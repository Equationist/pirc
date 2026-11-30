// Test 11: Mutable globals (.data & .bss), pointer relocations in globals, threadlocal (TLS).

var g_counter: i32 = 10;
var g_zero_arr: [16]i32 = @splat(0);
threadlocal var tls_accum: i64 = 100;

const g_table = [_]i32{ 11, 22, 33, 44, 55 };
const g_ptr_to_elem: *const i32 = &g_table[3];

noinline fn bumpGlobals(delta: i32) i64 {
    g_counter += delta;
    g_zero_arr[5] += delta * 2;
    tls_accum += @as(i64, delta) * 3;
    return @as(i64, g_counter) + @as(i64, g_zero_arr[5]) + tls_accum;
}

export fn main() i32 {
    if (g_ptr_to_elem.* != 44) return 1;
    // After +5: g_counter=15, g_zero_arr[5]=10, tls_accum=115 -> sum = 140
    if (bumpGlobals(5) != 140) return 2;
    // After +3: g_counter=18, g_zero_arr[5]=16, tls_accum=124 -> sum = 158
    if (bumpGlobals(3) != 158) return 3;
    return 0;
}
