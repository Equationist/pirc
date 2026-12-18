module test20;

extern fn int printf(char* fmt, ...);

fn int main()
{
	/* Bug #11: Float atomic fetch_{add,sub,min,max} */
	float af = 10.5f;
	float f_old1 = $$atomic_fetch_add(&af, 2.25f, false, 6, 4);
	float f_old2 = $$atomic_fetch_sub(&af, 0.75f, false, 6, 4);
	float f_old3 = $$atomic_fetch_max(&af, 20.0f, false, 6, 4);
	float f_old4 = $$atomic_fetch_min(&af, 5.5f, false, 6, 4);

	double ad = 100.0;
	double d_old1 = $$atomic_fetch_add(&ad, 25.5, false, 6, 8);
	double d_old2 = $$atomic_fetch_sub(&ad, 5.5, false, 6, 8);
	double d_old3 = $$atomic_fetch_min(&ad, 50.25, false, 6, 8);
	double d_old4 = $$atomic_fetch_max(&ad, 75.75, false, 6, 8);

	float16 ah = (float16)4.0;
	float16 h_old = $$atomic_fetch_add(&ah, (float16)1.5, false, 6, 2);

	printf("fatomic: %.2f %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f %.2f | %.1f %.1f\n",
	       (double)f_old1, (double)f_old2, (double)f_old3, (double)f_old4, (double)af,
	       d_old1, d_old2, d_old3, d_old4, ad,
	       (double)h_old, (double)ah);

	/* Bug #13: Atomic fetch inc_wrap / dec_wrap */
	uint uw = 2;
	uint iw1 = $$atomic_fetch_inc_wrap(&uw, 3u, false, 6, 4);
	uint iw2 = $$atomic_fetch_inc_wrap(&uw, 3u, false, 6, 4);
	uint iw3 = $$atomic_fetch_inc_wrap(&uw, 3u, false, 6, 4);
	uint dw1 = $$atomic_fetch_dec_wrap(&uw, 3u, false, 6, 4);
	uint dw2 = $$atomic_fetch_dec_wrap(&uw, 3u, false, 6, 4);
	printf("wrap: %u %u %u %u %u %u\n", iw1, iw2, iw3, dw1, dw2, uw);

	/* Bug #12: Vector libm builtins (native float[<4>], double[<2>], and non-native float[<3>]) */
	float[<4>] vf4 = { 0.0f, 1.0f, 2.0f, 4.0f };
	float[<4>] vcos = $$cos(vf4);
	float[<4>] vsin = $$sin(vf4);
	float[<4>] vpow = $$pow(vf4, (float[<4>]){ 2.0f, 3.0f, 3.0f, 0.5f });
	float[<4>] vcp  = $$copysign(vf4, (float[<4>]){ -1.0f, 1.0f, -1.0f, 1.0f });
	float[<4>] vpi  = $$pow_int((float[<4>]){ 2.0f, 3.0f, 4.0f, 5.0f }, 2);

	float[<3>] vf3 = { 0.0f, 1.0f, 2.0f };
	float[<3>] v3exp = $$exp(vf3);
	float[<3>] v3cp  = $$copysign(vf3, (float[<3>]){ 1.0f, -1.0f, -1.0f });

	/* Bug #13: exp10 (scalar & vector) */
	double e10_s = $$exp10(3.0);
	double[<2>] e10_v = $$exp10((double[<2>]){ 1.0, 2.0 });

	printf("vlibm: %.3f %.3f %.2f %.2f %.1f %.1f | %.3f %.1f | %.1f %.1f %.1f\n",
	       (double)vcos[0], (double)vsin[0], (double)vpow[2], (double)vpow[3],
	       (double)vcp[2], (double)vpi[3],
	       (double)v3exp[0], (double)v3cp[1],
	       e10_s, e10_v[0], e10_v[1]);

	/* Bug #13: masked_load & masked_store */
	int[4] mem = { 10, 20, 30, 40 };
	bool[<4>] lmask = { true, false, true, false };
	int[<4>] pass = { -1, -2, -3, -4 };
	int[<4>] loaded = $$masked_load((int[<4>]*)&mem[0], lmask, pass, 4);

	int[4] dst = { 1, 2, 3, 4 };
	bool[<4>] smask = { false, true, false, true };
	$$masked_store((int[<4>]*)&dst[0], (int[<4>]){ 99, 88, 77, 66 }, smask, 4);
	printf("masked: %d %d %d %d | %d %d %d %d\n",
	       loaded[0], loaded[1], loaded[2], loaded[3],
	       dst[0], dst[1], dst[2], dst[3]);

	/* Bug #13: gather & scatter (with null pointer in masked-off lane!) */
	int[4] pool = { 100, 200, 300, 400 };
	int*[<4>] g_ptrs = { &pool[3], null, &pool[1], null };
	bool[<4>] g_mask = { true, false, true, false };
	int[<4>] g_res = $$gather(g_ptrs, g_mask, (int[<4>]){ 0, 55, 0, 66 }, 4);

	int[4] out_pool = { 1, 2, 3, 4 };
	int*[<4>] s_ptrs = { null, &out_pool[2], null, &out_pool[0] };
	bool[<4>] s_mask = { false, true, false, true };
	$$scatter(s_ptrs, (int[<4>]){ 111, 222, 333, 444 }, s_mask, 4);
	printf("gatscat: %d %d %d %d | %d %d %d %d\n",
	       g_res[0], g_res[1], g_res[2], g_res[3],
	       out_pool[0], out_pool[1], out_pool[2], out_pool[3]);

	/* Bug #13: matrix_transpose (2x3 column-major -> 3x2) & matrix_mul ((2x3)*(3x2) -> 2x2) */
	float[<6>] m_a = { 1.0f, 4.0f, 2.0f, 5.0f, 3.0f, 6.0f }; /* col0=[1,4], col1=[2,5], col2=[3,6] */
	float[<6>] m_at = $$matrix_transpose(m_a, 2, 3);
	float[<6>] m_b = { 7.0f, 8.0f, 9.0f, 10.0f, 11.0f, 12.0f }; /* 3x2: col0=[7,8,9], col1=[10,11,12] */
	float[<4>] m_prod = $$matrix_mul(m_a, m_b, 2, 3, 2);
	printf("mat: %.0f %.0f %.0f %.0f %.0f %.0f | %.0f %.0f %.0f %.0f\n",
	       (double)m_at[0], (double)m_at[1], (double)m_at[2],
	       (double)m_at[3], (double)m_at[4], (double)m_at[5],
	       (double)m_prod[0], (double)m_prod[1], (double)m_prod[2], (double)m_prod[3]);

	return 0;
}
