/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 531/631.deepsjeng (AI: alpha-beta chess tree search).
 * 64-bit bitboard chess engine performing iterative-deepening negamax
 * alpha-beta search with Zobrist transposition table and MVV-LVA capture
 * ordering (bitboards, ctz/popcnt, recursion, branch misprediction; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

enum { PAWN = 0, KNIGHT, BISHOP, ROOK, QUEEN, KING, NPIECES };

static const int PIECE_VAL[NPIECES] = { 100, 320, 330, 500, 900, 20000 };

static uint64_t KNIGHT_ATK[64];
static uint64_t KING_ATK[64];
static uint64_t ZOBRIST[2][NPIECES][64];
static uint64_t ZOBRIST_SIDE;
static int tables_ready = 0;

static inline uint32_t ctz64(uint64_t x) {
    static const uint8_t db[64] = {
         0,  1, 48,  2, 57, 49, 28,  3, 61, 58, 50, 42, 38, 29, 17,  4,
        62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12,  5,
        63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
        46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19,  9, 13,  8,  7,  6
    };
    uint64_t lsb = x & (UINT64_C(0) - x);
    return db[(lsb * UINT64_C(0x03f79d71b4cb0a89)) >> 58];
}

static inline uint32_t popcnt64(uint64_t x) {
    x = x - ((x >> 1) & UINT64_C(0x5555555555555555));
    x = (x & UINT64_C(0x3333333333333333)) + ((x >> 2) & UINT64_C(0x3333333333333333));
    x = (x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
    return (uint32_t)((x * UINT64_C(0x0101010101010101)) >> 56);
}

static void init_chess_tables(void) {
    const int kdr[8] = { -2, -2, -1, -1,  1,  1,  2,  2 };
    const int kdf[8] = { -1,  1, -2,  2, -2,  2, -1,  1 };
    for (int sq = 0; sq < 64; ++sq) {
        int r = sq >> 3, f = sq & 7;
        uint64_t kn = 0, kg = 0;
        for (int i = 0; i < 8; ++i) {
            int nr = r + kdr[i], nf = f + kdf[i];
            if (nr >= 0 && nr < 8 && nf >= 0 && nf < 8)
                kn |= UINT64_C(1) << (nr * 8 + nf);
        }
        for (int dr = -1; dr <= 1; ++dr) {
            for (int df = -1; df <= 1; ++df) {
                if (dr == 0 && df == 0) continue;
                int nr = r + dr, nf = f + df;
                if (nr >= 0 && nr < 8 && nf >= 0 && nf < 8)
                    kg |= UINT64_C(1) << (nr * 8 + nf);
            }
        }
        KNIGHT_ATK[sq] = kn;
        KING_ATK[sq] = kg;
    }
    uint64_t s = UINT64_C(0x9E3779B97F4A7C15);
    for (int c = 0; c < 2; ++c) {
        for (int p = 0; p < NPIECES; ++p) {
            for (int sq = 0; sq < 64; ++sq) {
                s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
                ZOBRIST[c][p][sq] = s * UINT64_C(2685821657736338717);
            }
        }
    }
    s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
    ZOBRIST_SIDE = s * UINT64_C(2685821657736338717);
    tables_ready = 1;
}

typedef struct {
    uint64_t bb[2][NPIECES];
    uint64_t occ[2];
    uint64_t hash;
    int side;
} Position;

typedef struct {
    uint8_t from, to, piece, cap;
    int16_t score;
} Move;

#define TT_SIZE (1u << 15)
#define TT_MASK (TT_SIZE - 1u)

typedef struct {
    uint64_t key;
    int16_t val;
    int8_t depth;
    uint8_t flag; /* 0=empty, 1=exact, 2=lower, 3=upper */
} TtEntry;

static TtEntry *g_tt = NULL;
static uint64_t g_nodes = 0;

static uint64_t ray_attacks(int sq, uint64_t occ, int dr, int df) {
    uint64_t atk = 0;
    int r = (sq >> 3) + dr;
    int f = (sq & 7) + df;
    while (r >= 0 && r < 8 && f >= 0 && f < 8) {
        uint64_t bit = UINT64_C(1) << (r * 8 + f);
        atk |= bit;
        if (occ & bit) break;
        r += dr;
        f += df;
    }
    return atk;
}

static uint64_t bishop_attacks(int sq, uint64_t occ) {
    return ray_attacks(sq, occ,  1,  1) | ray_attacks(sq, occ,  1, -1) |
           ray_attacks(sq, occ, -1,  1) | ray_attacks(sq, occ, -1, -1);
}

static uint64_t rook_attacks(int sq, uint64_t occ) {
    return ray_attacks(sq, occ,  1,  0) | ray_attacks(sq, occ, -1,  0) |
           ray_attacks(sq, occ,  0,  1) | ray_attacks(sq, occ,  0, -1);
}

static int find_victim(const Position *pos, int enemy, int sq) {
    uint64_t bit = UINT64_C(1) << sq;
    if ((pos->occ[enemy] & bit) == 0u) return -1;
    for (int p = 0; p < NPIECES; ++p) {
        if (pos->bb[enemy][p] & bit) return p;
    }
    return -1;
}

static int gen_moves(const Position *pos, Move *moves) {
    int n = 0;
    int us = pos->side;
    int them = us ^ 1;
    uint64_t own = pos->occ[us];
    uint64_t ene = pos->occ[them];
    uint64_t all = own | ene;

    /* Pawns */
    uint64_t pawns = pos->bb[us][PAWN];
    while (pawns) {
        int sq = (int)ctz64(pawns);
        pawns &= pawns - 1u;
        int r = sq >> 3, f = sq & 7;
        int nr = us == 0 ? r + 1 : r - 1;
        if (nr >= 0 && nr < 8) {
            int fwd = nr * 8 + f;
            if ((all & (UINT64_C(1) << fwd)) == 0u) {
                moves[n].from = (uint8_t)sq; moves[n].to = (uint8_t)fwd;
                moves[n].piece = PAWN; moves[n].cap = 255;
                moves[n].score = (int16_t)((us == 0 ? nr : 7 - nr) * 8);
                n++;
            }
            if (f > 0) {
                int cap_sq = nr * 8 + (f - 1);
                int vic = find_victim(pos, them, cap_sq);
                if (vic >= 0) {
                    moves[n].from = (uint8_t)sq; moves[n].to = (uint8_t)cap_sq;
                    moves[n].piece = PAWN; moves[n].cap = (uint8_t)vic;
                    moves[n].score = (int16_t)(1000 + PIECE_VAL[vic] * 10 - PIECE_VAL[PAWN]);
                    n++;
                }
            }
            if (f < 7) {
                int cap_sq = nr * 8 + (f + 1);
                int vic = find_victim(pos, them, cap_sq);
                if (vic >= 0) {
                    moves[n].from = (uint8_t)sq; moves[n].to = (uint8_t)cap_sq;
                    moves[n].piece = PAWN; moves[n].cap = (uint8_t)vic;
                    moves[n].score = (int16_t)(1000 + PIECE_VAL[vic] * 10 - PIECE_VAL[PAWN]);
                    n++;
                }
            }
        }
    }

    /* Other pieces */
    for (int p = KNIGHT; p < NPIECES; ++p) {
        uint64_t b = pos->bb[us][p];
        while (b) {
            int sq = (int)ctz64(b);
            b &= b - 1u;
            uint64_t atk = 0;
            if (p == KNIGHT) atk = KNIGHT_ATK[sq];
            else if (p == BISHOP) atk = bishop_attacks(sq, all);
            else if (p == ROOK) atk = rook_attacks(sq, all);
            else if (p == QUEEN) atk = bishop_attacks(sq, all) | rook_attacks(sq, all);
            else atk = KING_ATK[sq];
            atk &= ~own;
            while (atk) {
                int to = (int)ctz64(atk);
                atk &= atk - 1u;
                int vic = find_victim(pos, them, to);
                moves[n].from = (uint8_t)sq;
                moves[n].to = (uint8_t)to;
                moves[n].piece = (uint8_t)p;
                moves[n].cap = (vic >= 0) ? (uint8_t)vic : 255u;
                if (vic >= 0) {
                    moves[n].score = (int16_t)(1000 + PIECE_VAL[vic] * 10 - PIECE_VAL[p]);
                } else {
                    int tr = to >> 3, tf = to & 7;
                    int center = (3 - (tr > 3 ? tr - 4 : 3 - tr)) +
                                 (3 - (tf > 3 ? tf - 4 : 3 - tf));
                    moves[n].score = (int16_t)(center * 10);
                }
                n++;
            }
        }
    }
    return n;
}

static int evaluate(const Position *pos) {
    static const uint64_t CENTER_MASK = UINT64_C(0x00003C3C3C3C0000);
    int score = 0;
    for (int p = 0; p < KING; ++p) {
        int w = (int)popcnt64(pos->bb[0][p]);
        int b = (int)popcnt64(pos->bb[1][p]);
        score += (w - b) * PIECE_VAL[p];
        int wc = (int)popcnt64(pos->bb[0][p] & CENTER_MASK);
        int bc = (int)popcnt64(pos->bb[1][p] & CENTER_MASK);
        score += (wc - bc) * 12;
    }
    return pos->side == 0 ? score : -score;
}

static void make_move(Position *pos, const Move *m) {
    int us = pos->side, them = us ^ 1;
    uint64_t fbit = UINT64_C(1) << m->from;
    uint64_t tbit = UINT64_C(1) << m->to;
    pos->bb[us][m->piece] ^= fbit | tbit;
    pos->occ[us] ^= fbit | tbit;
    pos->hash ^= ZOBRIST[us][m->piece][m->from] ^ ZOBRIST[us][m->piece][m->to];
    if (m->cap != 255u) {
        pos->bb[them][m->cap] ^= tbit;
        pos->occ[them] ^= tbit;
        pos->hash ^= ZOBRIST[them][m->cap][m->to];
    }
    pos->side = them;
    pos->hash ^= ZOBRIST_SIDE;
}

static void unmake_move(Position *pos, const Move *m) {
    int them = pos->side, us = them ^ 1;
    pos->side = us;
    pos->hash ^= ZOBRIST_SIDE;
    uint64_t fbit = UINT64_C(1) << m->from;
    uint64_t tbit = UINT64_C(1) << m->to;
    pos->bb[us][m->piece] ^= fbit | tbit;
    pos->occ[us] ^= fbit | tbit;
    pos->hash ^= ZOBRIST[us][m->piece][m->from] ^ ZOBRIST[us][m->piece][m->to];
    if (m->cap != 255u) {
        pos->bb[them][m->cap] ^= tbit;
        pos->occ[them] ^= tbit;
        pos->hash ^= ZOBRIST[them][m->cap][m->to];
    }
}

static int alphabeta(Position *pos, int depth, int alpha, int beta) {
    g_nodes++;
    if (pos->bb[pos->side][KING] == 0u) return -25000 - depth;
    if (pos->bb[pos->side ^ 1][KING] == 0u) return 25000 + depth;
    if (depth == 0) return evaluate(pos);

    int orig_alpha = alpha;
    TtEntry *tte = &g_tt[pos->hash & TT_MASK];
    if (tte->flag != 0 && tte->key == pos->hash && tte->depth >= depth) {
        if (tte->flag == 1) return tte->val;
        if (tte->flag == 2 && tte->val > alpha) alpha = tte->val;
        else if (tte->flag == 3 && tte->val < beta) beta = tte->val;
        if (alpha >= beta) return tte->val;
    }

    Move moves[128];
    int n = gen_moves(pos, moves);
    if (n == 0) return evaluate(pos);

    int best = -30000;
    for (int i = 0; i < n; ++i) {
        /* Incremental selection sort for move ordering (highest score first) */
        int best_j = i;
        for (int j = i + 1; j < n; ++j) {
            if (moves[j].score > moves[best_j].score) best_j = j;
        }
        if (best_j != i) {
            Move tmp = moves[i];
            moves[i] = moves[best_j];
            moves[best_j] = tmp;
        }

        make_move(pos, &moves[i]);
        int val = -alphabeta(pos, depth - 1, -beta, -alpha);
        unmake_move(pos, &moves[i]);

        if (val > best) best = val;
        if (val > alpha) alpha = val;
        if (alpha >= beta) break;
    }

    tte->key = pos->hash;
    tte->val = (int16_t)best;
    tte->depth = (int8_t)depth;
    if (best <= orig_alpha) tte->flag = 3;
    else if (best >= beta) tte->flag = 2;
    else tte->flag = 1;
    return best;
}

static void setup_middlegame(Position *pos, int variant) {
    memset(pos, 0, sizeof(*pos));
    /* Rich tactical middlegame position */
    pos->bb[0][PAWN]   = UINT64_C(0x000000180000E700);
    pos->bb[0][KNIGHT] = UINT64_C(0x0000000000240000);
    pos->bb[0][BISHOP] = UINT64_C(0x0000000004100000);
    pos->bb[0][ROOK]   = UINT64_C(0x0000000000000021);
    pos->bb[0][QUEEN]  = UINT64_C(0x0000000000000800);
    pos->bb[0][KING]   = UINT64_C(0x0000000000000040);

    pos->bb[1][PAWN]   = UINT64_C(0x00E7001800000000);
    pos->bb[1][KNIGHT] = UINT64_C(0x0000240000000000);
    pos->bb[1][BISHOP] = UINT64_C(0x0010040000000000);
    pos->bb[1][ROOK]   = UINT64_C(0x2100000000000000);
    pos->bb[1][QUEEN]  = UINT64_C(0x0008000000000000);
    pos->bb[1][KING]   = UINT64_C(0x4000000000000000);

    if (variant == 1) {
        /* Shift a white knight and black bishop for second tactical test */
        pos->bb[0][KNIGHT] ^= (UINT64_C(1) << 18) | (UINT64_C(1) << 28);
        pos->bb[1][BISHOP] ^= (UINT64_C(1) << 42) | (UINT64_C(1) << 35);
    }

    pos->side = variant & 1;
    uint64_t h = pos->side ? ZOBRIST_SIDE : 0u;
    for (int c = 0; c < 2; ++c) {
        uint64_t o = 0;
        for (int p = 0; p < NPIECES; ++p) {
            o |= pos->bb[c][p];
            uint64_t b = pos->bb[c][p];
            while (b) {
                int sq = (int)ctz64(b);
                b &= b - 1u;
                h ^= ZOBRIST[c][p][sq];
            }
        }
        pos->occ[c] = o;
    }
    pos->hash = h;
}

static uint64_t bench_kernel(void) {
    if (!tables_ready) init_chess_tables();
    if (!g_tt) g_tt = (TtEntry *)malloc(TT_SIZE * sizeof(TtEntry));

    uint64_t acc = 0;
    for (int v = 0; v < 2; ++v) {
        memset(g_tt, 0, TT_SIZE * sizeof(TtEntry));
        g_nodes = 0;
        Position pos;
        setup_middlegame(&pos, v);
        int score = 0;
        for (int d = 1; d <= 4; ++d) {
            score = alphabeta(&pos, d, -29000, 29000);
        }
        acc = (acc * 131u) ^ (uint64_t)(int64_t)score ^ (g_nodes << 16);
    }
    return acc;
}
