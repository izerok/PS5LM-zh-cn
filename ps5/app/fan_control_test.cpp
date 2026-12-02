// Host check for fan_control.hpp's pure logic (the device itself needs the
// console): the target-temperature clamp, the settings file's parse/format,
// the autoservo object's byte 5, and the flat-JSON integer reader the
// /ps5lm/fan/target body goes through.
//   c++ -std=c++17 -O1 ps5/app/fan_control_test.cpp -o build/fan_control_test
// (scripts/test-native-build.sh runs it in CI)
//   build/fan_control_test
// SPDX-License-Identifier: GPL-3.0-or-later
#include "fan_control.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

using namespace ps5lm::fan_detail;

void clamp() {
    // The factory target read back on the reference machines is 91.
    assert(fan_target_allowed(91, 91));    // at the factory target: no hotter, allowed
    assert(fan_target_allowed(77, 91));    // etaHEN's default, comfortably inside
    assert(fan_target_allowed(60, 91));    // the floor itself
    assert(!fan_target_allowed(59, 91));   // below the floor
    assert(!fan_target_allowed(92, 91));   // hotter than factory: never
    assert(!fan_target_allowed(100, 91));
    // A board whose factory target is lower clamps to that instead.
    assert(fan_target_allowed(69, 69));
    assert(!fan_target_allowed(70, 69));
    // No factory read-back, no writes -- whatever the ask.
    assert(!fan_target_allowed(60, -1));
    assert(!fan_target_allowed(60, 0));
    // A factory target under the floor leaves no legal custom value.
    assert(!fan_target_allowed(60, 55));
}

void settings() {
    int c = -1;
    assert(parse_fan_setting("75\n", c) && c == 75);
    assert(parse_fan_setting("75", c) && c == 75);
    assert(parse_fan_setting("  60 \n", c) && c == 60);
    assert(parse_fan_setting("\t91\r\n", c) && c == 91);
    assert(parse_fan_setting("-5\n", c) && c == -5);  // parses; the clamp refuses it later
    assert(!parse_fan_setting("", c));
    assert(!parse_fan_setting("\n", c));
    assert(!parse_fan_setting("abc", c));
    assert(!parse_fan_setting("75x", c));
    assert(!parse_fan_setting("75 76", c));
    assert(!parse_fan_setting("75.5", c));
    assert(!parse_fan_setting("--75", c));
    assert(!parse_fan_setting("1234567", c));  // seven digits is not a temperature
    assert(format_fan_setting(75) == "75\n");
    assert(parse_fan_setting(format_fan_setting(60), c) && c == 60);
}

void object() {
    uint8_t obj[kFanObjectSize] = {};
    for (size_t i = 0; i < kFanObjectSize; ++i) {
        obj[i] = (uint8_t) (0xa0 + i);  // distinctive bytes, incl. byte 5 = 0xa5
    }
    assert(fan_object_target(obj) == 0xa5);
    uint8_t copy[kFanObjectSize];
    std::memcpy(copy, obj, sizeof(obj));
    fan_object_set_target(copy, 77);
    assert(fan_object_target(copy) == 77);
    // Only byte 5 moved: the rest of the controller's object is not ours.
    for (size_t i = 0; i < kFanObjectSize; ++i) {
        if (i != kFanTargetOffset) {
            assert(copy[i] == obj[i]);
        }
    }
    fan_object_set_target(copy, 0);
    assert(fan_object_target(copy) == 0);
}

void json() {
    long long v = 0;
    assert(json_get_int("{\"celsius\": 75}", "celsius", v) && v == 75);
    assert(json_get_int("{\"celsius\":75}", "celsius", v) && v == 75);
    assert(json_get_int("{ \"other\": 1, \"celsius\" : 60 }", "celsius", v) && v == 60);
    assert(json_get_int("{\"celsius\": -5}", "celsius", v) && v == -5);
    assert(!json_get_int("{\"celsius\": \"75\"}", "celsius", v));   // a string is not an integer
    assert(!json_get_int("{\"celsius\": 75.5}", "celsius", v));    // no fractions
    assert(!json_get_int("{\"celsius\": 7e1}", "celsius", v));     // no exponents
    assert(!json_get_int("{\"celsius\": }", "celsius", v));
    assert(!json_get_int("{\"celsius\": 75", "missing", v));
    assert(!json_get_int("", "celsius", v));
    assert(!json_get_int("{\"celsius\": 1234567890}", "celsius", v));  // ten digits: refuse
}

}  // namespace

int main() {
    clamp();
    settings();
    object();
    json();
    std::puts("fan_control_test: ok");
    return 0;
}
