#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

#include "common/log.h"
#include "common/socket_compat.h"
#include "node/peer_node.h"

static void usage() {
    std::printf("usage: peer --name NAME [--port PORT] [--join IP:PORT] [--dir FOLDER] [--loss PERCENT] [--verbose]\n");
}

static void help() {
    std::printf(
        "chat TEXT           send TEXT to everyone\n"
        "msg PEER TEXT       private message to a peer (name or id)\n"
        "list                peers in the group\n"
        "files               shared files\n"
        "share PATH          share a file with the group\n"
        "download FILE       download a file (name or id from 'files')\n"
        "status              this peer, the download and the transport\n"
        "help                this list\n"
        "quit                leave the group and exit\n");
}

static std::string human_size(uint64_t n) {
    char buf[32];
    // decimal units like browsers show; from 999950 B on, so it never prints "1000.0 KB"
    if (n >= 999950) std::snprintf(buf, sizeof buf, "%.1f MB", n / 1e6);
    else if (n >= 1000) std::snprintf(buf, sizeof buf, "%.1f KB", n / 1e3);
    else std::snprintf(buf, sizeof buf, "%llu B", (unsigned long long)n);
    return buf;
}

static bool parse_int(const std::string& s, int lo, int hi, int& out) {
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (s.empty() || *end != '\0' || v < lo || v > hi) return false;
    out = (int)v;
    return true;
}

static void show_peers(PeerNode& node) {
    std::vector<PeerEntry> peers = node.peers();
    // our address as the others see it: the interface that leads to a peer,
    // or to the internet if we are alone
    std::string target = peers.empty() ? "8.8.8.8" : peers.front().ip;
    std::string ip = local_ip_toward(target);
    if (ip.empty()) ip = "unknown";
    std::printf("you: %-15s id %-10u %s:%d\n", node.name().c_str(), node.id(), ip.c_str(), node.port());
    for (const PeerEntry& p : peers) std::printf("%-20s id %-10u %s:%d\n", p.name.c_str(), p.id, p.ip.c_str(), p.port);
    if (peers.empty()) std::printf("nobody else is online\n");
}

static void show_files(PeerNode& node) {
    std::vector<FileAnnounceMsg> files = node.files();
    if (files.empty()) std::printf("no files shared yet\n");
    for (const FileAnnounceMsg& f : files) {
        uint32_t available = 0;
        for (uint32_t i = 0; i < f.chunk_count; i++)
            if (node.live_holders(f.file_id, i) > 0) available++;
        std::printf("%-10u %-30s %10s  %u/%u chunks available\n", f.file_id, f.name.c_str(),
                    human_size(f.size).c_str(), available, f.chunk_count);
    }
}

static void show_status(PeerNode& node) {
    std::printf("name %s, id %u, port %d\n", node.name().c_str(), node.id(), node.port());
    std::printf("peers %zu, files %zu, chunks on disk %zu\n", node.peers().size(), node.files().size(),
                node.chunks_on_disk());
    DownloadInfo d = node.download_info();
    switch (d.state) {
    case DL_RUNNING:
        std::printf("download: %s, %u of %u chunks\n", d.name.c_str(), d.done, d.total);
        break;
    case DL_ASSEMBLING:
        std::printf("download: %s, all chunks received, checking the file\n", d.name.c_str());
        break;
    case DL_DONE:
        std::printf("last download: %s done\n", d.name.c_str());
        break;
    case DL_FAILED:
        std::printf("last download: %s failed: %s\n", d.name.c_str(), d.reason.c_str());
        break;
    default:
        std::printf("no download yet\n");
    }
    DownloadStats s = node.download_stats();
    if (s.requests > 0)
        std::printf("download stats: %d requests, %d timeouts, %d errors, %d failovers\n", s.requests, s.timeouts,
                    s.errors, s.failovers);
    TransportStats t = node.transport_stats();
    std::printf("transport: %llu datagrams sent, %llu retransmissions, %llu delivered\n",
                (unsigned long long)t.datagrams_sent, (unsigned long long)t.retransmissions,
                (unsigned long long)t.delivered);
}

