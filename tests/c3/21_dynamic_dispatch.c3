module test21;

extern fn int printf(char* fmt, ...);

faultdef BAD_INPUT;

/* Bug #3: Dynamic dispatch across multiple interfaces sharing the same method name,
 * different signatures, optional vs non-optional return, and non-@dynamic methods. */
interface IntOp
{
	fn int compute(int x);
}

interface DoubleOp
{
	fn double compute(double a, double b);
}

interface OptOp
{
	fn int? compute(int x);
}

struct Adder (IntOp)
{
	int bias;
}

fn int Adder.compute(&self, int x) @dynamic
{
	return self.bias + x;
}

struct Multiplier (DoubleOp)
{
	double scale;
}

fn double Multiplier.compute(&self, double a, double b) @dynamic
{
	return self.scale * (a + b);
}

struct CheckedDiv (OptOp)
{
	int numer;
}

fn int? CheckedDiv.compute(&self, int x) @dynamic
{
	if (x == 0) return BAD_INPUT~;
	return self.numer / x;
}

/* Must NOT be registered as dynamic (lacks @dynamic), even though name & sig match IntOp.compute */
struct NonDynamic
{
	int v;
}

fn int NonDynamic.compute(&self, int x)
{
	return self.v - x;
}

fn int run_int_op(IntOp op, int x) { return op.compute(x); }
fn double run_dbl_op(DoubleOp op, double a, double b) { return op.compute(a, b); }
fn int? run_opt_op(OptOp op, int x) { return op.compute(x); }

/* Bug #2: @init populating global optional variables */
int? g_init_ok;
int? g_init_fail;

fn void setup_globals() @init
{
	g_init_ok = 88;
	g_init_fail = BAD_INPUT~;
}

fn int main()
{
	Adder a = { 10 };
	Multiplier m = { 2.5 };
	CheckedDiv cd = { 100 };
	NonDynamic nd = { 50 };

	int d1 = run_int_op(&a, 5);
	double d2 = run_dbl_op(&m, 3.0, 1.0);
	int d3 = run_opt_op(&cd, 4) ?? -1;
	int d4_err = 0;
	if (catch err = run_opt_op(&cd, 0))
	{
		d4_err = (err == BAD_INPUT) ? 1 : 0;
	}
	int d5 = nd.compute(8);

	int gi_ok = g_init_ok ?? -1;
	int gi_fail = 0;
	if (catch err = g_init_fail)
	{
		gi_fail = (err == BAD_INPUT) ? 1 : 0;
	}

	printf("dyn: %d %.1f %d %d %d\n", d1, d2, d3, d4_err, d5);
	printf("initopt: %d %d\n", gi_ok, gi_fail);
	return 0;
}
