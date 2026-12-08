# Reliable transport over UDP

## Goal

UDP can lose, duplicate and reorder datagrams. Chat and file transfer need every message once and in order. The transport module (`src/transport/`) adds this on top of one UDP socket.

## Packet format

Every datagram has a 14 byte header followed by 0 to 1100 bytes of payload, all integers big endian.

| Bytes | Field | Use |
|---|---|---|
| 1 | version | protocol version, 1 |
| 1 | type | message type |
| 1 | stream | 0 = control and chat, 1 = file data |
| 1 | flags | bit 0 = RELIABLE |
| 4 | sender_id | id of the sending peer |
| 4 | seq | sequence number per (receiver, stream), 0 for unreliable packets |
| 2 | length | payload length |

The largest datagram is 1114 bytes, below the 1500 byte Ethernet MTU, so IP does not fragment it.

## Design

The scheme is selective repeat.

- **Sender.** For each (peer, stream) the sender may have the sequence numbers from the oldest unacknowledged one up to 15 past it in flight. Further messages wait in a queue of 4096. A timer resends every unacknowledged packet after 200 ms. After 10 resends the peer is reported unreachable.
- **Receiver.** Every reliable packet inside the window is acknowledged, duplicates too, because an earlier ACK may have been lost. Packets are delivered in sequence order. Early packets are buffered. Packets 16 or more past the expected one are dropped without an ACK.
- **ACKs** are per packet (selective), not cumulative.
- **Two streams** have separate sequence numbers and windows, so a file transfer cannot block chat or heartbeats.
- **Unreliable packets** (HEARTBEAT, DISCOVER, ACK) carry seq 0 and take no part in ordering.
- **JOIN** restarts the numbering in both directions. A JOIN seen again within 2.2 s is a resend and does not reset a second time.
- **No session id.** A peer picks a new random `sender_id` at every start, and receiver state is kept per (sender_id, stream), so a restarted peer never meets its old sequence numbers. A JOIN also wipes the sender state for that address. A separate session id would only help if a restart drew the same 32 bit id again on the same address.

## Testing

`tests/test_transport.cpp` forges single packets to check ordering, duplicates, the window limits and the JOIN rules, and runs two real peers on loopback with 15 to 20 % simulated loss in both directions.

`tests/test_integration.cpp` runs all modules together on loopback at 0 % and 5 % loss: four peers join, a 48 chunk file is shared during chat, a fifth peer joins late, then downloads the file while a holder is killed. The file arrives intact (about 2.5 to 3.3 s) and every chunk is back to two copies. No transport bug was found. The test suite passes on Linux and Windows.

## Measurement

**Method.** `tools/measure_transport.cpp` sends 1024 messages of 1024 bytes (1 MiB) from one peer to another on loopback. A loss simulator discards the given share of outgoing datagrams on both sides, so data and ACKs are both lost. Each row is the mean of 5 runs. Release build (`-O3`), g++ 15.2, Linux 7.0, 12 logical CPUs. Measured again on 8 Dec 2026 on the final code (main after PR #39).

Run it with `./build/measure_transport 1024 5`.

| Loss | Time (s) | Goodput (KiB/s) | min to max | Resends | Resends per 100 messages | Failed runs |
|---|---|---|---|---|---|---|
| 0 % | 0.009 | 128542 | 93031 to 216403 | 0 | 0.0 | 0 |
| 5 % | 9.819 | 104.3 | 99.8 to 106.1 | 112 | 11.0 | 0 |
| 10 % | 15.426 | 66.6 | 59.8 to 70.6 | 244 | 23.8 | 0 |
| 20 % | 28.428 | 36.2 | 33.5 to 39.7 | 591 | 57.7 | 0 |

**Discussion.**

- Resends are close to the expected number. A message is resent when either the data or its ACK is lost, with probability 1 - (1 - p)^2. Resending until both get through costs on average 1 / (1 - p)^2 - 1 extra sends per message: 10.8 % at p = 5 %, 23.5 % at 10 % and 56.3 % at 20 %.
- Goodput falls sharply as soon as there is loss. A lost packet at the front of the window stops the sender until the fixed 200 ms timeout expires, while the round trip on loopback is far below 1 ms.
- The 0 % figure measures CPU and loopback speed, not a network, and varies a lot between runs (about 2x between the slowest and fastest run).
- With loss the numbers are the same as in the first measurement (1 Dec), because the loss simulator uses fixed seeds and the transport code has not changed since the window fix.

## A window bug found by measuring

These numbers are from the first measurement, before the fix (the old version is not in the final code). The first version limited the number of unacknowledged packets to 16 but not their range. With one packet missing and later ones acknowledged, it sent packets the receiver had to throw away.

| 5 % loss in both directions | Goodput (KiB/s) | Resends per 100 messages |
|---|---|---|
| Count limit (first version) | 119.0 | 66.5 |
| Range limit (current) | 104.3 | 11.0 |

At 10 % loss in one direction only (256 KiB, 3 runs):

| Lost | Count limit | Range limit |
|---|---|---|
| Data only | 97.5 KiB/s, 74.3 resends per 100 | 105.9 KiB/s, 11.2 resends per 100 |
| ACKs only | 1178.5 KiB/s, 12.1 resends per 100 | 95.8 KiB/s, 12.1 resends per 100 |

The range limit removes the wasted resends. Its cost appears when ACKs are lost: the receiver already has the packet and could take more, but the sender cannot know that and waits for the timeout. The first version carried on and so was faster in that case.

## Limitations and possible improvements

- Fixed timeout of 200 ms. A timeout based on the measured round trip time would recover much faster on a LAN.
- No fast retransmit. Resending after a few later ACKs would avoid most of the waiting.
- Per packet ACKs. An ACK that also carried the receiver's next expected seq would cover earlier lost ACKs.
- No congestion control or flow control beyond the fixed window.
- Measured only on loopback and Linux. Not yet measured between machines or on Windows.
