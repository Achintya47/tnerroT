/**
 * @brief : Shared download state, handed to every peer thread.
 *
 * Design: ownership is per block (see piece_manager.h). pm->lock guards all
 * claim and state transitions. Two slow operations run without it:
 *   - copying a block: its WRITING state means only one thread touches
 *     that byte range;
 *   - hashing a piece: in VERIFYING no block can be claimed or written.
 */

#include <time.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "piece_manager.h"
#include "sha1.h"

PieceManager* piece_manager_create(Torrent* torrent) {
    if (!torrent || torrent->num_pieces == 0)
        return NULL;

    PieceManager* pm = calloc(1, sizeof(PieceManager));

    if (!pm)
        return NULL;

    pm->torrent = torrent;
    pm->num_pieces = (uint32_t)torrent->num_pieces;
    pm->total_length = torrent->length;

    /* Initialise the lock first so destroy() can always safely tear it
       down, regardless of which allocation below might fail. */
    PM_LOCK_INIT(&pm->lock);
    PM_COND_INIT(&pm->work_available);

    pm->pieces = calloc(pm->num_pieces, sizeof(PieceInfo));
    pm->rarity = calloc(pm->num_pieces, sizeof(uint32_t));
    pm->file_buffer = malloc((size_t)pm->total_length);

    if (!pm->pieces || !pm->rarity || !pm->file_buffer) {
        piece_manager_destroy(pm);
        return NULL;
    }

    for (uint32_t i = 0; i < pm->num_pieces; i++) {
        uint64_t offset = (uint64_t)i * torrent->piece_length;
        uint64_t piece_len = torrent->piece_length;

        /* last piece is usually shorter than piece_length */
        if (offset + piece_len > torrent->length)
            piece_len = torrent->length - offset;

        pm->pieces[i].length = (uint32_t)piece_len;
        pm->pieces[i].blocks_total = (uint32_t)((piece_len + BLOCK_SIZE - 1) / BLOCK_SIZE);
        pm->pieces[i].blocks_free = pm->pieces[i].blocks_total;
        pm->pieces[i].blocks = calloc(pm->pieces[i].blocks_total, sizeof(BlockInfo));
        pm->pieces[i].state = PIECE_MISSING;

        if (!pm->pieces[i].blocks) {
            piece_manager_destroy(pm);
            return NULL;
        }
    }

    return pm;
}

void piece_manager_destroy(PieceManager* pm) {
    if (!pm)
        return;

    if (pm->pieces) {
        for (uint32_t i = 0; i < pm->num_pieces; i++)
            free(pm->pieces[i].blocks);
        free(pm->pieces);
    }

    free(pm->rarity);
    free(pm->file_buffer);

    PM_COND_DESTROY(&pm->work_available);
    PM_LOCK_DESTROY(&pm->lock);

    free(pm);
}

void piece_manager_add_peer_bitfield(PieceManager* pm, const uint8_t* bitfield, uint32_t bitfield_len) {
    if (!pm || !bitfield)
        return;

    PM_LOCK(&pm->lock);

    for (uint32_t i = 0; i < pm->num_pieces; i++) {
        uint32_t byte_i = i / 8;

        if (byte_i >= bitfield_len)
            continue;

        if ((bitfield[byte_i] >> (7 - (i % 8))) & 1)
            pm->rarity[i]++;
    }

    PM_UNLOCK(&pm->lock);
}

void piece_manager_remove_peer_bitfield(PieceManager* pm, const uint8_t* bitfield, uint32_t bitfield_len) {
    if (!pm || !bitfield)
        return;

    PM_LOCK(&pm->lock);

    for (uint32_t i = 0; i < pm->num_pieces; i++) {
        uint32_t byte_i = i / 8;

        if (byte_i >= bitfield_len)
            continue;

        if (((bitfield[byte_i] >> (7 - (i % 8))) & 1) && pm->rarity[i] > 0)
            pm->rarity[i]--;
    }

    PM_UNLOCK(&pm->lock);
}

