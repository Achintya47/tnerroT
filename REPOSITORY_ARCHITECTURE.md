# tnerroT repository architecture (V1)

Sections 1–11 and the defect table describe the original V1 at commit `2c476b8`. Section 12 describes the V2 now implemented. Claims marked **reproduced** were run; see section 10 for the method and its limits.

## 1. Directory structure
```
.
├── Makefile  README.md  LICENSE  CONTRIBUTING.md  SECURITY.md  CODE_OF_CONDUCT.md  .gitignore
├── .github/  workflows/ci.yml  ISSUE_TEMPLATE/{bug_report,feature_request}.md
├── include/  RFC1738_url_parser bencoder btypes downloader file_writer log peer
│             piece_manager sha1 torrent tracker            (.h)
├── src/      main torrent tracker peer downloader piece_manager file_writer
│             bencoder btypes log                           (.c)
├── utils/    sha1.c RFC1738_url_parser.c
└── tests/    test_{bencoder,btypes,file_writer,peer_bitfield,piece_manager,rfc1738,sha1,torrent}.c test_utils.h
```

## 2. Modules

| Module | Public interface | State / ownership | Depends on | Errors | Threads |
|---|---|---|---|---|---|
| `main.c` | `main`, `read_file` | Owns file buffer, BValue tree, `Torrent`, tracker response, `PieceManager` | all | Exit code; some leaks on early exits | Main only |
| `btypes.c` | `create_*`, `list_*`, `dict_*`, `destroy_value` | Tagged-union tree owning its children and string copies | libc | Allocations largely unchecked | Main |
| `bencoder.c` | `decode_value`, `encode_value`, `parser_*` | `Parser` cursor over a borrowed buffer; values keep `encoded_begin/end` pointers into it | btypes | Returns NULL | Main |
| `torrent.c` | `torrent_parse`, `torrent_destroy`, `calculate_info_hash` | `Torrent` owns copied strings, hashes, files | btypes, sha1 | NULL + stderr | Main writes; peers read only |
| `tracker.c` | `connect_tracker`, `connect_tracker_http`, `tracker_response_destroy` | Response owns `peers`, messages | url parser, bencoder | NULL or `failure_reason` | Main, before peers start |
| `peer.c` | connect, handshake, `peer_send_*`, `peer_recv_message`, bitfield helpers | `PeerConnection` per thread; each message payload is malloc'd, freed by `peer_free_message` | log | 1/0 | One thread per connection |
| `downloader.c` | `peer_download_session`, `start_download` | `PeerThreadArgs` (freed by its thread) | peer, piece_manager, log | Ends the session | Creates and joins |
| `piece_manager.c` | create/destroy, select, next_block, store_block, release, rarity, counters | `PieceInfo[]`, `rarity[]`, `file_buffer`, lock | sha1 | Return codes | Shared |
| `file_writer.c` | `file_writer_save` | None | torrent | 0 + stderr | Main, after join |
| `log.c` | `log_init`, `log_set_level`, `log_msg` | Global lock and level | libc | None | All |
| `sha1.c` | `sha1_init/update/final/digest` | Caller's context | libc | None | Reentrant |
| `RFC1738_url_parser.c` | `encode_info_hash`, `parse_*_url` | Returns malloc'd host/path | libc | 1/0 | Main |

## 3. Execution flow

