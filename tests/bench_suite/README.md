# PIRC Scientific Benchmark Suite

A representative, multi-language, multi-target benchmark suite designed to guide and validate compiler optimizations across PIRC's integrated frontends and backends without overfitting to ad-hoc synthetic microkernels.

## Design Principles

1. **Active vs. Held-Out Split:** This suite serves as PIRC's *active* optimization benchmark suite. **Embench-IoT** and **Polybench/C** remain strictly held-out evaluation suites so compiler optimizations can be validated on unseen workloads.
2. **Real-World Workload Distribution (Mainframe vs. Microcontroller):**
   * **Mainframe / Server / Desktop** workloads exercise large dynamic working sets, multi-file C/Fortran libraries, B-tree databases, regex NFA/DFA engines, entropy & block-sorting compression, arbitrary-precision arithmetic, 2D image codecs, DOM/XPath parsing, bytecode VMs, and double-precision scientific solvers (dense/sparse linear algebra, FFT, quadrature, ODEs, B-splines, and 2D PDE stencils).
   * **Microcontroller / Embedded** workloads enforce zero-heap static SRAM budgets (fitting within AVR ATmega1280 8 KiB SRAM and MSP430 RAM), compact flash/ROM code size, tight stack depth, fixed-point (`int8`/`Q15`) DSP & motor control, CAN/Modbus bitfield framing, NOR-flash log-structured KV wear-leveling, TinyML int8 inference, zero-libc NMEA/AT ASCII parsing, and GF(2^8) Reed-Solomon FEC.
3. **Statistical & Correctness Rigor:**
   * All ratios are aggregated via **geometric mean** normalized to Clang/Flang or GCC (`100.0%` = parity, higher = faster).
   * Every run verifies deterministic output checksums across all compilers.
   * **Code size** (`.text` / `.text+.rodata` bytes) and **peak stack bytes** (embedded) are recorded alongside execution time / exact cycle counts.

## Suite Matrix

