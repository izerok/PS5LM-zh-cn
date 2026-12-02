// Fan management (fan_control.hpp): the boot probe, the watcher that keeps
// a user-set target temperature applied, and the two executors behind it.
//
// The probe is read-only: open /dev/icc_fan and GET the autoservo object.
// Its read-back at boot is also the factory target for this session -- the
// firmware has just reset the target to the factory profile to start this
// app, and nothing else writes the byte. When the probe works the title
// enforces the setting itself; when it does not (the expected case: the
// title may not even read the temperature sensors), the bundled
// ps5lm-fan.elf payload does, sent to elfldr the way ps5-exporter is, and
// reports back over a loopback status port.
//
// Either way the setting is one file (fan-target.txt in the data root) and
// the clamp in fan_control.hpp decides what may be written. Every write is
// GET fresh -> change byte 5 -> SET -> GET to verify, and is logged.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "fan_control.hpp"

#include "log.hpp"
#include "stats.hpp"
#include "storage.hpp"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace ps5lm {
namespace {

using namespace fan_detail;

constexpr const char * kDevice = "/dev/icc_fan";
constexpr const char * kSettingName = "fan-target.txt";
constexpr const char * kFactoryName = "fan-factory.txt";  // shared with the payload
constexpr const char * kPayloadAppPath = "/app0/payloads/ps5lm-fan.elf";
constexpr int          kPayloadStatusPort = 9107;  // the exporter's is 9100
constexpr double       kCycleS = 15.0;             // the watcher's period
constexpr double       kPayloadSendThrottleS = 60.0;  // like the exporter's retry

std::mutex       g_mutex;
FanStatus        g_status;
StatsCollector * g_stats = nullptr;
double           g_last_payload_send = -1e18;  // steady seconds
int              g_logged_clamp_refusal = -2;  // the setting value last logged as refused

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- the settings and factory-record files --------------------------------------

bool read_setting(int & celsius) {
    std::ifstream in(data_path(kSettingName));
    if (!in) {
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    return parse_fan_setting(ss.str(), celsius);
}

bool read_factory_record(int & celsius) {
    std::ifstream in(data_path(kFactoryName));
    if (!in) {
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    return parse_fan_setting(ss.str(), celsius) && celsius > 0;
}

void write_factory_record(int celsius) {
    std::ofstream out(data_path(kFactoryName), std::ios::trunc);
    if (out) {
        out << format_fan_setting(celsius);
    }
}

// ---- the device, from the title ---------------------------------------------------

struct Probe {
    bool ok = false;
    int  stage = 0;    // 0 open, 1 GET
    int  err = 0;      // errno of the failed step
    int  current = -1;
};

Probe probe_device() {
    Probe p;
    const int fd = open(kDevice, O_RDONLY);
    if (fd < 0) {
        p.err = errno;
        return p;
    }
    uint8_t obj[kFanObjectSize] = {};
    if (ioctl(fd, (unsigned long) kFanIoctlGet, obj) != 0) {
        p.stage = 1;
        p.err = errno;
        close(fd);
        return p;
    }
    close(fd);
    p.ok = true;
    p.current = fan_object_target(obj);
    return p;
}

// A fresh read of the target in effect; false when the device will not answer.
bool device_read(int & current) {
    const int fd = open(kDevice, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    uint8_t obj[kFanObjectSize] = {};
    const bool ok = ioctl(fd, (unsigned long) kFanIoctlGet, obj) == 0;
    close(fd);
    if (ok) {
        current = fan_object_target(obj);
    }
    return ok;
}

// One enforcement write: fresh GET, change byte 5 only, SET the whole
// object, GET again to verify. 0 when the target is in effect afterwards
// (or already was); 1 read failed, 2 write failed, 3 verify failed.
int device_apply(int want, int & current) {
    const int fd = open(kDevice, O_RDONLY);
    if (fd < 0) {
        return 1;
    }
    uint8_t obj[kFanObjectSize] = {};
    if (ioctl(fd, (unsigned long) kFanIoctlGet, obj) != 0) {
        close(fd);
        return 1;
    }
    current = fan_object_target(obj);
    if (current == want) {
        close(fd);
        return 0;
    }
    fan_object_set_target(obj, want);
    if (ioctl(fd, (unsigned long) kFanIoctlSet, obj) != 0) {
        close(fd);
        return 2;
    }
    uint8_t back[kFanObjectSize] = {};
    if (ioctl(fd, (unsigned long) kFanIoctlGet, back) != 0) {
        close(fd);
        return 3;
    }
    close(fd);
    current = fan_object_target(back);
    return current == want ? 0 : 3;
}

// ---- the payload executor -----------------------------------------------------------

// The payload's one-line status, parsed. False when it does not answer.
bool payload_status(int & factory, int & current, bool & applied) {
    const std::string body = http_get(kPayloadStatusPort, "/", 1);
    if (body.empty()) {
        return false;
    }
    long long f = -1, c = -1;
    if (!json_get_int(body, "factory", f) || !json_get_int(body, "current", c)) {
        return false;
    }
    factory = (int) f;
    current = (int) c;
    applied = body.find("\"applied\":true") != std::string::npos;
    return true;
}

// Sends the bundled payload when it is not answering, throttled like the
// exporter's resend (elfldr may come later, or not run at all).
void ensure_payload() {
    int f, c;
    bool a;
    if (payload_status(f, c, a)) {
        return;
    }
    static std::mutex send_mutex;
    std::lock_guard<std::mutex> lock(send_mutex);
    const double t = now_s();
    if (t - g_last_payload_send < kPayloadSendThrottleS) {
        return;
    }
    g_last_payload_send = t;
    const bool sent = send_payload(sandbox_path(kPayloadAppPath).c_str(), 9021);
    ps5lm::log_line("fan: payload not running; %s\n",
                    sent ? "sent the bundled fan payload to elfldr" : "no elfldr on 9021 to load it");
}

void publish() {
    if (!g_stats) {
        return;
    }
    FanStatus s;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        s = g_status;
    }
    g_stats->set_fan(s.factory_c, s.current_c, s.custom_active);
}

// ---- one watcher cycle -----------------------------------------------------------------

// Title executor. Returns nothing; state lands in g_status.
void cycle_title() {
    int custom = -1;
    const bool has_custom = read_setting(custom);
    int factory = -1, failures = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        factory = g_status.factory_c;
        failures = g_status.write_failures;
        g_status.custom_c = has_custom ? custom : -1;
        if (!has_custom) {
            g_status.custom_active = false;
        }
    }
    if (has_custom && factory > 0 && !fan_target_allowed(custom, factory)) {
        // The file's value may not be written (hand-edited, or the factory
        // target changed with a board/firmware change). Say so once per value.
        bool log_it = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            log_it = g_logged_clamp_refusal != custom;
            g_logged_clamp_refusal = custom;
            g_status.custom_active = false;
        }
        if (log_it) {
            ps5lm::log_line("fan: setting %d C is outside the allowed range %d..%d C; not applying it\n", custom,
                            kFanTargetFloorC, factory);
        }
        int cur = -1;
        if (device_read(cur)) {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_status.current_c = cur;
        }
        return;
    }
    if (has_custom && factory > 0) {
        if (failures >= 3) {
            // Writes stopped after three failures (a new setting or a reset
            // zeroes the count); keep the read-back honest meanwhile.
            int cur = -1;
            if (device_read(cur)) {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_status.current_c = cur;
                g_status.custom_active = cur == custom;
            }
            return;
        }
        int cur = -1;
        const int rc = device_apply(custom, cur);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (cur >= 0) {
            g_status.current_c = cur;
        }
        if (rc == 0) {
            g_status.custom_active = true;
            g_status.write_failures = 0;
        } else {
            g_status.custom_active = false;
            ++g_status.write_failures;
            if (g_status.write_failures >= 3) {
                ps5lm::log_line("fan: write failed three times in a row (last rc %d); stopping writes\n", rc);
            } else {
                ps5lm::log_line("fan: write of target %d C failed (rc %d), failure %d of 3\n", custom, rc,
                                g_status.write_failures);
            }
        }
        return;
    }
    // Automatic: keep the displayed current target honest with a read.
    int cur = -1;
    if (device_read(cur)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.current_c = cur;
        g_status.custom_active = false;
        g_status.write_failures = 0;
    }
}

// Payload executor: the payload holds the device; here we keep it delivered
// and mirror what it reports.
void cycle_payload() {
    int custom = -1;
    const bool has_custom = read_setting(custom);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.custom_c = has_custom ? custom : -1;
    }
    if (has_custom) {
        ensure_payload();
    }
    int f = -1, c = -1;
    bool applied = false;
    if (payload_status(f, c, applied)) {
        bool record_factory = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (f > 0) {
                record_factory = g_status.factory_c <= 0;
                g_status.factory_c = f;
            }
            if (c >= 0) {
                g_status.current_c = c;
            }
            g_status.custom_active = has_custom && applied && c == custom;
        }
        if (record_factory) {
            write_factory_record(f);
        }
    } else if (!has_custom) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.custom_active = false;
    }
}