| Stage | Function (file) |
|---|---|
| Load torrent | `read_file` (main.c) |
| Bencode decode | `decode_value` → `decode_dict/list/int/string` (bencoder.c) |
| Metadata | `torrent_parse` (torrent.c) |
| Info hash | `calculate_info_hash` over the original `info` bytes (torrent.c) |
| Tracker | `connect_tracker` → `connect_tracker_http` or `connect_tracker_udp` → `udp_connect`, `udp_announce` |
| Peer discovery | `parse_tracker_dict` or the UDP reply slicing (tracker.c) |
| Buffer and piece table | `piece_manager_create` |
| Threads | `start_download` → `peer_thread_entry` → `peer_download_session` |
| TCP | `peer_connect` (5 s connect timeout on Windows) |
| Handshake | `peer_send_handshake`, `peer_recv_handshake` |
| Bitfield, unchoke | `wait_until_unchoked` |
| Selection | `piece_manager_select_piece` |
| Requests / receive | `download_piece`: `piece_manager_next_block`, `peer_send_request`, `peer_recv_message` |
| Store and verify | `piece_manager_store_block` |
| Write | `file_writer_save`, only if every piece completed |
| Cleanup | `peer_close`, `WaitForMultipleObjects`, `CloseHandle`, `*_destroy` |

```mermaid
flowchart LR
  F[.torrent] --> M[main.c]
  M --> B[bencoder/btypes] --> T[torrent.c]
  M --> TR[tracker.c]
  M --> D[downloader.c]
  D --> P[peer.c]
  D --> PM[piece_manager.c]
  PM --> S[sha1.c]
  M --> W[file_writer.c]
  D -.-> L[log.c]
  P -.-> L
```

## 4. Data structures
- `Torrent`: `info_hash`, `piece_length`, `length`, `num_pieces`, `pieces[]` (20-byte hashes), `files[]`.
- `Peer`: packed 6-byte compact entry.
- `PeerConnection`: socket, IDs, the remote `bitfield`, four choke/interest flags.
- `PeerMessage`: `id`, `payload`, `length`.
- `PieceManager`: `pieces[]`, `num_pieces`, `pieces_complete`, `rarity[]`, `file_buffer`, `total_length`, `lock`, borrowed `torrent`.
- `PieceInfo`: `state`, `length`, `blocks_total`, `blocks_have`, `block_have[]` (one byte per block).

## 5. Peer lifecycle

```mermaid
flowchart TD
  A[thread start] --> B{connect}
  B -- fail --> Z[return]
  B --> C{handshake}
  C -- fail --> Y[peer_close]
  C --> D{wait_until_unchoked}
  D -- error --> R[remove bitfield rarity]
  D --> E{select_piece}
  E -- none --> R
  E --> F{download_piece}
  F -- ok --> E
  F -- choke, I/O error, bad hash --> G[release_piece] --> R
  R --> Y
```
- Any choke mid-piece ends the session; the peer is not retried.
- A peer that unchokes without sending a bitfield or HAVE has an all-zero bitfield, so the session ends at once.
- Only the first 61 tracker peers are used. There is no replacement and no re-announce.

## 6. Concurrency

```mermaid
stateDiagram-v2
  MISSING --> IN_PROGRESS: select_piece (locked)
  IN_PROGRESS --> COMPLETE: store_block, hash ok (locked)
  IN_PROGRESS --> MISSING: hash failed (store_block)
  IN_PROGRESS --> MISSING: release_piece (no owner check)
```

**Ownership.** `select_piece` finds the lowest-rarity `MISSING` piece the peer has and marks it `IN_PROGRESS` in one critical section. There is no owner ID; ownership is only the thread's local `piece_index`.

**Blocks.** `next_block` returns the first block with `block_have == 0`. One request is outstanding per peer. A reply is matched on piece index and begin, not on length.

**Release.** `block_have` is kept on release, so the next owner resumes a partial piece. Only a hash failure clears it.

**Termination.** A thread exits when `select_piece` returns -1 or its connection fails. The main thread joins all with `INFINITE`.

## 7. Shared state and synchronization

| Data | Protection | Safe because |
|---|---|---|
| `state` | `pm->lock` | Every access is locked |
| `rarity[]`, `pieces_complete` | `pm->lock` | Locked |
| `block_have`, `blocks_have` | None | One owner; lock hand-off orders memory between successive owners |
| `file_buffer` range | None | One owner per range |
| SHA1 verification | None (outside lock) | One owner |
| `PeerConnection.bitfield` | None | Thread-local |
| `Torrent`, `num_pieces`, piece `length` | None | Read only after creation |
| Log output | log lock | Locked |

