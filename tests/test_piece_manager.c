/**
 * @brief Unit tests for piece_manager.c: block claiming and ownership,
 *        storing, release on disconnect, SHA1 failure recovery, selection
 *        order and rarity. Compile with -DBLOCK_SIZE=4.
 *
 * These are deterministic, single-threaded tests that replay the call
 * orders concurrent sessions can produce.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "piece_manager.h"
#include "torrent.h"
#include "sha1.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, name) do { \
    if (cond) { printf("[PASS] %s\n", name); g_pass++; } \
    else      { printf("[FAIL] %s\n", name); g_fail++; } \
} while (0)

/* Two pieces: piece 0 is 8 bytes (2 blocks of BLOCK_SIZE=4), piece 1 is
   4 bytes (1 block). Total length 12. */
#define PIECE0_DATA "AAAABBBB"
#define PIECE1_DATA "CCCC"

static Torrent* make_test_torrent(void) {
    Torrent* t = calloc(1, sizeof(Torrent));

    t->piece_length = 8;
    t->length = 12;
    t->num_pieces = 2;
    t->pieces = malloc(sizeof(PieceHash) * 2);

    sha1_digest(PIECE0_DATA, 8, t->pieces[0].hash);
    sha1_digest(PIECE1_DATA, 4, t->pieces[1].hash);

    return t;
}

static void free_test_torrent(Torrent* t) {
    free(t->pieces);
    free(t);
}

static void test_create_and_destroy(void) {
    Torrent* t = make_test_torrent();
    PieceManager* pm = piece_manager_create(t);

    CHECK(pm != NULL, "piece_manager_create: succeeds for a valid torrent");
    CHECK(pm->num_pieces == 2, "piece_manager_create: num_pieces matches torrent");
    CHECK(pm->total_length == 12, "piece_manager_create: total_length matches torrent->length");
    CHECK(pm->pieces[0].blocks_total == 2, "piece_manager_create: piece 0 split into 2 blocks (8 / BLOCK_SIZE=4)");
    CHECK(pm->pieces[1].blocks_total == 1, "piece_manager_create: piece 1 (4 bytes) is a single block");
    CHECK(pm->pieces[0].state == PIECE_MISSING, "piece_manager_create: pieces start MISSING");
    CHECK(pm->pieces_complete == 0, "piece_manager_create: nothing complete yet");

    piece_manager_destroy(pm);
    free_test_torrent(t);

    /* destroying NULL must be safe */
    piece_manager_destroy(NULL);
    CHECK(1, "piece_manager_destroy: NULL is a safe no-op");
}

static void test_create_rejects_bad_input(void) {
    CHECK(piece_manager_create(NULL) == NULL, "piece_manager_create: NULL torrent returns NULL");

    Torrent t = {0};
    t.num_pieces = 0;
    CHECK(piece_manager_create(&t) == NULL, "piece_manager_create: zero-piece torrent returns NULL");
}

#define ALL 0xC0 /* bitfield: peer has both pieces (MSB-first) */

static StoreResult put(PieceManager* pm, uint16_t s, uint32_t p, uint32_t begin, const char* d) {
    return piece_manager_store_block(pm, s, p, begin, (const uint8_t*)d, 4);
}

static ClaimResult claim(PieceManager* pm, uint16_t s, uint8_t bf, BlockRequest* r) {
    return piece_manager_claim_block(pm, s, &bf, 1, r);
}

static void test_two_sessions_share_a_piece(void) {
    Torrent* t = make_test_torrent();
    PieceManager* pm = piece_manager_create(t);
    BlockRequest a, b, c, d;

    CHECK(claim(pm, 1, ALL, &a) == CLAIM_OK && a.piece == 0 && a.begin == 0, "claim: first block");
    CHECK(claim(pm, 2, ALL, &b) == CLAIM_OK && b.piece == 0 && b.begin == 4, "claim: second session joins the same piece");
    CHECK(claim(pm, 3, ALL, &c) == CLAIM_OK && c.piece == 1, "claim: next session starts the next piece");
    CHECK(claim(pm, 4, ALL, &d) == CLAIM_WAIT, "claim: WAIT when every needed block is taken");

    CHECK(put(pm, 2, 0, 0, "AAAA") == STORE_REJECTED, "store: another session's block is rejected");
    CHECK(put(pm, 2, 0, 4, "BBBB") == STORE_OK, "store: out-of-order block accepted");
    CHECK(put(pm, 2, 0, 4, "XXXX") == STORE_REJECTED, "store: duplicate rejected");
    CHECK(put(pm, 1, 0, 0, "AAAA") == STORE_COMPLETE, "store: last block completes the piece");
    CHECK(memcmp(pm->file_buffer, PIECE0_DATA, 8) == 0, "store: bytes at the right offsets");
    CHECK(pm->pieces_complete == 1, "store: piece counted once");
    CHECK(claim(pm, 4, 0x80, &d) == CLAIM_NONE, "claim: NONE when the peer has nothing left we need");

    piece_manager_destroy(pm);
    free_test_torrent(t);
}