void watcher_main() {
    const Probe p = probe_device();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.probed = true;
        if (p.ok) {
            g_status.executor = FanExecutor::title;
            g_status.factory_c = p.current;
            g_status.current_c = p.current;
        } else {
            g_status.executor = FanExecutor::payload;
            // A factory record from an earlier boot is a hint until the
            // payload reports its own fresh read.
            int recorded = -1;
            if (read_factory_record(recorded)) {
                g_status.factory_c = recorded;
            }
        }
    }
    if (p.ok) {
        ps5lm::log_line("fan: probe ok: %s answers the title (current target %d C, taken as the factory target); "
                        "executor: title\n",
                        kDevice, p.current);
    } else {
        ps5lm::log_line("fan: probe failed: %s %s: %s (errno %d); executor: payload\n", kDevice,
                        p.stage == 0 ? "open" : "GET", std::strerror(p.err), p.err);
    }
    publish();
    for (;;) {
        FanExecutor ex;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ex = g_status.executor;
        }
        // cycle_* take g_mutex themselves, in short sections; the device and
        // network work happens outside it.
        if (ex == FanExecutor::title) {
            cycle_title();
        } else {
            cycle_payload();
        }
        publish();
        std::this_thread::sleep_for(std::chrono::milliseconds((long long) (kCycleS * 1000)));
    }
}

}  // namespace