Every "one owner" row depends on invariant 1, which defect C1 (section 14) breaks.

## 8. Memory
- `file_buffer` holds the whole torrent in RAM for the whole run.
- `main` frees the response, BValue tree, `Torrent`, input buffer and manager on the normal path.
- `main` leaks the input buffer when decoding fails.
- `peer_set_bitfield` and `peer_close` own the per-connection bitfield.
- Unchecked allocations: `copy_bstring`, `torrent->files`, `tf->path` (torrent.c); `create_string`, list/dict growth (btypes.c).

## 9. Error handling
- Return codes plus stderr or `log_msg`. No retries for peers.
- UDP tracker: up to 5 attempts per step (15, 30, 60, 120, 240 s).
- HTTP tracker: no connect or receive timeout, no status check, no chunked decoding.
- A failed download writes nothing; all progress is lost.

## 10. Build and test

**Targets:** `all`, `clean`, `run` (passes no argument, so it only prints usage). Links `-lws2_32`. No optimisation or warning flags.

**Results** (Ubuntu 24.04, GCC 13.3 and MinGW-w64; no source file modified):

| Check | Result |
|---|---|
| `make` with MinGW cross compiler | Fails: `WinSock2.h` not found (environment: case-sensitive filesystem) |
| Cross build `-Wall -Wextra -Werror`, with a header-name shim outside the repo | Passes |
| Running Windows binaries under Wine | Not possible: Wine aborted even on hello-world |
| Native ASan+UBSan unit tests: bencoder 37, btypes 32, sha1 7, rfc1738 25, piece_manager 42, file_writer 12, peer_bitfield 17 | 172 checks, all pass |
| `test_torrent` | Cross-compiles; not run (needs Winsock). Its real-file case skips without the `.torrent`, which is not in the repo |
| Native build of the whole client | Fails: `tracker.c` is Windows-only |

**Swarm tests** used unmodified `downloader.c`, `peer.c`, `piece_manager.c` on pthreads with a Python seeder on loopback, under TSan and again under ASan+UBSan:

| Scenario | Result |
|---|---|
| 8 good peers | Complete, no sanitizer reports |
| 1 corrupt + 4 good | Complete, no sanitizer reports |
| Owner of the only piece disconnects after a good peer has left | **Incomplete** |
| Silent peer holds a piece | **Hung** until killed (8 s limit) |

Not exercised: `CreateThread` orchestration, the Windows connect path, both tracker clients.
A clean TSan run does not show absence of races; these scenarios did not force the C1 interleaving.

**Tooling.** TSan/ASan are usable on the portable modules through such a harness. No concurrency or integration tests exist in the repo.

## 11. Limitations and bottlenecks
- One outstanding 16 KiB request per peer: per-peer throughput is at most about 16 KiB / RTT. Likely the largest cost on real networks (not measured).
- Piece-wise ownership: a slow peer holds a whole piece.
- `select_piece` scans all pieces under the lock; ties go to the lowest index.
- A malloc and at least two `recv` calls per message; blocking thread per peer.
- Debug logging serialises all threads on one lock with `fflush`.
- No keep-alives sent, resume, upload, endgame, DHT or magnet links.

**README differs from code:** HAVE does not update rarity; HTTP tracker has no timeouts.

## 12. V2 as implemented: block ownership

### State
```c
typedef enum { BLOCK_FREE, BLOCK_REQUESTED, BLOCK_WRITING, BLOCK_RECEIVED } BlockState;
typedef struct { uint8_t state; uint16_t owner; } BlockInfo;   /* owner: session id, never reused, 0 = none */
typedef enum { PIECE_MISSING, PIECE_ACTIVE, PIECE_VERIFYING, PIECE_COMPLETE } PieceState;
/* PieceInfo: BlockInfo* blocks; blocks_free; blocks_have; exclusive; exclusive_owner */
```