void piece_manager_add_have(PieceManager* pm, uint32_t piece_index) {
    if (!pm || piece_index >= pm->num_pieces)
        return;

    PM_LOCK(&pm->lock);
    pm->rarity[piece_index]++;
    PM_UNLOCK(&pm->lock);
}

/* Wakes every waiting thread. Caller holds the lock. */
static void signal_work(PieceManager* pm) {
    pm->generation++;
    PM_COND_WAKE(&pm->work_available);
}

/* Discards everything known about a piece's blocks. Caller holds the lock. */
static void reset_piece(PieceInfo* pi) {
    memset(pi->blocks, 0, pi->blocks_total * sizeof(BlockInfo));
    pi->blocks_free = pi->blocks_total;
    pi->blocks_have = 0;
    pi->exclusive_owner = 0;
    pi->state = PIECE_MISSING;
}

/* The exact size of the block starting at 'begin' (the last may be short). */
static uint32_t block_length(const PieceInfo* pi, uint32_t begin) {
    uint32_t left = pi->length - begin;
    return left < BLOCK_SIZE ? left : BLOCK_SIZE;
}

ClaimResult piece_manager_claim_block(PieceManager* pm, uint16_t session,
    const uint8_t* peer_bitfield, uint32_t bitfield_len, BlockRequest* out) {

    if (!pm || !peer_bitfield || !out || session == 0)
        return CLAIM_NONE;

    int active = -1, fresh = -1, needed = 0;

    PM_LOCK(&pm->lock);

    for (uint32_t i = 0; i < pm->num_pieces; i++) {
        PieceInfo* pi = &pm->pieces[i];
        uint32_t byte_i = i / 8;

        if (pi->state == PIECE_COMPLETE || byte_i >= bitfield_len ||
            !((peer_bitfield[byte_i] >> (7 - (i % 8))) & 1))
            continue;

        needed = 1;

        if (pi->state == PIECE_MISSING) {
            if (fresh < 0 || pm->rarity[i] < pm->rarity[fresh])
                fresh = (int)i;
        }
        else if (pi->state == PIECE_ACTIVE && pi->blocks_free > 0 &&
            (!pi->exclusive || pi->exclusive_owner == 0 || pi->exclusive_owner == session)) {
            if (active < 0 || pm->rarity[i] < pm->rarity[active])
                active = (int)i;
        }
    }

    int best = active >= 0 ? active : fresh;
    ClaimResult result = needed ? CLAIM_WAIT : CLAIM_NONE;

    out->generation = pm->generation;

    if (best >= 0) {
        PieceInfo* pi = &pm->pieces[best];

        for (uint32_t b = 0; b < pi->blocks_total; b++) {
            if (pi->blocks[b].state != BLOCK_FREE)
                continue;

            pi->blocks[b].state = BLOCK_REQUESTED;
            pi->blocks[b].owner = session;
            pi->blocks_free--;
            pi->state = PIECE_ACTIVE;

            if (pi->exclusive)
                pi->exclusive_owner = session;

            out->piece = (uint32_t)best;
            out->begin = b * BLOCK_SIZE;
            out->length = block_length(pi, out->begin);
            result = CLAIM_OK;
            break;
        }
    }

    PM_UNLOCK(&pm->lock);

    return result;
}

