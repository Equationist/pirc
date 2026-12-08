/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 541/641.leela (AI: Monte Carlo Tree Search for Go).
 * 9x9 Go board engine running MCTS with UCB1 tree selection, node expansion,
 * fast random playouts with liberty flood-fill & stone capture, and tree
 * backpropagation (small-array indexing, flood-fill, mixed int/FP; pure C99).
 */
#include <math.h>
#include <string.h>
#include "bench_c_harness.h"

#define BSIZE 9
#define CELLS (BSIZE * BSIZE)
#define MAX_MCTS_NODES 2048

typedef struct {
    uint8_t cell[CELLS]; /* 0=empty, 1=black, 2=white */
    int8_t  ko_sq;
    uint8_t to_play;     /* 1 or 2 */
} GoBoard;

static const int8_t NBR_DR[4] = { -1, 1, 0, 0 };
static const int8_t NBR_DC[4] = { 0, 0, -1, 1 };

/* Iterative flood-fill to check if group containing start_sq has any liberty;
 * returns liberty count (early exits at >= 1 if count_only_one) and fills grp[]. */
static int group_liberties(const GoBoard *b, int start_sq, int *grp, int *glen_out, int stop_at_one) {
    uint8_t color = b->cell[start_sq];
    uint8_t vis[CELLS];
    memset(vis, 0, sizeof(vis));
    int sp = 0;
    int glen = 0;
    int libs = 0;
    int stk[CELLS];

    vis[start_sq] = 1;
    stk[sp++] = start_sq;
    while (sp > 0) {
        int sq = stk[--sp];
        grp[glen++] = sq;
        int r = sq / BSIZE, c = sq % BSIZE;
        for (int d = 0; d < 4; ++d) {
            int nr = r + NBR_DR[d], nc = c + NBR_DC[d];
            if (nr < 0 || nr >= BSIZE || nc < 0 || nc >= BSIZE) continue;
            int nsq = nr * BSIZE + nc;
            if (vis[nsq]) continue;
            uint8_t v = b->cell[nsq];
            if (v == 0) {
                vis[nsq] = 1;
                libs++;
                if (stop_at_one) {
                    *glen_out = glen;
                    return 1;
                }
            } else if (v == color) {
                vis[nsq] = 1;
                stk[sp++] = nsq;
            }
        }
    }
    *glen_out = glen;
    return libs;
}

static int is_eye_like(const GoBoard *b, int sq, uint8_t color) {
    int r = sq / BSIZE, c = sq % BSIZE;
    for (int d = 0; d < 4; ++d) {
        int nr = r + NBR_DR[d], nc = c + NBR_DC[d];
        if (nr >= 0 && nr < BSIZE && nc >= 0 && nc < BSIZE) {
            if (b->cell[nr * BSIZE + nc] != color) return 0;
        }
    }
    return 1;
}

static int play_move(GoBoard *b, int sq) {
    uint8_t us = b->to_play;
    uint8_t them = (uint8_t)(3u - us);
    if (sq < 0 || sq >= CELLS || b->cell[sq] != 0 || sq == b->ko_sq) return 0;

    b->cell[sq] = us;
    int r = sq / BSIZE, c = sq % BSIZE;
    int captured = 0;
    int last_cap_sq = -1;
    int grp[CELLS];
    int glen = 0;

    for (int d = 0; d < 4; ++d) {
        int nr = r + NBR_DR[d], nc = c + NBR_DC[d];
        if (nr < 0 || nr >= BSIZE || nc < 0 || nc >= BSIZE) continue;
        int nsq = nr * BSIZE + nc;
        if (b->cell[nsq] == them) {
            if (group_liberties(b, nsq, grp, &glen, 1) == 0) {
                for (int i = 0; i < glen; ++i) {
                    b->cell[grp[i]] = 0;
                    last_cap_sq = grp[i];
                }
                captured += glen;
            }
        }
    }

    if (captured == 0) {
        if (group_liberties(b, sq, grp, &glen, 1) == 0) {
            /* Suicide illegal */
            b->cell[sq] = 0;
            return 0;
        }
    }

    b->ko_sq = (captured == 1) ? (int8_t)last_cap_sq : -1;
    b->to_play = them;
    return 1;
}

/* Chinese-style Tromp-Taylor score: stones + single-color-surrounded empty intersections */
static int score_black_wins(const GoBoard *b) {
    int black = 0, white = 5; /* komi 5.5 modeled as +5 + tiebreak to white */
    for (int sq = 0; sq < CELLS; ++sq) {
        if (b->cell[sq] == 1) {
            black++;
        } else if (b->cell[sq] == 2) {
            white++;
        } else {
            int r = sq / BSIZE, c = sq % BSIZE;
            int sb = 0, sw = 0;
            for (int d = 0; d < 4; ++d) {
                int nr = r + NBR_DR[d], nc = c + NBR_DC[d];
                if (nr >= 0 && nr < BSIZE && nc >= 0 && nc >= BSIZE) {
                    uint8_t v = b->cell[nr * BSIZE + nc];
                    if (v == 1) sb = 1;
                    else if (v == 2) sw = 1;
                }
            }
            if (sb && !sw) black++;
            else if (sw && !sb) white++;
        }
    }
    return black > white ? 1 : 0;
}

