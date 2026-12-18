module test18;

extern fn int printf(char* fmt, ...);

faultdef ERR_A, ERR_B, ERR_C;

macro fault @get_fault(#expr)
{
	if (catch err = #expr) return err;
	return {};
}

int side_effects = 0;

fn int? fail_a()
{
	side_effects = side_effects * 10 + 1;
	return ERR_A~;
}

fn int? fail_b()
{
	side_effects = side_effects * 10 + 2;
	return ERR_B~;
}

fn int? ok_val(int v)
{
	side_effects = side_effects * 10 + 3;
	return v;
}

fn int dbl(int x)
{
	side_effects = side_effects * 10 + 4;
	return x * 2;
}

/* Bug #1: defer (catch err) ordering when returning an optional local */
int defer_catch_seen = 0;

fn int? ret_opt_local_with_defer(bool do_fail)
{
	defer (catch err)
	{
		if (err == ERR_A) { defer_catch_seen = 11; }
		else if (err == ERR_B) { defer_catch_seen = 22; }
		else { defer_catch_seen = 99; }
	}
	int? x = 42;
	if (do_fail) x = ERR_B~;
	return x;
}

fn int? rethrow_with_defer()
{
	defer (catch err)
	{
		if (err == ERR_A) { defer_catch_seen = 33; }
		else { defer_catch_seen = 88; }
	}
	int v = fail_a()!;
	return v + 1;
}

/* Bug #2: Global & static-local optional variables */
int? g_opt_ok = 123;
int? g_opt_fault = ERR_C~;
int? g_opt_rt_ok;
int? g_opt_rt_fail;

fn void init_opt_globals()
{
	g_opt_rt_ok = ok_val(55);
	g_opt_rt_fail = fail_a();
}

fn int test_static_local_opt(int step)
{
	static int? s_opt = ERR_A~;
	if (step == 0)
	{
		fault e = @get_fault(s_opt);
		return (e == ERR_A) ? 1 : 0;
	}
	if (step == 1)
	{
		s_opt = 77;
		return s_opt ?? -1;
	}
	if (step == 2)
	{
		s_opt = fail_b();
		fault e = @get_fault(s_opt);
		return (e == ERR_B) ? 2 : 0;
	}
	return s_opt ?? 999;
}

/* Bug #17: Nested macro block & unsigned narrow literals */
macro int @nested_inc(int a)
{
	return a + 1;
}

macro int @outer_macro(int a)
{
	return @nested_inc(a) * 3;
}

fn int? opt_ternary(bool c, bool fa, bool fb)
{
	int? a = fa ? ERR_A~ : 10;
	int? b = fb ? ERR_B~ : 5;
	return c ? a : b;
}

fn int? opt_else_chain(bool fail_first, bool fail_second)
{
	int? a = fail_first ? ERR_A~ : 10;
	int? b = fail_second ? ERR_B~ : 20;
	return a ?? b;
}

fn int main()
{
	/* Populate runtime-initialized optional globals and record init effect */
	init_opt_globals();
	int init_fx = side_effects;
	side_effects = 0;

	/* 1a. Optional arithmetic short-circuiting: fail_a() + ok_val(5) must NOT call ok_val */
	int? sum1 = fail_a() + ok_val(5);
	int fx_arith_fail = side_effects;
	fault e_sum1 = @get_fault(sum1);

	side_effects = 0;
	int? sum2 = ok_val(7) + ok_val(8);
	int fx_arith_ok = side_effects;

	/* 1b. Lifted call: dbl(opt) must NOT call dbl when opt is fault */
	side_effects = 0;
	int? bad_opt = ERR_A~;
	int? lifted1 = dbl(bad_opt);
	int fx_lift_fail = side_effects;
	fault e_lift1 = @get_fault(lifted1);

	side_effects = 0;
	int? good_opt = 21;
	int? lifted2 = dbl(good_opt);
	int fx_lift_ok = side_effects;

	/* 1c. Reassigning optional locals */
	int? x = 10;
	x = fail_b();
	int x_is_b = (@get_fault(x) == ERR_B) ? 1 : 0;
	x = 99;
	int x_after_ok = x ?? -1;
	int x_re_caught = 0;
	if (catch err = (x = fail_a()))
	{
		x_re_caught = (err == ERR_A) ? 1 : 0;
	}
	int x_still_a = (@get_fault(x) == ERR_A) ? 1 : 0;

	/* 1d. Multi-expr catch(a, b) short-circuiting */
	side_effects = 0;
	int mc1 = 0;
	if (catch err = fail_a(), fail_b())
	{
		mc1 = (err == ERR_A) ? 1 : 2;
	}
	int fx_mc1 = side_effects;

	side_effects = 0;
	int mc2 = 0;
	if (catch err = ok_val(1), fail_b())
	{
		mc2 = (err == ERR_B) ? 1 : 2;
	}
	int fx_mc2 = side_effects;

	/* 1e. Optional ternary & optional ?? chaining */
	int? t1 = opt_ternary(true, true, false);
	int? t2 = opt_ternary(false, true, false);
	int? c1 = opt_else_chain(true, true);
	int? c2 = opt_else_chain(true, false);
	int? c3 = opt_else_chain(false, true);

	/* 1f. defer (catch err) ordering */
	defer_catch_seen = 0;
	int? d1 = ret_opt_local_with_defer(true);
	int dc1 = defer_catch_seen;
	int d1_is_b = (@get_fault(d1) == ERR_B) ? 1 : 0;

	defer_catch_seen = 0;
	int? d2 = ret_opt_local_with_defer(false);
	int dc2 = defer_catch_seen;

	defer_catch_seen = 0;
	int? d3 = rethrow_with_defer();
	int dc3 = defer_catch_seen;
	int d3_is_a = (@get_fault(d3) == ERR_A) ? 1 : 0;

	/* 2. Global & static-local optionals */
	int g1 = g_opt_ok ?? -1;
	int g2 = (@get_fault(g_opt_fault) == ERR_C) ? 1 : 0;
	int g3 = g_opt_rt_ok ?? -1;
	int g4 = (@get_fault(g_opt_rt_fail) == ERR_A) ? 1 : 0;
	g_opt_ok = ERR_B~;
	int g5 = (@get_fault(g_opt_ok) == ERR_B) ? 1 : 0;
	g_opt_fault = 321;
	int g6 = g_opt_fault ?? -1;
	int g_try_ok = 0;
	if (try g_opt_fault) g_try_ok = 1;
	int g_try_fail = 0;
	if (try g_opt_ok) g_try_fail = 1;

	int s0 = test_static_local_opt(0);
	int s1 = test_static_local_opt(1);
	int s2 = test_static_local_opt(2);
	int s3 = test_static_local_opt(3);

	/* 17. Unsigned narrow literals & nested macro blocks */
	char u8max = (char)-1;
	ushort u16max = (ushort)-1;
	int mres = @outer_macro(6);

	printf("init: %d\n", init_fx);
	printf("arith: %d %d %d %d\n", (e_sum1 == ERR_A) ? 1 : 0, fx_arith_fail, sum2 ?? -1, fx_arith_ok);
	printf("lift: %d %d %d %d\n", (e_lift1 == ERR_A) ? 1 : 0, fx_lift_fail, lifted2 ?? -1, fx_lift_ok);
	printf("reassign: %d %d %d %d\n", x_is_b, x_after_ok, x_re_caught, x_still_a);
	printf("mcatch: %d %d %d %d\n", mc1, fx_mc1, mc2, fx_mc2);
	printf("tern_else: %d %d %d %d %d\n",
	       (@get_fault(t1) == ERR_A) ? 1 : 0, t2 ?? -1,
	       (@get_fault(c1) == ERR_B) ? 1 : 0, c2 ?? -1, c3 ?? -1);
	printf("defer: %d %d %d %d %d %d\n", dc1, d1_is_b, dc2, d2 ?? -1, dc3, d3_is_a);
	printf("globals: %d %d %d %d %d %d %d %d\n", g1, g2, g3, g4, g5, g6, g_try_ok, g_try_fail);
	printf("statics: %d %d %d %d\n", s0, s1, s2, s3);
	printf("narrow_macro: %u %u %d\n", (uint)u8max, (uint)u16max, mres);
	return 0;
}
