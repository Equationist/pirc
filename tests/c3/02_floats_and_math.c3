module test02;

extern fn int printf(char* fmt, ...);

fn int main()
{
	double x = 9.0;
	double y = 2.5;
	double s = $$sqrt(x);
	double f = $$fma(x, y, 1.5);
	double fl = $$floor(3.7);
	double ce = $$ceil(3.2);
	double tr = $$trunc(-3.9);
	double rd = $$round(3.5);
	double ab = $$abs(-12.25);
	double mn = $$min(x, y);
	double mx = $$max(x, y);

	float fx = 16.0f;
	float fs = $$sqrt(fx);
	double p = $$pow(2.0, 10.0);
	double c0 = $$cos(0.0);

	printf("basic: %.2f %.2f %.2f %.2f\n", x + y, x - y, x * y, x / y);
	printf("ops: %.2f %.2f %.2f %.2f %.2f %.2f %.2f\n", s, f, fl, ce, tr, rd, ab);
	printf("minmax: %.2f %.2f %.2f %.2f %.2f\n", mn, mx, (double)fs, p, c0);
	return 0;
}
