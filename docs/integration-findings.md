# Integration findings (4 Dec 2026)

From the review of main up to PR #31 and from `tests/test_integration.cpp`.

## What was tested

Real loopback sockets, all modules, once with 0 % and once with 5 % packet loss:
four peers join, one shares a 48 chunk file during chat, a fifth joins late and gets its share,
then downloads the file while one peer is killed without LEAVE.

Result on Linux: passes 5 runs in a row, full suite 22/22, no ThreadSanitizer warnings in one run
of this test. No transport bug found. The older tests also passed on Windows; this new one has not
been run there yet.

## Behaviour to know

- **Storage learns of a new peer about 1-2 s after the peer table** (`JOIN_SYNC_DELAY_MS`, so its
  HAVE_MAPs arrive first). Example: B joins A and A shares at once: `place_file` fails, storage
  knows only A. A couple of seconds later it works. If A already knew another peer, sharing works
  but the newest one gets nothing from the first placement. For the demo: wait after a join.
- **Download failover has two paths.** If the downloader still has an unacked packet to the dead
  peer, the transport reports it unreachable after about 2.2 s and its chunks move at once.
  Otherwise the 3 s chunk timeout moves them, usually before the 5 s heartbeat timeout.
- Downloads of the test file with one peer killed took about 2.5-3.3 s.

## Still missing in the app

`app/main.cpp` is a stub. The glue below exists only in the test (`struct Node`), use it as a
reference:

- Route FILE_ANNOUNCE, HAVE, HAVE_MAP and the chunk messages. `Membership` and `Chat` handle only
  their own types.
- Keep a CHUNK_STORE that arrives before its FILE_ANNOUNCE (other stream). It is already ACKed,
  so dropping it loses it.
- Run the `CopyAction`s, and send chunks only while the peer's file stream queue is short
  (`SEND_QUEUE_LIMIT`, `CHUNK_TIMEOUT_MS`). Answers to CHUNK_REQUEST go first.
- Tell the downloader when a peer dies. `Membership` has no callback, so compare `PeerTable` ids.
- A download on a peer that already holds some chunks must serve those from its own disk.
- A join retry with a new id must rebuild every object that holds the id (channel, storage,
  membership, chat).

## Other open points

- `udp_open` sets `SO_REUSEADDR`, so two peers can bind the same port by mistake (reproduced on
  Linux with the same socket option, not checked on Windows).
- `design.md` and `protocol.md` say a new peer pulls its chunks on join. The code has the current
  holders push them with CHUNK_STORE.
- With Visual Studio the program is `build\Release\peer.exe` (`cmake --build build --config
  Release`, `ctest --test-dir build -C Release`).
- Not measured: chunk bursts with the default socket receive buffer on Windows.
