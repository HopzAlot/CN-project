#include "membership/ip_util.h"

bool ipv4_to_u32(const std::string& text, uint32_t& out) {
    uint32_t value = 0;
    size_t pos = 0;
    for (int part = 0; part < 4; part++) {
        size_t start = pos;
        uint32_t n = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            n = n * 10 + (uint32_t)(text[pos] - '0');
            pos++;
            // stop at the fourth digit, so a long run of digits cannot overflow n
            if (pos - start > 3) return false;
        }
        size_t digits = pos - start;
        if (digits == 0 || n > 255) return false;
        // 01 and 001 are refused, like inet_pton does: some tools read them as octal
        if (digits > 1 && text[start] == '0') return false;
        value = (value << 8) | n;
        if (part < 3) {
            if (pos >= text.size() || text[pos] != '.') return false;
            pos++;
        }
    }
    if (pos != text.size()) return false;
    out = value;
    return true;
}

std::string u32_to_ipv4(uint32_t ip) {
    return std::to_string((ip >> 24) & 0xFF) + "." + std::to_string((ip >> 16) & 0xFF) + "." +
           std::to_string((ip >> 8) & 0xFF) + "." + std::to_string(ip & 0xFF);
}