int main(int argc, char** argv) {
    std::string name, join, dir;
    int port = 5000, loss = 0;
    bool verbose = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        bool has_value = i + 1 < argc;
        if (a == "--name" && has_value) name = argv[++i];
        else if (a == "--join" && has_value) join = argv[++i];
        else if (a == "--dir" && has_value) dir = argv[++i];
        else if (a == "--port" && has_value && parse_int(argv[i + 1], 0, 65535, port)) i++;
        else if (a == "--loss" && has_value && parse_int(argv[i + 1], 0, 100, loss)) i++;
        else if (a == "--verbose") verbose = true;
        else {
            usage();
            return 1;
        }
    }
    if (name.empty()) {
        usage();
        return 1;
    }
    if (dir.empty()) dir = "p2p_" + name;
    log_set_verbose(verbose);

    std::string join_ip;
    int join_port = 0;
    if (!join.empty()) {
        size_t colon = join.rfind(':');
        if (colon == std::string::npos || !parse_int(join.substr(colon + 1), 1, 65535, join_port)) {
            std::fprintf(stderr, "--join needs IP:PORT\n");
            return 1;
        }
        join_ip = join.substr(0, colon);
    }

    net_init();
    PeerNode node(name, port, dir);
    node.set_loss_percent(loss);
    node.set_on_chat([](const PeerEntry& from, const std::string& text, bool is_private) {
        std::printf("\n%s%s: %s\n> ", from.name.c_str(), is_private ? " (private)" : "", text.c_str());
        std::fflush(stdout);
    });
    node.set_on_history([](const std::string& from, const std::string& text) {
        std::printf("\n[history] %s: %s\n> ", from.c_str(), text.c_str());
        std::fflush(stdout);
    });
    node.set_on_notice([](const std::string& text) {
        std::printf("\n* %s\n> ", text.c_str());
        std::fflush(stdout);
    });

    std::string err;
    if (!node.start(err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        net_cleanup();
        return 1;
    }
    if (!join_ip.empty() && !node.join(join_ip, join_port, err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        node.stop();
        net_cleanup();
        return 1;
    }
    std::printf("%s is online on port %d, id %u. Type help for the commands.\n", name.c_str(), node.port(), node.id());

    std::string line;
    bool quit_warned = false;
    while (std::printf("> "), std::fflush(stdout), std::getline(std::cin, line)) {
        std::istringstream in(line);
        std::string cmd, rest;
        in >> cmd;
        std::getline(in, rest);
        size_t start = rest.find_first_not_of(' ');
        rest = start == std::string::npos ? "" : rest.substr(start);

        err.clear();
        if (cmd.empty()) continue;
        if (cmd == "quit" || cmd == "exit") {
            size_t left = node.upload_pending();
            if (left == 0 || quit_warned) break;
            // leaving now loses the copies still in our queue
            std::printf("upload not finished (%zu chunk copies not stored yet), type quit again to leave anyway\n", left);
            quit_warned = true;
            continue;
        }
        else if (cmd == "help") help();
        else if (cmd == "list") show_peers(node);
        else if (cmd == "files") show_files(node);
        else if (cmd == "status") show_status(node);
        else if (cmd == "chat") {
            if (!node.chat_all(rest, err)) std::printf("not sent: %s\n", err.c_str());
        } else if (cmd == "msg") {
            std::istringstream parts(rest);
            std::string to, text;
            parts >> to;
            std::getline(parts, text);
            size_t s = text.find_first_not_of(' ');
            text = s == std::string::npos ? "" : text.substr(s);
            if (!node.chat_private(to, text, err)) std::printf("not sent: %s\n", err.c_str());
        } else if (cmd == "share") {
            if (node.share(rest, err)) std::printf("sharing %s\n", rest.c_str());
            else std::printf("not shared: %s\n", err.c_str());
        } else if (cmd == "download") {
            if (node.download(rest, err)) std::printf("downloading %s\n", rest.c_str());
            else std::printf("not started: %s\n", err.c_str());
        } else {
            std::printf("unknown command, type help\n");
        }
    }

    node.stop();
    net_cleanup();
    return 0;
}
