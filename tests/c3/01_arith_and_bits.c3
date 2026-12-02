module test01;

extern fn int printf(char* fmt, ...);

fn int main()
{
	int a = 42;
	int b = -17;
	int sum = a + b;
	int diff = a - b;
	int prod = a * b;
	int quot = a / 5;
	int rem = a % 5;

	uint u = 0x12345678u;
	uint bs = $$bswap(u);
	uint br = $$bitreverse(0x80000001u);
	uint lz = $$clz(0x00010000u);
	uint tz = $$ctz(0x00010000u);
	uint pc = $$popcount(0x55AA33CCu);

	int ovf_res = 0;
	bool ovf1 = $$overflow_add(2147483647, 1, &ovf_res);
	bool ovf2 = $$overflow_add(100, 200, &ovf_res);
	int sat1 = $$sat_add(2147483640, 100);
	int sat2 = $$sat_sub(-2147483640, 100);
	int sat3 = $$sat_mul(1000000, 1000000);
	uint usat = $$sat_sub(5u, 20u);

	int128 big_a = (int128)1000000000000 * (int128)1000000;
	int128 big_b = big_a / (int128)1000000000;
	long big_lo = (long)big_b;

	printf("arith: %d %d %d %d %d\n", sum, diff, prod, quot, rem);
	printf("bits: %x %x %u %u %u\n", bs, br, lz, tz, pc);
	printf("ovf: %d %d %d\n", ovf1 ? 1 : 0, ovf2 ? 1 : 0, ovf_res);
	printf("sat: %d %d %d %u\n", sat1, sat2, sat3, usat);
	printf("i128: %lld\n", (long)big_lo);
	return 0;
}
