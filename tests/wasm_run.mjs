#!/usr/bin/env node
// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// WebAssembly 32-bit module validator and differential execution runner for pirc.
// Usage:
//   node tests/wasm_run.mjs --validate-only <file.wasm>
//   node tests/wasm_run.mjs <file.wasm>

import fs from 'node:fs';

const args = process.argv.slice(2);
let validateOnly = false;
let wasmPath = null;
for (const a of args) {
    if (a === '--validate-only') validateOnly = true;
    else wasmPath = a;
}
if (!wasmPath) {
    console.error('usage: wasm_run.mjs [--validate-only] <file.wasm>');
    process.exit(2);
}

const bytes = fs.readFileSync(wasmPath);
if (!WebAssembly.validate(bytes)) {
    try {
        new WebAssembly.Module(bytes);
    } catch (e) {
        console.error(`Wasm validation failed: ${e.message}`);
    }
    process.exit(2);
}
if (validateOnly) {
    process.exit(0);
}

const mod = new WebAssembly.Module(bytes);

class ExitSignal extends Error {
    constructor(code) {
        super(`exit(${code})`);
        this.code = code & 0xFF;
    }
}

let memory = null;
let heapBase = 0;
let heapPtr = 0;
let heapLimit = 0;
const allocSizes = new Map();

function u8()  { return new Uint8Array(memory.buffer); }
function dv()  { return new DataView(memory.buffer); }

function ensureHeap(needBytes) {
    if (heapBase === 0) {
        heapBase = memory.buffer.byteLength;
        heapPtr = heapBase;
        heapLimit = heapBase;
    }
    while (heapPtr + needBytes > heapLimit) {
        const growPages = Math.max(16, Math.ceil((heapPtr + needBytes - heapLimit) / 65536));
        memory.grow(growPages);
        heapLimit = memory.buffer.byteLength;
    }
}

function readCString(ptr) {
    const mem = u8();
    let end = ptr >>> 0;
    while (end < mem.length && mem[end] !== 0) end++;
    return Buffer.from(mem.subarray(ptr >>> 0, end)).toString('utf8');
}

function formatPrintf(fmtPtr, vaPtr) {
    const fmt = readCString(fmtPtr);
    const view = dv();
    let cur = vaPtr >>> 0;
    let out = '';
    for (let i = 0; i < fmt.length; ++i) {
        if (fmt[i] !== '%') {
            out += fmt[i];
            continue;
        }
        i++;
        if (i >= fmt.length) break;
        if (fmt[i] === '%') { out += '%'; continue; }
        let left = false, zeroPad = false, plus = false;
        while (i < fmt.length && '-+0 #'.includes(fmt[i])) {
            if (fmt[i] === '-') left = true;
            if (fmt[i] === '0') zeroPad = true;
            if (fmt[i] === '+') plus = true;
            i++;
        }
        let width = 0;
        while (i < fmt.length && fmt[i] >= '0' && fmt[i] <= '9') {
            width = width * 10 + (fmt.charCodeAt(i) - 48);
            i++;
        }
        let prec = -1;
        if (i < fmt.length && fmt[i] === '.') {
            i++;
            prec = 0;
            while (i < fmt.length && fmt[i] >= '0' && fmt[i] <= '9') {
                prec = prec * 10 + (fmt.charCodeAt(i) - 48);
                i++;
            }
        }
        let lenMod = '';
        if (i + 1 < fmt.length && fmt[i] === 'l' && fmt[i + 1] === 'l') { lenMod = 'll'; i += 2; }
        else if (i < fmt.length && (fmt[i] === 'l' || fmt[i] === 'h' || fmt[i] === 'z')) { lenMod = fmt[i]; i++; }
        const spec = fmt[i] || '';
        let piece = '';
        if (spec === 'd' || spec === 'i') {
            if (lenMod === 'll') {
                const v = view.getBigInt64(cur, true); cur += 8;
                piece = (plus && v >= 0n ? '+' : '') + v.toString();
            } else {
                const v = view.getInt32(cur, true); cur += 4;
                piece = (plus && v >= 0 ? '+' : '') + v.toString();
            }
        } else if (spec === 'u') {
            if (lenMod === 'll') {
                const v = view.getBigUint64(cur, true); cur += 8;
                piece = v.toString();
            } else {
                const v = view.getUint32(cur, true); cur += 4;
                piece = v.toString();
            }
        } else if (spec === 'x' || spec === 'X') {
            if (lenMod === 'll') {
                const v = view.getBigUint64(cur, true); cur += 8;
                piece = v.toString(16);
            } else {
                const v = view.getUint32(cur, true); cur += 4;
                piece = v.toString(16);
            }
            if (spec === 'X') piece = piece.toUpperCase();
        } else if (spec === 'p') {
            const v = view.getUint32(cur, true); cur += 4;
            piece = '0x' + v.toString(16);
        } else if (spec === 'c') {
            const v = view.getInt32(cur, true); cur += 4;
            piece = String.fromCharCode(v & 0xFF);
        } else if (spec === 's') {
            const p = view.getUint32(cur, true); cur += 4;
            piece = p === 0 ? '(null)' : readCString(p);
            if (prec >= 0 && piece.length > prec) piece = piece.slice(0, prec);
        } else if (spec === 'f' || spec === 'F' || spec === 'g' || spec === 'e') {
            const v = view.getFloat64(cur, true); cur += 8;
            const p = prec >= 0 ? prec : 6;
            piece = (spec === 'e') ? v.toExponential(p) : v.toFixed(p);
        }
        if (width > piece.length) {
            const pad = (zeroPad && !left ? '0' : ' ').repeat(width - piece.length);
            piece = left ? (piece + pad) : (pad + piece);
        }
        out += piece;
    }
    return out;
}

