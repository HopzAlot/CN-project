#ifndef CHAT_H
#define CHAT_H

#include <cstdint>
#include <functional>
#include <string>

#include "membership/peer_table.h"
#include "transport/reliable_channel.h"

// Group chat and private messages on the control stream. The transport already gives order and
// no duplicates per sender, so this module only picks the receivers and checks the limits.
class Chat {
public:
    // Called for every chat message that is for this peer. from is the sender's table entry.
    typedef std::function<void(const PeerEntry& from, const std::string& text, bool is_private)> ShowFn;

    Chat(ReliableChannel& channel, PeerTable& table, uint32_t my_id);

    // Set before the first message can arrive.
    void set_on_chat(ShowFn fn);

    // Sends text to every peer in the table. False with a readable error when the text is empty
    // or longer than CHAT_TEXT_MAX, when nobody else is online, or when the transport refused it
    // for some peers (the error names them, the others did get it).
    bool send_all(const std::string& text, std::string& error);

    // `to` is a peer name, or a peer id as digits when the name is not unique or not found.
    // False with a readable error when no such peer, several peers have that name, the text is
    // empty or too long, or the transport refused it.
    bool send_private(const std::string& to, const std::string& text, std::string& error);

    // Call for every delivered message. Returns true if it was a CHAT (handled or dropped).
    // A CHAT from a sender that is not in the peer table is dropped, and one for another
    // peer id is dropped too.
    bool handle(const Delivered& d);

private:
    ReliableChannel& ch_;
    PeerTable& table_;
    uint32_t my_id_;
    ShowFn on_chat_;
};

#endif
