module test16;
import helper_mod;

extern fn int printf(char* fmt, ...);

fn int main()
{
	Accum acc = { 0 };
	for (int i = 1; i <= 6; i++)
	{
		acc.add(helper_mod::fib_helper(i));
	}
	printf("multi: %d %d\n", acc.total, helper_mod::fib_helper(10));
	return 0;
}
