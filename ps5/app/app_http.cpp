// The app's own HTTP service (app_http.hpp): a small socket server in the
// title process. One listener thread, one thread per connection, plain
// POSIX sockets like the rest of the app (stats.cpp, main.cpp's probes).
//
// The forwarding half is a framing relay, not a store-and-forward proxy:
// request and response bodies move in socket-sized pieces, chunked bodies
// frame by frame, so llama-server's streamed (SSE) answers reach the
// browser as they are produced and a chat request's multi-megabyte image
// never sits whole in memory. Uploads are the one streamed-to-disk route,
// with the patches/0025 rules.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "app_http.hpp"

#include "fan_control.hpp"
#include "log.hpp"
#include "stats.hpp"
#include "storage.hpp"
#include "version.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

namespace ps5lm {
namespace {

using namespace app_http_detail;

StatsCollector * g_stats = nullptr;

// One upload at a time, as in patches/0025: two writers to the same folder
// invite half-written files.
std::mutex g_upload_mutex;
bool       g_upload_busy = false;  // under g_upload_mutex

constexpr uint64_t kMaxUploadBytes = 16ull << 30;
constexpr size_t   kHeadCap        = 64u << 10;
constexpr size_t   kJsonCap        = 1u << 20;

// ---- socket plumbing -----------------------------------------------------------

bool send_all(int fd, const char * data, size_t len) {
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    while (len > 0) {
        const ssize_t sent = send(fd, data, len, flags);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        data += sent;
        len -= (size_t) sent;
    }
    return true;
}

bool send_all(int fd, const std::string & s) {
    return send_all(fd, s.data(), s.size());
}

void set_timeouts(int fd, int seconds) {
    timeval tv = { seconds, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

void set_nodelay(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

// A receive buffer over one socket: the head parser, the body pumps and the
// upload writer all read through it, so bytes recv() pulled past a boundary
// are never lost.
struct SocketBuf {
    explicit SocketBuf(int f) : fd(f) {}
    int         fd;
    std::string data;
    size_t      pos = 0;
    bool        eof = false;

    // >0 bytes added, 0 at end of stream, -1 on error.
    int fill() {
        if (eof) {
            return 0;
        }
        if (pos > 0) {
            data.erase(0, pos);
            pos = 0;
        }
        char buf[65536];
        const ssize_t got = recv(fd, buf, sizeof(buf), 0);
        if (got < 0) {
            if (errno == EINTR) {
                return fill();
            }
            return -1;
        }
        if (got == 0) {
            eof = true;
            return 0;
        }
        data.append(buf, (size_t) got);
        return (int) got;
    }

    size_t avail() const { return data.size() - pos; }

    // The head, through the blank line. False on error, EOF or over the cap.
    bool read_head(std::string & head) {
        for (;;) {
            const size_t at = data.find("\r\n\r\n", pos);
            if (at != std::string::npos) {
                head = data.substr(pos, at + 4 - pos);
                pos = at + 4;
                return true;
            }
            if (avail() > kHeadCap || fill() <= 0) {
                return false;
            }
        }
    }

    // One line, CRLF included.
    bool read_line(std::string & line) {
        for (;;) {
            const size_t at = data.find("\r\n", pos);
            if (at != std::string::npos) {
                line = data.substr(pos, at + 2 - pos);
                pos = at + 2;
                return true;
            }
            if (avail() > kHeadCap || fill() <= 0) {
                return false;
            }
        }
    }

    // Up to `max` bytes; 0 at end of stream, -1 on error.
    ssize_t read_some(void * out, size_t max) {
        if (avail() == 0 && fill() <= 0) {
            return eof ? 0 : -1;
        }
        const size_t n = std::min(max, avail());
        std::memcpy(out, data.data() + pos, n);
        pos += n;
        return (ssize_t) n;
    }

    bool read_exact(uint64_t n, std::string & out) {
        out.clear();
        char buf[65536];
        while (n > 0) {
            const ssize_t got = read_some(buf, (size_t) std::min<uint64_t>(sizeof(buf), n));
            if (got <= 0) {
                return false;
            }
            out.append(buf, (size_t) got);
            n -= (uint64_t) got;
        }
        return true;
    }

    // Exactly n bytes onward to another socket.
    bool pump_to(int out, uint64_t n) {
        char buf[65536];
        while (n > 0) {
            const ssize_t got = read_some(buf, (size_t) std::min<uint64_t>(sizeof(buf), n));
            if (got <= 0 || !send_all(out, buf, (size_t) got)) {
                return false;
            }
            n -= (uint64_t) got;
        }
        return true;
    }

    // Chunked framing onward, frame by frame, trailers included.
    bool pump_chunked_to(int out) {
        std::string line;
        for (;;) {
            if (!read_line(line) || !send_all(out, line)) {
                return false;
            }
            uint64_t size = 0;
            if (!parse_chunk_size(line, size)) {
                return false;
            }
            if (size > 0) {
                if (!pump_to(out, size + 2)) {  // the frame and its CRLF
                    return false;
                }
                continue;
            }
            // The terminal chunk: trailer lines until the blank one.
            for (;;) {
                if (!read_line(line) || !send_all(out, line)) {
                    return false;
                }
                if (line == "\r\n") {
                    return true;
                }
            }
        }
    }

    bool pump_to_eof(int out) {
        char buf[65536];
        for (;;) {
            const ssize_t got = read_some(buf, sizeof(buf));
            if (got < 0) {
                return false;
            }
            if (got == 0) {
                return true;
            }
            if (!send_all(out, buf, (size_t) got)) {
                return false;
            }
        }
    }
};

// ---- responses -------------------------------------------------------------------

const char * reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        case 507: return "Insufficient Storage";
        default: return "Status";
    }
}

void send_body(int fd, int status, const std::string & content_type, const std::string & body) {
    char head[256];
    std::snprintf(head, sizeof(head), "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                  status, reason_phrase(status), content_type.c_str(), body.size());
    send_all(fd, head, std::strlen(head));
    send_all(fd, body);
}

void send_json(int fd, int status, const std::string & body) {
    send_body(fd, status, "application/json; charset=utf-8", body);
}

// The patches/0025 error shape, so the web UI sees one contract on both
// implementations.
void send_error(int fd, int status, const std::string & message) {
    send_json(fd, status,
              "{\"error\":{\"message\":\"" + json_escape(message) + "\",\"type\":\"ps5lm_model_files_error\",\"code\":" +
                  std::to_string(status) + "}}");
}

// ---- shared state ------------------------------------------------------------------

std::string models_dir() {
    return data_root() + "/models";
}

const char * state_text(ServerState s) {
    switch (s) {
        case ServerState::loading: return "loading";
        case ServerState::ready: return "ready";
        case ServerState::generating: return "generating";
        case ServerState::failed: return "failed";
        default: return "no_model";
    }
}

struct Running {
    bool        any = false;
    std::string path;  // the running model's full path, when any
    ServerState state = ServerState::no_model;
};

Running running() {
    Running r;
    if (!g_stats) {
        return r;
    }
    const Live live = g_stats->snapshot();
    r.state = live.state;
    if (!live.model_file.empty() && live.state != ServerState::no_model) {
        r.any = true;
        r.path = live.model_file;
    }
    return r;
}

std::string base_name_of(const std::string & path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::vector<std::string> list_names(const std::string & dir) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto & e : std::filesystem::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        if (valid_name(n)) {
            names.push_back(n);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::string file_entry_json(const std::string & dir, const std::vector<std::string> & names, const std::string & name) {
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(dir + "/" + name, ec);
    const bool proj = is_mmproj(name);
    const std::string paired = proj ? std::string() : find_mmproj(names, name);
    return "{\"name\":\"" + json_escape(name) + "\",\"size_bytes\":" + std::to_string(ec ? 0 : size) +
           ",\"is_mmproj\":" + (proj ? "true" : "false") + ",\"loadable\":" + (loadable(name) ? "true" : "false") +
           ",\"mmproj\":" + (paired.empty() ? "null" : "\"" + json_escape(paired) + "\"") + "}";
}

void space_json(const std::string & dir, std::string & free_out, std::string & total_out) {
    std::error_code ec;
    const std::filesystem::space_info space = std::filesystem::space(dir, ec);
    if (ec) {
        free_out = total_out = "null";
        return;
    }
    free_out = std::to_string(space.available);
    total_out = std::to_string(space.capacity);
}

// The choice + trigger write behind start/stop/switch, exactly the order
// patches/0025 set: clear the manual override (it outranks the choice at
// boot), write the choice, then the trigger the app polls for. On a trigger
// failure the choice goes again, so a later restart does not pick up a
// switch nobody asked for.
bool write_choice_and_trigger(int fd, const std::string & choice, const std::string & trigger) {
    const std::string root = data_root();
    {
        std::error_code ec;
        std::filesystem::remove(root + "/app-args.txt", ec);
        if (ec) {
            send_error(fd, 500, "cannot clear the manual model override");
            return false;
        }
    }
    const std::string choice_path = root + "/model.txt";
    {
        std::ofstream out(choice_path, std::ios::trunc);
        if (!out) {
            send_error(fd, 500, "cannot write the model choice");
            return false;
        }
        out << choice << "\n";
        out.close();
        if (!out) {
            send_error(fd, 500, "cannot write the model choice");
            return false;
        }
    }
    {
        std::ofstream out(root + "/switch-request.txt", std::ios::trunc);
        if (!out) {
            std::error_code ec;
            std::filesystem::remove(choice_path, ec);
            send_error(fd, 500, "cannot write the switch request");
            return false;
        }
        out << trigger << "\n";
        out.close();
        if (!out) {
            std::error_code ec;
            std::filesystem::remove(choice_path, ec);
            send_error(fd, 500, "cannot write the switch request");
            return false;
        }
    }
    return true;
}

bool upload_in_progress() {
    std::lock_guard<std::mutex> lock(g_upload_mutex);
    return g_upload_busy;
}

// A small JSON request body, whole (these carry only file names).
bool read_json_body(int fd, const Head & head, SocketBuf & in, std::string & body) {
    if (head.chunked()) {
        // De-chunk into memory, capped: these bodies are a few hundred bytes.
        body.clear();
        std::string line;
        for (;;) {
            if (!in.read_line(line)) {
                send_error(fd, 400, "invalid request body");
                return false;
            }
            uint64_t size = 0;
            if (!parse_chunk_size(line, size)) {
                send_error(fd, 400, "invalid request body");
                return false;
            }
            if (size == 0) {
                // Trailers until the blank line; the body is complete.
                for (;;) {
                    if (!in.read_line(line)) {
                        send_error(fd, 400, "invalid request body");
                        return false;
                    }
                    if (line == "\r\n") {
                        return true;
                    }
                }
            }
            if (body.size() + size > kJsonCap) {
                send_error(fd, 413, "request body too large");
                return false;
            }
            std::string chunk;
            if (!in.read_exact(size + 2, chunk)) {  // the frame and its CRLF
                send_error(fd, 400, "invalid request body");
                return false;
            }
            body.append(chunk, 0, (size_t) size);
        }
    }
    const long long len = head.content_length();
    if (len < 0) {
        send_error(fd, len == -1 ? 411 : 400, "a JSON body with a Content-Length is required");
        return false;
    }
    if (len > (long long) kJsonCap) {
        send_error(fd, 413, "request body too large");
        return false;
    }
    if (!in.read_exact((uint64_t) len, body)) {
        send_error(fd, 400, "invalid request body");
        return false;
    }
    return true;
}

// ---- /ps5lm/* handlers -------------------------------------------------------------

void handle_status(int fd) {
    if (data_root().empty()) {
        send_error(fd, 501, "model file management is not available on this server");
        return;
    }
    const Running r = running();
    std::string free_json, total_json;
    space_json(models_dir(), free_json, total_json);
    std::string body = "{\"version\":\"" PS5LM_VERSION "\",\"state\":\"" + std::string(state_text(r.state)) + "\",\"running\":";
    if (r.any) {
        body += "{\"name\":\"" + json_escape(base_name_of(r.path)) + "\",\"path\":\"" + json_escape(r.path) + "\"}";
    } else {
        body += "null";
    }
    body += ",\"models_dir\":\"" + json_escape(models_dir()) + "\",\"free_bytes\":" + free_json +
            ",\"total_bytes\":" + total_json + "}";
    send_json(fd, 200, body);
}

void handle_list(int fd) {
    if (data_root().empty()) {
        send_error(fd, 501, "model file management is not available on this server");
        return;
    }
    const std::string dir = models_dir();
    const std::vector<std::string> names = list_names(dir);
    std::string files;
    for (const auto & n : names) {
        if (!files.empty()) {
            files += ",";
        }
        files += file_entry_json(dir, names, n);
    }
    std::string free_json, total_json;
    space_json(dir, free_json, total_json);
    send_json(fd, 200,
              "{\"models_dir\":\"" + json_escape(dir) + "\",\"free_bytes\":" + free_json + ",\"total_bytes\":" + total_json +
                  ",\"files\":[" + files + "]}");
}

void handle_upload(int fd, const Head & head, SocketBuf & in, const std::string & query) {
    if (data_root().empty()) {
        send_error(fd, 501, "model file management is not available on this server");
        return;
    }
    std::string name;
    if (!query_param(query, "name", name) || !valid_name(name)) {
        send_error(fd, 400, "invalid file name: a plain .gguf name is required");
        return;
    }
    const long long declared_ll = head.chunked() ? -1 : head.content_length();
    if (declared_ll < 0) {
        send_error(fd, 411, "upload needs a Content-Length header");
        return;
    }
    const uint64_t declared = (uint64_t) declared_ll;
    if (declared > kMaxUploadBytes) {
        send_error(fd, 413, "file is larger than the 16 GiB upload limit");
        return;
    }
    const std::string dir = models_dir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    ec.clear();
    const std::filesystem::space_info space = std::filesystem::space(dir, ec);
    if (ec) {
        send_error(fd, 500, "cannot stat the models folder");
        return;
    }
    // Keep a little headroom so the drive never fills to the last byte.
    if (declared > space.available || space.available - declared < (1ull << 20)) {
        send_error(fd, 507, "not enough free space for this file");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_upload_mutex);
        if (g_upload_busy) {
            send_error(fd, 409, "another upload is in progress");
            return;
        }
        g_upload_busy = true;
    }
    struct BusyGuard {
        ~BusyGuard() {
            std::lock_guard<std::mutex> lock(g_upload_mutex);
            g_upload_busy = false;
        }
    } guard;

    const std::string tmp_path = dir + "/" + name + ".part";
    const std::string final_path = dir + "/" + name;
    if (std::filesystem::exists(final_path, ec)) {
        send_error(fd, 409, "a file with this name already exists");
        return;
    }
    // A stale temp file from an interrupted upload must not block a retry.
    std::filesystem::remove(tmp_path, ec);

    FILE * file = std::fopen(tmp_path.c_str(), "wb");
    if (!file) {
        send_error(fd, 500, "cannot create the upload file");
        return;
    }
    // Stream the body to disk; the first four bytes must be the GGUF magic.
    // Bytes before the magic is settled stay in `pending`, as in patches/0025.
    bool magic_checked = false, magic_ok = false, write_failed = false, read_failed = false;
    uint64_t written = 0;
    std::string pending;
    char chunk[65536];
    while (written + pending.size() < declared) {
        const size_t want = (size_t) std::min<uint64_t>(sizeof(chunk), declared - written - pending.size());
        const ssize_t got = in.read_some(chunk, want);
        if (got <= 0) {
            read_failed = true;
            break;
        }
        if (!magic_checked) {
            pending.append(chunk, (size_t) got);
            if (pending.size() < 4) {
                continue;
            }
            magic_checked = true;
            if (pending.compare(0, 4, "GGUF") != 0) {
                break;  // not a GGUF file, stop the stream
            }
            magic_ok = true;
            if (std::fwrite(pending.data(), 1, pending.size(), file) != pending.size()) {
                write_failed = true;
                break;
            }
            written += pending.size();
            pending.clear();
            continue;
        }
        if (std::fwrite(chunk, 1, (size_t) got, file) != (size_t) got) {
            write_failed = true;
            break;
        }
        written += (uint64_t) got;
    }
    std::fclose(file);
    if (!magic_ok || write_failed || read_failed || written != declared) {
        std::filesystem::remove(tmp_path, ec);
        if (magic_checked && !magic_ok) {
            send_error(fd, 400, "not a GGUF file");
        } else if (write_failed) {
            send_error(fd, 500, "cannot write the upload file");
        } else {
            send_error(fd, 400, "upload was interrupted");
        }
        return;
    }
    std::filesystem::rename(tmp_path, final_path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        send_error(fd, 500, "cannot move the upload into place");
        return;
    }
    send_json(fd, 201, file_entry_json(dir, list_names(dir), name));
}

void handle_delete(int fd, const std::string & name) {
    if (data_root().empty()) {
        send_error(fd, 501, "model file management is not available on this server");
        return;
    }
    if (!valid_name(name)) {
        send_error(fd, 400, "invalid file name");
        return;
    }
    const std::string path = models_dir() + "/" + name;
    if (path == running().path) {
        send_error(fd, 409, "the running model cannot be deleted");
        return;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        send_error(fd, 400, "no such file");
        return;
    }
    if (!std::filesystem::remove(path, ec) || ec) {
        send_error(fd, 500, "cannot delete the file");
        return;
    }
    send_json(fd, 200, "{\"deleted\":\"" + json_escape(name) + "\"}");
}

void handle_rename(int fd, const Head & head, SocketBuf & in) {
    if (data_root().empty()) {
        send_error(fd, 501, "model file management is not available on this server");
        return;
    }
    std::string body, from, to;
    if (!read_json_body(fd, head, in, body)) {
        return;
    }
    if (!json_get_string(body, "from", from) || !json_get_string(body, "to", to) || !valid_name(from) || !valid_name(to)) {
        send_error(fd, 400, "invalid file name: plain .gguf names are required");
        return;
    }
    const std::string from_path = models_dir() + "/" + from;
    const std::string to_path = models_dir() + "/" + to;
    if (from_path == running().path) {
        send_error(fd, 409, "the running model cannot be renamed");
        return;
    }
    std::error_code ec;
    if (!std::filesystem::exists(from_path, ec)) {
        send_error(fd, 400, "no such file");
        return;
    }
    if (std::filesystem::exists(to_path, ec)) {
        send_error(fd, 409, "a file with the new name already exists");
        return;
    }
    std::filesystem::rename(from_path, to_path, ec);
    if (ec) {
        send_error(fd, 500, "cannot rename the file");
        return;
    }
    send_json(fd, 200, "{\"from\":\"" + json_escape(from) + "\",\"to\":\"" + json_escape(to) + "\"}");
}

// Start and switch are one act here, as on the TV: write the choice and let
// the app restart into it. With nothing running it is a start; with a model
// running it is a switch.
void handle_start(int fd, const Head & head, SocketBuf & in) {
    if (data_root().empty()) {
        send_error(fd, 501, "model file management is not available on this server");
        return;
    }
    std::string body, name;
    if (!read_json_body(fd, head, in, body)) {
        return;
    }
    if (!json_get_string(body, "name", name) || !valid_name(name) || !loadable(name)) {
        send_error(fd, 400, "not a loadable model file");
        return;
    }
    if (upload_in_progress()) {
        send_error(fd, 409, "an upload is in progress");
        return;
    }
    const std::string path = models_dir() + "/" + name;
    if (path == running().path) {
        send_error(fd, 409, "this model is already running");
        return;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        send_error(fd, 400, "no such file");
        return;
    }
    if (!write_choice_and_trigger(fd, path, name)) {
        return;
    }
    send_json(fd, 200, "{\"restarting\":true,\"model\":\"" + json_escape(name) + "\"}");
}

void handle_stop(int fd) {
    if (data_root().empty()) {
        send_error(fd, 501, "model file management is not available on this server");
        return;
    }
    if (upload_in_progress()) {
        send_error(fd, 409, "an upload is in progress");
        return;
    }
    if (!running().any) {
        send_error(fd, 409, "no model is running");
        return;
    }
    // "none" is the library's word for an unload (main.cpp's boot reads it).
    if (!write_choice_and_trigger(fd, "none", "none")) {
        return;
    }
    send_json(fd, 200, "{\"restarting\":true,\"model\":null}");
}

// ---- /ps5lm/fan* handlers ------------------------------------------------------------
// The fan's one knob (fan_control.cpp): the autoservo target temperature.
// Temperatures and the duty come from the stats snapshot (read through
// ps5-exporter, as the dashboard's are); the targets and the executor are
// fan_control's own state.

const char * executor_text(FanExecutor e) {
    switch (e) {
        case FanExecutor::title: return "title";
        case FanExecutor::payload: return "payload";
        default: return "none";
    }
}

std::string fan_status_json() {
    const FanStatus fs = fan_status();
    const Live live = g_stats ? g_stats->snapshot() : Live();
    const auto num = [](int v) { return v < 0 ? std::string("null") : std::to_string(v); };
    const auto temp = [](float t) {
        if (t < -100) {
            return std::string("null");
        }
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.0f", (double) t);
        return std::string(buf);
    };
    const auto duty = [](float f) {
        if (f < 0) {
            return std::string("null");
        }
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3f", (double) f);
        return std::string(buf);
    };
    return "{\"executor\":\"" + std::string(executor_text(fs.executor)) +
           "\",\"factory_celsius\":" + num(fs.factory_c) + ",\"current_celsius\":" + num(fs.current_c) +
           ",\"custom_celsius\":" + num(fs.custom_c) + ",\"custom_active\":" + (fs.custom_active ? "true" : "false") +
           ",\"soc_celsius\":" + temp(live.soc_temp) + ",\"cpu_celsius\":" + temp(live.cpu_temp) +
           ",\"fan_duty\":" + duty(live.fan) + "}";
}

void handle_fan(int fd) {
    if (data_root().empty()) {
        send_error(fd, 501, "fan control is not available on this server");
        return;
    }
    send_json(fd, 200, fan_status_json());
}

void handle_fan_target(int fd, const Head & head, SocketBuf & in) {
    if (data_root().empty()) {
        send_error(fd, 501, "fan control is not available on this server");
        return;
    }
    std::string body;
    if (!read_json_body(fd, head, in, body)) {
        return;
    }
    long long celsius = 0;
    if (!fan_detail::json_get_int(body, "celsius", celsius)) {
        send_error(fd, 400, "a JSON body with an integer \"celsius\" is required");
        return;
    }
    std::string error;
    const int rc = fan_set_target((int) celsius, error);
    if (rc != 200) {
        send_error(fd, rc, error);
        return;
    }
    send_json(fd, 200, fan_status_json());
}

void handle_fan_reset(int fd) {
    if (data_root().empty()) {
        send_error(fd, 501, "fan control is not available on this server");
        return;
    }
    std::string error;
    const int rc = fan_reset(error);
    if (rc != 200) {
        send_error(fd, rc, error);
        return;
    }
    send_json(fd, 200, fan_status_json());
}

// ---- the management page -------------------------------------------------------------
// One page, no assets, drawn only from this service's own endpoints. It is
// what "/" shows while no model runs, and it stays reachable at /ps5lm.

const char kPage[] = R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>PS5LM 模型管理</title>
<style>
body{font-family:system-ui,sans-serif;margin:2em auto;max-width:56em;padding:0 1em;color:#222}
h1{font-size:1.4em} h2{font-size:1.15em;margin-top:1.4em}
table{border-collapse:collapse;width:100%}
td,th{border-bottom:1px solid #ddd;padding:.45em .5em;text-align:left;vertical-align:top}
button{margin-right:.4em;padding:.35em .9em;cursor:pointer}
button:disabled{opacity:.45;cursor:default}
.tag{color:#666;font-size:.85em;margin-right:.5em}
#status{background:#f4f6f8;border-radius:.5em;padding:.8em 1em;margin:1em 0}
progress{width:100%;height:1.1em}
.mut{color:#666}
</style>
</head>
<body>
<h1>PS5LM 模型管理</h1>
<div id="status">正在读取状态…</div>
<p>
  <input type="file" id="file" accept=".gguf">
  <button id="upload">上传模型</button>
  <button id="stop">停止当前模型</button>
</p>
<progress id="prog" value="0" max="1" style="display:none"></progress>
<table>
<thead><tr><th>文件</th><th>大小</th><th>说明</th><th>操作</th></tr></thead>
<tbody id="rows"></tbody>
</table>
<p class="mut">启动、停止、切换都会让 app 重启一次（约半分钟），页面会自动恢复刷新。聊天界面在模型就绪后回到根路径。</p>
<h2>风扇</h2>
<div id="fan">正在读取风扇状态…</div>
<p>
  <label>目标温度 <input type="number" id="fanTarget" min="60" step="1" style="width:6em"> °C</label>
  <button id="fanSet">设置目标</button>
  <button id="fanReset">恢复自动</button>
</p>
<p class="mut">目标温度只能设在 60 °C 到出厂目标之间：设得越低，风扇越早介入，机器更凉也更吵。设置由 app 持续巡检保持，app 重启后自动恢复；「恢复自动」回到出厂目标。没设置过时这里只显示状态。</p>
<script>
const $ = id => document.getElementById(id);
let cur = { state: 'no_model', running: null };
function gib(n){ return n == null ? '未知' : (n / 1073741824).toFixed(2) + ' GiB'; }
function stateText(s){
  const map = { loading: '正在加载模型', ready: '就绪', generating: '正在生成', failed: '已停止（出错）', no_model: '没有模型在运行' };
  return map[s] || s;
}
async function api(path, opts){
  const res = await fetch(path, opts);
  const data = await res.json().catch(() => ({}));
  if (!res.ok) throw new Error((data.error && data.error.message) || ('HTTP ' + res.status));
  return data;
}
async function refresh(){
  try {
    const s = await api('/ps5lm/status');
    const m = await api('/ps5lm/models');
    cur = s;
    $('status').textContent = '状态：' + stateText(s.state)
      + (s.running ? '（' + s.running.name + '）' : '')
      + '；模型文件夹 ' + m.models_dir + '；剩余空间 ' + gib(m.free_bytes) + ' / ' + gib(m.total_bytes)
      + '；版本 ' + s.version;
    $('stop').disabled = !s.running;
    const tb = $('rows');
    tb.textContent = '';
    for (const f of m.files) {
      const tr = document.createElement('tr');
      const running = s.running && s.running.path.endsWith('/' + f.name);
      const c1 = document.createElement('td'); c1.textContent = f.name; tr.appendChild(c1);
      const c2 = document.createElement('td'); c2.textContent = gib(f.size_bytes); tr.appendChild(c2);
      const c3 = document.createElement('td');
      const tags = [];
      if (f.is_mmproj) tags.push('图像投影器');
      if (f.mmproj) tags.push('投影器：' + f.mmproj);
      if (running) tags.push('运行中');
      c3.textContent = tags.join('；'); tr.appendChild(c3);
      const c4 = document.createElement('td');
      if (f.loadable && !running) {
        const b = document.createElement('button');
        b.textContent = s.running ? '切换' : '启动';
        b.onclick = () => act(() => api('/ps5lm/models/start', { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ name: f.name }) }));
        c4.appendChild(b);
      }
      const br = document.createElement('button');
      br.textContent = '改名';
      br.disabled = running;
      br.onclick = () => {
        const to = prompt('新的文件名（.gguf）：', f.name);
        if (to && to !== f.name) act(() => api('/ps5lm/models/rename', { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ from: f.name, to }) }));
      };
      c4.appendChild(br);
      const bd = document.createElement('button');
      bd.textContent = '删除';
      bd.disabled = running;
      bd.onclick = () => { if (confirm('删除 ' + f.name + '？')) act(() => api('/ps5lm/models/' + encodeURIComponent(f.name), { method: 'DELETE' })); };
      c4.appendChild(bd);
      tr.appendChild(c4);
      tb.appendChild(tr);
    }
    if (!m.files.length) {
      const tr = document.createElement('tr');
      const td = document.createElement('td');
      td.colSpan = 4; td.textContent = '还没有模型文件，先上传一个 .gguf。';
      tr.appendChild(td); tb.appendChild(tr);
    }
  } catch (e) {
    $('status').textContent = '服务暂时不应答（app 可能正在重启），稍后自动重试…';
  }
  refreshFan();
}
async function refreshFan(){
  try {
    const f = await api('/ps5lm/fan');
    const deg = v => v == null ? '未知' : v + ' °C';
    $('fan').textContent = 'SoC ' + deg(f.soc_celsius) + '；CPU ' + deg(f.cpu_celsius)
      + '；风扇占空比 ' + (f.fan_duty == null ? '未知' : Math.round(f.fan_duty * 100) + '%')
      + '；当前目标 ' + deg(f.current_celsius) + '（出厂 ' + deg(f.factory_celsius) + '）'
      + (f.custom_celsius != null
          ? (f.custom_active ? '；自定义 ' + f.custom_celsius + ' °C 生效中' : '；自定义 ' + f.custom_celsius + ' °C 已设置，等待生效')
          : '；自动（出厂目标）')
      + '；执行：' + (f.executor === 'title' ? 'app 直写' : f.executor === 'payload' ? '随包 payload' : '未就绪');
    if (f.factory_celsius != null) $('fanTarget').max = f.factory_celsius;
    if (document.activeElement !== $('fanTarget') && f.custom_celsius != null) $('fanTarget').value = f.custom_celsius;
  } catch (e) {
    $('fan').textContent = '风扇状态暂时不可用。';
  }
}
async function act(fn){
  try { await fn(); } catch (e) { alert(e.message); }
  setTimeout(refresh, 800);
}
$('stop').onclick = () => { if (confirm('停止当前模型？app 将不带模型重启。')) act(() => api('/ps5lm/models/stop', { method: 'POST' })); };
$('fanSet').onclick = () => {
  const v = parseInt($('fanTarget').value, 10);
  if (!Number.isFinite(v)) { alert('先填一个目标温度'); return; }
  act(() => api('/ps5lm/fan/target', { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ celsius: v }) }));
};
$('fanReset').onclick = () => { if (confirm('恢复自动（出厂目标温度）？')) act(() => api('/ps5lm/fan/reset', { method: 'POST' })); };
$('upload').onclick = () => {
  const file = $('file').files[0];
  if (!file) { alert('先选择一个 .gguf 文件'); return; }
  const xhr = new XMLHttpRequest();
  xhr.open('POST', '/ps5lm/models/upload?name=' + encodeURIComponent(file.name));
  xhr.upload.onprogress = e => { if (e.lengthComputable) { $('prog').style.display = ''; $('prog').value = e.loaded / e.total; } };
  xhr.onload = () => {
    $('prog').style.display = 'none';
    if (xhr.status !== 201) {
      try { alert(JSON.parse(xhr.responseText).error.message); } catch (e) { alert('上传失败：HTTP ' + xhr.status); }
    }
    refresh();
  };
  xhr.onerror = () => { $('prog').style.display = 'none'; alert('上传中断'); refresh(); };
  xhr.send(file);
};
refresh();
setInterval(refresh, 4000);
</script>
</body>
</html>
)HTML";

void handle_page(int fd) {
    send_body(fd, 200, "text/html; charset=utf-8", std::string(kPage, sizeof(kPage) - 1));
}

// ---- forwarding to llama-server -------------------------------------------------------

bool backend_up() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_in to = {};
#ifdef __FreeBSD__
    to.sin_len = sizeof(to);
#endif
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t) kBackendPort);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool ok = connect(fd, (sockaddr *) &to, sizeof(to)) == 0;
    close(fd);
    return ok;
}

