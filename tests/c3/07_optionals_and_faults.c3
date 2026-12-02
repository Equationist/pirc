module test07;

extern fn int printf(char* fmt, ...);

faultdef DIV_ZERO, NEGATIVE;

int defer_log = 0;

fn int? safe_div(int a, int b)
{
	if (b == 0) return DIV_ZERO~;
	if (a < 0) return NEGATIVE~;
	return a / b;
}

fn int? chained(int a, int b)
{
	defer defer_log = defer_log * 10 + 1;
	defer catch defer_log = defer_log * 10 + 9;
	defer try defer_log = defer_log * 10 + 2;
	int q = safe_div(a, b)!;
	return q + 100;
}

fn void? check_pos(int x)
{
	if (x <= 0) return NEGATIVE~;
}

fn int main()
{
	int r1 = safe_div(20, 4) ?? -1;
	int r2 = safe_div(20, 0) ?? -1;
	int r3 = safe_div(18, 3)!!;

	int got = 0;
	int ok_try = 0;
	if (try v = chained(20, 5))
	{
		got = v;
		ok_try = 1;
	}
	int log_after_ok = defer_log;

	fault caught = {};
	int fail_try = 0;
	if (catch err = chained(20, 0))
	{
		caught = err;
		fail_try = 1;
	}
	int log_after_fail = defer_log;

	int void_fail = 0;
	if (catch e = check_pos(-5))
	{
		void_fail = (e == NEGATIVE) ? 1 : 0;
	}
	int void_ok = 1;
	if (catch check_pos(5))
	{
		void_ok = 0;
	}

	printf("opt: %d %d %d\n", r1, r2, r3);
	printf("try: %d %d %d\n", ok_try, got, log_after_ok);
	printf("catch: %d %d %d\n", fail_try, (caught == DIV_ZERO) ? 1 : 0, log_after_fail);
	printf("voidopt: %d %d\n", void_fail, void_ok);
	return 0;
}
