#include "chat/chat.h"

#include <string>
#include <vector>

#include "protocol/control_messages.h"
#include "protocol/packet.h"

// Only plain text goes on the wire and onto the screen: a remote peer must not be able to send
// terminal escape codes or line breaks. Tab is allowed.
static bool has_control_char(const std::string& text) {
    for (size_t i = 0; i < text.size(); i++) {
        unsigned char c = (unsigned char)text[i];
        if ((c < 0x20 && c != '\t') || c == 0x7F) return true;
    }
    return false;
}

static bool only_blanks(const std::string& text) {
    for (size_t i = 0; i < text.size(); i++) {
        char c = text[i];
        if (c != ' ' && c != '\t') return false;
    }
    return true;
}

// Receiver side: same rule, but we cannot refuse the message, so bad bytes become '?'.
static std::string clean_text(const std::string& text) {
    std::string out = text;
    for (size_t i = 0; i < out.size(); i++) {
        unsigned char c = (unsigned char)out[i];
        if ((c < 0x20 && c != '\t') || c == 0x7F) out[i] = '?';
    }
    return out;
}

static bool check_text(const std::string& text, std::string& error) {
    if (text.empty() || only_blanks(text)) {
        error = "the message is empty";
        return false;
    }
    if (text.size() > CHAT_TEXT_MAX) {
        error = "the message is " + std::to_string(text.size()) + " bytes, the limit is " +
                std::to_string(CHAT_TEXT_MAX);
        return false;
    }
    if (has_control_char(text)) {
        error = "the message has a line break or another control character";
        return false;
    }
    return true;
}

// Digits only, 1 to 4294967295. Peer id 0 means "everyone" on the wire, so it is never a peer.
static bool parse_peer_id(const std::string& s, uint32_t& out) {
    if (s.empty() || s.size() > 10) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (v == 0 || v > 0xFFFFFFFFull) return false;
    out = (uint32_t)v;
    return true;
}

Chat::Chat(ReliableChannel& channel, PeerTable& table, uint32_t my_id)
    : ch_(channel), table_(table), my_id_(my_id) {}

void Chat::set_on_chat(ShowFn fn) { on_chat_ = fn; }

bool Chat::send_all(const std::string& text, std::string& error) {
    error.clear();
    if (!check_text(text, error)) return false;
    std::vector<PeerEntry> peers = table_.list();
    if (peers.empty()) {
        error = "nobody else is online";
        return false;
    }
    ChatMsg m;
    m.target_id = CHAT_TO_EVERYONE;
    m.text = text;
    std::vector<uint8_t> payload;
    if (!encode_chat(m, payload)) {
        error = "the message does not fit in one packet";
        return false;
    }
    std::string refused;
    for (size_t i = 0; i < peers.size(); i++) {
        if (ch_.send_reliable(peers[i].ip, peers[i].port, STREAM_CONTROL, MSG_CHAT, payload)) continue;
        if (!refused.empty()) refused += ", ";
        refused += peers[i].name;
    }
    if (!refused.empty()) {
        error = "not sent to " + refused + " (too many messages waiting), the others got it";
        return false;
    }
    return true;
}

bool Chat::send_private(const std::string& to, const std::string& text, std::string& error) {
    error.clear();
    if (to.empty()) {
        error = "no receiver given";
        return false;
    }
    if (!check_text(text, error)) return false;

    PeerEntry target;
    std::vector<PeerEntry> named = table_.find_by_name(to);
    uint32_t id = 0;
    if (named.size() == 1) {
        target = named[0];
    } else if (named.size() > 1) {
        error = "several peers are called " + to + ", use an id:";
        for (size_t i = 0; i < named.size(); i++) error += " " + std::to_string(named[i].id);
        return false;
    } else if (parse_peer_id(to, id) && table_.find(id, target)) {
        // addressed by id
    } else {
        error = "no peer called " + to + " is online";
        return false;
    }

    ChatMsg m;
    m.target_id = target.id;
    m.text = text;
    std::vector<uint8_t> payload;
    if (!encode_chat(m, payload)) {
        error = "the message does not fit in one packet";
        return false;
    }
    if (!ch_.send_reliable(target.ip, target.port, STREAM_CONTROL, MSG_CHAT, payload)) {
        error = "not sent to " + target.name + " (too many messages waiting)";
        return false;
    }
    return true;
}

bool Chat::handle(const Delivered& d) {
    if (d.type != MSG_CHAT) return false;

    ChatMsg m;
    if (!decode_chat(d.payload.data(), d.payload.size(), m)) return true;   // does not parse: drop
    if (m.text.empty()) return true;

    PeerEntry from;
    if (!table_.find(d.sender_id, from)) return true;                        // not a member
    if (from.ip != d.ip || from.port != d.port) return true;                 // someone else using its id

    bool is_private = false;
    if (m.target_id == my_id_) is_private = true;
    else if (m.target_id != CHAT_TO_EVERYONE) return true;                   // meant for another peer

    if (on_chat_) on_chat_(from, clean_text(m.text), is_private);
    return true;
}
