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
* **C (`mainframe_c/`)** — `cc-pir + pirc` vs. **Clang** and **GNU GCC** (15 widely deployed real-world libraries):
  * `zlib` (1.3.1 — DEFLATE/inflate on mixed 512 KiB corpus + Adler32/CRC32)
  * `lz4` (1.10.0 — high-speed block compress + decompress)
  * `bzip2` (1.0.8 — Burrows-Wheeler block sorting, MTF, canonical Huffman)
  * `zstd` (1.5.6 — FSE/ANS entropy coding + LZ77 + Huffman at levels 1 & 5)
  * `monocypher` (4.0.2 — XChaCha20-Poly1305 AEAD, BLAKE2b, X25519)
  * `lua` (5.4.7 — ANSI C bytecode VM, GC, tables, string patterns, numerics)
  * `sqlite3` (3.47.2 amalgamation — in-memory B-tree DB engine, SQL parser, VDBE VM, joins & aggregates)
  * `pcre2` (10.44 — regex compilation, NFA backtracking & DFA matching across log corpus)
  * `cblas` (Reference C BLAS `dgemm`/`sgemm`/`dgemv`/`dtrsm`/`daxpy`/`ddot`, paired 1-to-1 with Fortran BLAS)
  * `libbf` (2025-06-03 — Fabrice Bellard's arbitrary-precision library: Chudnovsky $\pi$ to 20,000 bits with NTT/FFT multiply, `bf_divrem`, `bf_sqrt`, `bf_pow`, base-10 conversion, large-integer GCD & modular exponentiation)
  * `yyjson` (0.10.0 — single-file JSON parser, DOM traversal, serializer)
  * `xxhash` (0.8.2 — XXH64 + XXH3-64/128 portable scalar hashing)
  * `kissfft` (131.1.0 — mixed-radix 2/3/4/5 complex & real FFT, paired with F77 `fftpack`)
  * `stb` (`stb_perlin`, `stb_image_write`, `stb_image`, `stb_dxt` — 3D Perlin synthesis, PNG/JPEG encode & decode, DXT5 texture compression)
  * `libxml2` (2.12.9 — XML DOM parse, tree traversal, attribute lookup, XPath)
* **Fortran 77 (`mainframe_f77/`)** — `f77-pir + pirc` vs. **Flang** and **gfortran** (9 Netlib / HPC scientific codes):
  * `f77_blas` (Netlib Reference BLAS L1/L2/L3, paired 1-to-1 with `cblas`)
  * `f77_linpack` (Netlib LINPACK `DGEFA`/`DGESL` + EISPACK `TQL2`)
  * `f77_fftpack` (Netlib FFTPACK mixed-radix 2/3/4/5 complex & real FFT)
  * `f77_minpack` (Netlib MINPACK `LMDIF1` Levenberg-Marquardt nonlinear least squares)
  * `f77_sparskit` (SPARSKIT-style CSR SpMV `AMUX` + Conjugate Gradient on 2D Poisson PDE)
  * `f77_quadpack` (Netlib QUADPACK `DQAGS` adaptive Gauss-Kronrod 21-point quadrature + Wynn epsilon extrapolation)
  * `f77_rkf45` (Netlib ODE `RKF45` adaptive Runge-Kutta-Fehlberg 4(5) integrator on Arenstorf 3-body orbit + Lorenz)
  * `f77_fitpack` (Netlib Dierckx FITPACK `CURFIT`/`SPLEV` smoothing cubic B-spline approximation & evaluation)
  * `f77_shallow` (NCAR Shallow-Water 2D atmospheric PDE finite-difference stencil with Asselin time filter)

### 2. Secondary Languages (vs. GCC)
* **Ada 83 (`secondary_ada83/`)** — `ada-pir + pirc` vs. **GNAT (`-gnat83`)** (7 workloads):
  * `01_booch_containers` (Booch-style generic bounded heap + open-addressed map)
  * `02_avionics_ekf` (6-state Extended Kalman Filter + saturated 3-axis PID)
  * `03_telemetry_crc_lz` (CRC-16 telemetry framing + Ada 83 LZ77 codec)
  * `04_dense_lu_chol` (Dense LU with partial pivoting + Cholesky on unconstrained 2D arrays)
  * `05_atc_radar_track` (Air Traffic Control 3D alpha-beta-gamma radar tracker + pairwise CPA conflict probe)
  * `06_arinc429_sched` (ARINC-429 32-bit avionics bus codec, odd parity, TMR sensor voting & cyclic executive)
  * `07_sparse_fem_cg` (Structural FEM 2D 9-point CSR sparse matrix assembly + Jacobi-preconditioned CG solver)
* **Modula-2 PIM4 (`secondary_m2/`)** — `m2-pir + pirc` vs. **GNU Modula-2 (`gm2 -fpim4`)** (7 workloads):
  * `01_compiler_front` (MacMETH/Coco-R-style scanner, recursive-descent parser & symbol table)
  * `02_bitset_dataflow` (CFG backward liveness fixed-point solver using `BITSET`)
  * `03_lzw_codec` (LZW dictionary compressor + decompressor)
  * `04_numlib_fft_lu` (ETH `NumLib`-style dense LU + radix-2 FFT using open arrays)
  * `05_btree_index` (Niklaus Wirth *Algorithms + Data Structures* B-Tree insert, split, lookup & ordered traversal)
  * `06_dijkstra_mst` (Dijkstra shortest paths + Prim MST network/PCB router with binary min-heap)
  * `07_lilith_raster` (ETH Lilith 1-bit `BITSET` scanline polygon rasterizer, Bresenham lines & circles)
* **Algol 68RS (`secondary_a68/`)** — `a68-pir + pirc` vs. **GCC `ga68`** (when installed; else `-O0` vs `-O2` vs `-O3`) (7 workloads):
  * `01_nag_lu_cheb` (NAG-style `[,]REAL` LU solver + Clenshaw Chebyshev evaluation)
  * `02_compl_fft` (Complex radix-2 FFT using built-in `COMPL` mode)
  * `03_adaptive_quad` (Adaptive Simpson quadrature with `PROC (REAL) REAL` closures)
  * `04_ella_sim` (DRA/RSRE ELLA-style gate-level circuit simulator using `UNION`/`CASE`/`STRUCT`)
  * `05_rk4_nbody_ode` (NAG-style RK4 gravitational N-body ODE integrator with custom `VEC3` operators `OP +`/`-`/`*`)
  * `06_sym_diff_eval` (Symbolic algebra expression differentiator & evaluator using `UNION`/`CASE` ASTs)
  * `07_sor_pde_2d` (2D elliptic Poisson PDE Red-Black SOR relaxation solver on `[,]REAL` grids)

### 3. Embedded C — 9 Targets with Exact Cycle Counts (`embedded_c/`)
Benchmarks 12 real freestanding MCU/embedded workloads comparing `cc-pir + pirc` against **Clang** (all 9 targets) and **`arm-none-eabi-gcc`** (Cortex-M4F, Cortex-M4 soft-FP, & Cortex-M0):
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
Benchmarks **12 bare-metal MCU kernels** (3 per language) across 4 targets (`cortex-m4f`, `cortex-m0`, `rv32imafc`, `rv32imac`), comparing `pirc` `-O0` vs `-O3` against bare-metal **GCC/GNAT 16 (`-O3`)** for Ada 83, **Flang + Clang (`-O3`)** for Fortran 77, **GCC 16 `gm2` (`-O3`)** for Modula-2, and **GCC 16 `ga68` (`-O3`)** for Algol 68:
* **Ada 83**: `ada_pid_ring` (3-axis Q12 PID + telemetry ring), `ada_can_crc` (CAN/ARINC-429 frame codec + CRC-16-CCITT + TMR voter), `ada_kalman_q12` (4-state fixed-point Q12 IMU attitude filter)
* **Fortran 77**: `f77_dsp_fir` (12-tap Q12 FIR + 4×4 state-space), `f77_biquad_fft` (single-precision `REAL` 4-stage biquad IIR + 32-pt radix-2 FFT), `f77_svpwm_lut` (Q15 sin LUT + Clarke/Park + SVPWM + 5-tap median)
* **Modula-2 PIM4**: `m2_rtos_cfg` (RTOS priority scheduler + `BITSET` CFG liveness), `m2_proto_modbus` (UART ring + COBS + Modbus-RTU CRC-16), `m2_flash_kv` (NOR-flash log-structured TLV KV store + GC)
* **Algol 68RS**: `a68_ella_net` (gate-level logic netlist simulator), `a68_dsp_lut` (Q12 FIR/IIR + NTC thermistor LUT + 5-tap median), `a68_fsm_heap` (RTOS timer binary heap + protocol FSM)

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
