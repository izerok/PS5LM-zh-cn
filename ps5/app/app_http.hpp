// The app's own HTTP service: the one listener on the console's LAN address,
// up from the moment the app starts, before any model loads.
//
// Port 8081 belongs to this service now, not to llama-server. It answers
// /ps5lm/* itself (status, the model files, start/stop/switch), serves the
// management page at "/" while no model runs, and forwards everything else
// to llama-server on its loopback port, so the chat page and the OpenAI API
// keep the address they always had. llama-server binds 127.0.0.1:kBackendPort
// (Models::start in main.cpp normalizes its arguments to say so).
//
// No authentication, like the rest of the app on the LAN; trusted networks
// only. The model-file rules are the ones the llama.cpp-side endpoints
// (patches/0025) set: writes stay in the data folder's models subfolder,
// uploads stream to a .part file and rename into place, the running model
// cannot be deleted or renamed.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace ps5lm {

class StatsCollector;

inline constexpr int kAppHttpPort = 8081;   // the LAN-facing service
inline constexpr int kBackendPort = 18081;  // llama-server, loopback only

// Starts the service on its own thread. Call once, after the data root is
// set (storage.hpp) and before the model starts. A bind failure is logged
// and retried on the service thread; this never throws.
void app_http_start(StatsCollector * stats);

namespace app_http_detail {

// ---- model file names (the patches/0025 rules) --------------------------------

inline std::string lower_copy(std::string s) {
    for (auto & c : s) {
        c = (char) std::tolower((unsigned char) c);
    }
    return s;
}

// A file name the endpoints accept: a plain .gguf name, nothing that can
// escape the models folder (no separators, no leading dot).
inline bool valid_name(const std::string & name) {
    if (name.empty() || name.size() > 255 || name[0] == '.') {
        return false;
    }
    if (name.find_first_of("/\\") != std::string::npos) {
        return false;
    }
    return name.size() >= 5 && lower_copy(name).compare(name.size() - 5, 5, ".gguf") == 0;
}

inline bool is_mmproj(const std::string & name) {
    return lower_copy(name).find("mmproj") != std::string::npos;
}

// A model the app can load: a .gguf that is not a projector and not a later
// part of a split model.
inline bool loadable(const std::string & name) {
    if (!valid_name(name) || is_mmproj(name)) {
        return false;
    }
    const std::string low = lower_copy(name);
    const size_t split = low.find("-of-");
    return split == std::string::npos || low.find("-00001-of-") != std::string::npos;
}

// The pairing key for a projector, as the app's find_mmproj computes it:
// "mmproj" and the separators set aside.
inline std::string mmproj_key(std::string n) {
    n = lower_copy(n);
    if (const size_t at = n.find("mmproj"); at != std::string::npos) {
        n.erase(at, 6);
    }
    n.erase(std::remove_if(n.begin(), n.end(), [](char c) { return c == '-' || c == '_' || c == '.'; }), n.end());
    return n;
}

// The projector paired with a model, among `names` (the models folder's
// valid names): the mmproj whose key shares the longest start with the
// model's, at least 5 characters. Empty when there is none.
inline std::string find_mmproj(const std::vector<std::string> & names, const std::string & model_name) {
    const std::string want = mmproj_key(model_name);
    std::string best;
    size_t best_len = 0;
    for (const auto & n : names) {
        if (!is_mmproj(n) || !valid_name(n)) {
            continue;
        }
        const std::string k = mmproj_key(n);
        size_t common = 0;
        while (common < k.size() && common < want.size() && k[common] == want[common]) {
            ++common;
        }
        if (common >= 5 && common > best_len) {
            best = n;
            best_len = common;
        }
    }
    return best;
}

// ---- small JSON helpers (the endpoints speak a little JSON, by hand) ----------

inline std::string json_escape(const std::string & s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (const unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char) c;
                }
        }
    }
    return out;
}