const envBase = {
    putchar(c) {
        process.stdout.write(Buffer.from([c & 0xFF]));
        return c & 0xFF;
    },
    puts(ptr) {
        const s = readCString(ptr);
        process.stdout.write(s + '\n');
        return s.length + 1;
    },
    printf(fmtPtr, vaPtr) {
        const s = formatPrintf(fmtPtr, vaPtr);
        process.stdout.write(s);
        return Buffer.byteLength(s, 'utf8');
    },
    snprintf(dstPtr, cap, fmtPtr, vaPtr) {
        const s = formatPrintf(fmtPtr, vaPtr);
        const buf = Buffer.from(s, 'utf8');
        const mem = u8();
        const dst = dstPtr >>> 0;
        const limit = cap >>> 0;
        if (limit > 0) {
            const n = Math.min(buf.length, limit - 1);
            mem.set(buf.subarray(0, n), dst);
            mem[dst + n] = 0;
        }
        return buf.length;
    },
    sprintf(dstPtr, fmtPtr, vaPtr) {
        const s = formatPrintf(fmtPtr, vaPtr);
        const buf = Buffer.from(s, 'utf8');
        const mem = u8();
        const dst = dstPtr >>> 0;
        mem.set(buf, dst);
        mem[dst + buf.length] = 0;
        return buf.length;
    },
    malloc(sz) {
        const n = Math.max(1, Number(sz) >>> 0);
        const aligned = (n + 15) & ~15;
        ensureHeap(aligned);
        const p = heapPtr;
        heapPtr += aligned;
        allocSizes.set(p, n);
        return p | 0;
    },
    calloc(nmemb, sz) {
        const n = Math.max(1, (Number(nmemb) >>> 0) * (Number(sz) >>> 0));
        const aligned = (n + 15) & ~15;
        ensureHeap(aligned);
        const p = heapPtr;
        heapPtr += aligned;
        u8().fill(0, p, p + aligned);
        allocSizes.set(p, n);
        return p | 0;
    },
    realloc(ptr, sz) {
        const p = ptr >>> 0;
        const n = Math.max(1, Number(sz) >>> 0);
        if (p === 0) return envBase.malloc(n);
        const oldN = allocSizes.get(p) || 0;
        const np = envBase.malloc(n) >>> 0;
        const copyN = Math.min(oldN, n);
        if (copyN > 0) u8().copyWithin(np, p, p + copyN);
        return np | 0;
    },
    free(_ptr) {},
    memcpy(dst, src, n) {
        const d = dst >>> 0, s = src >>> 0, len = Number(n) >>> 0;
        if (len > 0) u8().copyWithin(d, s, s + len);
        return dst | 0;
    },
    memmove(dst, src, n) {
        const d = dst >>> 0, s = src >>> 0, len = Number(n) >>> 0;
        if (len > 0) u8().copyWithin(d, s, s + len);
        return dst | 0;
    },
    memset(dst, c, n) {
        const d = dst >>> 0, len = Number(n) >>> 0;
        if (len > 0) u8().fill(c & 0xFF, d, d + len);
        return dst | 0;
    },
    memcmp(a, b, n) {
        const mem = u8();
        const pa = a >>> 0, pb = b >>> 0, len = Number(n) >>> 0;
        for (let i = 0; i < len; ++i) {
            if (mem[pa + i] !== mem[pb + i]) return mem[pa + i] - mem[pb + i];
        }
        return 0;
    },
    strlen(p) {
        const mem = u8();
        let i = p >>> 0;
        while (i < mem.length && mem[i] !== 0) i++;
        return (i - (p >>> 0)) | 0;
    },
    strcmp(a, b) {
        const mem = u8();
        let pa = a >>> 0, pb = b >>> 0;
        while (true) {
            const ca = mem[pa++], cb = mem[pb++];
            if (ca !== cb) return ca - cb;
            if (ca === 0) return 0;
        }
    },
    strncmp(a, b, n) {
        const mem = u8();
        let pa = a >>> 0, pb = b >>> 0, len = Number(n) >>> 0;
        for (let i = 0; i < len; ++i) {
            const ca = mem[pa + i], cb = mem[pb + i];
            if (ca !== cb) return ca - cb;
            if (ca === 0) return 0;
        }
        return 0;
    },
    strcpy(dst, src) {
        const mem = u8();
        let d = dst >>> 0, s = src >>> 0;
        while (true) {
            const c = mem[s++];
            mem[d++] = c;
            if (c === 0) break;
        }
        return dst | 0;
    },
    exit(code) { throw new ExitSignal(code); },
    _exit(code) { throw new ExitSignal(code); },
    abort() { throw new ExitSignal(134); },
    fabs: Math.abs,
    fabsf: Math.abs,
    sqrt: Math.sqrt,
    sqrtf: Math.sqrt,
    floor: Math.floor,
    floorf: Math.floor,
    ceil: Math.ceil,
    ceilf: Math.ceil,
    trunc: Math.trunc,
    truncf: Math.trunc,
    round(x) { return x < 0 ? -Math.floor(-x + 0.5) : Math.floor(x + 0.5); },
    roundf(x) { return Math.fround(x < 0 ? -Math.floor(-x + 0.5) : Math.floor(x + 0.5)); },
    fma(a, b, c) { return a * b + c; },
    fmaf(a, b, c) { return Math.fround(a * b + c); },
    sin: Math.sin,
    cos: Math.cos,
    pow: Math.pow,
    fmod(a, b) { return a % b; },
    fmodf(a, b) { return Math.fround(a % b); },
    // 128-bit integer division/remainder runtime libcalls
    __pir_udivti3(outPtr, alo, ahi, blo, bhi) { ti3Helper(outPtr, alo, ahi, blo, bhi, false, false); },
    __pir_divti3(outPtr, alo, ahi, blo, bhi)  { ti3Helper(outPtr, alo, ahi, blo, bhi, true,  false); },
    __pir_umodti3(outPtr, alo, ahi, blo, bhi) { ti3Helper(outPtr, alo, ahi, blo, bhi, false, true);  },
    __pir_modti3(outPtr, alo, ahi, blo, bhi)  { ti3Helper(outPtr, alo, ahi, blo, bhi, true,  true);  },
    // 128-bit atomic runtime libcalls (single-threaded Wasm linear memory)
    __pir_atomic_load_16(srcPtr, outPtr) {
        u8().copyWithin(outPtr >>> 0, srcPtr >>> 0, (srcPtr >>> 0) + 16);
    },
    __pir_atomic_store_16(dstPtr, valPtr) {
        u8().copyWithin(dstPtr >>> 0, valPtr >>> 0, (valPtr >>> 0) + 16);
    },
    __pir_atomic_rmw_16(op, dstPtr, valPtr, outPtr) {
        const view = dv();
        const d = dstPtr >>> 0, v = valPtr >>> 0, o = outPtr >>> 0;
        const olo = view.getBigUint64(d, true), ohi = view.getBigUint64(d + 8, true);
        const vlo = view.getBigUint64(v, true), vhi = view.getBigUint64(v + 8, true);
        view.setBigUint64(o, olo, true); view.setBigUint64(o + 8, ohi, true);
        const old128 = (ohi << 64n) | olo;
        const val128 = (vhi << 64n) | vlo;
        const mask128 = (1n << 128n) - 1n;
        let res = old128;
        if (op === 0) res = (old128 + val128) & mask128;
        else if (op === 1) res = (old128 - val128) & mask128;
        else if (op === 2) res = old128 & val128;
        else if (op === 3) res = old128 | val128;
        else if (op === 4) res = old128 ^ val128;
        else if (op === 5) res = val128;
        view.setBigUint64(d, res & 0xFFFFFFFFFFFFFFFFn, true);
        view.setBigUint64(d + 8, (res >> 64n) & 0xFFFFFFFFFFFFFFFFn, true);
    },
    __pir_atomic_cmpxchg_16(dstPtr, expPtr, desPtr, outPtr) {
        const mem = u8();
        const d = dstPtr >>> 0, e = expPtr >>> 0, s = desPtr >>> 0, o = outPtr >>> 0;
        mem.copyWithin(o, d, d + 16);
        let eq = true;
        for (let i = 0; i < 16; ++i) {
            if (mem[d + i] !== mem[e + i]) { eq = false; break; }
        }
        if (eq) mem.copyWithin(d, s, s + 16);
        return eq ? 1 : 0;
    },
};