void handle_proxy(int cfd, const Head & head, SocketBuf & in, const std::string & method, const std::string & target) {
    const int bfd = socket(AF_INET, SOCK_STREAM, 0);
    if (bfd < 0) {
        send_error(cfd, 503, "no model is running");
        return;
    }
    set_timeouts(bfd, 600);
    set_nodelay(bfd);
    sockaddr_in to = {};
#ifdef __FreeBSD__
    to.sin_len = sizeof(to);
#endif
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t) kBackendPort);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(bfd, (sockaddr *) &to, sizeof(to)) != 0) {
        close(bfd);
        send_error(cfd, 503, "no model is running");
        return;
    }
    // The request head, with the hop-by-hop headers rewritten.
    std::string out = method + " " + target + " HTTP/1.1\r\n";
    for (const auto & [k, v] : head.headers) {
        const std::string lk = lower_copy(k);
        if (lk == "host" || lk == "connection" || lk == "proxy-connection") {
            continue;
        }
        out += k + ": " + v + "\r\n";
    }
    out += "Host: 127.0.0.1:" + std::to_string(kBackendPort) + "\r\nConnection: close\r\n\r\n";
    bool ok = send_all(bfd, out);
    // The request body, framed as it arrived.
    if (ok) {
        if (head.chunked()) {
            ok = in.pump_chunked_to(bfd);
        } else {
            const long long len = head.content_length();
            if (len > 0) {
                ok = in.pump_to(bfd, (uint64_t) len);
            } else if (len == -2) {
                ok = false;
            }
        }
    }
    if (ok) {
        SocketBuf bin{ bfd };
        std::string raw;
        if (bin.read_head(raw)) {
            Head res;
            if (parse_head(raw, res)) {
                std::string head_out = res.first_line + "\r\n";
                for (const auto & [k, v] : res.headers) {
                    if (lower_copy(k) == "connection") {
                        continue;
                    }
                    head_out += k + ": " + v + "\r\n";
                }
                head_out += "Connection: close\r\n\r\n";
                ok = send_all(cfd, head_out);
                // The response body, framed as it arrives; a streamed (SSE)
                // answer is chunked and goes frame by frame.
                int status = 0;
                {
                    const size_t sp = res.first_line.find(' ');
                    if (sp != std::string::npos) {
                        status = std::atoi(res.first_line.c_str() + sp + 1);
                    }
                }
                const bool no_body = method == "HEAD" || (status >= 100 && status < 200) || status == 204 || status == 304;
                if (ok && !no_body) {
                    if (res.chunked()) {
                        bin.pump_chunked_to(cfd);
                    } else {
                        const long long len = res.content_length();
                        if (len > 0) {
                            bin.pump_to(cfd, (uint64_t) len);
                        } else if (len == -1) {
                            bin.pump_to_eof(cfd);
                        }
                    }
                }
            }
        }
    }
    close(bfd);
}

