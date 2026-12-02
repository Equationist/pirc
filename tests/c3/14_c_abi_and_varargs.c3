module test14;

extern fn int printf(char* fmt, ...);
extern fn int snprintf(char* buf, usz size, char* fmt, ...);

struct Vec2d
{
	double x;
	double y;
}

fn Vec2d add_vec2d(Vec2d a, Vec2d b)
{
	return { a.x + b.x, a.y + b.y };
}

fn int sum_typed(int... nums)
{
	int s = 0;
	foreach (n : nums) s += n;
	return s;
}

fn int sum_any_ints(any... items)
{
	int s = 0;
	foreach (it : items)
	{
		if (it.type == int::typeid)
		{
			s += *(int*)it.ptr;
		}
	}
	return s;
}

fn int main()
{
	Vec2d r = add_vec2d({ 1.5, 2.5 }, { 3.5, 4.5 });
	int s1 = sum_typed(1, 2, 3, 4, 5);
	int[3] arr = { 10, 20, 30 };
	int s2 = sum_typed(...arr[..]);
	int a = 7;
	int b = 8;
	int c = 9;
	int s3 = sum_any_ints(&a, &b, &c);

	char[64] buf;
	int n = snprintf(&buf, 64, "v=(%.1f,%.1f)", r.x, r.y);
	printf("cabi: %s n=%d va=%d %d %d\n", &buf, n, s1, s2, s3);
	return 0;
}