StoreResult piece_manager_store_block(PieceManager* pm, uint16_t session,
    uint32_t piece_index, uint32_t begin, const uint8_t* data, uint32_t length) {

    if (!pm || !data || session == 0 || piece_index >= pm->num_pieces)
        return STORE_REJECTED;

    PieceInfo* pi = &pm->pieces[piece_index];

    /* A short or long block would leave a gap or overwrite a neighbour
       that another thread may be writing. */
    if (begin >= pi->length || begin % BLOCK_SIZE != 0 || length != block_length(pi, begin))
        return STORE_REJECTED;

    uint64_t piece_offset = (uint64_t)piece_index * pm->torrent->piece_length;
    uint64_t abs_offset = piece_offset + begin;

    if (abs_offset + length > pm->total_length)
        return STORE_REJECTED;

    BlockInfo* block = &pi->blocks[begin / BLOCK_SIZE];

    PM_LOCK(&pm->lock);
    if (block->state != BLOCK_REQUESTED || block->owner != session) {
        PM_UNLOCK(&pm->lock);
        return STORE_REJECTED;
    }
    block->state = BLOCK_WRITING;
    PM_UNLOCK(&pm->lock);

    memcpy(pm->file_buffer + abs_offset, data, length);

    PM_LOCK(&pm->lock);
    block->state = BLOCK_RECEIVED;
    pi->blocks_have++;

    if (pi->blocks_have < pi->blocks_total) {
        PM_UNLOCK(&pm->lock);
        return STORE_OK;
    }

    pi->state = PIECE_VERIFYING; /* only the thread storing the last block gets here */
    PM_UNLOCK(&pm->lock);

    unsigned char digest[20];
    sha1_digest(pm->file_buffer + piece_offset, pi->length, digest);
    int ok = memcmp(digest, pm->torrent->pieces[piece_index].hash, 20) == 0;

    StoreResult result = STORE_COMPLETE;

    PM_LOCK(&pm->lock);
    if (ok) {
        pi->state = PIECE_COMPLETE;
        pm->pieces_complete++;
    }
    else {
        result = STORE_BAD_SOLE;

        for (uint32_t b = 0; b < pi->blocks_total; b++)
            if (pi->blocks[b].owner != session)
                result = STORE_BAD_SHARED;

        reset_piece(pi);
        pi->exclusive = 1;
    }
    signal_work(pm);
    PM_UNLOCK(&pm->lock);

    return result;
}

void piece_manager_release_peer(PieceManager* pm, uint16_t session) {
    if (!pm || session == 0)
        return;

    PM_LOCK(&pm->lock);

    for (uint32_t i = 0; i < pm->num_pieces; i++) {
        PieceInfo* pi = &pm->pieces[i];

        if (pi->state != PIECE_ACTIVE)
            continue;

        /* An exclusive piece must come from one source: start it over. */
        if (pi->exclusive_owner == session) {
            reset_piece(pi);
            continue;
        }

        for (uint32_t b = 0; b < pi->blocks_total; b++) {
            if (pi->blocks[b].state == BLOCK_REQUESTED && pi->blocks[b].owner == session) {
                pi->blocks[b].state = BLOCK_FREE;
                pi->blocks[b].owner = 0;
                pi->blocks_free++;
            }
        }

        if (pi->blocks_free == pi->blocks_total)
            pi->state = PIECE_MISSING;
    }

    signal_work(pm);
    PM_UNLOCK(&pm->lock);
}

void piece_manager_wait(PieceManager* pm, uint64_t seen, uint32_t timeout_ms) {
    if (!pm)
        return;

#ifndef _WIN32
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
#endif

    PM_LOCK(&pm->lock);
    while (pm->generation == seen) {
#ifdef _WIN32
        if (!SleepConditionVariableCS(&pm->work_available, &pm->lock, timeout_ms))
            break;
#else
        if (pthread_cond_timedwait(&pm->work_available, &pm->lock, &until) != 0)
            break;
#endif
    }
    PM_UNLOCK(&pm->lock);
}

int piece_manager_is_piece_complete(PieceManager* pm, uint32_t piece_index) {
    if (!pm || piece_index >= pm->num_pieces)
        return 0;

    int result;

    PM_LOCK(&pm->lock);
    result = (pm->pieces[piece_index].state == PIECE_COMPLETE);
    PM_UNLOCK(&pm->lock);

    return result;
}

int piece_manager_all_complete(PieceManager* pm) {
    if (!pm)
        return 0;

    int result;

    PM_LOCK(&pm->lock);
    result = (pm->pieces_complete == pm->num_pieces);
    PM_UNLOCK(&pm->lock);

    return result;
}

uint32_t piece_manager_pieces_remaining(PieceManager* pm) {
    if (!pm)
        return 0;

    uint32_t result;

    PM_LOCK(&pm->lock);
    result = pm->num_pieces - pm->pieces_complete;
    PM_UNLOCK(&pm->lock);

    return result;
}
