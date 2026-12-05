# File transfer, node glue and command line

## Goal

A file is cut into chunks, stored on several peers and downloaded from all of them at once. If a source dies during a download, the download continues from the other holders. The code is in `src/protocol/` (messages), `src/transfer/` (assembler, sender, downloader), `src/node/` (`PeerNode`) and `app/main.cpp` (command line).

## Chunks and messages

- A file is cut into 16 KB chunks (`CHUNK_SIZE`). A chunk travels as up to 16 fragments of 1024 bytes in `CHUNK_DATA` (to a downloader) or `CHUNK_STORE` (to a new holder). Both have the same layout: file id, chunk index, fragment number, fragment count, crc32 of the whole chunk, data.
- `FILE_ANNOUNCE` carries file id, name, size, chunk count and the crc32 of the whole file. A name with `/`, `\`, `:`, control characters, or equal to `.` or `..` is rejected when encoding and decoding, so a peer cannot make another peer write outside its download folder.
- `ChunkAssembler` collects the fragments of one chunk in any order, ignores duplicates, rejects fragments of the wrong shape and checks the chunk crc32. `make_chunk_payloads()` is the reverse: it cuts a chunk into encoded fragments.

## Downloader

The `Downloader` asks for chunks through a callback and is fed `CHUNK_DATA`, `CHUNK_ERR` and peer events. It does not use the network itself, so the tests run it against fake holders with a simulated clock.

- At most 8 chunk requests are in flight (`DOWNLOAD_WINDOW`), at most 4 to one holder (`PER_PEER_REQUESTS`). Each request goes to the least busy holder, so the work spreads over all sources.
- A chunk may arrive in any order. A damaged chunk (crc32), a `CHUNK_ERR` or a timeout (`CHUNK_TIMEOUT_MS`, 3 s) sends the request to another holder. After 6 tries (`CHUNK_MAX_TRIES`) the download fails.
- When membership reports a dead peer, its requests in flight are moved at once. A chunk with no live holder waits up to 10 s (`NO_HOLDER_WAIT_MS`) for re-replication before the download fails.
- When the transport refuses a request (send queue full), the chunk waits 200 ms and is asked again. The holder is not blamed.
- The receiver thread only collects chunks. Joining the chunks and checking the crc32 of the whole file is done in `tick()`, so a large file does not hold up the transport.

## PeerNode and the command line

`PeerNode` owns one running peer: socket, channel, storage, membership, chat and downloader. It routes every delivered message, sends chunks only while the peer's file stream has room, answers `CHUNK_REQUEST` before copies, runs the copy plans of membership, serves chunks the peer holds itself from its own disk and writes finished downloads to `<dir>/downloads`. `join()` tries `JOIN_MAX_TRIES` times, each time with a new id, because every object that holds the id is rebuilt.

`peer --name NAME [--port N] [--join IP:PORT] [--dir FOLDER] [--loss PERCENT] [--verbose]` starts a peer. Commands: `chat`, `msg`, `list`, `files`, `share`, `download`, `status`, `help`, `quit`.

## Testing

- `tests/test_chunk_assembler.cpp`, `test_chunk_sender.cpp`, `test_file_messages.cpp`: fragments in any order, duplicates, bad crc, bad shape, unsafe file names.
- `tests/test_downloader.cpp`: good, silent, corrupting and erroring holders, failover, no holder, wrong file crc, refused requests.
- `tests/test_peer_node.cpp`: four peers on loopback join, chat and share a file. A fifth peer joins late, downloads while a holder is killed, and the result is byte-identical.

## Measurement

**Method.** `tools/measure_download.cpp` runs on loopback with REPLICATION 2 and a 16 MiB file (1024 chunks). N peers form a group and one of them shares the file. A further peer joins, waits until its join sync has ended, then downloads the file from the other peers only (it does not use chunks it holds itself). Each case ran 3 times, Release build. Run it with `./build/measure_download 16 3`.

**Download time against the number of sources**

| Sources | Time (ms) | min to max | Speed (MiB/s) | Speed-up |
|---|---|---|---|---|
| 2 | 1702 | 1679 to 1724 | 9.4 | 1.00 |
| 3 | 1193 | 1187 to 1203 | 13.4 | 1.43 |
| 4 | 1036 | 1011 to 1067 | 15.4 | 1.64 |
| 5 | 1041 | 1029 to 1058 | 15.3 | 1.63 |

Every source delivered chunks in every run, so the work is spread over all holders. The gain flattens at 4 sources. All peers and the downloader run in one process on one machine, so from 4 sources on the limit is the CPU of this machine, not the number of holders. A real network was not measured.

**Failover.** One source is killed (no LEAVE) when 25 % of the chunks have arrived.

| Sources | Total time (ms) | Kill to finish (ms) | Moved by timeout | Moved by dead-peer report |
|---|---|---|---|---|
| 3 | 2603 to 3473 | 2302 to 3164 | 1 of 3 runs | 2 of 3 runs |
| 4 | 3262 to 3327 | 3020 to 3025 | 3 of 3 runs | 0 |
| 5 | 3282 to 3296 | 3020 to 3035 | 3 of 3 runs | 0 |

The download always finished with the correct file. The same download without a kill takes about 1.0 to 1.2 s, so a killed source costs about 2 s more. The cost is the time until the requests in flight to the dead peer are noticed. Either the 3 s chunk timeout fires, or the transport reports the peer unreachable after about 2.2 s (200 ms resend interval, 10 resends) and the downloader moves the chunks at once. Both are far below the 5 s heartbeat timeout of membership.
