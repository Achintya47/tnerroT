/**
 * @authors : @Achintya47, @loki533
 * @brief   : Peer-Wire-Protocol downloading. Two layers:
 *
 *   1. peer_download_session() — everything needed for ONE peer:
 *      connect -> handshake -> read bitfield/have until unchoked ->
 *      loop { claim one block -> request it -> hand it to piece_manager }.
 *      This is exactly what each thread below runs — nothing peer-specific lives outside it.
 *
 *   2. start_download() — spins up one Windows thread per peer (capped
 *      at MAX_CONCURRENT_PEERS), all hammering the same PieceManager.
 *      Blocks are the unit of ownership (see piece_manager.h), so several
 *      peers can fill one piece and no two threads write the same bytes.
 *
 * No pipelining and no WSAPoll yet on purpose — one block requested at a
 * time, one blocking recv() per thread. Good enough for correctness first;
 * event-driven I/O and endgame mode are the natural next step.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "peer.h"
#include "downloader.h"

#include "log.h"

#ifdef _WIN32
#include <windows.h>
#endif

static uint32_t count_set_bits(const uint8_t* data, uint32_t len) {
    uint32_t count = 0;

    for (uint32_t i = 0; i < len; i++) {
        unsigned char byte = data[i];
        while (byte) {
            count += byte & 1;
            byte >>= 1;
        }
    }

    return count;
}

static uint32_t read_u32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

/* Applies a BITFIELD / HAVE / CHOKE / UNCHOKE message to the connection,
   keeping the manager's rarity counts in step with pc->bitfield. */
static void handle_state_message(PeerConnection* pc, PieceManager* pm,
    const PeerMessage* msg, int* registered) {

    switch (msg->id) {
        case MSG_BITFIELD:
            if (*registered)
                piece_manager_remove_peer_bitfield(pm, pc->bitfield, pc->bitfield_len);
            peer_set_bitfield(pc, msg->payload, msg->length);
            piece_manager_add_peer_bitfield(pm, pc->bitfield, pc->bitfield_len);
            *registered = 1;
            log_msg(LOG_INFO, pc->ip, pc->port, "bitfield received: has %u/%u pieces",
                count_set_bits(pc->bitfield, pc->bitfield_len), pm->num_pieces);
            break;

        case MSG_HAVE:
            if (msg->length >= 4) {
                uint32_t idx = read_u32(msg->payload);

                if (idx < pm->num_pieces && !peer_has_piece(pc, idx)) {
                    peer_mark_have(pc, idx);

                    if (peer_has_piece(pc, idx)) {
                        piece_manager_add_have(pm, idx);
                        *registered = 1;
                    }
                }
                log_msg(LOG_DEBUG, pc->ip, pc->port, "have piece %u", idx);
            }
            break;

        case MSG_CHOKE:
            pc->peer_choking = 1;
            log_msg(LOG_DEBUG, pc->ip, pc->port, "choked");
            break;

        case MSG_UNCHOKE:
            pc->peer_choking = 0;
            log_msg(LOG_INFO, pc->ip, pc->port, "unchoked — ready to download");
            break;

        default:
            /* keep-alive, and requests from peers we don't upload to */
            break;
    }
}

/**
 * @brief Drains messages until we're unchoked or the connection dies.
 * @return 1 if unchoked and ready, 0 on any failure/EOF.
 */
static int wait_until_unchoked(PeerConnection* pc, PieceManager* pm, int* registered) {
    while (1) {
        PeerMessage msg;

        if (!peer_recv_message(pc, &msg)) {
            log_msg(LOG_WARN, pc->ip, pc->port, "connection lost while waiting to be unchoked");
            return 0;
        }

        handle_state_message(pc, pm, &msg, registered);
        peer_free_message(&msg);

        if (!pc->am_interested) {
            peer_send_interested(pc);
            log_msg(LOG_DEBUG, pc->ip, pc->port, "sent interested");
        }

        if (!pc->peer_choking)
            return 1;
    }
}

/* Processes whatever arrived while this thread was waiting for work, so a
   queued CHOKE/UNCHOKE pair isn't mistaken for a choke of the next request. */
static int drain_messages(PeerConnection* pc, PieceManager* pm, int* registered) {
    while (peer_has_data(pc)) {
        PeerMessage msg;

        if (!peer_recv_message(pc, &msg))
            return 0;

        handle_state_message(pc, pm, &msg, registered);
        peer_free_message(&msg);
    }

    return 1;
}