// ---- routing and the listener ------------------------------------------------------------

void handle_conn(int cfd) {
    set_timeouts(cfd, 30);
    set_nodelay(cfd);
    SocketBuf in{ cfd };
    std::string raw;
    if (!in.read_head(raw)) {
        return;
    }
    Head head;
    if (!parse_head(raw, head)) {
        send_error(cfd, 400, "malformed request");
        return;
    }
    // The request line: METHOD SP TARGET SP VERSION.
    const size_t sp1 = head.first_line.find(' ');
    const size_t sp2 = sp1 == std::string::npos ? std::string::npos : head.first_line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) {
        send_error(cfd, 400, "malformed request line");
        return;
    }
    const std::string method = head.first_line.substr(0, sp1);
    const std::string target = head.first_line.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t q = target.find('?');
    const std::string path = q == std::string::npos ? target : target.substr(0, q);
    const std::string query = q == std::string::npos ? std::string() : target.substr(q + 1);

    if (path == "/ps5lm/status" && method == "GET") {
        handle_status(cfd);
    } else if (path == "/ps5lm/models" && method == "GET") {
        handle_list(cfd);
    } else if (path == "/ps5lm/models/upload" && method == "POST") {
        handle_upload(cfd, head, in, query);
    } else if (path == "/ps5lm/models/rename" && method == "POST") {
        handle_rename(cfd, head, in);
    } else if ((path == "/ps5lm/models/switch" || path == "/ps5lm/models/start") && method == "POST") {
        handle_start(cfd, head, in);
    } else if (path == "/ps5lm/models/stop" && method == "POST") {
        handle_stop(cfd);
    } else if (path.rfind("/ps5lm/models/", 0) == 0 && method == "DELETE") {
        handle_delete(cfd, pct_decode(path.substr(std::strlen("/ps5lm/models/"))));
    } else if (path == "/ps5lm/fan" && method == "GET") {
        handle_fan(cfd);
    } else if (path == "/ps5lm/fan/target" && method == "POST") {
        handle_fan_target(cfd, head, in);
    } else if (path == "/ps5lm/fan/reset" && method == "POST") {
        handle_fan_reset(cfd);
    } else if (path == "/ps5lm" && method == "GET") {
        handle_page(cfd);
    } else if (path.rfind("/ps5lm/", 0) == 0 || path == "/ps5lm") {
        send_error(cfd, 404, "no such endpoint");
    } else if (path == "/" && method == "GET" && !backend_up()) {
        handle_page(cfd);
    } else {
        // The facade's other half: everything else is llama-server's.
        set_timeouts(cfd, 600);
        handle_proxy(cfd, head, in, method, target);
    }
}