static int random_playout(GoBoard b, uint32_t *rng_io) {
    uint32_t rng = *rng_io;
    int passes = 0;
    for (int ply = 0; ply < 110 && passes < 2; ++ply) {
        rng = rng * 1664525u + 1013904223u;
        int start = (int)((rng >> 16) % CELLS);
        int played = 0;
        for (int k = 0; k < CELLS; ++k) {
            int sq = start + k;
            if (sq >= CELLS) sq -= CELLS;
            if (b.cell[sq] != 0 || sq == b.ko_sq) continue;
            if (is_eye_like(&b, sq, b.to_play)) continue;
            if (play_move(&b, sq)) {
                played = 1;
                passes = 0;
                break;
            }
        }
        if (!played) {
            b.to_play = (uint8_t)(3u - b.to_play);
            b.ko_sq = -1;
            passes++;
        }
    }
    *rng_io = rng;
    return score_black_wins(&b);
}

typedef struct {
    int32_t parent;
    int32_t first_child;
    int32_t next_sib;
    int8_t  move_sq;
    uint8_t expanded;
    uint32_t visits;
    uint32_t wins;
} MctsNode;

static uint64_t bench_kernel(void) {
    static MctsNode *tree = NULL;
    if (!tree) tree = (MctsNode *)malloc(MAX_MCTS_NODES * sizeof(MctsNode));

    GoBoard root_board;
    memset(&root_board, 0, sizeof(root_board));
    root_board.ko_sq = -1;
    root_board.to_play = 1;
    /* Seed opening fuseki position */
    const int init_moves[6] = { 20, 60, 24, 56, 40, 22 };
    for (int i = 0; i < 6; ++i) play_move(&root_board, init_moves[i]);

    int32_t nnodes = 1;
    tree[0].parent = -1;
    tree[0].first_child = -1;
    tree[0].next_sib = -1;
    tree[0].move_sq = -1;
    tree[0].expanded = 0;
    tree[0].visits = 0;
    tree[0].wins = 0;

    uint32_t rng = 0x517CC1B7u;
    const int SIMS = 420;

    for (int sim = 0; sim < SIMS; ++sim) {
        GoBoard cur_b = root_board;
        int32_t node = 0;

        /* 1. Selection via UCB1 */
        while (tree[node].expanded && tree[node].first_child >= 0) {
            double log_n = log((double)(tree[node].visits + 1u));
            int32_t best_c = -1;
            double best_ucb = -1.0;
            for (int32_t c = tree[node].first_child; c >= 0; c = tree[c].next_sib) {
                double ucb;
                if (tree[c].visits == 0u) {
                    ucb = 1e9;
                } else {
                    double win_rate = (double)tree[c].wins / (double)tree[c].visits;
                    ucb = win_rate + 1.41421356 * sqrt(log_n / (double)tree[c].visits);
                }
                if (ucb > best_ucb) {
                    best_ucb = ucb;
                    best_c = c;
                }
            }
            if (best_c < 0) break;
            play_move(&cur_b, tree[best_c].move_sq);
            node = best_c;
        }

        /* 2. Expansion */
        if (!tree[node].expanded && nnodes + 16 < MAX_MCTS_NODES) {
            tree[node].expanded = 1;
            int added = 0;
            int32_t last_c = -1;
            for (int sq = 0; sq < CELLS && added < 16 && nnodes < MAX_MCTS_NODES; sq += 5) {
                int cand = (sq + sim * 7) % CELLS;
                GoBoard test_b = cur_b;
                if (play_move(&test_b, cand)) {
                    int32_t cid = nnodes++;
                    tree[cid].parent = node;
                    tree[cid].first_child = -1;
                    tree[cid].next_sib = -1;
                    tree[cid].move_sq = (int8_t)cand;
                    tree[cid].expanded = 0;
                    tree[cid].visits = 0;
                    tree[cid].wins = 0;
                    if (last_c < 0) tree[node].first_child = cid;
                    else tree[last_c].next_sib = cid;
                    last_c = cid;
                    added++;
                }
            }
            if (tree[node].first_child >= 0) {
                node = tree[node].first_child;
                play_move(&cur_b, tree[node].move_sq);
            }
        }

        /* 3. Playout */
        int black_win = random_playout(cur_b, &rng);

        /* 4. Backpropagation */
        int32_t cur = node;
        while (cur >= 0) {
            tree[cur].visits++;
            tree[cur].wins += (uint32_t)black_win;
            cur = tree[cur].parent;
        }
    }

    uint64_t h = (uint64_t)nnodes << 32;
    for (int32_t i = 0; i < nnodes; ++i) {
        h = (h * 131u) ^ ((uint64_t)tree[i].visits << 16) ^ (uint64_t)tree[i].wins ^ (uint64_t)(uint8_t)tree[i].move_sq;
    }
    return h;
}
