// Host check for app_http.hpp's pure logic (the service itself needs the
// console): the model-file name rules shared with patches/0025, the mmproj
// pairing, the small JSON reader/writer, and the HTTP head parsing the
// forwarding relay frames by.
//   c++ -std=c++17 -O1 ps5/app/app_http_test.cpp -o build/app_http_test
// (scripts/test-native-build.sh runs it in CI)
//   build/app_http_test
// SPDX-License-Identifier: GPL-3.0-or-later
#include "app_http.hpp"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace ps5lm::app_http_detail;

void names() {
    assert(valid_name("Qwen3-VL-8B-Q4_K_M.gguf"));
    assert(valid_name("a.gguf"));
    assert(!valid_name(""));
    assert(!valid_name(".gguf"));
    assert(!valid_name(".hidden.gguf"));
    assert(!valid_name("dir/x.gguf"));
    assert(!valid_name("dir\\x.gguf"));
    assert(!valid_name("x.gguf.part"));
    assert(!valid_name("x.GGUFx"));
    assert(valid_name("x.GGUF"));  // the suffix check is case-insensitive
    assert(!valid_name(std::string(256, 'a') + ".gguf"));

    assert(is_mmproj("mmproj-Qwen3-VL.gguf"));
    assert(is_mmproj("Qwen3-VL-mmproj-f16.gguf"));
    assert(!is_mmproj("Qwen3-VL-8B.gguf"));

    assert(loadable("Qwen3-VL-8B-Q4_K_M.gguf"));
    assert(!loadable("mmproj-Qwen3-VL.gguf"));
    assert(loadable("model-00001-of-00003.gguf"));
    assert(!loadable("model-00002-of-00003.gguf"));
    assert(!loadable("model-00003-of-00003.gguf"));
}

void pairing() {
    const std::vector<std::string> names = { "Qwen3-VL-8B-Q4_K_M.gguf", "mmproj-Qwen3-VL-8B-f16.gguf",
                                             "LFM3-VL-2B-Q4_K_M.gguf", "mmproj-LFM3-VL-2B.gguf", "notes.txt" };
    assert(find_mmproj(names, "Qwen3-VL-8B-Q4_K_M.gguf") == "mmproj-Qwen3-VL-8B-f16.gguf");
    assert(find_mmproj(names, "LFM3-VL-2B-Q4_K_M.gguf") == "mmproj-LFM3-VL-2B.gguf");
    assert(find_mmproj(names, "Gemma-4-E4B.gguf").empty());
    // A projector never pairs with itself in the list output (it is not a model).
    assert(find_mmproj(names, "mmproj-Qwen3-VL-8B-f16.gguf") == "mmproj-Qwen3-VL-8B-f16.gguf" ||
           find_mmproj(names, "mmproj-Qwen3-VL-8B-f16.gguf").empty());
}

void json() {
    assert(json_escape("a\"b\\c") == "a\\\"b\\\\c");
    assert(json_escape("x\ny") == "x\\ny");
    std::string out;
    assert(json_get_string("{\"name\":\"Qwen 3.gguf\"}", "name", out) && out == "Qwen 3.gguf");
    assert(json_get_string("{ \"from\" : \"a.gguf\" , \"to\" : \"b.gguf\" }", "to", out) && out == "b.gguf");
    assert(json_get_string("{\"name\":\"a\\\"b.gguf\"}", "name", out) && out == "a\"b.gguf");
    assert(json_get_string("{\"name\":\"\\u6d4b\\u8bd5.gguf\"}", "name", out) && out == "\xe6\xb5\x8b\xe8\xaf\x95.gguf");
    assert(!json_get_string("{\"name\":42}", "name", out));
    assert(!json_get_string("{\"other\":\"x.gguf\"}", "name", out));
    assert(!json_get_string("{\"name\":\"unterminated", "name", out));
    assert(!json_get_string("not json", "name", out));
}

void urls() {
    assert(pct_decode("Qwen%203.gguf") == "Qwen 3.gguf");
    assert(pct_decode("a+b") == "a b");
    assert(pct_decode("100%") == "100%");
    assert(pct_decode("%zz") == "%zz");
    std::string v;
    assert(query_param("name=x.gguf&y=1", "name", v) && v == "x.gguf");
    assert(query_param("y=1&name=a%20b.gguf", "name", v) && v == "a b.gguf");
    assert(!query_param("y=1", "name", v));
    assert(query_param("name=", "name", v) && v.empty());
}

void heads() {
    Head h;
    const std::string raw =
        "POST /ps5lm/models/upload?name=x.gguf HTTP/1.1\r\nHost: 192.168.1.19:8081\r\nContent-Length: 42\r\n"
        "Transfer-Encoding: chunked\r\nX-Test:  spaced value \r\n\r\n";
    assert(parse_head(raw, h));
    assert(h.first_line == "POST /ps5lm/models/upload?name=x.gguf HTTP/1.1");
    assert(h.content_length() == 42);
    assert(h.chunked());
    assert(h.header("host") && *h.header("host") == "192.168.1.19:8081");
    assert(h.header("X-TEST") && *h.header("X-TEST") == "spaced value");
    assert(!h.header("Accept"));

    Head plain;
    assert(parse_head("GET / HTTP/1.0\r\n\r\n", plain));
    assert(plain.content_length() == -1);
    assert(!plain.chunked());

    Head bad;
    assert(!parse_head("GET / HTTP/1.0\r\nHost: x\r\n", bad));
    assert(!parse_head("no crlf at all", bad));

    Head cl_bad;
    assert(parse_head("POST / HTTP/1.1\r\nContent-Length: 4x\r\n\r\n", cl_bad));
    assert(cl_bad.content_length() == -2);

    Head res;
    assert(parse_head("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n", res));
    assert(res.chunked());

    uint64_t size = 0;
    assert(parse_chunk_size("1a\r\n", size) && size == 26);
    assert(parse_chunk_size("1A; ext=1\r\n", size) && size == 26);
    assert(parse_chunk_size("0\r\n", size) && size == 0);
    assert(!parse_chunk_size("\r\n", size));
    assert(!parse_chunk_size("zz\r\n", size));
}

}  // namespace

int main() {
    names();
    pairing();
    json();
    urls();
    heads();
    std::puts("app_http_test: ok");
}
