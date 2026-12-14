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
const uint64_t JOIN_SYNC_DELAY_MS = 1000;   // a new peer's HAVE_MAPs get this long to arrive before we plan copies

const size_t PEER_NAME_MAX = 20;            // bytes

// A random peer id, never 0.
uint32_t make_peer_id();

// A name the group accepts: 1 to PEER_NAME_MAX printable ASCII characters, no space, and not
// only digits (a number is how chat addresses a peer by id). The app checks --name with it.
bool is_valid_peer_name(const std::string& name);

// Who is in the group: join, welcome, heartbeat, leave, crash detection. It keeps the PeerTable
// and tells StorageManager about every peer that joins or dies.
//
// Every message reaches it through handle(), called by the app for every delivered message.
class Membership {
public:
    // The copies this peer has to send after a peer joined or died. The transfer code sends them.
    typedef std::function<void(const std::vector<CopyAction>&)> CopyFn;

    Membership(ReliableChannel& channel, StorageManager& storage, PeerTable& table,
               uint32_t my_id, const std::string& my_name, int my_port);
    ~Membership();

    // Set before start(). Called from the receiver thread or the timer thread, keep it short.
    void set_on_copy_actions(CopyFn fn);
    // Called for a JOIN from a peer that is not in the table yet, before it is added.
    typedef std::function<void(uint32_t id)> JoiningFn;
    void set_on_peer_joining(JoiningFn fn);

    // Starts the thread that sends a HEARTBEAT every HEARTBEAT_MS and drops silent peers.
    bool start();
    void stop();

    // Sends JOIN to the bootstrap peer and waits up to timeout_ms for its WELCOME. False on
    // timeout: wrong address, nobody there, or the id is taken. The app then builds a new
    // channel with make_peer_id() and tries again, JOIN_MAX_TRIES times in all.
    // Never call it from the receiver thread, it waits for that thread to deliver the WELCOME.
    // A restarted peer calls StorageManager::load_from_disk() before this.
    bool join(const std::string& ip, int port, int timeout_ms);

    // Tells every peer we are leaving (LEAVE), waits a moment for the ACKs and empties the
    // table. After it, handle() ignores everything until the next join(). Not from the receiver thread.
    void leave();

    // Handles JOIN, WELCOME, HEARTBEAT, LEAVE. Returns true if the message was one of those.
    // For every message, of any type, from an id that is not in the table (except JOIN, WELCOME
    // and LEAVE) it also sends that address a JOIN, at most once per STRANGER_JOIN_GAP_MS, so a
    // peer that was dropped while frozen introduces itself again.
    bool handle(const Delivered& d);

    // The transport gave up on this address: same as a peer that stopped heartbeating.
    void handle_unreachable(const std::string& ip, int port);

    // One pass of the timer thread: heartbeat to everyone, drop peers silent for PEER_TIMEOUT_MS,
    // plan the copies for peers that joined JOIN_SYNC_DELAY_MS ago.
    // Public so tests can drive time without waiting.
    void tick(uint64_t now_ms);

private:
    bool send_join(const std::string& ip, int port);
    void send_welcome(const std::string& ip, int port, size_t file_count);
    // FILE_ANNOUNCEs first, then the HAVE_MAPs. only_held: only files of which this peer holds chunks.
    void send_files(const std::string& ip, int port, const std::vector<FileAnnounceMsg>& files,
                    bool only_held);
    void schedule_join_sync(uint32_t id);
    void on_join(const Delivered& d);
    void on_welcome(const Delivered& d);
    void on_leave(const Delivered& d);
    void note_unknown_sender(const Delivered& d);
    bool add_peer(const PeerEntry& p, bool& is_new);
    void drop_peer(const PeerEntry& p, const char* why);
    void run_copy_actions(const std::vector<CopyAction>& plan);
    void timer_loop();

    ReliableChannel& ch_;
    StorageManager& storage_;
    PeerTable& table_;
    uint32_t my_id_;
    std::string my_name_;
    int my_port_;

    std::atomic<bool> running_;
    std::thread timer_;

    typedef std::pair<std::string, int> Addr;

    std::mutex mu_;   // guards everything below
    std::condition_variable welcomed_cv_;
    bool joining_ = false;                      // join() is waiting for the first WELCOME
    bool welcomed_ = false;
    bool left_ = false;                         // leave() was called, ignore all messages
    std::map<uint32_t, uint64_t> left_at_;      // id -> when it sent LEAVE
    std::map<Addr, uint64_t> join_sent_at_;     // address -> when we last sent it a JOIN
    std::map<uint32_t, uint64_t> join_due_;     // id -> when to call StorageManager::on_peer_joined
    CopyFn on_copy_;
    JoiningFn on_joining_;
};

#endif
