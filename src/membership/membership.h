#ifndef MEMBERSHIP_H
#define MEMBERSHIP_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "membership/peer_table.h"
#include "protocol/file_messages.h"
#include "storage/replication.h"
#include "storage/storage_manager.h"
#include "transport/reliable_channel.h"

const int JOIN_TIMEOUT_MS = 3000;           // join() waits this long for a WELCOME
const int JOIN_MAX_TRIES = 3;               // the app tries a new random id this many times
const uint64_t STRANGER_JOIN_GAP_MS = 2000; // at most one JOIN per unknown address in this time
const uint64_t LEFT_MEMORY_MS = 10000;      // a peer that sent LEAVE is ignored this long

// A random peer id, never 0.
uint32_t make_peer_id();

// Who is in the group: join, welcome, heartbeat, leave, crash detection. It keeps the PeerTable
// and tells StorageManager about every peer that joins or dies.
//
// Every message reaches it through handle(), called by the app for every delivered message.
class Membership {
public:
    // The copies this peer has to send after a peer joined or died. The transfer code sends them.
    typedef std::function<void(const std::vector<CopyAction>&)> CopyFn;
    // All files this peer knows, for the FILE_ANNOUNCEs sent to a joining peer.
    typedef std::function<std::vector<FileAnnounceMsg>()> FilesFn;

    Membership(ReliableChannel& channel, StorageManager& storage, PeerTable& table,
               uint32_t my_id, const std::string& my_name, int my_port);
    ~Membership();

    // Set both before start().
    void set_on_copy_actions(CopyFn fn);
    void set_files_provider(FilesFn fn);

    // Starts the thread that sends a HEARTBEAT every HEARTBEAT_MS and drops silent peers.
    bool start();
    void stop();

    // Sends JOIN to the bootstrap peer and waits up to timeout_ms for its WELCOME. False on
    // timeout: wrong address, nobody there, or the id is taken. The app then builds a new
    // channel with make_peer_id() and tries again, JOIN_MAX_TRIES times in all.
    // Never call it from the receiver thread, it waits for that thread to deliver the WELCOME.
    bool join(const std::string& ip, int port, int timeout_ms);

    // Tells every peer we are leaving (LEAVE) and empties the table.
    void leave();

    // Handles JOIN, WELCOME, HEARTBEAT, LEAVE. Returns true if the message was one of those.
    // For every message, of any type, from an id that is not in the table (except JOIN and
    // WELCOME) it also sends that address a JOIN, at most once per STRANGER_JOIN_GAP_MS, so a
    // peer that was dropped while frozen introduces itself again.
    bool handle(const Delivered& d);

    // The transport gave up on this address: same as a peer that stopped heartbeating.
    void handle_unreachable(const std::string& ip, int port);

    // One pass of the timer thread: heartbeat to everyone, drop peers silent for PEER_TIMEOUT_MS.
    // Public so tests can drive time without waiting.
    void tick(uint64_t now_ms);

private:
    void send_join(const std::string& ip, int port);
    void send_welcome(const std::string& ip, int port);
    void on_join(const Delivered& d);
    void on_welcome(const Delivered& d);
    void on_heartbeat(const Delivered& d);
    void on_leave(const Delivered& d);
    void note_stranger(const Delivered& d);
    bool add_peer(const PeerEntry& p);
    void drop_peer(const PeerEntry& p, const char* why);
    void timer_loop();

    ReliableChannel& ch_;
    StorageManager& storage_;
    PeerTable& table_;
    uint32_t my_id_;
    std::string my_name_;
    int my_port_;

    std::atomic<bool> running_;
    std::thread timer_;

    std::mutex mu_;   // guards everything below
    std::condition_variable welcomed_cv_;
    bool welcomed_ = false;
    std::map<uint32_t, uint64_t> left_at_;                          // id -> when it sent LEAVE
    std::map<std::pair<std::string, int>, uint64_t> stranger_at_;   // address -> last JOIN sent to it
    CopyFn on_copy_;
    FilesFn files_;
};

#endif
