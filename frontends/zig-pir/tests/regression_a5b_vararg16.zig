// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// 16-bit target C variadic default promotion test (u8/i8 -> i16, u16/i16 kept as i16).

extern fn va_sink(tag: i16, ...) callconv(.c) i16;

export fn call_va16(a: i8, b: u8, c: i16, d: u16) callconv(.c) i16 {
    return va_sink(1, a, b, c, d);
}
