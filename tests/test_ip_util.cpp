#include <string>

#include "check.h"
#include "membership/ip_util.h"

static void test_valid() {
    struct Case {
        const char* text;
        uint32_t value;
    };
    const Case cases[] = {
        {"0.0.0.0", 0x00000000},       {"127.0.0.1", 0x7F000001},
        {"192.168.1.5", 0xC0A80105},   {"255.255.255.255", 0xFFFFFFFF},
        {"10.0.0.255", 0x0A0000FF},    {"1.2.3.4", 0x01020304},
        {"100.200.10.99", 0x64C80A63},
    };
    for (const Case& c : cases) {
        uint32_t out = 1;
        CHECK(ipv4_to_u32(c.text, out));
        CHECK(out == c.value);
    }
}

static void test_invalid() {
    const char* bad[] = {
        "",           "1.2.3",       "1.2.3.4.5",   "256.1.1.1",    "1.2.3.256",
        "1.2.3.-4",   "a.b.c.d",     " 1.2.3.4",    "1.2.3.4 ",     "1..2.3",
        "01.2.3.4",   "1.2.3.04",    "1.2.3.0004",  "1.2.3.4:80",   "1.2.3.",
        ".1.2.3",     "+1.2.3.4",    "1234.1.1.1",  "1.2.3.4\n",    "localhost",
        "1.2.3.4.",   "1,2,3,4",     "1.2. 3.4",    "0x7f.0.0.1",   "99999999999999999999.1.1.1",
        "1.2.3.4/24", "...",         "1.1.1.1.1.1",
    };
    for (const char* text : bad) {
        uint32_t out = 0xDEADBEEF;
        CHECK(!ipv4_to_u32(text, out));
        CHECK(out == 0xDEADBEEF);   // untouched on failure
    }
    // a text with an embedded zero byte is not an address either
    uint32_t out = 0xDEADBEEF;
    CHECK(!ipv4_to_u32(std::string("1.2.3.4\0x", 9), out));
}

static void test_text_of_number() {
    CHECK(u32_to_ipv4(0) == "0.0.0.0");
    CHECK(u32_to_ipv4(0x7F000001) == "127.0.0.1");
    CHECK(u32_to_ipv4(0xC0A80105) == "192.168.1.5");
    CHECK(u32_to_ipv4(0xFFFFFFFF) == "255.255.255.255");
}

static void test_round_trip() {
    uint32_t v = 12345;
    for (int i = 0; i < 2000; i++) {
        v = v * 1664525u + 1013904223u;   // a simple generator, enough to cover many values
        uint32_t back = 0;
        CHECK(ipv4_to_u32(u32_to_ipv4(v), back));
        CHECK(back == v);
    }
}

int main() {
    test_valid();
    test_invalid();
    test_text_of_number();
    test_round_trip();
    return test_result("test_ip_util");
}
