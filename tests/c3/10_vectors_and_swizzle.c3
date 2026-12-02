module test10;

extern fn int printf(char* fmt, ...);

fn int main()
{
	int[<4>] a = { 1, 2, 3, 4 };
	int[<4>] b = { 10, 20, 30, 40 };
	int[<4>] c = a + b;
	int[<4>] d = a * (int[<4>])3;
	int[<4>] rev = c.wzyx;

	int rsum = $$reduce_add(c);
	int rmin = $$reduce_min(c);
	int rmax = $$reduce_max(c);

	float[<3>] f1 = { 1.0f, 2.0f, 3.0f };
	float[<3>] f2 = { 4.0f, 5.0f, 6.0f };
	float[<3>] f3 = f1 + f2;
	float fsum = $$reduce_fadd(f3, 0.0f);

	int[<4>] sw2 = $$swizzle2(a, b, 0, 5, 2, 7);

	printf("vec: %d %d %d %d\n", c[0], c[1], c[2], c[3]);
	printf("mul_rev: %d %d %d %d\n", d[3], rev[0], rev[1], rev[3]);
	printf("reduce: %d %d %d %.1f\n", rsum, rmin, rmax, (double)fsum);
	printf("sw2: %d %d %d %d\n", sw2[0], sw2[1], sw2[2], sw2[3]);
	return 0;
}
