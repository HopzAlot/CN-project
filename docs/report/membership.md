# Membership and chat

## Goal

There is no server, so every peer must keep its own list of who is in the group: who joined, who left and who died without saying so. On top of that list the peers chat, to everybody or to one peer, with every message delivered once and in order. The code is in `src/membership/` and `src/chat/`.

## Design

### Joining

A new peer is given the address of any member (`--join ip:port`).

1. It sends `JOIN` (its name and port) to that peer.
2. The peer adds it and answers `WELCOME` with the list of members, then the list of shared files and which chunks it holds.
3. The new peer sends `JOIN` to every other member in the list. Each one adds it and answers in the same way.

`JOIN` and `WELCOME` are sent reliably. If no `WELCOME` arrives within 3 s, the peer tries again with a new id, 3 tries in all. A peer ignores a `JOIN` whose id already belongs to a member at another address, so an id clash also ends in a new id.

### Staying, leaving and dying

- Every peer sends a `HEARTBEAT` to every member once per second. Any packet from a member counts as a sign of life.
- A member that is silent for 5 s is removed. So is a member that the transport reports unreachable (10 resends without an ACK).
- `quit` sends `LEAVE`, so the others remove the peer at once. Late packets from it are ignored for 10 s.
- A peer that was removed while it was only frozen, not dead, is still sending. A member that hears from an unknown id sends it a `JOIN` (at most once per 2 s), and the two add each other again.

Each removal and each new member is passed to the storage module, which plans the chunk copies.

### Chat

- A group message is sent to every member over the reliable transport (stream 0). A private message is sent to one member only, chosen by name, or by id when two members have the same name.
- Order and "no duplicates" come from the transport, per sender. There is no common order between different senders.
- A message is at most 1000 bytes. Line breaks and other control characters are refused, and on the receiving side they are replaced, so a peer cannot send terminal escape codes to another.
- A message from an id that is not a member, or from another address than the member's, is dropped.
- File data uses stream 1, so a file transfer does not block chat.

## Testing

`tests/test_peer_table.cpp`, `tests/test_membership.cpp` and `tests/test_chat.cpp` run real peers on loopback. They cover joining, an id clash, forged `JOIN` and `WELCOME` packets, a silent peer, a frozen peer that comes back, `LEAVE`, private and group messages, the size limits, and order without duplicates at 20 % loss.

## Measurement

**Method.** `tools/measure_membership.cpp` runs real peers on loopback in one process. The loss simulator discards the given share of outgoing datagrams of every peer. Release build (`-O3`), g++ 13.3, Linux 6.18, 2 CPUs. Run it with `./build/measure_membership 20`.

### Join time

Time for one new peer to join, 20 runs per row. "Peer list" is until the new peer has its first `WELCOME`. "All know all" is until every peer has every other one in its table.

| Group before | Loss | Peer list, median (ms) | max (ms) | All know all, median (ms) | max (ms) | Failed |
|---|---|---|---|---|---|---|
| 1 | 0 % | 0.3 | 0.5 | 0.3 | 0.5 | 0 |
| 3 | 0 % | 0.3 | 0.7 | 0.3 | 1.4 | 0 |
| 7 | 0 % | 0.3 | 2.4 | 0.4 | 3.5 | 0 |
| 3 | 5 % | 0.3 | 219.8 | 0.3 | 220.9 | 0 |
| 3 | 10 % | 0.2 | 220.2 | 1.3 | 402.7 | 0 |
| 3 | 20 % | 199.9 | 422.4 | 201.6 | 624.9 | 0 |

Without loss a join takes a few round trips, well under 5 ms on loopback, also with 7 members. With loss the time is set by the 200 ms resend timeout of the transport: each lost packet on the way adds about one timeout.

### Crash detection time

One of 4 peers is removed, and the time until all 3 others have dropped it is measured, 20 runs per row. A crash closes the peer without `LEAVE`. "Chat in progress" means each of the others sends a group message right after the crash.

| How it left | Loss | min (ms) | median (ms) | max (ms) | Not detected |
|---|---|---|---|---|---|
| crash, quiet group | 0 % | 4021 | 4345 | 5005 | 0 |
| crash, chat in progress | 0 % | 2220 | 2283 | 2324 | 0 |
| quit (`LEAVE`) | 0 % | 50 | 54 | 101 | 0 |
| crash, quiet group | 20 % | 4014 | 4767 | 5011 | 0 |
| crash, chat in progress | 20 % | 2230 | 2285 | 2327 | 0 |
| quit (`LEAVE`) | 20 % | 50 | 267 | 564 | 0 |

- In a quiet group the 5 s heartbeat timeout decides. It counts from the last heartbeat, which was sent up to 1 s before the crash, so detection takes less than 5 s after the crash in most runs.
- When a message is waiting for an ACK, the transport gives up first, after 10 resends of 200 ms, about 2.2 s.
- `LEAVE` removes the peer at once. The leaving peer waits for the ACKs before it closes, which is why the times are not zero and grow with loss.

### Chat delivery under loss

One of 4 peers sends 100 group messages, 100 ms apart, to the other 3. 5 runs per row, 1500 deliveries. Latency is from the send call to the receiver's chat callback.

| Loss | Delivered | Duplicates | Out of order | median (ms) | mean (ms) | 95th (ms) | max (ms) | Resends |
|---|---|---|---|---|---|---|---|---|
| 0 % | 1500 of 1500 | 0 | 0 | 0.1 | 0.2 | 0.3 | 2.4 | 0 |
| 5 % | 1500 of 1500 | 0 | 0 | 0.2 | 14.8 | 115.9 | 409.7 | 165 |
| 10 % | 1500 of 1500 | 0 | 0 | 0.2 | 40.7 | 214.9 | 621.4 | 357 |
| 20 % | 1500 of 1500 | 0 | 0 | 5.5 | 97.8 | 409.4 | 819.1 | 855 |

Every message arrived once and in order. Loss shows up as delay, not as missing text. Most messages are still immediate, and the slow ones waited for one or more 200 ms resends, their own or that of an earlier message they had to stay behind. The resends per message (11 %, 24 % and 57 %) are close to the expected 1 / (1 - p)^2 - 1 (10.8 %, 23.5 % and 56.3 %).

## Limitations and possible improvements

- Every peer sends heartbeats to every other one, so traffic grows with the square of the group size. A `WELCOME` holds about 49 peers. This is enough for a small group, not for a large one.
- A crash and a long network break look the same. A removed peer is added again when it is heard from.
- A very bad link can lose all 10 resends. The transport then gives up and the peer is removed, and messages still waiting for it are lost.
- Peers are found only through a member's address. Discovery by LAN broadcast was optional and is not implemented.
- There is no authentication or encryption. Anyone who can reach a peer can join.
- Measured on loopback on one Linux machine, with simulated loss. Not measured between machines or on Windows.
