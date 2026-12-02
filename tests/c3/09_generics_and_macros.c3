module pair <TypeA, TypeB>;

struct Pair
{
	TypeA first;
	TypeB second;
}

fn TypeA Pair.get_first(&self)
{
	return self.first;
}

module test09;
import pair;

extern fn int printf(char* fmt, ...);

alias IntPair = Pair { int, int };

macro void @swap(#a, #b)
{
	var tmp = #a;
	#a = #b;
	#b = tmp;
}

macro void @repeat(int n; @body(int i))
{
	for (int k = 0; k < n; k++)
	{
		@body(k);
	}
}

fn int main()
{
	IntPair p = { 12, 34 };
	int x = p.get_first();
	int y = p.second;
	@swap(x, y);

	int acc = 0;
	@repeat(5; int i)
	{
		acc += i * i;
	};

	int ct_sum = 0;
	$for var $k = 1; $k <= 4; $k++:
		ct_sum += $k * 10;
	$endfor

	printf("gen_macro: %d %d %d %d\n", x, y, acc, ct_sum);
	return 0;
}
