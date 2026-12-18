module test19;

extern fn int printf(char* fmt, ...);

/* Bug #5: Global slice initializers */
int[] g_slice = { 11, 22, 33 };

struct SliceHolder
{
	int tag;
	int[] items;
}

SliceHolder g_holder = { 7, { 100, 200 } };

/* Bug #8: C3 typed & any varargs with trailing parameter after `...` */
fn int sum_with_tail(int head, int... nums, int tail = 100)
{
	int total = head;
	foreach (n : nums) total += n;
	return total + tail;
}

fn int count_any_with_tail(any... args, int bonus = 5)
{
	return (int)args.len * 10 + bonus;
}

/* Bug #9: Global &g_outer.anon_inner_field offset */
struct OuterAnon
{
	int pad0;
	struct
	{
		int pad1;
		int secret;
	}
	int tail;
}

OuterAnon g_outer = { 1, 2, 777, 4 };
int* g_secret_ptr = &g_outer.secret;

/* Bug #10: Bitstruct assignment eval order */
bitstruct Flags : uint
{
	uint low : 0..7;
	uint mid : 8..15;
}

int eval_log = 0;
Flags[2] g_flags_arr = { { 1, 2 }, { 3, 4 } };

fn Flags* pick_flags(int idx)
{
	eval_log = eval_log * 10 + 1;
	return &g_flags_arr[idx];
}

fn uint pick_rhs_and_bump(int* idx, uint v)
{
	eval_log = eval_log * 10 + 2;
	*idx = *idx + 1;
	return v;
}

fn uint pick_rhs(uint v)
{
	eval_log = eval_log * 10 + 2;
	return v;
}

/* Bug #14: @packed struct alignment */
struct PackedRec @packed
{
	char tag;
	int val;
	long big;
}

/* Bug #15: Slice/array equality on floats, float vectors, and nested slices */

fn int test_switch_nextcase(int start)
{
	int acc = 0;
	switch (start)
	{
		case 1:
			acc += 10;
			nextcase 3;
		case 2:
			acc += 20;
		case 3:
			acc += 30;
			nextcase 5;
		case 4:
			acc += 40;
		case 5:
			acc += 50;
		default:
			acc += 1;
	}
	return acc;
}

fn int test_foreach_labeled()
{
	int[4] a = { 1, 2, 3, 4 };
	int[3] b = { 10, 20, 30 };
	int sum = 0;
	foreach OUTER: (x : a)
	{
		foreach_r (i, y : b)
		{
			if (y == 20) continue;
			if (x == 3 && i == 0) break OUTER;
			sum += x * y;
		}
	}
	return sum;
}

