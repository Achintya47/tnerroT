#ifndef PIECE_MANAGER_H
#define PIECE_MANAGER_H

#include <stdint.h>
#include "torrent.h"

/* Same value as peer.h's BLOCK_SIZE; both are guarded so tests can override. */
#ifndef BLOCK_SIZE
#define BLOCK_SIZE (16 * 1024)
#endif

/* --- Mutex + condition variable shim (Windows is the target; POSIX kept
   so this module can be built/tested elsewhere). --- */
#ifdef _WIN32
#include <windows.h>
typedef CRITICAL_SECTION pm_lock_t;
typedef CONDITION_VARIABLE pm_cond_t;
#define PM_LOCK_INIT(l)    InitializeCriticalSection(l)
#define PM_LOCK_DESTROY(l) DeleteCriticalSection(l)
#define PM_LOCK(l)         EnterCriticalSection(l)
#define PM_UNLOCK(l)       LeaveCriticalSection(l)
#define PM_COND_INIT(c)    InitializeConditionVariable(c)
#define PM_COND_DESTROY(c) ((void)(c))
#define PM_COND_WAKE(c)    WakeAllConditionVariable(c)
#else
#include <pthread.h>
typedef pthread_mutex_t pm_lock_t;
typedef pthread_cond_t pm_cond_t;
#define PM_LOCK_INIT(l)    pthread_mutex_init(l, NULL)
#define PM_LOCK_DESTROY(l) pthread_mutex_destroy(l)
#define PM_LOCK(l)         pthread_mutex_lock(l)
#define PM_UNLOCK(l)       pthread_mutex_unlock(l)
#define PM_COND_INIT(c)    pthread_cond_init(c, NULL)
#define PM_COND_DESTROY(c) pthread_cond_destroy(c)
#define PM_COND_WAKE(c)    pthread_cond_broadcast(c)
#endif

/*
 * Ownership is per BLOCK. A "session" is a non-zero id, unique per peer
 * thread and never reused within a run.
 *
 *   FREE --claim--> REQUESTED --store (owner only)--> WRITING --> RECEIVED
 *   REQUESTED --release_peer--> FREE
 *   RECEIVED  --piece hash failed--> FREE
 */
typedef enum {
    BLOCK_FREE = 0,
    BLOCK_REQUESTED,   /* one session has asked its peer for it */
    BLOCK_WRITING,     /* owner is copying it into file_buffer */
    BLOCK_RECEIVED
} BlockState;

typedef struct {
    uint8_t  state;
    uint16_t owner;    /* claiming / supplying session; 0 = none */
} BlockInfo;

typedef enum {
    PIECE_MISSING = 0,  /* no block claimed or received */
    PIECE_ACTIVE,       /* at least one block claimed or received */
    PIECE_VERIFYING,    /* all blocks in; one thread is hashing it */
    PIECE_COMPLETE
} PieceState;

typedef struct {
    PieceState state;
    uint32_t   length;
    uint32_t   blocks_total;
    uint32_t   blocks_free;
    uint32_t   blocks_have;
    /* Set after a failed hash: one session must supply the whole piece, so
       a bad peer can be identified. */
    int        exclusive;
    uint16_t   exclusive_owner;
    BlockInfo* blocks;
} PieceInfo;

typedef struct {
    Torrent*  torrent;

    PieceInfo* pieces;
    uint32_t   num_pieces;
    uint32_t   pieces_complete;

    uint32_t*  rarity;   /* connected peers known to have each piece */

    uint8_t*   file_buffer;
    uint64_t   total_length;

    pm_lock_t lock;      /* guards every field above that changes after create */
    pm_cond_t work_available;
    uint64_t  generation; /* bumped whenever waiting threads should look again */
} PieceManager;

typedef enum {
    CLAIM_OK,    /* a block was claimed: request it */
    CLAIM_WAIT,  /* this peer has pieces we still need, all claimed for now */
    CLAIM_NONE   /* this peer has nothing left that we need */
} ClaimResult;

typedef struct {
    uint32_t piece;
    uint32_t begin;
    uint32_t length;
    uint64_t generation; /* for piece_manager_wait() after CLAIM_WAIT */
} BlockRequest;

typedef enum {
    STORE_BAD_SHARED = -2, /* piece failed SHA1; several sessions contributed */
    STORE_BAD_SOLE   = -1, /* piece failed SHA1; this session supplied all of it */
    STORE_REJECTED   = 0,  /* not claimed by this session, or wrong offset/length */
    STORE_OK         = 1,
    STORE_COMPLETE   = 2
} StoreResult;

PieceManager* piece_manager_create(Torrent* torrent);
/* Call only after every thread using the manager has been joined. */
void piece_manager_destroy(PieceManager* pm);

/* Rarity bookkeeping: add on BITFIELD, add_have on a new HAVE, and remove
   the peer's final bitfield on disconnect. */
void piece_manager_add_peer_bitfield(PieceManager* pm, const uint8_t* bitfield, uint32_t bitfield_len);
void piece_manager_remove_peer_bitfield(PieceManager* pm, const uint8_t* bitfield, uint32_t bitfield_len);
void piece_manager_add_have(PieceManager* pm, uint32_t piece_index);

/**
 * @brief Atomically claims one free block that this peer can supply.
 *        Partly downloaded pieces are preferred (rarest first), then the
 *        rarest untouched piece.
 */
ClaimResult piece_manager_claim_block(PieceManager* pm, uint16_t session,
    const uint8_t* peer_bitfield, uint32_t bitfield_len, BlockRequest* out);

/**
 * @brief Stores a block this session claimed. The copy and the SHA1 check
 *        run outside the lock; the block and piece states keep them exclusive.
 */
StoreResult piece_manager_store_block(PieceManager* pm, uint16_t session,
    uint32_t piece_index, uint32_t begin, const uint8_t* data, uint32_t length);

/* Frees the session's unreceived blocks. Call when a session ends. */
void piece_manager_release_peer(PieceManager* pm, uint16_t session);

/* Blocks until the generation moves past 'seen' or timeout_ms elapses. */
void piece_manager_wait(PieceManager* pm, uint64_t seen, uint32_t timeout_ms);

int piece_manager_is_piece_complete(PieceManager* pm, uint32_t piece_index);
int piece_manager_all_complete(PieceManager* pm);
uint32_t piece_manager_pieces_remaining(PieceManager* pm);

#endif
