# PIRC Scientific Benchmark Suite

A representative, multi-language, multi-target benchmark suite designed to guide and validate compiler optimizations across PIRC's integrated frontends and backends without overfitting to ad-hoc synthetic microkernels.

## Design Principles

1. **Active vs. Held-Out Split:** This suite serves as PIRC's *active* optimization benchmark suite. **Embench-IoT** and **Polybench/C** remain strictly held-out evaluation suites so compiler optimizations can be validated on unseen workloads.
2. **Real-World Workload Distribution:** Workloads span distinct compiler stress axes (compression bitstreams, DOM/XPath parsing, bytecode VMs & GC, cryptography, dense & sparse numerical linear algebra, FFTs, nonlinear solvers, aerospace EKF/control, BITSET dataflow, gate-level simulation, and embedded DSP/RTOS/OTA firmware).
3. **Statistical & Correctness Rigor:**
   * All ratios are aggregated via **geometric mean** normalized to Clang/Flang or GCC (`100.0%` = parity, higher = faster).
   * Every run verifies deterministic output checksums across all compilers.
   * **Code size** (`.text` / `.text+.rodata` bytes) and **peak stack bytes** (embedded) are recorded alongside execution time / exact cycle counts.

## Suite Matrix

### 1. Mainframe / Server / Desktop (`x86_64` & `AArch64`)
* **C (`mainframe_c/`)** — `cc-pir + pirc` vs. **Clang** and **GNU GCC** (9 diverse, mostly small real-world libraries):
  * `zlib` (1.3.1 — DEFLATE/inflate on mixed 512 KiB corpus + Adler32/CRC32)
  * `lz4` (1.10.0 — high-speed block compress + decompress)
  * `monocypher` (4.0.2 — XChaCha20-Poly1305 AEAD, BLAKE2b, X25519)
  * `lua` (5.4.7 — ANSI C bytecode VM, GC, tables, string patterns, numerics)
  * `cblas` (Reference C BLAS `dgemm`/`sgemm`/`dgemv`/`dtrsm`/`daxpy`/`ddot`, paired 1-to-1 with Fortran BLAS)
  * `yyjson` (0.10.0 — single-file JSON parser, DOM traversal, serializer)
  * `xxhash` (0.8.2 — XXH64 + XXH3-64/128 portable scalar hashing)
  * `kissfft` (131.1.0 — mixed-radix 2/3/4/5 complex & real FFT, paired with F77 `fftpack`)
  * `libxml2` (2.12.9 — XML DOM parse, tree traversal, attribute lookup, XPath)
* **Fortran 77 (`mainframe_f77/`)** — `f77-pir + pirc` vs. **Flang** and **gfortran**:
  * `f77_blas` (Netlib Reference BLAS L1/L2/L3, paired 1-to-1 with `cblas`)
  * `f77_linpack` (Netlib LINPACK `DGEFA`/`DGESL` + EISPACK `TQL2`)
  * `f77_fftpack` (Netlib FFTPACK mixed-radix 2/3/4/5 complex & real FFT)
  * `f77_minpack` (Netlib MINPACK `LMDIF1` Levenberg-Marquardt nonlinear least squares)
  * `f77_sparskit` (SPARSKIT-style CSR SpMV `AMUX` + Conjugate Gradient on 2D Poisson PDE)

### 2. Secondary Languages (vs. GCC)
* **Ada 83 (`secondary_ada83/`)** — `ada-pir + pirc` vs. **GNAT (`-gnat83`)**:
  * `01_booch_containers` (Booch-style generic bounded heap + open-addressed map)
  * `02_avionics_ekf` (6-state Extended Kalman Filter + saturated 3-axis PID)
  * `03_telemetry_crc_lz` (CRC-16 telemetry framing + Ada 83 LZ77 codec)
  * `04_dense_lu_chol` (Dense LU with partial pivoting + Cholesky on unconstrained 2D arrays)
* **Modula-2 PIM4 (`secondary_m2/`)** — `m2-pir + pirc` vs. **GNU Modula-2 (`gm2 -fpim4`)**:
  * `01_compiler_front` (MacMETH/Coco-R-style scanner, recursive-descent parser & symbol table)
  * `02_bitset_dataflow` (CFG backward liveness fixed-point solver using `BITSET`)
  * `03_lzw_codec` (LZW dictionary compressor + decompressor)
  * `04_numlib_fft_lu` (ETH `NumLib`-style dense LU + radix-2 FFT using open arrays)
* **Algol 68RS (`secondary_a68/`)** — `a68-pir + pirc` vs. **GCC `ga68`** (when installed; else `-O0` vs `-O2` vs `-O3`):
  * `01_nag_lu_cheb` (NAG-style `[,]REAL` LU solver + Clenshaw Chebyshev evaluation)
  * `02_compl_fft` (Complex radix-2 FFT using built-in `COMPL` mode)
  * `03_adaptive_quad` (Adaptive Simpson quadrature with `PROC (REAL) REAL` closures)
  * `04_ella_sim` (DRA/RSRE ELLA-style gate-level circuit simulator using `UNION`/`CASE`/`STRUCT`)

### 3. Embedded C — 7 Targets with Exact Cycle Counts (`embedded_c/`)
Benchmarks 6 real freestanding MCU workloads (`01_dsp_fir_iir`, `02_dsp_fft_imu`, `03_crypto_chacha_sha`, `04_proto_crc_cbor`, `05_ota_lz_compress`, `06_rtos_gui_ctrl`) comparing `cc-pir + pirc` against **Clang** (all 7 targets) and **`arm-none-eabi-gcc`** (Cortex-M4F & Cortex-M0):

| Target | Triple | Cycle Simulator | Architecture Model |
|---|---|---|---|
| `cortex-m4f` | `thumbv7em-none-eabihf` | `sim/cm4_cycle_sim.c` | ARM DDI 0439B + FPv4-SP |
| `cortex-m0` | `thumbv6m-none-eabi` | `../benchmarks_embedded/cm0_cycle_sim.c` | ARMv6-M DDI 0432C §3.3.1 |
| `rv32imac` | `riscv32imac-unknown-elf` | `../benchmarks_embedded/rv_cycle_sim.c` | 5-stage in-order, soft-FP + RVC |
| `rv32imafc` | `riscv32imafc-unknown-elf` | `../benchmarks_embedded/rv_cycle_sim.c` | 5-stage in-order, HW `f32` + RVC |
| `rv32ec` | `riscv32ec-unknown-elf` | `../benchmarks_embedded/rv_cycle_sim.c` | 5-stage in-order, 16-reg RVC |
| `avr` | `avr-unknown-elf` | `sim/avr_cycle_sim.c` | ATmega1280 DS40002198A |
| `msp430` | `msp430-unknown-elf` | `sim/msp430_cycle_sim.c` | TI MSP430 SLAU144J |

## Usage

```sh
# Run everything (or individual suites via Make)
make bench-all
make bench-mainframe-c
make bench-mainframe-f77
make bench-secondary
make bench-embedded

# Or invoke the unified runner directly with filters (all suites default to OPT=-O3; pass OPT=-O2 to compare):
./tests/bench_suite/run_all.sh [all|mainframe|secondary|embedded]
ARCH=x86_64 CAPS=x86-64-v3 ./tests/bench_suite/mainframe_c/run_mainframe_c.sh
OPT=-O2 TARGETS="cortex-m4f rv32imafc avr msp430" ./tests/bench_suite/embedded_c/run_embedded_c.sh
```