/**
 * @brief Requests one claimed block and waits for it.
 * @return 1 if stored (the session may continue), 0 if the session must end.
 *         The caller releases any block still claimed.
 */
static int download_block(PeerConnection* pc, PieceManager* pm, uint16_t session,
    const BlockRequest* req, int* registered, uint32_t* pieces_completed) {

    log_msg(LOG_DEBUG, pc->ip, pc->port, "requesting piece %u block @%u (%u bytes)",
        req->piece, req->begin, req->length);

    if (!peer_send_request(pc, req->piece, req->begin, req->length)) {
        log_msg(LOG_WARN, pc->ip, pc->port, "failed to send request for piece %u @%u — connection lost",
            req->piece, req->begin);
        return 0;
    }

    time_t requested_at = time(NULL);

    while (difftime(time(NULL), requested_at) <= PEER_IO_TIMEOUT_SEC) {
        PeerMessage msg;

        if (!peer_recv_message(pc, &msg)) {
            log_msg(LOG_WARN, pc->ip, pc->port,
                "connection lost waiting for piece %u block @%u", req->piece, req->begin);
            return 0;
        }

        if (msg.id == MSG_PIECE && msg.length >= 8 &&
            read_u32(msg.payload) == req->piece && read_u32(msg.payload + 4) == req->begin) {

            StoreResult rc = piece_manager_store_block(pm, session, req->piece, req->begin,
                msg.payload + 8, msg.length - 8);

            peer_free_message(&msg);

            switch (rc) {
                case STORE_COMPLETE:
                    (*pieces_completed)++;
                    log_msg(LOG_INFO, pc->ip, pc->port,
                        "piece %u COMPLETE and verified (SHA1 OK)", req->piece);
                    return 1;
                case STORE_OK:
                    return 1;
                case STORE_BAD_SHARED:
                    log_msg(LOG_WARN, pc->ip, pc->port,
                        "piece %u FAILED SHA1 (several contributors) — retrying from one peer", req->piece);
                    return 1;
                case STORE_BAD_SOLE:
                    log_msg(LOG_WARN, pc->ip, pc->port,
                        "piece %u FAILED SHA1, all from this peer — dropping it", req->piece);
                    return 0;
                default:
                    log_msg(LOG_ERROR, pc->ip, pc->port,
                        "piece %u block @%u rejected (bad length)", req->piece, req->begin);
                    return 0;
            }
        }

        handle_state_message(pc, pm, &msg, registered);
        peer_free_message(&msg);

        if (pc->peer_choking) {
            log_msg(LOG_WARN, pc->ip, pc->port, "choked mid-piece %u — ending session", req->piece);
            return 0;
        }
    }

    log_msg(LOG_WARN, pc->ip, pc->port, "timed out waiting for piece %u block @%u",
        req->piece, req->begin);
    return 0;
}

void peer_download_session(Torrent* torrent, PieceManager* pm,
    uint32_t peer_ip, uint16_t peer_port, const unsigned char my_peer_id[20],
    uint16_t session_id) {

    PeerConnection pc;
    uint32_t pieces_completed = 0;

    log_msg(LOG_INFO, peer_ip, peer_port, "session starting");

    if (!peer_connect(&pc, peer_ip, peer_port)) {
        log_msg(LOG_WARN, peer_ip, peer_port, "session ended: could not connect");
        return;
    }

    if (!peer_send_handshake(&pc, torrent->info_hash, my_peer_id) ||
        !peer_recv_handshake(&pc, torrent->info_hash)) {
        log_msg(LOG_WARN, peer_ip, peer_port, "session ended: handshake failed");
        peer_close(&pc);
        return;
    }

    if (!peer_ensure_bitfield(&pc, pm->num_pieces)) {
        log_msg(LOG_ERROR, peer_ip, peer_port, "session ended: out of memory allocating bitfield");
        peer_close(&pc);
        return;
    }

    int registered = 0;

    if (!wait_until_unchoked(&pc, pm, &registered))
        goto cleanup;

    while (1) {
        BlockRequest req;
        ClaimResult claim = piece_manager_claim_block(pm, session_id,
            pc.bitfield, pc.bitfield_len, &req);

        if (claim == CLAIM_NONE) {
            log_msg(LOG_INFO, pc.ip, pc.port, "no more needed pieces from this peer — ending session");
            break;
        }

        if (claim == CLAIM_WAIT) {
            /* Others hold every block we could fetch; one may be released. */
            piece_manager_wait(pm, req.generation, 1000);

            if (!drain_messages(&pc, pm, &registered))
                break;
            if (pc.peer_choking && !wait_until_unchoked(&pc, pm, &registered))
                break;
            continue;
        }

        if (!download_block(&pc, pm, session_id, &req, &registered, &pieces_completed))
            break;
    }

cleanup:
    piece_manager_release_peer(pm, session_id);

    if (registered)
        piece_manager_remove_peer_bitfield(pm, pc.bitfield, pc.bitfield_len);

    log_msg(LOG_INFO, peer_ip, peer_port, "session ended: completed %u piece(s), %u/%u total complete",
        pieces_completed, pm->num_pieces - piece_manager_pieces_remaining(pm), pm->num_pieces);

    peer_close(&pc);
}

