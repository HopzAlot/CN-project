# Share, rejoin and file list: findings and changes (8 Dec 2026)

Found while testing with four peers (Hamdan, Afaq, Hamna, Rehan). Every change below is listed
with the files it touches, so the owner of each file can review it.

## The problem

Hamdan shared `blender.exe` (107.8 MiB, 6899 chunks), got the prompt back with `sharing blender.exe`,
and typed `quit`. After he rejoined, `files` showed `4807/6899 chunks available`, `share blender.exe`
failed with "a file named blender.exe is already shared", and nobody could download the file.

Reproduced on loopback with a 6912 chunk file, Hamdan quitting 0.7 s after `share`:

| Moment | Hamdan sees | Afaq sees |
|---|---|---|
| right after `share` | 6912/6912 | |
| just before `quit` | 6912/6912 | 4615/6912 |
| after `quit` | | 2129/6912 |
| after rejoin | 4615/6912 | 2129/6912 (Rehan 4615) |
| `share` again | fails: already shared | |
| `download` | | fails: holders not known yet |

### Causes

1. **`share` returns before anything is sent.** `PeerNode::share()` queues every chunk in `jobs_` and
   returns; the pump thread sends them later (at most 32 packets waiting per peer). `quit` runs
   `teardown()`, which clears `jobs_`. The file is only in memory, so the chunks still queued
   (about 2300 in the test, 2092 in the real run) exist nowhere.
2. **The sender's count is the plan, not what arrived.** `place_file()` records the two planned holders
   of every chunk at once, so the sender sees `6899/6899` before a single packet left. The other peers
   only count a chunk after its HAVE, so their number rises slowly. Hamdan could not see that the
   share was still running.
3. **No resume.** After a restart the peer has a new id and no plan. The others announce the file to it,
   so `share` refuses the name, and even without that check it would make a new `file_id`.
4. **Rejoined peer's HAVE_MAP does not reach every peer** (membership). After the first WELCOME the
   joiner sends its HAVE_MAPs to the sender of that WELCOME, but the FILE_ANNOUNCE arrives after the
   WELCOME, so the joiner does not know the file yet and sends nothing. Afaq and Hamna never learn
   that Hamdan holds 3456 chunks again; Rehan does (his WELCOME came later).
5. **One missing chunk blocks the whole download.** `download()` refuses to start if any chunk has no
   holder.
6. **A queued chunk for a dropped peer is thrown away.** `send_jobs()` skips a job whose peer is no
   longer in the table, and re-replication asks the other planned holder, which may never have
   received the chunk. Not seen in this run (no peer was dropped), but the same loss.

## Fixed on main by PR #42 (node/share-progress, merged 8 Dec 23:01)

- Cause 1: `upload_pending()` counts chunk copies no holder confirmed yet; `quit` warns once while it
  is not 0 ("upload not finished ... type quit again to leave anyway"), and a notice says when a share
  is done ("blender.exe shared: all 6899 chunks stored on 2 peers each").
- Cause 4: `on_file_message` sends our HAVE_MAP to everyone when a FILE_ANNOUNCE teaches us a file we
  hold chunks of (test `test_lost_chunks_and_rejoin`). We had written the same fix in Membership
  (`Membership::on_new_file`); it was dropped when merging main so the HAVE_MAP is not sent twice.
- Cause 6: `upload_peer_left()` sends again, from the file kept in memory, the chunks a leaving
  holder never confirmed (test `test_holder_leaves_during_share`).
- New: `check_files()` prints "X is incomplete: N of M chunks have no copy" and "X is complete again".

The scenario on main 4183ca8 (108 MiB, quit 0.7 s after share without the CLI warning, rejoin):

| Moment | Hamdan | Afaq | Hamna | Rehan |
|---|---|---|---|---|
| at quit | `upload_pending` 8287 | 4251/6912 | | |
| after rejoin | 4251/6912 | 4251/6912 | 4251/6912 | 4251/6912 |
| `share` again | fails: already shared | | | |
| `download` | | fails: holders not known yet | | |

All peers now agree, but the 2661 chunks still in the queue at quit are lost and cannot come back.

## Changes made (branch node/resume-share)