void fan_control_start(StatsCollector * stats) {
    g_stats = stats;
    if (data_root().empty()) {
        ps5lm::log_line("fan: no data root; fan control is off\n");
        return;
    }
    std::thread([] { watcher_main(); }).detach();
}

FanStatus fan_status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

int fan_set_target(int celsius, std::string & error) {
    if (data_root().empty()) {
        error = "fan control is not available on this server";
        return 503;
    }
    FanStatus s = fan_status();
    if (!s.probed) {
        error = "fan control is still starting";
        return 503;
    }
    if (s.factory_c <= 0 && s.executor == FanExecutor::payload) {
        // The clamp needs the factory target, which only the payload can
        // read on this path: get it running and wait briefly for its report.
        ensure_payload();
        for (int i = 0; i < 12 && s.factory_c <= 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            int f = -1, c = -1;
            bool applied = false;
            if (payload_status(f, c, applied) && f > 0) {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_status.factory_c = f;
                if (c >= 0) {
                    g_status.current_c = c;
                }
                s = g_status;
            }
        }
    }
    if (s.factory_c <= 0) {
        error = "the factory fan target is not known yet; fan control is unavailable";
        return 503;
    }
    if (!fan_target_allowed(celsius, s.factory_c)) {
        error = "target must be between " + std::to_string(kFanTargetFloorC) + " and the factory target (" +
                std::to_string(s.factory_c) + " C)";
        return 400;
    }
    {
        std::ofstream out(data_path(kSettingName), std::ios::trunc);
        if (!out) {
            error = "cannot write the fan setting";
            return 500;
        }
        out << format_fan_setting(celsius);
        out.close();
        if (!out) {
            error = "cannot write the fan setting";
            return 500;
        }
    }
    ps5lm::log_line("fan: target set to %d C (factory %d C, executor %s)\n", celsius, s.factory_c,
                    s.executor == FanExecutor::title ? "title" : "payload");
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.custom_c = celsius;
        g_status.write_failures = 0;  // a new setting retries writes
        g_logged_clamp_refusal = -2;
    }
    if (s.executor == FanExecutor::title) {
        cycle_title();  // apply at once, not at the next 15 s tick
    } else {
        ensure_payload();
    }
    publish();
    return 200;
}

int fan_reset(std::string & error) {
    if (data_root().empty()) {
        error = "fan control is not available on this server";
        return 503;
    }
    const FanStatus s = fan_status();
    {
        std::error_code ec;
        std::filesystem::remove(data_path(kSettingName), ec);
        if (ec) {
            error = "cannot remove the fan setting";
            return 500;
        }
    }
    ps5lm::log_line("fan: target cleared; back to automatic (factory %d C)\n", s.factory_c);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.custom_c = -1;
        g_status.custom_active = false;
        g_status.write_failures = 0;
    }
    if (s.executor == FanExecutor::title && s.factory_c > 0) {
        int cur = -1;
        const int rc = device_apply(s.factory_c, cur);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (cur >= 0) {
            g_status.current_c = cur;
        }
        g_status.custom_active = false;
        ps5lm::log_line("fan: factory target restored (rc %d, now %d C)\n", rc, cur);
    } else if (s.executor == FanExecutor::payload) {
        ensure_payload();  // the payload sees the setting go and restores it
    }
    publish();
    return 200;
}

}  // namespace ps5lm
