module test04;

extern fn int printf(char* fmt, ...);

struct Point
{
	int x;
	int y;
}

fn int Point.dot(&self, Point other)
{
	return self.x * other.x + self.y * other.y;
}

fn Point Point.add(self, Point other)
{
	return { .x = self.x + other.x, .y = self.y + other.y };
}

struct Holder
{
	int tag;
	struct
	{
		int a;
		int b;
	}
}

struct SubPoint
{
	inline Point base;
	int z;
}

union NumBits
{
	uint u;
	float f;
	char[4] bytes;
}

fn int main()
{
	Point p1 = { 3, 4 };
	Point p2 = { .y = 6, .x = 5 };
	Point p3 = p1.add(p2);
	int d = p1.dot(p2);

	Holder h = { .tag = 7 };
	h.a = 11;
	h.b = 22;

	SubPoint sp = { .base = { 1, 2 }, .z = 3 };
	int sp_sum = sp.x + sp.y + sp.z;

	NumBits nb;
	nb.f = 1.5f;

	printf("point: %d %d %d\n", p3.x, p3.y, d);
	printf("holder: %d %d %d\n", h.tag, h.a, h.b);
	printf("sub: %d\n", sp_sum);
	printf("union: %x %u\n", nb.u, (uint)nb.bytes[3]);
	return 0;
}
