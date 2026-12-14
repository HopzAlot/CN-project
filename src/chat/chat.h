#ifndef CHAT_H
#define CHAT_H

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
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

    // Called for each earlier group message received after joining, oldest first.
    typedef std::function<void(const std::string& name, const std::string& text)> HistoryFn;

    // Set before the first message can arrive.
    void set_on_chat(ShowFn fn);
    void set_on_history(HistoryFn fn);
    void set_my_name(const std::string& name);

    // History. Every peer keeps the last CHAT_HISTORY_MAX group messages (never private ones).
    // A newcomer asks only the peer it joined through, so it gets one copy.
    void request_history(const std::string& ip, int port);
    // Call before a new peer is added to the table: what came earlier is history for it,
    // what comes later reaches it live.
    void peer_joining(uint32_t id);

    // Sends text to every peer in the table. False with a readable error when the text is empty
    // or longer than CHAT_TEXT_MAX, when nobody else is online, or when the transport refused it
    // for some peers (the error names them, the others did get it).
    bool send_all(const std::string& text, std::string& error);

    // `to` is a peer name, or a peer id as digits when the name is not unique or not found.
    // False with a readable error when no such peer, several peers have that name, the text is
    // empty or too long, or the transport refused it.
    bool send_private(const std::string& to, const std::string& text, std::string& error);

    // Call for every delivered message. Returns true if it was a chat message (handled or dropped).
    // A CHAT from a sender that is not in the peer table is dropped, and one for another
    // peer id is dropped too.
    bool handle(const Delivered& d);

private:
    struct Past {
        uint64_t n;            // order of arrival here, 0 = received as history
        std::string name, text;
    };
    void remember(const std::string& name, const std::string& text);
    void send_history(const PeerEntry& to);
    void on_history_entry(const Delivered& d);
    ReliableChannel& ch_;
    PeerTable& table_;
    uint32_t my_id_;
    ShowFn on_chat_;
    HistoryFn on_history_;
    std::string my_name_;

    std::mutex mu_;             // guards everything below
    std::deque<Past> history_;
    std::map<uint32_t, uint64_t> join_mark_;    // peer -> first message it got live
    uint64_t next_n_ = 1;
    size_t received_ = 0;       // history entries at the front of history_
    std::string asked_ip_;
    int asked_port_ = 0;
};

#endif