inline void json_put_utf8(std::string & out, uint32_t cp) {
    if (cp < 0x80) {
        out += (char) cp;
    } else if (cp < 0x800) {
        out += (char) (0xc0 | (cp >> 6));
        out += (char) (0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
        out += (char) (0xe0 | (cp >> 12));
        out += (char) (0x80 | ((cp >> 6) & 0x3f));
        out += (char) (0x80 | (cp & 0x3f));
    } else {
        out += (char) (0xf0 | (cp >> 18));
        out += (char) (0x80 | ((cp >> 12) & 0x3f));
        out += (char) (0x80 | ((cp >> 6) & 0x3f));
        out += (char) (0x80 | (cp & 0x3f));
    }
}

// The string value of "key" in a flat JSON object body. False when the key
// is absent or the value is not a well-formed string.
inline bool json_get_string(const std::string & body, const std::string & key, std::string & out) {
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
    if (at >= body.size() || body[at] != '"') {
        return false;
    }
    ++at;
    out.clear();
    while (at < body.size()) {
        const char c = body[at++];
        if (c == '"') {
            return true;
        }
        if (c != '\\') {
            out += c;
            continue;
        }
        if (at >= body.size()) {
            return false;
        }
        const char esc = body[at++];
        switch (esc) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                if (at + 4 > body.size()) {
                    return false;
                }
                uint32_t cp = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = body[at++];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') {
                        cp |= (uint32_t) (h - '0');
                    } else if (h >= 'a' && h <= 'f') {
                        cp |= (uint32_t) (h - 'a' + 10);
                    } else if (h >= 'A' && h <= 'F') {
                        cp |= (uint32_t) (h - 'A' + 10);
                    } else {
                        return false;
                    }
                }
                if (cp >= 0xd800 && cp <= 0xdbff && at + 6 <= body.size() && body[at] == '\\' && body[at + 1] == 'u') {
                    uint32_t low = 0;
                    bool ok = true;
                    for (int i = 0; i < 4; ++i) {
                        const char h = body[at + 2 + i];
                        low <<= 4;
                        if (h >= '0' && h <= '9') {
                            low |= (uint32_t) (h - '0');
                        } else if (h >= 'a' && h <= 'f') {
                            low |= (uint32_t) (h - 'a' + 10);
                        } else if (h >= 'A' && h <= 'F') {
                            low |= (uint32_t) (h - 'A' + 10);
                        } else {
                            ok = false;
                        }
                    }
                    if (ok && low >= 0xdc00 && low <= 0xdfff) {
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                        at += 6;
                    }
                }
                json_put_utf8(out, cp);
                break;
            }
            default: return false;
        }
    }
    return false;  // unterminated
}

// ---- URL pieces -----------------------------------------------------------------

inline std::string pct_decode(const std::string & s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char) s[i + 1]) &&
            std::isxdigit((unsigned char) s[i + 2])) {
            const auto hex = [](char h) {
                return h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h - 'A' + 10;
            };
            out += (char) (hex(s[i + 1]) * 16 + hex(s[i + 2]));
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

// One query parameter's decoded value; false when absent.
inline bool query_param(const std::string & query, const std::string & key, std::string & out) {
    size_t at = 0;
    while (at <= query.size()) {
        const size_t amp = query.find('&', at);
        const std::string pair = query.substr(at, amp == std::string::npos ? std::string::npos : amp - at);
        const size_t eq = pair.find('=');
        if (pct_decode(pair.substr(0, eq)) == key) {
            out = eq == std::string::npos ? std::string() : pct_decode(pair.substr(eq + 1));
            return true;
        }
        if (amp == std::string::npos) {
            return false;
        }
        at = amp + 1;
    }
    return false;
}

// ---- HTTP head parsing ------------------------------------------------------------

struct Head {
    std::string first_line;
    std::vector<std::pair<std::string, std::string>> headers;

    const std::string * header(const std::string & name) const {
        for (const auto & [k, v] : headers) {
            if (lower_copy(k) == lower_copy(name)) {
                return &v;
            }
        }
        return nullptr;
    }
    // -1 when absent, -2 when malformed.
    long long content_length() const {
        const std::string * v = header("Content-Length");
        if (!v) {
            return -1;
        }
        if (v->empty()) {
            return -2;
        }
        long long n = 0;
        for (const char c : *v) {
            if (c < '0' || c > '9') {
                return -2;
            }
            n = n * 10 + (c - '0');
            if (n > (1ll << 62)) {
                return -2;
            }
        }
        return n;
    }
    bool chunked() const {
        const std::string * v = header("Transfer-Encoding");
        return v && lower_copy(*v).find("chunked") != std::string::npos;
    }
};

// Parses a request or response head; `raw` must end with the blank line.
inline bool parse_head(const std::string & raw, Head & out) {
    const size_t eol = raw.find("\r\n");
    if (eol == std::string::npos) {
        return false;
    }
    out.first_line = raw.substr(0, eol);
    size_t at = eol + 2;
    while (at < raw.size()) {
        const size_t end = raw.find("\r\n", at);
        if (end == std::string::npos) {
            return false;
        }
        if (end == at) {
            return true;  // the blank line
        }
        const std::string line = raw.substr(at, end - at);
        const size_t colon = line.find(':');
        if (colon == std::string::npos) {
            return false;
        }
        std::string value = line.substr(colon + 1);
        const size_t first = value.find_first_not_of(" \t");
        const size_t last = value.find_last_not_of(" \t");
        value = first == std::string::npos ? std::string() : value.substr(first, last - first + 1);
        out.headers.emplace_back(line.substr(0, colon), value);
        at = end + 2;
    }
    return false;  // no blank line
}

// A chunk-size line's value ("1a; ext=1" -> 26). False when malformed.
inline bool parse_chunk_size(const std::string & line, uint64_t & out) {
    uint64_t n = 0;
    bool any = false;
    for (const char c : line) {
        if (c == ';' || c == '\r' || c == '\n' || c == ' ' || c == '\t') {
            break;
        }
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = (uint32_t) (c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t) (c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t) (c - 'A' + 10);
        } else {
            return false;
        }
        n = n * 16 + d;
        if (n > (1ull << 62)) {
            return false;
        }
        any = true;
    }
    if (!any) {
        return false;
    }
    out = n;
    return true;
}

}  // namespace app_http_detail
}  // namespace ps5lm
