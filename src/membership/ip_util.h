#ifndef IP_UTIL_H
#define IP_UTIL_H

#include <cstdint>
#include <string>

// IPv4 text <-> the u32 of PeerInfo.ip (host order, 127.0.0.1 is 0x7F000001).
// Plain string code, no socket headers.

// Strict dotted quad: four numbers 0 to 255 of one to three digits, no leading zeros, no spaces,
// nothing before or after. Returns false and leaves out untouched for anything else.
bool ipv4_to_u32(const std::string& text, uint32_t& out);

std::string u32_to_ipv4(uint32_t ip);

#endif