void * conn_main(void * p) {
    const int fd = (int) (intptr_t) p;
    handle_conn(fd);
    close(fd);
    return nullptr;
}

void * listen_main(void *) {
    bool logged_failure = false;
    for (;;) {
        const int lfd = socket(AF_INET, SOCK_STREAM, 0);
        if (lfd < 0) {
            usleep(1000 * 1000);
            continue;
        }
        int one = 1;
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr = {};
#ifdef __FreeBSD__
        addr.sin_len = sizeof(addr);
#endif
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t) kAppHttpPort);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(lfd, (sockaddr *) &addr, sizeof(addr)) != 0 || listen(lfd, 32) != 0) {
            if (!logged_failure) {
                ps5lm::log_line("app http: cannot listen on port %d: %s (retrying)\n", kAppHttpPort, std::strerror(errno));
                logged_failure = true;
            }
            close(lfd);
            usleep(2000 * 1000);
            continue;
        }
        ps5lm::log_line("app http: listening on port %d, llama-server behind it on 127.0.0.1:%d\n", kAppHttpPort,
                        kBackendPort);
        for (;;) {
            const int cfd = accept(lfd, nullptr, nullptr);
            if (cfd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;  // listener trouble: reopen it
            }
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 16u << 20);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            pthread_t t{};
            if (pthread_create(&t, &attr, conn_main, (void *) (intptr_t) cfd) != 0) {
                close(cfd);
            }
            pthread_attr_destroy(&attr);
        }
        close(lfd);
    }
}

}  // namespace

void app_http_start(StatsCollector * stats) {
    g_stats = stats;
    std::signal(SIGPIPE, SIG_IGN);  // a peer that hangs up must not kill the app
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t{};
    if (pthread_create(&t, &attr, listen_main, nullptr) != 0) {
        ps5lm::log_line("app http: cannot start the service thread\n");
    }
    pthread_attr_destroy(&attr);
}

}  // namespace ps5lm
