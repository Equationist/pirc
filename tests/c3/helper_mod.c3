module helper_mod;

struct Accum
{
	int total;
}

fn void Accum.add(&self, int x)
{
	self.total += x;
}

fn int fib_helper(int n)
{
	if (n <= 1) return n;
	return fib_helper(n - 1) + fib_helper(n - 2);
}