function ti3Helper(outPtr, alo, ahi, blo, bhi, isSigned, wantRem) {
    const mask64 = 0xFFFFFFFFFFFFFFFFn;
    const mask128 = (1n << 128n) - 1n;
    let a = ((BigInt(ahi) & mask64) << 64n) | (BigInt(alo) & mask64);
    let b = ((BigInt(bhi) & mask64) << 64n) | (BigInt(blo) & mask64);
    if (b === 0n) throw new WebAssembly.RuntimeError('128-bit division by zero');
    if (isSigned) {
        const sign = 1n << 127n;
        if (a >= sign) a -= (1n << 128n);
        if (b >= sign) b -= (1n << 128n);
    }
    const r = (wantRem ? (a % b) : (a / b)) & mask128;
    const view = dv();
    const o = outPtr >>> 0;
    view.setBigUint64(o, r & mask64, true);
    view.setBigUint64(o + 8, (r >> 64n) & mask64, true);
}

// Build dynamic import object matching all declared "env" imports
const imports = { env: {} };
for (const imp of WebAssembly.Module.imports(mod)) {
    if (imp.module === 'env' && imp.kind === 'function') {
        if (Object.prototype.hasOwnProperty.call(envBase, imp.name)) {
            imports.env[imp.name] = envBase[imp.name];
        } else {
            // Unprovided external function: fail cleanly if actually invoked
            imports.env[imp.name] = () => {
                console.error(`Missing env import called: ${imp.name}`);
                process.exit(127);
            };
        }
    }
}

const instance = new WebAssembly.Instance(mod, imports);
memory = instance.exports.memory;

const mainFn = instance.exports.main;
if (typeof mainFn !== 'function') {
    console.error('Wasm module has no exported main() function');
    process.exit(3);
}

try {
    const ret = mainFn.length === 0 ? mainFn() : mainFn(0, 0);
    const code = (typeof ret === 'bigint') ? Number(ret & 0xFFn) : ((ret | 0) & 0xFF);
    process.exit(code);
} catch (e) {
    if (e instanceof ExitSignal) {
        process.exit(e.code);
    }
    if (e instanceof WebAssembly.RuntimeError) {
        // Match pirc --interp PIR_INTERP_TRAP exit code (132)
        process.exit(132);
    }
    console.error(e);
    process.exit(1);
}
