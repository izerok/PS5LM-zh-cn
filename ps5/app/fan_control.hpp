// Fan management: the one fan knob the console lets a process turn.
//
// The fan's closed loop lives in the southbridge controller; it works to a
// target temperature. That target is byte 5 of the 28-byte autoservo object
// /dev/icc_fan exchanges (GET 0xC01C8F08 reads it, SET 0xC01C8F07 writes the
// whole object back). Nothing else is writable in any useful sense: a manual
// duty register exists but the automatic controller ignores it, and there is
// no curve API. etaHEN, drakmor's fan_target and ps5upload all turn this same
// one knob, from payloads.
//
// The firmware resets the target to the factory profile at every app start
// and mode change, so a set target only sticks while something keeps
// re-applying it: a watcher here (or in the bundled payload) re-reads the
// object fresh every 15 seconds, changes byte 5, writes it back and reads
// again to verify.
//
// Whether the title itself may open /dev/icc_fan is not established (the
// title may not even read the temperature sensors; that is what
// ps5-exporter is for). fan_control_start probes the device read-only at
// start and picks the executor at runtime: the title's own watcher when the
// probe works, the bundled ps5lm-fan payload (sent to elfldr like the
// exporter) when it does not.
//
// The kernel forwards the target byte unchecked and no hardware overheat
// backstop is documented, so the clamp lives here and is not optional: a
// target may only be at or below the factory target read back this boot
// (cooler, never hotter), and never below kFanTargetFloorC. With no factory
// read-back there are no writes at all.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>

namespace ps5lm {

class StatsCollector;

// Starts the probe and, behind it, the watcher thread. Call once, after
// app_http_start. Never throws; with no data root it stays inert.
void fan_control_start(StatsCollector * stats);

enum class FanExecutor : uint8_t { none, title, payload };

struct FanStatus {
    FanExecutor executor = FanExecutor::none;  // who applies the target
    bool        probed = false;                // the boot probe has run
    int         factory_c = -1;   // the factory target read back this boot; -1 unknown
    int         current_c = -1;   // the target in effect at the last read-back; -1 unknown
    int         custom_c = -1;    // the user's setting; -1 = automatic (factory)
    bool        custom_active = false;  // the last read-back showed custom_c in effect
    int         write_failures = 0;         // consecutive failed enforcement writes
};

// A snapshot of the above, for the web endpoints and the dashboard.
FanStatus fan_status();

// Sets the user's target temperature: validates against the clamp (in
// payload mode, first makes sure the payload is running so the factory
// target is known), stores the setting and starts enforcing it at once.
// Returns an HTTP-style status (200, 400 out of range, 503 unavailable);
// on failure `error` says why, in the endpoints' message style.
int fan_set_target(int celsius, std::string & error);

// Back to automatic: drops the setting and, when a write path is available,
// puts the factory target back at once. The payload does the same when it
// sees the setting go. Same return contract as fan_set_target.
int fan_reset(std::string & error);

namespace fan_detail {

// ---- the device object (the research's numbers, one place) --------------------

inline constexpr uint32_t kFanIoctlGet = 0xC01C8F08;  // read the 28-byte autoservo object
inline constexpr uint32_t kFanIoctlSet = 0xC01C8F07;  // write it back whole
inline constexpr size_t   kFanObjectSize = 28;        // the size is part of the ABI
inline constexpr size_t   kFanTargetOffset = 5;       // byte 5 is the target temperature

// The clamp's floor: below this the fan would sit near full speed for no
// gain on a machine that runs all day.
inline constexpr int kFanTargetFloorC = 60;

inline int fan_object_target(const uint8_t obj[kFanObjectSize]) {
    return obj[kFanTargetOffset];
}

inline void fan_object_set_target(uint8_t obj[kFanObjectSize], int celsius) {
    obj[kFanTargetOffset] = (uint8_t) celsius;
}

// May `want` be written, given the factory target read back this boot?
// False when the factory value is unknown: no writes without it.
inline bool fan_target_allowed(int want, int factory) {
    return factory > 0 && want >= kFanTargetFloorC && want <= factory;
}

// ---- the settings file ----------------------------------------------------------
// fan-target.txt in the data root: one integer Celsius and nothing else.
// Absent (or unreadable as such) means automatic.

// Parses the file's whole text. Surrounding whitespace is fine; anything
// else (a second token, a fraction, junk) is not a setting.
inline bool parse_fan_setting(const std::string & text, int & celsius) {
    size_t at = 0;
    const auto skip_ws = [&] {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n' || text[at] == '\r')) {
            ++at;
        }
    };
    skip_ws();
    bool negative = false;
    if (at < text.size() && (text[at] == '-' || text[at] == '+')) {
        negative = text[at] == '-';
        ++at;
    }
    long long value = 0;
    int digits = 0;
    while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
        value = value * 10 + (text[at] - '0');
        ++digits;
        ++at;
        if (digits > 6) {
            return false;  // no real target has seven digits; stop before overflow
        }
    }
    if (digits == 0) {
        return false;
    }
    skip_ws();
    if (at != text.size()) {
        return false;
    }
    celsius = (int) (negative ? -value : value);
    return true;
}

inline std::string format_fan_setting(int celsius) {
    return std::to_string(celsius) + "\n";
}

// ---- a flat JSON integer ---------------------------------------------------------
// The integer value of "key" in a flat JSON object body (the
// /ps5lm/fan/target body {"celsius": 75}). False when absent or not an
// integer; a fraction or exponent is not an integer.
inline bool json_get_int(const std::string & body, const std::string & key, long long & out) {
    const std::string needle = "\"" + key + "\"";
    size_t at = body.find(needle);
    if (at == std::string::npos) {
        return false;
    }
    at += needle.size();
    const auto skip_ws = [&] {
        while (at < body.size() && (body[at] == ' ' || body[at] == '\t' || body[at] == '\n' || body[at] == '\r')) {
            ++at;
        }
    };
    skip_ws();
    if (at >= body.size() || body[at] != ':') {
        return false;
    }
    ++at;
    skip_ws();
    bool negative = false;
    if (at < body.size() && (body[at] == '-' || body[at] == '+')) {
        negative = body[at] == '-';
        ++at;
    }
    long long value = 0;
    int digits = 0;
    while (at < body.size() && body[at] >= '0' && body[at] <= '9') {
        value = value * 10 + (body[at] - '0');
        ++digits;
        ++at;
        if (digits > 9) {
            return false;
        }
    }
    if (digits == 0) {
        return false;
    }
    // The value must end the number: no fraction, no exponent, no letters.
    if (at < body.size() && body[at] != ',' && body[at] != '}' && body[at] != ' ' && body[at] != '\t' &&
        body[at] != '\n' && body[at] != '\r') {
        return false;
    }
    out = negative ? -value : value;
    return true;
}

}  // namespace fan_detail
}  // namespace ps5lm
