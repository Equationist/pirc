/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Lua 5.4 VM (pure ANSI C bytecode VM, GC, tables, strings, numerics).
 */

#include "../lib/bench_common.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

static const char *const LUA_BENCH_SCRIPT =
    "local function run_all()\n"
    "  -- 1. Sieve + hash table churn (integer loops + table allocation + GC)\n"
    "  local N = 12000\n"
    "  local flags = {}\n"
    "  for i = 2, N do flags[i] = true end\n"
    "  local pcnt, psum = 0, 0\n"
    "  for i = 2, N do\n"
    "    if flags[i] then\n"
    "      pcnt = pcnt + 1\n"
    "      psum = (psum + i * pcnt) & 0x7FFFFFFF\n"
    "      for j = i * i, N, i do flags[j] = false end\n"
    "    end\n"
    "  end\n"
    "  -- 2. Binary tree / object graph build & recursive check (tables + GC)\n"
    "  local function make_tree(d, v)\n"
    "    if d == 0 then return { val = v } end\n"
    "    return { val = v, l = make_tree(d - 1, v * 2 - 1), r = make_tree(d - 1, v * 2) }\n"
    "  end\n"
    "  local function check_tree(t)\n"
    "    if not t.l then return t.val end\n"
    "    return t.val + check_tree(t.l) - check_tree(t.r)\n"
    "  end\n"
    "  local tsum = 0\n"
    "  for iter = 1, 20 do\n"
    "    local root = make_tree(11, iter)\n"
    "    tsum = tsum + check_tree(root)\n"
    "  end\n"
    "  -- 3. String pattern matching & table sorting\n"
    "  local words = {}\n"
    "  local sample = 'alpha123 beta456 gamma789 delta012 epsilon345 zeta678 '\n"
    "  local big = string.rep(sample, 400)\n"
    "  local wsum = 0\n"
    "  for w, num in string.gmatch(big, '(%a+)(%d+)') do\n"
    "    wsum = (wsum + #w + tonumber(num)) & 0x7FFFFFFF\n"
    "    if #words < 2000 then words[#words + 1] = w .. num end\n"
    "  end\n"
    "  table.sort(words)\n"
    "  -- 4. Floating-point spectral-norm / matvec inner loops\n"
    "  local M = 180\n"
    "  local u, v = {}, {}\n"
    "  for i = 1, M do u[i] = 1.0; v[i] = 0.0 end\n"
    "  local function A(i, j)\n"
    "    local ij = i + j - 2\n"
    "    return 1.0 / (ij * (ij + 1) * 0.5 + i)\n"
    "  end\n"
    "  for rep = 1, 6 do\n"
    "    for i = 1, M do\n"
    "      local s = 0.0\n"
    "      for j = 1, M do s = s + A(i, j) * u[j] end\n"
    "      v[i] = s\n"
    "    end\n"
    "    for i = 1, M do\n"
    "      local s = 0.0\n"
    "      for j = 1, M do s = s + A(j, i) * v[j] end\n"
    "      u[i] = s\n"
    "    end\n"
    "  end\n"
    "  local vbv, vv = 0.0, 0.0\n"
    "  for i = 1, M do vbv = vbv + u[i] * v[i]; vv = vv + v[i] * v[i] end\n"
    "  local spec = math.floor(math.sqrt(vbv / vv) * 1000000.0)\n"
    "  return (psum ~ (tsum * 17) ~ (wsum * 31) ~ (spec * 131) ~ #words[1]) & 0x7FFFFFFFFFFFFFFF\n"
    "end\n"
    "return run_all()\n";

static uint64_t bench_lua_iter(void *vp) {
    (void)vp;
    lua_State *L = luaL_newstate();
    if (!L) exit(1);
    luaL_openlibs(L);
    if (luaL_dostring(L, LUA_BENCH_SCRIPT) != LUA_OK) {
        fprintf(stderr, "Lua error: %s\n", lua_tostring(L, -1));
        lua_close(L);
        exit(1);
    }
    lua_Integer res = lua_tointeger(L, -1);
    lua_close(L);
    return (uint64_t)res;
}

int main(void) {
    return bench_run_harness("lua", bench_lua_iter, NULL, 1, 7);
}
