#!/usr/bin/env node
// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// WebAssembly 32-bit / 64-bit & WASI Preview 1 module validator and execution runner for pirc.
// Usage:
//   node tests/wasm_run.mjs [--validate-only] [--wasm64] [--wasi] [--no-env] <file.wasm>

import fs from 'node:fs';
import { WASI } from 'node:wasi';

const args = process.argv.slice(2);
let validateOnly = false;
let isWasm64 = false;
let isWasi = false;
let strictNoEnv = false;
let wasmPath = null;
for (const a of args) {
    if (a === '--validate-only') validateOnly = true;
    else if (a === '--wasm64') isWasm64 = true;
    else if (a === '--wasi') isWasi = true;
    else if (a === '--no-env') strictNoEnv = true;
    else wasmPath = a;
}
if (!wasmPath) {
    console.error('usage: wasm_run.mjs [--validate-only] [--wasm64] [--wasi] [--no-env] <file.wasm>');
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

if (strictNoEnv) {
    for (const imp of WebAssembly.Module.imports(mod)) {
        if (imp.module === 'env') {
            console.error(`Unexpected "env" import in standalone WASI module: ${imp.module}.${imp.name}`);
            process.exit(4);
        }
    }
}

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

const fpScratchBuf = new ArrayBuffer(8);
const fpScratchView = new DataView(fpScratchBuf);

// Exact IEEE-754 round-to-nearest, ties away from zero (C99 round / roundf),
// preserving NaN, ±Infinity, signed zero, and all large integers without x + 0.5 double rounding.
function ieeeRound(x) {
    if (!Number.isFinite(x) || x === 0) return x;
    const t = Math.trunc(x);
    const frac = Math.abs(x - t);
    if (frac >= 0.5) {
        return x < 0 ? t - 1 : t + 1;
    }
    return t;
}

function ieeeRoundF32(x) {
    return Math.fround(ieeeRound(Math.fround(x)));
}

// Exact IEEE-754 binary32 / binary64 fused multiply-add (single round-to-nearest-even).
function ieeeFma(a, b, c, isF32) {
    const expBits = isF32 ? 8 : 11;
    const mantBits = isF32 ? 23 : 52;
    const expMask = (1 << expBits) - 1;
    const bias = (1 << (expBits - 1)) - 1;
    const minNormalExp = 1 - bias;
    const maxNormalExp = expMask - 1 - bias;
    const minSubShift = minNormalExp - mantBits;

    const unpack = (x) => {
        if (isF32) {
            fpScratchView.setFloat32(0, x, true);
            const bits = fpScratchView.getUint32(0, true);
            return {
                sign: (bits >>> 31) & 1,
                exp: (bits >>> 23) & 0xFF,
                mant: BigInt(bits & 0x7FFFFF),
            };
        }
        fpScratchView.setFloat64(0, x, true);
        const bits = fpScratchView.getBigUint64(0, true);
        return {
            sign: Number((bits >> 63n) & 1n),
            exp: Number((bits >> 52n) & 0x7FFn),
            mant: bits & 0xFFFFFFFFFFFFFn,
        };
    };

    const pack = (sign, exp, mant) => {
        if (isF32) {
            const bits = (((sign & 1) << 31) | ((exp & 0xFF) << 23) | Number(mant & 0x7FFFFFn)) >>> 0;
            fpScratchView.setUint32(0, bits, true);
            return fpScratchView.getFloat32(0, true);
        }
        const bits = (BigInt(sign & 1) << 63n) | (BigInt(exp & 0x7FF) << 52n) | (mant & 0xFFFFFFFFFFFFFn);
        fpScratchView.setBigUint64(0, bits, true);
        return fpScratchView.getFloat64(0, true);
    };

    if (isF32) {
        a = Math.fround(a);
        b = Math.fround(b);
        c = Math.fround(c);
    }

    const ua = unpack(a);
    const ub = unpack(b);
    const uc = unpack(c);

    // NaN propagation
    if ((ua.exp === expMask && ua.mant !== 0n) ||
        (ub.exp === expMask && ub.mant !== 0n) ||
        (uc.exp === expMask && uc.mant !== 0n)) {
        return NaN;
    }

    const prodSign = ua.sign ^ ub.sign;
    const aZero = ua.exp === 0 && ua.mant === 0n;
    const bZero = ub.exp === 0 && ub.mant === 0n;
    const cZero = uc.exp === 0 && uc.mant === 0n;
    const aInf = ua.exp === expMask;
    const bInf = ub.exp === expMask;
    const cInf = uc.exp === expMask;

    // Infinity handling
    if (aInf || bInf) {
        if (aZero || bZero) return NaN; // Inf * 0
        if (cInf && uc.sign !== prodSign) return NaN; // Inf - Inf
        return prodSign ? -Infinity : Infinity;
    }
    if (cInf) return c;

    // Zero handling (preserving IEEE-754 RNE signed zero rules)
    if (aZero || bZero) {
        if (cZero) return (prodSign && uc.sign) ? -0 : 0;
        return c;
    }
    if (cZero) {
        return isF32 ? Math.fround(a * b) : (a * b);
    }

    // Exact significands and binary exponents: value = (-1)^sign * M * 2^E
    const sigBit = 1n << BigInt(mantBits);
    const ma = ua.exp === 0 ? ua.mant : (sigBit | ua.mant);
    const ea = ua.exp === 0 ? minSubShift : (ua.exp - bias - mantBits);
    const mb = ub.exp === 0 ? ub.mant : (sigBit | ub.mant);
    const eb = ub.exp === 0 ? minSubShift : (ub.exp - bias - mantBits);
    const mc = uc.exp === 0 ? uc.mant : (sigBit | uc.mant);
    const ec = uc.exp === 0 ? minSubShift : (uc.exp - bias - mantBits);

    const mp = ma * mb;
    const ep = ea + eb;
    const emin = ep < ec ? ep : ec;

    const pAligned = mp << BigInt(ep - emin);
    const cAligned = mc << BigInt(ec - emin);
    const sum = (prodSign ? -pAligned : pAligned) + (uc.sign ? -cAligned : cAligned);

    // Exact cancellation in RNE always yields +0.0
    if (sum === 0n) return 0;

    const resSign = sum < 0n ? 1 : 0;
    const mag = sum < 0n ? -sum : sum;
    const bitLen = mag.toString(2).length;

    const shiftNormal = bitLen - (mantBits + 1);
    const shiftSub = minSubShift - emin;
    const shift = shiftNormal > shiftSub ? shiftNormal : shiftSub;

    let q;
    if (shift <= 0) {
        q = mag << BigInt(-shift);
    } else {
        const s = BigInt(shift);
        q = mag >> s;
        const rem = mag & ((1n << s) - 1n);
        const half = 1n << (s - 1n);
        if (rem > half || (rem === half && (q & 1n) === 1n)) {
            q += 1n;
        }
    }

    let scaleExp = emin + shift;
    const carryLimit = sigBit << 1n;
    if (q >= carryLimit) {
        q >>= 1n;
        scaleExp += 1;
    }

    if (q === 0n) return resSign ? -0 : 0;
    if (scaleExp === minSubShift && q < sigBit) {
        return pack(resSign, 0, q);
    }
    const unbiasedExp = scaleExp + mantBits;
    if (unbiasedExp > maxNormalExp) {
        return resSign ? -Infinity : Infinity;
    }
    return pack(resSign, unbiasedExp + bias, q & (sigBit - 1n));
}

function fromPtr(p) {
    return typeof p === 'bigint' ? Number(p) : (p >>> 0);
}

function toPtr(p) {
    return isWasm64 ? BigInt(p) : (p | 0);
}

function ensureHeap(needBytes) {
    if (heapBase === 0) {
        heapBase = memory.buffer.byteLength;
        heapPtr = heapBase;
        heapLimit = heapBase;
    }
    while (heapPtr + needBytes > heapLimit) {
        const growPages = Math.max(16, Math.ceil((heapPtr + needBytes - heapLimit) / 65536));
        memory.grow(Number(growPages));
        heapLimit = memory.buffer.byteLength;
    }
}

function readCString(ptr) {
    const mem = u8();
    const base = fromPtr(ptr);
    let end = base;
    while (end < mem.length && mem[end] !== 0) end++;
    return Buffer.from(mem.subarray(base, end)).toString('utf8');
}

function formatPrintf(fmtPtr, vaPtr) {
    const fmt = readCString(fmtPtr);
    const view = dv();
    const slotSz = isWasm64 ? 8 : 4;
    let cur = fromPtr(vaPtr);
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
        const is64Int = (lenMod === 'll') || (isWasm64 && (lenMod === 'l' || lenMod === 'z'));
        let piece = '';
        if (spec === 'd' || spec === 'i') {
            if (is64Int) {
                const v = view.getBigInt64(cur, true); cur += 8;
                piece = (plus && v >= 0n ? '+' : '') + v.toString();
            } else {
                const v = view.getInt32(cur, true); cur += slotSz;
                piece = (plus && v >= 0 ? '+' : '') + v.toString();
            }
        } else if (spec === 'u') {
            if (is64Int) {
                const v = view.getBigUint64(cur, true); cur += 8;
                piece = v.toString();
            } else {
                const v = view.getUint32(cur, true); cur += slotSz;
                piece = v.toString();
            }
        } else if (spec === 'x' || spec === 'X') {
            if (is64Int) {
                const v = view.getBigUint64(cur, true); cur += 8;
                piece = v.toString(16);
            } else {
                const v = view.getUint32(cur, true); cur += slotSz;
                piece = v.toString(16);
            }
            if (spec === 'X') piece = piece.toUpperCase();
        } else if (spec === 'p') {
            if (isWasm64) {
                const v = view.getBigUint64(cur, true); cur += 8;
                piece = '0x' + v.toString(16);
            } else {
                const v = view.getUint32(cur, true); cur += 4;
                piece = '0x' + v.toString(16);
            }
        } else if (spec === 'c') {
            const v = view.getInt32(cur, true); cur += slotSz;
            piece = String.fromCharCode(v & 0xFF);
        } else if (spec === 's') {
            const p = isWasm64 ? Number(view.getBigUint64(cur, true)) : view.getUint32(cur, true);
            cur += slotSz;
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
        process.stdout.write(Buffer.from([Number(c) & 0xFF]));
        return Number(c) & 0xFF;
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
        const dst = fromPtr(dstPtr);
        const limit = Number(cap) >>> 0;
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
        const dst = fromPtr(dstPtr);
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
        return toPtr(p);
    },
    calloc(nmemb, sz) {
        const n = Math.max(1, (Number(nmemb) >>> 0) * (Number(sz) >>> 0));
        const aligned = (n + 15) & ~15;
        ensureHeap(aligned);
        const p = heapPtr;
        heapPtr += aligned;
        u8().fill(0, p, p + aligned);
        allocSizes.set(p, n);
        return toPtr(p);
    },
    realloc(ptr, sz) {
        const p = fromPtr(ptr);
        const n = Math.max(1, Number(sz) >>> 0);
        if (p === 0) return envBase.malloc(n);
        const oldN = allocSizes.get(p) || 0;
        const np = fromPtr(envBase.malloc(n));
        const copyN = Math.min(oldN, n);
        if (copyN > 0) u8().copyWithin(np, p, p + copyN);
        return toPtr(np);
    },
    free(_ptr) {},
    memcpy(dst, src, n) {
        const d = fromPtr(dst), s = fromPtr(src), len = Number(n) >>> 0;
        if (len > 0) u8().copyWithin(d, s, s + len);
        return toPtr(d);
    },
    memmove(dst, src, n) {
        const d = fromPtr(dst), s = fromPtr(src), len = Number(n) >>> 0;
        if (len > 0) u8().copyWithin(d, s, s + len);
        return toPtr(d);
    },
    memset(dst, c, n) {
        const d = fromPtr(dst), len = Number(n) >>> 0;
        if (len > 0) u8().fill(Number(c) & 0xFF, d, d + len);
        return toPtr(d);
    },
    memcmp(a, b, n) {
        const mem = u8();
        const pa = fromPtr(a), pb = fromPtr(b), len = Number(n) >>> 0;
        for (let i = 0; i < len; ++i) {
            if (mem[pa + i] !== mem[pb + i]) return mem[pa + i] - mem[pb + i];
        }
        return 0;
    },
    strlen(p) {
        const mem = u8();
        const base = fromPtr(p);
        let i = base;
        while (i < mem.length && mem[i] !== 0) i++;
        const len = i - base;
        return isWasm64 ? BigInt(len) : (len | 0);
    },
    strcmp(a, b) {
        const mem = u8();
        let pa = fromPtr(a), pb = fromPtr(b);
        while (true) {
            const ca = mem[pa++], cb = mem[pb++];
            if (ca !== cb) return ca - cb;
            if (ca === 0) return 0;
        }
    },
    strncmp(a, b, n) {
        const mem = u8();
        let pa = fromPtr(a), pb = fromPtr(b), len = Number(n) >>> 0;
        for (let i = 0; i < len; ++i) {
            const ca = mem[pa + i], cb = mem[pb + i];
            if (ca !== cb) return ca - cb;
            if (ca === 0) return 0;
        }
        return 0;
    },
    strcpy(dst, src) {
        const mem = u8();
        const baseD = fromPtr(dst);
        let d = baseD, s = fromPtr(src);
        while (true) {
            const c = mem[s++];
            mem[d++] = c;
            if (c === 0) break;
        }
        return toPtr(baseD);
    },
    exit(code) { throw new ExitSignal(Number(code)); },
    _exit(code) { throw new ExitSignal(Number(code)); },
    abort() { throw new ExitSignal(134); },
    fabs: Math.abs,
    fabsf(x) { return Math.fround(Math.abs(Math.fround(x))); },
    sqrt: Math.sqrt,
    sqrtf(x) { return Math.fround(Math.sqrt(Math.fround(x))); },
    floor: Math.floor,
    floorf(x) { return Math.fround(Math.floor(Math.fround(x))); },
    ceil: Math.ceil,
    ceilf(x) { return Math.fround(Math.ceil(Math.fround(x))); },
    trunc: Math.trunc,
    truncf(x) { return Math.fround(Math.trunc(Math.fround(x))); },
    round: ieeeRound,
    roundf: ieeeRoundF32,
    fma(a, b, c) { return ieeeFma(a, b, c, false); },
    fmaf(a, b, c) { return ieeeFma(a, b, c, true); },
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
        const s = fromPtr(srcPtr), o = fromPtr(outPtr);
        u8().copyWithin(o, s, s + 16);
    },
    __pir_atomic_store_16(dstPtr, valPtr) {
        const d = fromPtr(dstPtr), v = fromPtr(valPtr);
        u8().copyWithin(d, v, v + 16);
    },
    __pir_atomic_rmw_16(op, dstPtr, valPtr, outPtr) {
        const view = dv();
        const d = fromPtr(dstPtr), v = fromPtr(valPtr), o = fromPtr(outPtr);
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
        const d = fromPtr(dstPtr), e = fromPtr(expPtr), s = fromPtr(desPtr), o = fromPtr(outPtr);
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
    const o = fromPtr(outPtr);
    view.setBigUint64(o, r & mask64, true);
    view.setBigUint64(o + 8, (r >> 64n) & mask64, true);
}

// Build dynamic import object matching all declared "env" and/or WASI imports
const imports = {};
let wasi = null;
if (isWasi) {
    wasi = new WASI({ version: 'preview1', returnOnExit: true });
    Object.assign(imports, wasi.getImportObject());
}

for (const imp of WebAssembly.Module.imports(mod)) {
    if (imp.module === 'env' && imp.kind === 'function') {
        if (!imports.env) imports.env = {};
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

if (isWasi) {
    try {
        const rc = wasi.start(instance);
        process.exit((rc | 0) & 0xFF);
    } catch (e) {
        if (e instanceof ExitSignal) {
            process.exit(e.code);
        }
        if (e instanceof WebAssembly.RuntimeError) {
            process.exit(132);
        }
        console.error(e);
        process.exit(1);
    }
}

const mainFn = instance.exports.main;
if (typeof mainFn !== 'function') {
    console.error('Wasm module has no exported main() function');
    process.exit(3);
}

try {
    const ret = mainFn.length === 0 ? mainFn() : (isWasm64 ? mainFn(0, 0n) : mainFn(0, 0));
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
