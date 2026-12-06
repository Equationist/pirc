/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * ISO/IEC 9899:2018 (C17) §6.8.4.1 — Declaration in if() condition is a C2y extension.
 */
int main(void) {
    if (int x = 1)
        return 0;
    return 1;
}