| # | Change | Files | Owner | Status |
|---|---|---|---|---|
| 1 | `files` shows sizes in decimal MB / KB (÷ 1,000,000), like browsers and Windows Properties in bytes. From 999,950 B up it prints MB, so never "1000.0 KB". Example: blender.exe now shows 113.0 MB instead of 107.8 MiB. | `app/main.cpp` (`human_size`) | Hamdan | done, tested |
| 2 | "File too big" message says 143 MB instead of 136 MiB (same limit, 8736 chunks). | `src/node/peer_node.cpp` (`share`) | Hamdan | done, tested |
| 3 | **Resume share** (cause 3). `share` of a file with the same name, size and CRC as one already announced calls the new `resume_share()`: it keeps the old `file_id`, sends no FILE_ANNOUNCE, and sends again only the chunks that no peer holds, to the holders `choose_holders` picks among the live peers. It is tracked like a normal share (`upload_pending`, quit warning, "shared" notice, resend if a holder leaves). Errors: same name with other content -> "another file named X is already shared (different content)"; nothing missing -> "X is already shared and complete"; own upload still running -> "X is still being shared"; less than 3 s (`SETTLE_MS`) after our join -> "joined just now, wait a few seconds" (the others' HAVE_MAPs may still be coming, and every chunk would look lost). Also works when another peer has the same file. | `src/node/peer_node.h`, `src/node/peer_node.cpp` (`share`, `resume_share`, `join`) | Hamdan | done, tested |
| 4 | **Clear download error** (cause 5, also reported by Rehan). `download` counts every chunk without a holder. If `check_files()` has reported the file incomplete (it was complete before, or no new chunk came for 5 s), it says "X is incomplete: N of M chunks have no copy (their holders left), whoever has the file must share it again". Otherwise (maps still coming after a join, or the upload still running) it keeps "holders of X are not known yet, try again in a few seconds". The reported files are kept in `incomplete_`, guarded by `mu_`, because `watch_` belongs to the pump thread. Rehan proposed "seen complete" alone; that would say "try again" forever for a peer that never saw the file complete (Hamdan's case, or a late joiner). A time-after-join rule alone would call a share that is still running "incomplete". The check_files state covers all three. | `src/node/peer_node.h`, `src/node/peer_node.cpp` (`download`, `check_files`, `teardown`) | Hamdan | done, tested |

Measurement tools and report tables keep MiB / KiB on purpose: they are measurements, not user output.

### Tests for changes 1-2

Two real `peer` processes, `files` after sharing files of 500 B, 999 B, 1000 B, 999,949 B, 999,950 B,
1,000,000 B, 113,024,512 B (6899 chunks), 143,130,624 B (largest allowed) and one byte more:
`500 B`, `999 B`, `1.0 KB`, `999.9 KB`, `1.0 MB`, `1.0 MB`, `113.0 MB`, `143.1 MB`, and
`not shared: file must be 1 byte to 143 MB`. Full suite on main 4183ca8 with these changes,
one test at a time: 23/23 pass (Linux, Release).

### Tests for changes 3-4

- `test_resume_share_after_quit` (test_peer_node): 4 peers, `a` shares a 300 chunk file and quits at
  once. `b` reports the file incomplete; `b`'s download says "incomplete: N of 300 chunks have no copy".
  `a` restarts with its folder: right after the join, share says "joined just now" and download says
  "not known yet"; then a file with the same name but one changed byte is refused; then `share` resumes
  ("resuming big.bin: K of 300 chunks had no copy", K = chunks still lost, a's own disk chunks count
  again), "big.bin shared" follows, every peer has every chunk under the same file id, `b` prints
  "complete again", a further share says "already shared and complete", and `c` downloads the file
  from the others byte for byte. With resume disabled (old "already shared" behaviour) 4 checks fail.
  Also: a download while the share is still running says "not known yet", not "incomplete".
- `test_lost_chunks_and_rejoin` (Rehan's idea): after both holders crash and the file is reported
  incomplete, `download` must say "data.bin is incomplete: N of 24 chunks have no copy (their holders left)".
- Mutations: with "lost" always false (old message) 2 checks fail; with "lost" always true 2 checks fail.
  test_peer_node passes 3 runs in a row; full suite one test at a time: 23/23 pass.
- The real scenario (108 MiB, 6912 chunks, quit 0.7 s after share, rejoin, share again, download):

```
after rejoin:   hamdan, afaq, hamna, rehan all 4521/6912
hamdan share:   resuming blender.exe: 2391 of 6912 chunks had no copy, sending them again
                blender.exe shared: all 6912 chunks stored on 2 peers each
after resume:   hamdan, afaq, hamna, rehan all 6912/6912
afaq download:  DONE, identical to the original (113,246,208 bytes)
```

## Still open

| Fix | Files | Owner |
|---|---|---|
| Cause 2: the sharer's `files` still counts planned holders, not confirmed ones (the new notices make it less misleading). | `src/storage`, `src/node/peer_node.cpp` | Afaq, Hamdan |
| `test_chat` `test_full_queue_names_the_peer` failed now and then on a slow 2-core machine (also on unchanged main): it sends 4146 messages as fast as it can and sometimes the live peer's queue fills too. | `tests/test_chat.cpp` | Hamna |
| Resume only refills chunks with no copy at all; a chunk left with 1 copy is refilled by re-replication, as before. | | |