```mermaid
stateDiagram-v2
  state "block" as b {
    FREE --> REQUESTED: claim_block
    REQUESTED --> WRITING: owner's data arrives, length exact
    WRITING --> RECEIVED: copy done
    REQUESTED --> FREE: release_peer
    RECEIVED --> FREE: piece hash failed
  }
```

### Synchronization
Keep the single `pm->lock`. Store in three steps:
1. Lock; require `REQUESTED`, matching owner and exact length; set `WRITING`; unlock.
2. `memcpy` without the lock (the range is exclusive).
3. Lock; set `RECEIVED`; increment `blocks_have`. The one thread that reaches `blocks_total` sets `VERIFYING`.

That thread hashes without the lock (no block is writable then), then locks to set `COMPLETE` once, or reset the blocks.

### Function changes
| Current | V2 |
|---|---|
| `select_piece` + `next_block` | `claim_block(pm, session, bitfield, len, &request)` → `CLAIM_OK/WAIT/NONE` |
| `store_block` | Takes `session`; validates owner, alignment, exact length |
| `release_piece` | `release_peer(pm, session)`: frees only that session's `REQUESTED` blocks |
| (none) | `add_have(pm, index)` for rarity |
| `download_piece` + session loop | `download_block`; claim → request → receive → store. After a wait, queued messages are drained |
| `PeerThreadArgs`, `start_download` | Pass a unique session id |
| `create` / `destroy` | Allocate block array and condition variable |

**Claim order:** free blocks in `ACTIVE` pieces the peer has (rarest first), then a new rarest `MISSING` piece. This limits the number of partial pieces.

**No work right now.** `claim_block` must distinguish "nothing this peer has is still needed" (exit) from "all needed blocks are claimed" (wait on a condition variable with a timeout, then retry). Signal on release, reset and completion.

**Timeouts:** 30 s socket timeout and 30 s per-block deadline (`PEER_IO_TIMEOUT_SEC`).

**Bad hash with several contributors:** the culprit is unknown, so no session is dropped. The piece becomes `exclusive`; one session downloads all of it, and is dropped if that fails too. Releasing an exclusive owner discards its partial data.

**Pipelining:** keep one outstanding request in the first V2 so the comparison isolates ownership granularity. The API allows repeated claims later.

```mermaid
sequenceDiagram
  participant A as Peer A
  participant B as Peer B
  participant PM as PieceManager
  A->>PM: claim_block → piece 10, block 0
  B->>PM: claim_block → piece 10, block 1
  A->>PM: store block 0
  B--xPM: disconnect → release_peer frees block 1
  A->>PM: claim_block → piece 10, block 1
  A->>PM: store block 1 → VERIFYING → COMPLETE
```

**Untouched:** `bencoder`, `btypes`, `tracker`, `torrent`, `sha1`, URL parser, `file_writer`, `log`. `peer.c` gained the timeouts and `peer_has_data`. `test_piece_manager.c` was rewritten (43 checks).

### Verification
Strict MinGW cross-build passes. Loopback swarms under TSan and ASan+UBSan (deaths, choke, slow, silent, keep-alive trickle, short and corrupt blocks, 20 peers on 3 pieces) behaved as expected with no reports; the three most contended cases were repeated 15 times. The Windows runtime paths (threads, condition variable, socket timeouts) have only been compiled, not run.

### V1 baseline
Includes the C1 and C3 fixes only. C2 remains: in three of the same scenarios (owner drops, silent peer, trickle) V1 ends incomplete where V2 completes.

## 13. Benchmarking

### Preserving V1 (not executed; needs your approval)
`git tag -a v1.0-piecewise 2c476b8 -m "V1 piece-wise baseline"`. No tags exist today.
V1's hang and false-completion defects can spoil runs. Recommended: keep that tag, then apply the robustness fixes (C1, C3) on a `v1-baseline` branch and tag it too, so V2 is compared against a V1 with the same fixes.