### 1. Mainframe / Server / Desktop (`x86_64` & `AArch64`)
* **C (`mainframe_c/`)** — `cc-pir + pirc` vs. **Clang** and **GNU GCC** (28 widely deployed permissive-licensed real-world libraries; supports `CAPS=baseline` generic SSE2, `CAPS=x86-64-v3`, `CAPS=x86-64-v4`, and `CAPS=native` on `x86_64`):
  * `zlib` (1.3.1, zlib — DEFLATE/inflate on mixed 512 KiB corpus + Adler32/CRC32)
  * `lz4` (1.10.0, BSD-2-Clause — high-speed block compress + decompress)
  * `bzip2` (1.0.8, bzip2 — Burrows-Wheeler block sorting, MTF, canonical Huffman)
  * `zstd` (1.5.6, BSD-3-Clause — FSE/ANS entropy coding + LZ77 + Huffman at levels 1 & 5)
  * `brotli` (1.1.0, MIT — Google web compression: LZ77 + 2nd-order context-modeled canonical Huffman + static dictionary)
  * `monocypher` (4.0.2, CC0/BSD-2-Clause — XChaCha20-Poly1305 AEAD, BLAKE2b, X25519)
  * `bearssl` (0.6, MIT — pure portable C99 TLS cryptography: constant-time bitsliced AES-128-GCM, SHA-256/512, RSA-1024 PKCS#1 sign/verify, NIST P-256 ECDSA)
  * `lua` (5.4.7, MIT — ANSI C bytecode VM, GC, tables, string patterns, numerics)
  * `duktape` (2.7.0, MIT — portable C89/C99 ECMAScript E5.1 VM, compiler, GC, JSON, RegExp)
  * `sqlite3` (3.47.2, Public Domain — in-memory B-tree DB engine, SQL parser, VDBE VM, joins & aggregates)
  * `pcre2` (10.44, BSD-3-Clause — regex compilation, NFA backtracking & DFA matching across log corpus)
  * `cblas` (MIT — Reference C BLAS `dgemm`/`sgemm`/`dgemv`/`dtrsm`/`daxpy`/`ddot`, paired 1-to-1 with Fortran BLAS)
  * `libbf` (2025-06-03, MIT — Fabrice Bellard's arbitrary-precision library: Chudnovsky $\pi$ to 20,000 bits with NTT/FFT multiply, `bf_divrem`, `bf_sqrt`, `bf_pow`, base-10 conversion, large-integer GCD & modular exponentiation)
  * `yyjson` (0.10.0, MIT — single-file JSON parser, DOM traversal, serializer)
  * `libyaml` (0.2.5, MIT — YAML 1.1 lexer, streaming event parser, DOM loader & emitter)
  * `cmark` (0.31.1, BSD-2-Clause — CommonMark Markdown parser, AST iterator, HTML & CommonMark renderer)
  * `xxhash` (0.8.2, BSD-2-Clause — XXH64 + XXH3-64/128 portable scalar hashing)
  * `kissfft` (131.1.0, BSD-3-Clause — mixed-radix 2/3/4/5 complex & real FFT, paired with F77 `fftpack`)
  * `stb` (MIT/PD — `stb_perlin`, `stb_image_write`, `stb_image`, `stb_dxt` — 3D Perlin synthesis, PNG/JPEG encode & decode, DXT5 texture compression)
  * `libpng` (1.6.44, PNG Reference Library License v2 — reference PNG RGBA encode + decode with Paeth/Sub/Up/Avg scanline filters + zlib)
  * `libxml2` (2.12.9, MIT — XML DOM parse, tree traversal, attribute lookup, XPath)
  * `qhull` (8.0.2, Qhull permissive — reentrant 3D convex hull & 3D Delaunay triangulation computational geometry)
  * `opus` (1.5.2, BSD-3-Clause — IETF RFC 6716 pure-C fixed-point audio codec: CELT MDCT/range-coder music + SILK VoIP speech LPC)
  * `zfp` (1.0.1, BSD-3-Clause — LLNL 3D floating-point array compression: 3D orthogonal block transforms, strided passes & bit-plane coding on `double`/`float` grids)
  * `btree` (0.6.4, MIT — `tidwall/btree.c` generic B-tree with `compare` function-pointer callbacks, constant element-size specialization, insert/get/delete/scan)
  * `picosat` (965, MIT — Armin Biere's pure-C CDCL SAT solver on phase-transition 3-SAT, pigeonhole UNSAT & graph coloring instances)
  * `plutovg` (1.0.0, MIT — pure-C99 2D vector graphics rasterizer: cubic/quadratic Bézier tessellation, linear/radial gradients & Porter-Duff RGBA compositing)
  * `dr_mp3` (`dr_libs`, MIT-0 — pure-C MPEG-1 Layer III decoder (`DR_MP3_NO_SIMD`): Huffman decoding, 36-pt IMDCT, joint stereo & polyphase QMF synthesis)
* **Fortran 77 (`mainframe_f77/`)** — `f77-pir + pirc` vs. **Flang** and **gfortran** (17 Netlib / HPC scientific libraries & codes):
  * `f77_blas` (Netlib Reference BLAS L1/L2/L3, paired 1-to-1 with `cblas`)
  * `f77_linpack` (Netlib LINPACK `DGEFA`/`DGESL` + EISPACK `TQL2`)
  * `f77_lapack` (Netlib LAPACK BSD-3-Clause blocked Level-3 BLAS Cholesky `DPOTRF`/`DPOTRS` + LU `DGETRF`/`DGETRS`)
  * `f77_eispack` (Netlib EISPACK Golub-Reinsch `SVD` + unsymmetric QR eigensolver `BALANC`/`ELMHES`/`ELTRAN`/`HQR2`/`BALBAK`)
  * `f77_fftpack` (Netlib FFTPACK mixed-radix 2/3/4/5 complex & real FFT)
  * `f77_minpack` (Netlib MINPACK `LMDIF1` Levenberg-Marquardt nonlinear least squares)
  * `f77_lbfgs` (Netlib Jorge Nocedal `LBFGS` large-scale limited-memory BFGS quasi-Newton unconstrained optimization)
  * `f77_sparskit` (SPARSKIT-style CSR SpMV `AMUX` + Conjugate Gradient on 2D Poisson PDE)
  * `f77_quadpack` (Netlib QUADPACK `DQAGS` adaptive Gauss-Kronrod 21-point quadrature + Wynn epsilon extrapolation)
  * `f77_rkf45` (Netlib ODE `RKF45` adaptive Runge-Kutta-Fehlberg 4(5) integrator on Arenstorf 3-body orbit + Lorenz)
  * `f77_odepack` (Netlib LLNL Alan Hindmarsh `DLSODE` stiff BDF ODE solver with dense Jacobian & Newton iteration on Robertson kinetics + stiff Van der Pol)
  * `f77_fitpack` (Netlib Dierckx FITPACK `CURFIT`/`SPLEV` smoothing cubic B-spline approximation & evaluation)
  * `f77_fishpack` (Netlib NCAR Swarztrauber & Sweet `HWSCRT`/`GENBUN` direct 2D elliptic Helmholtz/Poisson PDE solver via cyclic reduction)
  * `f77_shallow` (NCAR Shallow-Water 2D atmospheric PDE finite-difference stencil with Asselin time filter)
  * `f77_slatec` (Netlib SLATEC `FNLIB` Wayne Fullerton double-precision special functions: Bessel J0/J1/Y0/Y1, Gamma, Erf/Erfc, Airy Ai)
  * `f77_fishpack3d` (Netlib NCAR FISHPACK `HW3CRT`/`POIS3D`/`POS3D1` direct 3D elliptic Helmholtz/Poisson PDE solver via FFT/cosine transforms + Thomas tridiagonal sweeps)
  * `f77_linpack_qr` (Netlib LINPACK `DPOFA`/`DPOSL` Cholesky & `DQRDC`/`DQRSL` column-pivoted Householder QR triangular factorizations)

### 2. Secondary Languages (vs. GCC)
* **Ada 83 (`secondary_ada83/`)** — `ada-pir + pirc` vs. **GNAT (`-gnat83`)** (11 upstream permissive-licensed Ada 83 libraries from the Public Ada Library / ASE2):
  * `ada_dlist` (Richard Conn 1988 SIMTEL20 `Double_List_With_Sort`, Public Domain — generic doubly-linked list & in-place list Quicksort)
  * `ada_stab` (Stanford Anna Compiler `Symbol_Table_Manager`, Geoffrey O. Mendal 1987, 3,083 LOC, Public Domain — generic scoped compiler symbol table)
  * `ada_kalle` (Kalle Utilities Library, Wasiliy W. Molostoff 1995, unrestricted free software — generic balanced AVL tree `B_Tree_Avl`, generic `Deque_Types`, and packed `Boolean_Set`)
  * `ada_nwg` (ISO/SIGAda Numerics Working Group `Generic_Real_Types`, Rolf Ebert 1992, Public Domain — ISO/IEC 11729-style generic vector & matrix algebra)
  * `ada_codywait` (USAF Whitaker & Eicholz `Generic_Math_Functions`, 1986, 1,856 LOC, Public Domain — Cody-Waite generic transcendental math library)
  * `ada_sort_search` (Stanford `Sort_Utilities` + `Search_Utilities`, Geoffrey O. Mendal 1985–88, Public Domain — generic Quicksort/Heapsort/Merge_Sort + binary search)
  * `ada_vstring` (Rational Software Corp `Vstring`, 1988–90, 17 units, MIT/X11-equivalent permissive — heap dynamic strings, assign/append/prepend, breakset scan, compare & hash)
  * `ada_lparse_gset` (Richard Conn `Line_Parser` 1988 + TI/Booch Ch. 15 `Set_Package` 1985, Public Domain — lexical token parser + generic set algebra)
  * `ada_occ` (The Aerospace Corporation 1992–93 MIL-STD-1750A Object Code Compression, Public Domain — space-borne ROM lossless pattern-token compressor/decompressor with nested generic `Compression_Primitives` → `Memory_Hash_Table`)
  * `ada_fft` (PAL/ASE2 `ada_fft`, Public Domain — Glassman general-N radix complex FFT on power-of-2 and mixed-radix sizes)
  * `ada_matrix` (PAL/ASE2 `matrix`, Roger Lee / Art Adamson 1984–91, Public Domain — dense matrix algebra, transpose, multiply & Gauss-Jordan inversion with complete pivoting)
* **Modula-2 PIM4 (`secondary_m2/`)** — `m2-pir + pirc` vs. **GNU Modula-2 (`gm2 -fpim4`)** (7 upstream permissive-licensed Modula-2 libraries):
  * `m2_cocktail_sets` (GMD Karlsruhe Cocktail `Sets`, Apache-2.0 — compiler arbitrary-size bitset algebra)
  * `m2_cocktail_rel` (GMD Karlsruhe Cocktail `Relation` + `Sets`, Apache-2.0 — directed-graph Warshall transitive closure & topological cycle detection)
  * `m2_cocktail_sort` (GMD Karlsruhe Cocktail `Sort`, Apache-2.0 — generic Quicksort with procedure-variable callbacks)
  * `m2_cocktail_lists` (GMD Karlsruhe Cocktail `Lists`, Apache-2.0 — generic pointer linked lists)
  * `m2_cocktail_idents` (GMD Karlsruhe Cocktail `Idents` + `StringM` + `DynArray` + `General`, Apache-2.0 — compiler identifier hash table & dynamic string arena)
  * `m2_ack_mathlib` (Vrije Universiteit ACK `Mathlib`, Ceriel Jacobs 1988, BSD-3-Clause — 15-KB pure Modula-2 polynomial transcendental math library)
  * `m2_ack_strings_conv` (Vrije Universiteit ACK `Strings` + `Conversions`, BSD-3-Clause — string manipulation & decimal/hex/octal radix formatting)
* **Algol 68RS (`secondary_a68/`)** — `a68-pir + pirc` (`-O0` vs `-O2` vs `-O3`) on 6 upstream permissive-licensed UK Defence Research Agency (DRA) Malvern Algol 68RS `ctrans` compiler & `liba68prel` prelude libraries (Crown Copyright 1984–1994, `LICENCE-DRA` permissive; strictly excludes GPL `examples/` and `qad/`):
  * `a68_dra_lookup` (DRA `ctrans` `src/lookup.a68`, 413 LOC — Algol 68RS compiler keyword & bold-tag lookup tables)
  * `a68_dra_denotations` (DRA `ctrans` `src/denotations.a68` + `incinstallation.a68` + `centities.a68` + `strops.a68`, 681 LOC — radix string conversion, literal denotation translation & C string control-char escaping)
  * `a68_dra_modes` (DRA `ctrans` `src/modes.a68` + `incmode.a68` + `incinstallation.a68` + `centities.a68` + `incvalue.a68` + `incenviron.a68`, 1,976 LOC — two-pass mutually-recursive structural mode table, layout/sizeof & C typedef/temporary emitter)
  * `a68_dra_putstrings` (DRA `liba68prel` `putstrings.a68` + `iobasics.a68` + `strops.a68`, 921 LOC — ELLA/Algol 68RS formatted channel transput & text layout engine)
  * `a68_dra_commandsyntax` (DRA `liba68prel` `commandreader.a68` + `commandsyntax.a68` + `putstrings.a68` + `messageproc.a68` + `iobasics.a68` + `strops.a68`, ~2,200 LOC — ELLA recursive-descent command language grammar & parser)
  * `a68_dra_msg_options` (DRA `liba68prel` `messageproc.a68` + `options.a68` + `osmessages.a68` + `iomessages.a68` + `strops.a68`, 759 LOC — structured diagnostic message formatter & bitset options algebra)

### 3. Embedded C — 9 Targets with Exact Cycle Counts (`embedded_c/`)
Benchmarks 20 real freestanding MCU/embedded workloads (12 embedded domain kernels + 8 upstream permissive-licensed zero-heap C libraries) comparing `cc-pir + pirc` against **Clang** (all 9 targets) and **`arm-none-eabi-gcc`** (Cortex-M4F, Cortex-M4 soft-FP, & Cortex-M0):
* `01_dsp_fir_iir` (CMSIS-DSP Q15 FIR + f32 Biquad IIR cascade)
* `02_dsp_fft_imu` (Radix-2 f32 FFT + Madgwick IMU sensor fusion + FOC PID)
* `03_crypto_chacha_sha` (RFC 8439 ChaCha20 + SHA-256 + AES-128)
* `04_proto_crc_cbor` (CRC-16-CCITT, nibble CRC-32, RFC 1071 LwIP checksum, CBOR codec)
* `05_ota_lz_compress` (Heatshrink-style small-window bit-packed LZSS OTA codec)
* `06_rtos_gui_ctrl` (Binary-heap RTOS timer queue, 1-bit OLED rasterizer, protocol FSM)
* `07_can_modbus_ringbuf` (Lockless ring buffer, COBS framing, CAN/J1939 bitfield signal codec, Modbus-RTU + CRC-16)
* `08_motor_svpwm_lut` (100% integer Q15 sin/cos LUT, Clarke/Park, 6-sector SVPWM, 5-tap median, NTC thermistor LUT, PI loop)
* `09_flash_kv_store` (LittleFS/NVS-style NOR-flash log-structured TLV KV store with CRC-8, GC compaction & wear leveling)
* `10_tinyml_int8_nn` (CMSIS-NN / TFLite-Micro int8 quantized 1D Conv + depthwise-separable Conv + FC inference)
* `11_nmea_at_base64` (Zero-libc GPS NMEA-0183 & cellular AT-command ASCII parser, fixed-point formatter & Base64 codec)
* `12_fec_reed_solomon` (GF(2^8) Reed-Solomon `RS(31,23)` Berlekamp-Massey/Chien/Forney FEC + Hamming(12,8) ECC)
* `13_heatshrink` (`atomicobject/heatshrink` 0.4.1, ISC — static zero-heap LZSS embedded streaming compression & decompression)
* `14_ascon_aead` (`ascon/ascon-c`, CC0-1.0 — NIST SP 800-232 lightweight IoT cryptography: Ascon-AEAD128 authenticated encryption + Ascon-Hash256)
* `15_jsmn_json` (`zserge/jsmn` 1.1.0, MIT — single-pass zero-malloc embedded JSON tokenizer on IoT telemetry payloads)
* `16_nanopb_proto` (`nanopb/nanopb` 0.4.9, zlib — zero-malloc embedded Protocol Buffers wire encoder & decoder)
* `17_libfixmath` (`PetteriAimonen/libfixmath`, MIT — Q16.16 fixed-point trigonometry, sqrt, exp/log & linear interpolation)
* `18_tiny_aes` (`kokke/tiny-AES-c` 1.0.0, Unlicense — freestanding AES-128 CBC & CTR block cipher)
* `19_tjpgdec` (ChaN `TJpgDec` R0.03, permissive BSD-1-clause — zero-heap MCU baseline JPEG decoder: 8×8 integer IDCT, Huffman decoding & RGB565 output)
* `20_qoi_codec` (`phoboslab/qoi`, MIT — zero-heap QOI lossless pixel encoder & decoder with 64-entry pixel hash table and run/diff/luma switches)

| Target | Triple | Cycle Simulator | Architecture Model |
|---|---|---|---|
| `cortex-m4f` | `thumbv7em-none-eabihf` | `sim/cm4_cycle_sim.c` | ARM DDI 0439B + FPv4-SP |
| `cortex-m4` | `thumbv7em-none-eabi` | `sim/cm4_cycle_sim.c` | ARM DDI 0439B, soft-FP Thumb-2 |
| `cortex-m0` | `thumbv6m-none-eabi` | `../benchmarks_embedded/cm0_cycle_sim.c` | ARMv6-M DDI 0432C §3.3.1 |
| `rv32imac` | `riscv32imac-unknown-elf` | `../benchmarks_embedded/rv_cycle_sim.c` | 5-stage in-order, soft-FP + RVC |
| `rv32imafc` | `riscv32imafc-unknown-elf` | `../benchmarks_embedded/rv_cycle_sim.c` | 5-stage in-order, HW `f32` + RVC |
| `rv32ec` | `riscv32ec-unknown-elf` | `../benchmarks_embedded/rv_cycle_sim.c` | 5-stage in-order, 16-reg RVC |
| `rv64gcv` | `riscv64-unknown-elf` (`--caps=rvv`) | `../benchmarks_embedded/rv_cycle_sim.c` | 5-stage in-order + RVV 1.0 (`VLEN=128`, `DLEN=128`) |
| `avr` | `avr-unknown-elf` | `sim/avr_cycle_sim.c` | ATmega1280 DS40002198A |
| `msp430` | `msp430-unknown-elf` | `sim/msp430_cycle_sim.c` | TI MSP430 SLAU144J |

### 4. Embedded Secondary Languages (`../embedded_frontends/`)
Benchmarks **20 bare-metal MCU kernels** (5 per language: 3 MCU control/DSP kernels + 2 upstream permissive-licensed libraries per language) across 4 targets (`cortex-m4f`, `cortex-m0`, `rv32imafc`, `rv32imac`), comparing `pirc` `-O0` vs `-O3` against bare-metal **GCC/GNAT 16 (`-O3`)** for Ada 83, **Flang + Clang (`-O3`)** for Fortran 77, **GCC 16 `gm2` (`-O3`)** for Modula-2, and **GCC 16 `ga68` (`-O3`)** for Algol 68:
* **Ada 83**: `ada_pid_ring` (3-axis Q12 PID + telemetry ring), `ada_can_crc` (CAN/ARINC-429 frame codec + CRC-16-CCITT + TMR voter), `ada_kalman_q12` (4-state fixed-point Q12 IMU attitude filter), `ada_sort_search` (Stanford `Sort_Utilities` + `Search_Utilities`, Public Domain — generic Quicksort/Heapsort & binary search), `ada_nwg_mat` (ISO/SIGAda `Generic_Real_Types`, Public Domain — single-precision matrix/vector algebra)
* **Fortran 77**: `f77_dsp_fir` (12-tap Q12 FIR + 4×4 state-space), `f77_biquad_fft` (single-precision `REAL` 4-stage biquad IIR + 32-pt radix-2 FFT), `f77_svpwm_lut` (Q15 sin LUT + Clarke/Park + SVPWM + 5-tap median), `f77_netlib_linpack` (Netlib single-precision LINPACK `SGEFA`/`SGESL` + BLAS, Public Domain), `f77_netlib_fft` (Netlib NCAR FFTPACK `RFFTI`/`RFFTF`/`RFFTB` mixed-radix 60-pt & 64-pt real FFT, Public Domain)
* **Modula-2 PIM4**: `m2_rtos_cfg` (RTOS priority scheduler + `BITSET` CFG liveness), `m2_proto_modbus` (UART ring + COBS + Modbus-RTU CRC-16), `m2_flash_kv` (NOR-flash log-structured TLV KV store + GC), `m2_cocktail_sort` (GMD Karlsruhe Cocktail `Sort`, Apache-2.0 — generic Quicksort), `m2_ack_mathlib` (Vrije Universiteit ACK `Mathlib`, BSD-3-Clause — polynomial transcendental math)
* **Algol 68RS**: `a68_ella_net` (gate-level logic netlist simulator), `a68_dsp_lut` (Q12 FIR/IIR + NTC thermistor LUT + 5-tap median), `a68_fsm_heap` (RTOS timer binary heap + protocol FSM), `a68_dra_lookup` (UK DRA Malvern `ctrans` `src/lookup.a68`, `LICENCE-DRA` — compiler keyword lookup tables), `a68_dra_options` (UK DRA Malvern `liba68prel` `options.a68` + `strops.a68`, `LICENCE-DRA` — bitset options algebra & string utilities)

## Usage

```sh
# Run everything (or individual suites via Make)
make bench-all
make bench-mainframe-c
make bench-mainframe-f77
make bench-secondary
make bench-embedded
make test-embedded-frontends

# Or invoke the unified runner directly with filters (all suites default to OPT=-O3; pass OPT=-O2 to compare):
./tests/bench_suite/run_all.sh [all|mainframe|secondary|embedded|embedded-frontends]
ARCH=x86_64 CAPS=x86-64-v3 ./tests/bench_suite/mainframe_c/run_mainframe_c.sh
OPT=-O2 TARGETS="cortex-m4f rv32imafc avr msp430" ./tests/bench_suite/embedded_c/run_embedded_c.sh
```
