/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 548/648.exchange2 (AI: recursive Sudoku generator/solver).
 * Bitmask constraint-propagating recursive Sudoku solver with MRV (minimum
 * remaining values) cell selection over a suite of hard puzzles (deep
 * recursion, 16-bit bitmasks, ctz/popcnt, register pressure; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

static uint8_t POPCNT9[512];
static uint8_t CTZ9[512];
static uint8_t CELL_BOX[81];
static int sudoku_tables_ready = 0;

static void init_sudoku_tables(void) {
    for (int m = 0; m < 512; ++m) {
        uint8_t c = 0;
        for (int b = 0; b < 9; ++b) {
            if (m & (1 << b)) c++;
        }
        POPCNT9[m] = c;
        uint8_t tz = 9;
        for (int b = 0; b < 9; ++b) {
            if (m & (1 << b)) { tz = (uint8_t)b; break; }
        }
        CTZ9[m] = tz;
    }
    for (int i = 0; i < 81; ++i) {
        int r = i / 9, c = i % 9;
        CELL_BOX[i] = (uint8_t)((r / 3) * 3 + (c / 3));
    }
    sudoku_tables_ready = 1;
}

typedef struct {
    uint8_t  grid[81];
    uint16_t row_mask[9];
    uint16_t col_mask[9];
    uint16_t box_mask[9];
    uint8_t  empty_cells[81];
    int      nempty;
    uint64_t nodes;
    uint64_t solutions;
    uint64_t sol_hash;
} SudokuState;

static void solve_rec(SudokuState *st, int idx, int find_all) {
    st->nodes++;
    if (idx == st->nempty) {
        st->solutions++;
        uint64_t h = UINT64_C(14695981039346656037);
        for (int i = 0; i < 81; ++i) {
            h = (h ^ st->grid[i]) * UINT64_C(1099511628211);
        }
        st->sol_hash ^= h;
        return;
    }

    /* MRV: choose empty cell with fewest legal digits */
    int best_k = idx;
    int best_cnt = 10;
    uint16_t best_avail = 0;
    for (int k = idx; k < st->nempty; ++k) {
        int cell = st->empty_cells[k];
        int r = cell / 9, c = cell % 9, b = CELL_BOX[cell];
        uint16_t used = st->row_mask[r] | st->col_mask[c] | st->box_mask[b];
        uint16_t avail = (uint16_t)((~used) & 0x1FFu);
        int cnt = POPCNT9[avail];
        if (cnt == 0) return; /* Dead end */
        if (cnt < best_cnt) {
            best_cnt = cnt;
            best_k = k;
            best_avail = avail;
            if (cnt == 1) break;
        }
    }

    /* Swap chosen cell to front */
    uint8_t cell = st->empty_cells[best_k];
    st->empty_cells[best_k] = st->empty_cells[idx];
    st->empty_cells[idx] = cell;

    int r = cell / 9, c = cell % 9, b = CELL_BOX[cell];
    uint16_t avail = best_avail;
    while (avail) {
        uint8_t d = CTZ9[avail];
        uint16_t bit = (uint16_t)(1u << d);
        avail &= (uint16_t)(avail - 1u);

        st->grid[cell] = (uint8_t)(d + 1u);
        st->row_mask[r] |= bit;
        st->col_mask[c] |= bit;
        st->box_mask[b] |= bit;

        solve_rec(st, idx + 1, find_all);

        st->row_mask[r] &= (uint16_t)(~bit);
        st->col_mask[c] &= (uint16_t)(~bit);
        st->box_mask[b] &= (uint16_t)(~bit);
        st->grid[cell] = 0;

        if (!find_all && st->solutions > 0) break;
    }

    /* Restore swap order */
    st->empty_cells[idx] = st->empty_cells[best_k];
    st->empty_cells[best_k] = cell;
}

static uint64_t run_puzzle(const char *puz, int find_all) {
    SudokuState st;
    memset(&st, 0, sizeof(st));
    for (int i = 0; i < 81; ++i) {
        char ch = puz[i];
        if (ch >= '1' && ch <= '9') {
            uint8_t d = (uint8_t)(ch - '1');
            uint16_t bit = (uint16_t)(1u << d);
            st.grid[i] = (uint8_t)(d + 1u);
            st.row_mask[i / 9] |= bit;
            st.col_mask[i % 9] |= bit;
            st.box_mask[CELL_BOX[i]] |= bit;
        } else {
            st.empty_cells[st.nempty++] = (uint8_t)i;
        }
    }
    solve_rec(&st, 0, find_all);
    return st.sol_hash ^ (st.nodes << 12) ^ st.solutions;
}

static uint64_t bench_kernel(void) {
    if (!sudoku_tables_ready) init_sudoku_tables();

    /* Classic notoriously hard 17-clue / backtracking-intensive Sudoku puzzles */
    static const char *PUZZLES[6] = {
        /* Arto Inkala's "World's Hardest" */
        "800000000003600000070090200050007000000045700000100030001000068008500010090000400",
        /* AI Escargot */
        "100007090030020008009600500005300900010080002600004000300000010040000007007000300",
        /* Hard 17-clue #1 */
        "000000010400000000020000000000050407008000300001090000300400200050100000000806000",
        /* Hard 17-clue #2 */
        "000000001000002003000400000000000500401600000007100000050000200000080040030910000",
        /* Platinum Blonde */
        "000000012000000003002300400001800005060070800000009000008500000900040500470006000",
        /* Golden Nugget */
        "000000039000001005003050800008090006070002000100400000009080050020000600400700000"
    };

    uint64_t acc = 0;
    for (int i = 0; i < 6; ++i) {
        acc = (acc * 131u) ^ run_puzzle(PUZZLES[i], 1);
    }
    return acc;
}