static void test_release_peer(void) {
    Torrent* t = make_test_torrent();
    PieceManager* pm = piece_manager_create(t);
    BlockRequest a, b, c;

    claim(pm, 1, ALL, &a);
    claim(pm, 2, ALL, &b);
    uint64_t before = pm->generation;
    piece_manager_release_peer(pm, 2);
    CHECK(pm->generation != before, "release: waiting threads are signalled");
    CHECK(pm->pieces[0].state == PIECE_ACTIVE, "release: piece stays active while another session holds a block");
    CHECK(claim(pm, 3, ALL, &c) == CLAIM_OK && c.piece == 0 && c.begin == 4, "release: abandoned block is reassigned");
    CHECK(put(pm, 2, 0, 4, "BBBB") == STORE_REJECTED, "release: the old owner can no longer store");

    piece_manager_release_peer(pm, 1);
    piece_manager_release_peer(pm, 3);
    CHECK(pm->pieces[0].state == PIECE_MISSING && pm->pieces[0].blocks_free == 2, "release: empty piece returns to MISSING");

    piece_manager_destroy(pm);
    free_test_torrent(t);
}

static void test_bad_hash_recovery(void) {
    Torrent* t = make_test_torrent();
    PieceManager* pm = piece_manager_create(t);
    BlockRequest a, b;

    claim(pm, 1, 0x80, &a);
    claim(pm, 2, 0x80, &b);
    put(pm, 1, 0, 0, "ZZZZ");
    CHECK(put(pm, 2, 0, 4, "BBBB") == STORE_BAD_SHARED, "bad hash: shared failure does not blame one session");
    CHECK(pm->pieces[0].state == PIECE_MISSING && pm->pieces[0].exclusive, "bad hash: piece reset, now exclusive");
    piece_manager_release_peer(pm, 1); /* must not disturb the next claimant */

    CHECK(claim(pm, 2, 0x80, &a) == CLAIM_OK, "exclusive: one session claims");
    CHECK(claim(pm, 3, 0x80, &b) == CLAIM_WAIT, "exclusive: others cannot join");
    put(pm, 2, 0, 0, "AAAA");
    piece_manager_release_peer(pm, 2);
    CHECK(pm->pieces[0].blocks_have == 0, "exclusive: partial data is discarded on release");

    claim(pm, 3, 0x80, &a);
    put(pm, 3, 0, 0, "ZZZZ");
    claim(pm, 3, 0x80, &a);
    CHECK(put(pm, 3, 0, 4, "ZZZZ") == STORE_BAD_SOLE, "bad hash: sole supplier is identified");
    claim(pm, 4, 0x80, &a);
    put(pm, 4, 0, 0, "AAAA");
    claim(pm, 4, 0x80, &a);
    CHECK(put(pm, 4, 0, 4, "BBBB") == STORE_COMPLETE, "bad hash: a good retry completes");
    CHECK(pm->pieces_complete == 1, "bad hash: counted exactly once");

    piece_manager_destroy(pm);
    free_test_torrent(t);
}

static void test_bad_arguments(void) {
    Torrent* t = make_test_torrent();
    PieceManager* pm = piece_manager_create(t);
    BlockRequest a;

    claim(pm, 1, ALL, &a);
    CHECK(put(pm, 1, 99, 0, "AAAA") == STORE_REJECTED, "store: bad piece index");
    CHECK(put(pm, 1, 0, 100, "AAAA") == STORE_REJECTED, "store: begin past the piece");
    CHECK(put(pm, 1, 0, 2, "AAAA") == STORE_REJECTED, "store: misaligned begin");
    CHECK(piece_manager_store_block(pm, 1, 0, 0, (const uint8_t*)"AAAAAAAA", 8) == STORE_REJECTED, "store: oversize block");
    CHECK(piece_manager_store_block(pm, 1, 0, 0, (const uint8_t*)"AA", 2) == STORE_REJECTED, "store: short block");
    CHECK(put(pm, 1, 0, 0, "AAAA") == STORE_OK, "store: the claim survives rejected attempts");

    piece_manager_destroy(pm);
    free_test_torrent(t);
}

static void test_rarity(void) {
    Torrent* t = make_test_torrent();
    PieceManager* pm = piece_manager_create(t);
    BlockRequest a;
    uint8_t one = 0x80, both = ALL;

    piece_manager_add_peer_bitfield(pm, &one, 1);
    piece_manager_add_peer_bitfield(pm, &both, 1);
    CHECK(claim(pm, 1, ALL, &a) == CLAIM_OK && a.piece == 1, "claim: rarest untouched piece first");

    piece_manager_add_have(pm, 1);
    CHECK(pm->rarity[1] == 2, "rarity: HAVE is counted");
    piece_manager_remove_peer_bitfield(pm, &both, 1);
    piece_manager_remove_peer_bitfield(pm, &both, 1);
    piece_manager_remove_peer_bitfield(pm, &both, 1);
    CHECK(pm->rarity[0] == 0 && pm->rarity[1] == 0, "rarity: never underflows");

    piece_manager_destroy(pm);
    free_test_torrent(t);
}

int main(void) {
    test_create_and_destroy();
    test_create_rejects_bad_input();
    test_two_sessions_share_a_piece();
    test_release_peer();
    test_bad_hash_recovery();
    test_bad_arguments();
    test_rarity();

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
