# Distributed file storage

## Goal

A file shared by one peer must be stored on the group, not on one machine. Every chunk is kept on 2 different peers, so no peer holds a whole file (with 3 or more peers) and the file survives one peer leaving. When a peer dies or joins, the group moves chunks so that every chunk has 2 copies again. The storage module (`src/storage/`) does the planning and the disk work. It sends nothing itself: it returns lists of copies to make, and the transfer code sends the data.

## Design

- **Chunks.** A file is cut into 16 KB chunks (`CHUNK_SIZE`). Each chunk has a CRC32, and the whole file has one, both in FILE_ANNOUNCE. A chunk is sent as 16 packets of 1 KB.
- **Chunk store.** Each peer saves its chunks on disk in `p2p_<name>/chunks/` (the peer folder can be changed with `--dir`). After a restart `load_from_disk()` lists them again and the peer announces them in HAVE_MAP.
- **Chunk map.** Every peer keeps the full map `chunk -> holders` (`ChunkMap`), updated by HAVE and HAVE_MAP messages. There is no central index, and any peer can start a download.
- **First placement.** Chunk `i` of file `f` goes to the peers at positions `(f + i) mod n` and the next one in the sorted peer list (`choose_holders`). The chunks are spread evenly, and a different file starts at a different peer.
- **Re-replication.** When a peer dies, each chunk with fewer than 2 live holders is copied by its lowest-id surviving holder to the least loaded live peer that does not hold it. Every peer runs the same function on the same map and gets the same plan, so each peer only does the copies that start with itself, and no two peers do the same work. Chunks with no live holder are listed as lost.
- **Join sync.** A new peer takes the chunks that round-robin placement over all live peers, itself included, would give it. Each chunk is copied from one of its current holders, and the senders are spread out. The old holders keep their copy, so the chunk then has 3 copies and nothing is deleted.

The planners are pure functions of the chunk map and the list of live peers, so they were tested without a network (`tests/test_replication.cpp`, `test_storage_manager.cpp`, `test_chunk_store.cpp`).

## Measurement

`tools/measure_storage.cpp` builds a map for a 1 MiB file (64 chunks) with the real planner functions and prints the results below. It runs without a network, so the numbers are exact, not timings. Run it with `build/measure_storage [KiB]`.

### Storage per peer

Most loaded peer, in KiB, for N peers and R copies per chunk. The whole file is 1024 KiB.

| N | R = 1 | R = 2 (used) | R = 3 |
|---|---|---|---|
| 3 | 352 | 688 | 1024 |
| 4 | 256 | 512 | 768 |
| 5 | 208 | 416 | 624 |
| 6 | 176 | 352 | 528 |
| 7 | 160 | 304 | 448 |
| 8 | 128 | 256 | 384 |

The load follows `file * R / N`, so more peers mean less per peer. The spread between the most and least loaded peer is at most R chunks. At R = 2 no peer holds the whole file from N = 3 on. With 2 peers each peer holds everything, so the brief's rule needs at least 3 peers. R = 3 with 3 peers also puts the whole file on every peer.

### Peer death

The first peer dies, the group re-replicates, then the next peer dies.

| N | Dead peer | Copies made | Chunks lost | Chunks per peer afterwards | Under-replicated |
|---|---|---|---|---|---|
| 4 | 1 | 32 | 0 | 42..43 | 0 |
| 4 | 2 | 43 | 0 | 64..64 | 0 |
| 6 | 1 | 22 | 0 | 25..26 | 0 |
| 6 | 2 | 26 | 0 | 32..32 | 0 |
| 8 | 1 | 16 | 0 | 18..19 | 0 |
| 8 | 2 | 19 | 0 | 21..22 | 0 |

The number of copies is the number of chunks the dead peer held, about `2 * 64 / N`, so a larger group has less to repair after a failure. The copies end up evenly spread (the range is 1 chunk). With 2 peers left, both hold the whole file.

Two peers that die **at the same moment** can take both copies of a chunk. For peers 1 and 2 this lost 16 of 64 chunks with N = 4, 11 with N = 6 and 8 with N = 8. Two copies tolerate one failure at a time, not two together. The re-replication has to finish before the next peer dies.

### Join sync

A new peer joins N peers.

| N | Copies sent to the new peer | Share of all chunks | Peers that send |
|---|---|---|---|
| 3 | 32 | 50.0 % | 3 |
| 4 | 26 | 40.6 % | 3 |
| 5 | 22 | 34.4 % | 5 |
| 6 | 18 | 28.1 % | 4 |
| 7 | 16 | 25.0 % | 7 |

The share is close to `R / (N + 1)`, as for round-robin placement. The work is spread over several senders, so no single peer has to upload the whole share.

## Limitations and possible improvements

- Placement counts chunks, not bytes or free disk space. All peers are treated as equal.
- The round-robin rule gives the new peer its chunks, but the old holders keep theirs, so after joins some chunks have 3 copies. A cleanup that drops the extra copy would bring the storage back to R copies.
- Only 1 simultaneous failure is tolerated (R = 2). A larger R costs more storage, as the first table shows.
- The measurements use the planners alone. The time that re-replication takes on a real network depends on the transport and is not included here.
- A lost chunk (all holders dead) is only reported. Nothing can restore it unless the original owner is still online.
