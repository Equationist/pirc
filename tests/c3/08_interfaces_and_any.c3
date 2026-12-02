module test08;

extern fn int printf(char* fmt, ...);

interface Shape
{
	fn int area();
	fn int scale(int k);
}

struct Rect (Shape)
{
	int w;
	int h;
}

fn int Rect.area(&self) @dynamic
{
	return self.w * self.h;
}

fn int Rect.scale(&self, int k) @dynamic
{
	return self.w * self.h * k;
}

struct Square (Shape)
{
	int s;
}

fn int Square.area(&self) @dynamic
{
	return self.s * self.s;
}

fn int Square.scale(&self, int k) @dynamic
{
	return self.s * self.s * k;
}

fn int describe_any(any v)
{
	switch (v.type)
	{
		case int:
			return *(int*)v.ptr * 2;
		case Rect:
			Rect* r = (Rect*)v.ptr;
			return r.w + r.h;
		default:
			return -1;
	}
}

fn int main()
{
	Rect r = { 3, 5 };
	Square sq = { 4 };
	Shape s1 = &r;
	Shape s2 = &sq;

	int x = 21;
	any a1 = &x;
	any a2 = &r;

	typeid ti = int::typeid;
	typeid tr = Rect::typeid;

	printf("iface: %d %d %d %d\n", s1.area(), s1.scale(2), s2.area(), s2.scale(3));
	printf("any: %d %d\n", describe_any(a1), describe_any(a2));
	printf("typeid: %lld %lld\n", (long)ti.size, (long)tr.size);
	return 0;
}
