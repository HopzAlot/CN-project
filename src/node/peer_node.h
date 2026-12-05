#ifndef PEER_NODE_H
#define PEER_NODE_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "chat/chat.h"
#include "common/socket_compat.h"
#include "membership/membership.h"
#include "membership/peer_table.h"
#include "protocol/file_messages.h"
#include "storage/chunk_store.h"
#include "storage/storage_manager.h"
#include "transfer/chunk_assembler.h"
#include "transfer/downloader.h"
#include "transport/reliable_channel.h"

struct DownloadInfo {
    DownloadState state = DL_IDLE;
    uint32_t file_id = 0;
    std::string name;
    uint32_t done = 0;
    uint32_t total = 0;
    std::string reason;
};

// One running peer: all modules plus the glue between them. Routes every delivered message,
// sends chunks, runs the downloader and tells membership and storage about each other.
class PeerNode {
public:
    typedef std::function<void(const std::string& text)> NoticeFn;

    PeerNode(const std::string& name, int port, const std::string& dir);
    ~PeerNode();

    // Set before start(). Both are called from internal threads.
    void set_on_chat(Chat::ShowFn fn);
    void set_on_notice(NoticeFn fn);
    void set_loss_percent(int percent);

    bool start(std::string& error);
    // Joins the group of the peer at ip:port. Tries JOIN_MAX_TRIES times, each with a new id.
    bool join(const std::string& ip, int port, std::string& error);
    void stop();    // LEAVE, then shut down
    void crash();   // shut down without LEAVE

    uint32_t id() const { return id_; }
    const std::string& name() const { return name_; }
    int port() const { return port_; }

    bool chat_all(const std::string& text, std::string& error);
    bool chat_private(const std::string& to, const std::string& text, std::string& error);

    bool share(const std::string& path, std::string& error);
    // `what` is a file name or a file id. use_own_chunks false asks every chunk from other peers.
    bool download(const std::string& what, std::string& error, bool use_own_chunks = true);

    std::vector<PeerEntry> peers() const;
    std::vector<FileAnnounceMsg> files() const;
    size_t chunks_on_disk() const;
    size_t live_holders(uint32_t file_id, uint32_t chunk) const;
    TransportStats transport_stats() const;
    DownloadInfo download_info() const;
    DownloadStats download_stats() const;
    bool take_downloaded(std::vector<uint8_t>& out);

private:
    typedef std::pair<uint32_t, uint32_t> Key;

    struct Job {
        uint32_t to, file_id, chunk;
        uint8_t type;
        std::vector<uint8_t> data;
    };

    bool build(uint32_t id, std::string& error);
    void teardown(bool leave);
    void pump_loop();
    void on_message(const Delivered& d);
    void on_file_message(const Delivered& d);
    void on_chunk_store(const Delivered& d);
    void save_and_tell(uint32_t file_id, uint32_t chunk, const std::vector<uint8_t>& data);
    void send_to(uint32_t peer, uint8_t type, const std::vector<uint8_t>& payload);
    void send_everyone(uint8_t type, const std::vector<uint8_t>& payload);
    void send_jobs();
    void feed_local();
    void check_download();
    bool find_file(uint32_t file_id, FileAnnounceMsg& out) const;
    void notice(const std::string& text);

    std::string name_;
    int port_;
    std::string dir_;
    uint32_t id_ = 0;
    int loss_ = 0;
    sock_t sock_ = INVALID_SOCK;
    bool started_ = false;

    std::unique_ptr<ChunkStore> store_;
    std::unique_ptr<StorageManager> storage_;
    std::unique_ptr<PeerTable> table_;
    std::unique_ptr<ReliableChannel> ch_;
    std::unique_ptr<Membership> mem_;
    std::unique_ptr<Chat> chat_;
    std::unique_ptr<Downloader> dl_;

    Chat::ShowFn on_chat_;
    NoticeFn on_notice_;

    std::atomic<bool> running_{false};
    std::thread pump_;

    mutable std::mutex mu_;           // guards jobs_, local_, current_, result_
    std::deque<Job> jobs_;
    std::deque<Key> local_;
    FileAnnounceMsg current_;
    bool downloading_ = false;
    std::vector<uint8_t> result_;

    // receiver thread only
    std::map<Key, std::unique_ptr<ChunkAssembler>> incoming_;
    std::vector<Delivered> early_;
};

#endif