fn int main()
{
	/* Bug #4: Switch nextcase expr & labeled foreach */
	printf("cf: %d %d %d\n", test_switch_nextcase(1), test_switch_nextcase(2), test_foreach_labeled());

	/* Bug #5: Global slice initializers */
	printf("gslice: %d %d %d %d %d %d %d\n",
	       (int)g_slice.len, g_slice[0], g_slice[1], g_slice[2],
	       g_holder.tag, (int)g_holder.items.len, g_holder.items[0] + g_holder.items[1]);

	/* Bug #6: Multi-component vector swizzle assignment */
	int[<4>] v4 = { 1, 2, 3, 4 };
	v4.yw = { 20, 40 };
	v4.xz += { 100, 300 };
	v4.xy = v4.yx;
	int[<3>] v3 = { 5, 6, 7 };
	v3.xz = { 50, 70 };
	v3.zy = v3.yz;
	printf("swiz: %d %d %d %d | %d %d %d\n",
	       v4[0], v4[1], v4[2], v4[3], v3[0], v3[1], v3[2]);

	/* Bug #7: Non-native vector ++/-- (no OOB stack read) */
	int[<3>] nv = { 10, 20, 30 };
	int[<3>] prev_inc = nv++;
	int[<3>] after_pre = ++nv;
	int[<3>] prev_dec = nv--;
	int[<3>] after_dec = --nv;
	printf("vecinc: %d %d %d | %d %d %d | %d %d %d | %d %d %d\n",
	       prev_inc[0], prev_inc[1], prev_inc[2],
	       after_pre[0], after_pre[1], after_pre[2],
	       prev_dec[0], prev_dec[1], prev_dec[2],
	       after_dec[0], after_dec[1], after_dec[2]);

	/* Bug #8: C3 varargs trailing parameter */
	int va1 = sum_with_tail(1, 2, 3, 4);
	int va2 = sum_with_tail(1, 2, 3, 4, tail: 500);
	int va3 = sum_with_tail(1, tail: 7);
	int x1 = 10;
	double x2 = 2.0;
	int va4 = count_any_with_tail(&x1, &x2);
	int va5 = count_any_with_tail(&x1, &x2, bonus: 9);
	printf("varargs: %d %d %d %d %d\n", va1, va2, va3, va4, va5);

	/* Bug #9: Global &g_outer.anon_inner_field */
	printf("anonptr: %d %d\n", *g_secret_ptr, (int)(g_secret_ptr - &g_outer.pad0));

	/* Bug #10: Bitstruct compound assignment eval order (LHS before RHS, evaluated once) */
	int bidx = 0;
	eval_log = 0;
	pick_flags(bidx).low += pick_rhs_and_bump(&bidx, 5);
	int log1 = eval_log;
	eval_log = 0;
	pick_flags(1).mid ^= pick_rhs(6);
	int log2 = eval_log;
	printf("bitord: %d %d %u %u %d %u\n", log1, bidx, g_flags_arr[0].low, g_flags_arr[1].low, log2, g_flags_arr[1].mid);

	/* Bug #14: @packed struct alignment */
	PackedRec[2] packed = { { 7, 100000, 1234567890123 }, { 9, -42, -9876543210 } };
	packed[0].val += 234;
	packed[1].big -= 10;
	printf("packed: %u %d %lld %u %d %lld\n",
	       (uint)packed[0].tag, packed[0].val, (long)packed[0].big,
	       (uint)packed[1].tag, packed[1].val, (long)packed[1].big);

	/* Bug #15: Slice & array equality on floats (+0/-0, NaN), float vectors, and nested slices */
	double[2] fa = { 0.0, 1.5 };
	double[2] fb = { -0.0, 1.5 };
	double[] sfa = fa[..];
	double[] sfb = fb[..];
	int flt_zero_eq = (sfa == sfb) ? 1 : 0;
	int flt_arr_eq = (fa == fb) ? 1 : 0;

	double nan_v = 0.0 / 0.0;
	double[1] fnan = { nan_v };
	double[] sfnan = fnan[..];
	int flt_nan_eq = (sfnan == sfnan) ? 1 : 0;

	float[<2>][2] fv1 = { { 0.0f, 2.5f }, { -0.0f, 3.0f } };
	float[<2>][2] fv2 = { { -0.0f, 2.5f }, { 0.0f, 3.0f } };
	float[<2>][] sfv1 = fv1[..];
	float[<2>][] sfv2 = fv2[..];
	int fvec_slice_eq = (sfv1 == sfv2) ? 1 : 0;

	int[2] r1 = { 1, 2 };
	int[2] r2 = { 1, 2 };
	int[2] r3 = { 1, 3 };
	int[][2] n1 = { r1[..], r2[..] };
	int[][2] n2 = { r2[..], r1[..] };
	int[][2] n3 = { r1[..], r3[..] };
	int[][] sn1 = n1[..];
	int[][] sn2 = n2[..];
	int[][] sn3 = n3[..];
	int nest_eq1 = (sn1 == sn2) ? 1 : 0;
	int nest_eq2 = (sn1 == sn3) ? 1 : 0;

	printf("sliceeq: %d %d %d %d %d %d\n", flt_zero_eq, flt_arr_eq, flt_nan_eq, fvec_slice_eq, nest_eq1, nest_eq2);
	return 0;
}
