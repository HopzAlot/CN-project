// Goodput and retransmissions of the transport under simulated loss, for the report.
// Two peers on loopback. Loss applies to both directions, so data and ACKs are dropped.
// usage: measure_transport [KiB per run = 1024] [runs per loss rate = 5]
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "common/constants.h"
#include "common/socket_compat.h"
#include "protocol/bytes.h"
#include "protocol/packet.h"
#include "transport/reliable_channel.h"

typedef std::chrono::steady_clock Clock;

struct Result {
    bool ok = false;
    double seconds = 0;
    uint64_t retransmissions = 0;
    uint64_t sent = 0;   // data datagrams the sender put out, resends included
};

// sends `count` messages of FRAGMENT_SIZE bytes on the file stream and times their delivery
static Result run_once(uint32_t count, int loss, uint32_t seed) {
    Result res;
    sock_t sa, sb;
    if (!udp_open(0, sa) || !udp_open(0, sb)) return res;
    {
        ReliableChannel a(sa, 1), b(sb, 2);
        std::atomic<uint32_t> got(0);
        std::atomic<bool> wrong(false), gave_up(false);
        Clock::time_point last = Clock::now();   // written by b's receiver thread only

        b.set_on_message([&](const Delivered& d) {
            ByteReader r(d.payload.data(), d.payload.size());
            uint32_t index = 0;
            if (!r.get_u32(index) || index != got) wrong = true;
            if (got + 1 == count) last = Clock::now();
            got++;
        });
        a.set_on_unreachable([&](const std::string&, int) { gave_up = true; });
        a.set_loss_percent(loss, seed);
        b.set_loss_percent(loss, seed + 1000);
        a.start();
        b.start();

        int port = udp_local_port(sb);
        std::vector<uint8_t> payload(FRAGMENT_SIZE, 0);
        Clock::time_point start = Clock::now();
        for (uint32_t i = 0; i < count && !gave_up; i++) {
            ByteWriter w;
            w.put_u32(i);
            std::copy(w.buf.begin(), w.buf.end(), payload.begin());
            while (!a.send_reliable("127.0.0.1", port, STREAM_FILE, MSG_CHUNK_DATA, payload))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));   // queue full
        }
        // wait for the last ACK too, so the retransmission count is complete
        while (!gave_up && (got < count || a.unacked("127.0.0.1", port, STREAM_FILE) > 0))
            std::this_thread::sleep_for(std::chrono::milliseconds(2));

        a.stop();
        b.stop();
        res.ok = !gave_up && !wrong && got == count;
        res.seconds = std::chrono::duration<double>(last - start).count();
        res.retransmissions = a.stats().retransmissions;
        res.sent = a.stats().datagrams_sent;
    }
    udp_close(sa);
    udp_close(sb);
    return res;
}

int main(int argc, char** argv) {
    int kib = argc > 1 ? std::atoi(argv[1]) : 1024;
    int runs = argc > 2 ? std::atoi(argv[2]) : 5;
    if (kib <= 0 || runs <= 0) {
        std::printf("usage: measure_transport [KiB per run] [runs]\n");
        return 1;
    }
    uint32_t count = (uint32_t)kib * 1024 / FRAGMENT_SIZE;

    net_init();
    std::printf("%u messages of %d bytes, window %d, RTO %d ms, %d runs per row\n",
                count, FRAGMENT_SIZE, WINDOW_SIZE, RTO_MS, runs);
    std::printf("loss%%   time s   goodput KiB/s (min..max)   resends   resends per 100 msgs  failed\n");

    const int losses[] = {0, 5, 10, 20};
    for (int loss : losses) {
        double time = 0, rate = 0, low = 0, high = 0, resends = 0;
        int good = 0;
        for (int k = 0; k < runs; k++) {
            Result r = run_once(count, loss, (uint32_t)(k + 1));
            if (!r.ok) continue;
            double v = kib / r.seconds;
            if (good == 0 || v < low) low = v;
            if (good == 0 || v > high) high = v;
            time += r.seconds;
            rate += v;
            resends += (double)r.retransmissions;
            good++;
        }
        if (good == 0) {
            std::printf("%5d   all runs failed\n", loss);
            continue;
        }
        std::printf("%5d %8.3f %12.1f (%.1f..%.1f) %9.1f %12.1f %14d\n", loss, time / good,
                    rate / good, low, high, resends / good, 100.0 * resends / good / count, runs - good);
        std::fflush(stdout);
    }
    net_cleanup();
    return 0;
}
