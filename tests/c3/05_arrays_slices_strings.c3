module test05;

extern fn int printf(char* fmt, ...);

fn int sum_slice(int[] s)
{
	int total = 0;
	foreach (v : s) total += v;
	return total;
}

fn int main()
{
	int[6] a = { 10, 20, 30, 40, 50, 60 };
	int[] s1 = a[1..3];
	int[] s2 = a[2:3];
	int[] s3 = a[^2..];

	int[3] b = { 0, 0, 0 };
	b[..] = 7;
	int fill_sum = sum_slice(b[..]);

	int[3] c;
	c[..] = s1[..];
	bool eq1 = (c[..] == s1);
	bool eq2 = (c[..] == s2);

	foreach (&v : c)
	{
		*v += 1;
	}

	char[] msg = "hello";
	char[] msg2 = "hello";
	char[] msg3 = "world";

	printf("slices: %d %d %d %lld %lld\n", sum_slice(s1), sum_slice(s2), sum_slice(s3), (long)s1.len, (long)s3.len);
	printf("copy: %d %d %d %d %d %d\n", fill_sum, eq1 ? 1 : 0, eq2 ? 1 : 0, c[0], c[1], c[2]);
	printf("str: %lld %d %d %c\n", (long)msg.len, (msg == msg2) ? 1 : 0, (msg == msg3) ? 1 : 0, msg[4]);
	return 0;
}