### Metrics
| Metric | Today | How |
|---|---|---|
| Completion time | Yes | External timer |
| Average throughput | Yes | Bytes / time (subtract startup, or log first and last block) |
| CPU time, peak memory | Yes | `Get-Process` / job object on Windows |
| Peers connected, completed pieces, hash failures | Partly | Parse log lines |
| Peak throughput | No | Timestamped byte counter, fixed window |
| Peer utilisation | No | Per-session time with a request outstanding |
| Block wait | No | Request → store timestamps |
| Work wait | No | Time with nothing claimable |
| Lock wait and hold | No | `QueryPerformanceCounter` around the lock |
| Released / reassigned blocks | No | Counters in release and claim |

Add identical instrumentation to both versions, accumulated per thread and printed at exit.

### Environment
- Same machine, power plan and compiler version; same explicit flags (e.g. `-O2`, because the Makefile sets none).
- Same torrent data and piece size; verify output by hash after each run.
- Local tracker plus scripted seeders on distinct ports, with set per-peer rate and latency. Loopback without added latency hides request-wait costs.
- Scenarios: uniform peers; mixed speeds; one very slow peer; mid-run disconnects; corrupt peer.
- Same peer count and `MAX_CONCURRENT_PEERS`, log level `INFO` or lower for both.
- At least 10 runs per case, alternating V1/V2; report median and spread.

## 14. Defects and risks

### Confirmed defects
Status: C1 and C3 fixed in V1 and V2. C2, C5 and C6 fixed in V2 only. C4 and C7–C10 are open.

| ID | Severity | Defect | Location | Evidence |
|---|---|---|---|---|
| C1 | Critical | After a failed hash, `store_block` marks the piece `MISSING`; the same thread then calls `release_piece`, which can free a new owner's claim. Two owners can complete one piece twice; `all_complete` turns true with another piece never downloaded, and `main` saves the file as success | `download_piece` (`rc == -1`), `peer_download_session`, `release_piece` | Reproduced by calling the API in that order: `pieces_complete=2 all_complete=1 piece1_complete=0`. Not seen in a live run |
| C2 | High | Threads exit permanently when nothing is `MISSING`; a later release strands the piece | `peer_download_session` | Reproduced |
| C3 | High | No receive timeout after connect: hang | `peer_connect`, `recv_all` | Reproduced |
| C4 | High (security) | `..` in file paths writes outside the output directory (`name` is also unchecked) | `file_writer_save` | Reproduced |
| C5 | Medium | HAVE does not raise rarity, but disconnect subtracts those bits | `wait_until_unchoked`, `download_piece`, `remove_peer_bitfield` | Reproduced |
| C6 | Medium | Block length is not checked against the request | `download_piece`, `store_block` | Oversize block accepted (reproduced) |
| C7 | Medium | Deeply nested bencode overflows the stack | `decode_list/dict` | Reproduced with a 4 MB input |
| C8 | Medium | Hash count, `piece length` and total length are not cross-checked; piece length wraps | `torrent_parse`, `piece_manager_create` | Reproduced: `len=10`, piece 1 length 4294967290 |
| C9 | Low | HTTP announce appends a second `?` if the URL already has a query | `build_http_get_request` | Code reading |
| C10 | Low | Non-string path component gives a NULL string later passed to `strncat` | `torrent_parse`, `file_writer_save` | Code reading |

### V2 risks (not current defects)
- Double claim if the check and the state change are split across two critical sections.
- Stale owner writing after its block was reassigned (matters once requests can time out while the session lives).
- Two threads verifying one piece; prevented by the `VERIFYING` transition.
- A block that runs past its boundary now races with a neighbour's writes (C6 must be fixed).
- Missed wake-ups or waiting while holding the lock.
- Many partial pieces at once; lock contention rises from per-piece to per-block calls.
- Last block and last piece sizes: derive the expected length in one helper and test it.
- Destroying the manager or condition variable before every thread has joined.