#ifdef _WIN32

typedef struct {
    Torrent* torrent;
    PieceManager* pm;
    uint32_t peer_ip;
    uint16_t peer_port;
    unsigned char my_peer_id[20];
    uint16_t session_id;
} PeerThreadArgs;

static DWORD WINAPI peer_thread_entry(LPVOID arg) {
    PeerThreadArgs* args = (PeerThreadArgs*)arg;

    peer_download_session(args->torrent, args->pm, args->peer_ip, args->peer_port, args->my_peer_id,
        args->session_id);

    free(args);
    return 0;
}

int start_download(Torrent* torrent, PieceManager* pm, const Peer* peers,
    uint64_t num_peers, const unsigned char my_peer_id[20]) {

    if (!torrent || !pm || !peers || num_peers == 0)
        return piece_manager_all_complete(pm);

    uint64_t count = num_peers;
    if (count > MAX_CONCURRENT_PEERS)
        count = MAX_CONCURRENT_PEERS;

    log_msg(LOG_INFO, 0, 0, "starting download: %u pieces total, spawning up to %llu peer thread(s) (of %llu peers from tracker)",
        pm->num_pieces, (unsigned long long)count, (unsigned long long)num_peers);

    HANDLE* threads = calloc((size_t)count, sizeof(HANDLE));

    if (!threads)
        return 0;

    uint64_t spawned = 0;

    for (uint64_t i = 0; i < count; i++) {
        PeerThreadArgs* args = malloc(sizeof(PeerThreadArgs));

        if (!args)
            continue;

        args->torrent = torrent;
        args->pm = pm;
        args->peer_ip = peers[i].ip;
        args->peer_port = ntohs(peers[i].port); /* compact format is network-order */
        memcpy(args->my_peer_id, my_peer_id, 20);
        args->session_id = (uint16_t)(i + 1);

        HANDLE h = CreateThread(NULL, 0, peer_thread_entry, args, 0, NULL);

        if (h == NULL) {
            log_msg(LOG_ERROR, args->peer_ip, args->peer_port, "CreateThread failed, skipping this peer");
            free(args);
            continue;
        }

        threads[spawned++] = h;
    }

    log_msg(LOG_INFO, 0, 0, "%llu peer thread(s) spawned, waiting for completion...", (unsigned long long)spawned);

    if (spawned > 0) {
        WaitForMultipleObjects((DWORD)spawned, threads, TRUE, INFINITE);

        for (uint64_t i = 0; i < spawned; i++)
            CloseHandle(threads[i]);
    }

    free(threads);

    log_msg(LOG_INFO, 0, 0, "download finished: %u/%u pieces complete",
        pm->num_pieces - piece_manager_pieces_remaining(pm), pm->num_pieces);

    return piece_manager_all_complete(pm);
}

#else /* non-Windows fallback, single-threaded, for portability/testing only */

int start_download(Torrent* torrent, PieceManager* pm, const Peer* peers,
    uint64_t num_peers, const unsigned char my_peer_id[20]) {

    if (!torrent || !pm || !peers || num_peers == 0)
        return piece_manager_all_complete(pm);

    uint64_t count = num_peers;
    if (count > MAX_CONCURRENT_PEERS)
        count = MAX_CONCURRENT_PEERS;

    for (uint64_t i = 0; i < count; i++) {
        peer_download_session(torrent, pm, peers[i].ip, ntohs(peers[i].port), my_peer_id,
            (uint16_t)(i + 1));

        if (piece_manager_all_complete(pm))
            break;
    }

    return piece_manager_all_complete(pm);
}

#endif