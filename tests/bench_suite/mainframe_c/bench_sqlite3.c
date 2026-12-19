/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: SQLite 3 (in-memory B-tree database engine, SQL parser,
 * query planner, VDBE bytecode VM, secondary indexes, joins & aggregations).
 */

#include "../lib/bench_common.h"
#include "sqlite3.h"
#include <string.h>

static void die_sql(sqlite3 *db, int rc, const char *what) {
    if (rc != SQLITE_OK && rc != SQLITE_DONE && rc != SQLITE_ROW) {
        fprintf(stderr, "sqlite3 error in %s: %d (%s)\n",
                what, rc, db ? sqlite3_errmsg(db) : "no db");
        exit(1);
    }
}

static void exec_sql(sqlite3 *db, const char *sql) {
    char *errmsg = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlite3_exec failed: %s\n", errmsg ? errmsg : "?");
        sqlite3_free(errmsg);
        exit(1);
    }
}

static uint64_t bench_sqlite3_iter(void *vp) {
    (void)vp;
    sqlite3 *db = NULL;
    die_sql(db, sqlite3_open(":memory:", &db), "open");

    exec_sql(db,
        "CREATE TABLE accounts (id INTEGER PRIMARY KEY, region TEXT, balance INTEGER, tier INTEGER);"
        "CREATE TABLE orders (oid INTEGER PRIMARY KEY, acct_id INTEGER, amount INTEGER, status INTEGER, tag TEXT);"
        "CREATE INDEX idx_orders_acct ON orders(acct_id);"
        "CREATE INDEX idx_orders_status ON orders(status, amount);"
        "CREATE INDEX idx_acct_region ON accounts(region, tier);");

    static const char *const regions[4] = { "us-west", "us-east", "eu-central", "ap-south" };
    static const char *const tags[5] = { "compute", "storage", "network", "ml", "edge" };

    /* 1. Bulk transactional inserts */
    exec_sql(db, "BEGIN;");
    sqlite3_stmt *ins_a = NULL;
    die_sql(db, sqlite3_prepare_v2(db,
        "INSERT INTO accounts(id, region, balance, tier) VALUES (?1, ?2, ?3, ?4);",
        -1, &ins_a, NULL), "prep_ins_a");
    for (int i = 1; i <= 500; ++i) {
        sqlite3_bind_int(ins_a, 1, i);
        sqlite3_bind_text(ins_a, 2, regions[i & 3], -1, SQLITE_STATIC);
        sqlite3_bind_int(ins_a, 3, 10000 + ((i * 7919) % 50000));
        sqlite3_bind_int(ins_a, 4, (i % 5) + 1);
        die_sql(db, sqlite3_step(ins_a), "step_ins_a");
        sqlite3_reset(ins_a);
    }
    sqlite3_finalize(ins_a);

    sqlite3_stmt *ins_o = NULL;
    die_sql(db, sqlite3_prepare_v2(db,
        "INSERT INTO orders(oid, acct_id, amount, status, tag) VALUES (?1, ?2, ?3, ?4, ?5);",
        -1, &ins_o, NULL), "prep_ins_o");
    uint32_t st = UINT32_C(0x12345678);
    for (int i = 1; i <= 2500; ++i) {
        st = st * UINT32_C(1664525) + UINT32_C(1013904223);
        int acct = (int)((st >> 8) % 500u) + 1;
        int amt  = (int)((st >> 16) % 4000u) + 50;
        int stat = (int)(st & 3u);
        sqlite3_bind_int(ins_o, 1, i);
        sqlite3_bind_int(ins_o, 2, acct);
        sqlite3_bind_int(ins_o, 3, amt);
        sqlite3_bind_int(ins_o, 4, stat);
        sqlite3_bind_text(ins_o, 5, tags[(i + stat) % 5], -1, SQLITE_STATIC);
        die_sql(db, sqlite3_step(ins_o), "step_ins_o");
        sqlite3_reset(ins_o);
    }
    sqlite3_finalize(ins_o);
    exec_sql(db, "COMMIT;");

    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    /* 2. Analytical multi-table JOIN + GROUP BY + HAVING + ORDER BY */
    sqlite3_stmt *q_agg = NULL;
    die_sql(db, sqlite3_prepare_v2(db,
        "SELECT a.region, o.tag, COUNT(*), SUM(o.amount), AVG(a.balance) "
        "FROM orders o JOIN accounts a ON a.id = o.acct_id "
        "WHERE o.status IN (1, 2) AND a.tier >= 2 "
        "GROUP BY a.region, o.tag "
        "HAVING SUM(o.amount) > 10000 "
        "ORDER BY SUM(o.amount) DESC, a.region ASC, o.tag ASC;",
        -1, &q_agg, NULL), "prep_agg");
    for (int rep = 0; rep < 4; ++rep) {
        while (sqlite3_step(q_agg) == SQLITE_ROW) {
            const unsigned char *reg = sqlite3_column_text(q_agg, 0);
            const unsigned char *tag = sqlite3_column_text(q_agg, 1);
            int64_t cnt = sqlite3_column_int64(q_agg, 2);
            int64_t sum = sqlite3_column_int64(q_agg, 3);
            if (reg) chk = bench_fnv1a(reg, strlen((const char *)reg), chk);
            if (tag) chk = bench_fnv1a(tag, strlen((const char *)tag), chk);
            chk ^= (uint64_t)cnt * UINT64_C(0x9e3779b97f4a7c15);
            chk ^= (uint64_t)sum * UINT64_C(0xbf58476d1ce4e5b9);
        }
        sqlite3_reset(q_agg);
    }
    sqlite3_finalize(q_agg);

    /* 3. Indexed point lookups + correlated range scan */
    sqlite3_stmt *q_pt = NULL;
    die_sql(db, sqlite3_prepare_v2(db,
        "SELECT COALESCE(SUM(amount), 0), COUNT(*) FROM orders WHERE acct_id = ?1 AND amount > ?2;",
        -1, &q_pt, NULL), "prep_pt");
    for (int id = 1; id <= 500; ++id) {
        sqlite3_bind_int(q_pt, 1, id);
        sqlite3_bind_int(q_pt, 2, 500 + (id % 1000));
        if (sqlite3_step(q_pt) == SQLITE_ROW) {
            chk ^= (uint64_t)sqlite3_column_int64(q_pt, 0) * UINT64_C(0x100000001b3);
            chk += (uint64_t)sqlite3_column_int64(q_pt, 1);
        }
        sqlite3_reset(q_pt);
    }
    sqlite3_finalize(q_pt);

    /* 4. Transactional UPDATE + DELETE + count verification */
    exec_sql(db,
        "BEGIN;"
        "UPDATE accounts SET balance = balance - 250 WHERE tier >= 3;"
        "DELETE FROM orders WHERE status = 0 AND amount < 800;"
        "COMMIT;");

    sqlite3_stmt *q_end = NULL;
    die_sql(db, sqlite3_prepare_v2(db,
        "SELECT (SELECT SUM(balance) FROM accounts), (SELECT SUM(amount) FROM orders);",
        -1, &q_end, NULL), "prep_end");
    if (sqlite3_step(q_end) == SQLITE_ROW) {
        chk ^= (uint64_t)sqlite3_column_int64(q_end, 0);
        chk ^= (uint64_t)sqlite3_column_int64(q_end, 1) << 11;
    }
    sqlite3_finalize(q_end);

    sqlite3_close(db);
    return chk;
}

int main(void) {
    return bench_run_harness("sqlite3", bench_sqlite3_iter, NULL, 1, 5);
}
