#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Unified orchestrator for the PIRC Scientific Benchmark Suite.
# Usage:
#   ./tests/bench_suite/run_all.sh [all|mainframe|secondary|embedded|embedded-frontends]

set -euo pipefail

SUITE_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
MODE="${1:-all}"

case "$MODE" in
    all)
        "$SUITE_DIR/mainframe_c/run_mainframe_c.sh"
        "$SUITE_DIR/mainframe_f77/run_mainframe_f77.sh"
        "$SUITE_DIR/secondary_ada83/run_secondary_ada83.sh"
        "$SUITE_DIR/secondary_m2/run_secondary_m2.sh"
        "$SUITE_DIR/secondary_a68/run_secondary_a68.sh"
        "$SUITE_DIR/embedded_c/run_embedded_c.sh"
        "$ROOT/tests/embedded_frontends/run_embedded_frontends.sh"
        ;;
    mainframe)
        "$SUITE_DIR/mainframe_c/run_mainframe_c.sh"
        "$SUITE_DIR/mainframe_f77/run_mainframe_f77.sh"
        ;;
    secondary)
        "$SUITE_DIR/secondary_ada83/run_secondary_ada83.sh"
        "$SUITE_DIR/secondary_m2/run_secondary_m2.sh"
        "$SUITE_DIR/secondary_a68/run_secondary_a68.sh"
        ;;
    embedded)
        "$SUITE_DIR/embedded_c/run_embedded_c.sh"
        "$ROOT/tests/embedded_frontends/run_embedded_frontends.sh"
        ;;
    embedded-frontends)
        "$ROOT/tests/embedded_frontends/run_embedded_frontends.sh"
        ;;
    *)
        echo "Usage: $0 [all|mainframe|secondary|embedded|embedded-frontends]" >&2
        exit 2
        ;;
esac
