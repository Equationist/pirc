module test11;

extern fn int printf(char* fmt, ...);
extern fn void qsort(void* base, usz nmemb, usz size, CompareFn cmp);

alias UnaryFn = fn int(int);
alias CompareFn = fn int(void*, void*);

fn int add_ten(int x) { return x + 10; }
fn int mul_three(int x) { return x * 3; }

fn int apply(UnaryFn f, int v)
{
	return f(v);
}

fn int cmp_int(void* a, void* b)
{
	int va = *(int*)a;
	int vb = *(int*)b;
	return (va > vb ? 1 : 0) - (va < vb ? 1 : 0);
}

fn int main()
{
	UnaryFn[3] fns = { &add_ten, &mul_three, fn int(int x) => x * x };
	int r0 = apply(fns[0], 5);
	int r1 = apply(fns[1], 5);
	int r2 = apply(fns[2], 5);

	int[5] arr = { 42, 7, 19, 3, 25 };
	qsort(&arr, 5, int::size, &cmp_int);

	printf("fnptr: %d %d %d\n", r0, r1, r2);
	printf("sorted: %d %d %d %d %d\n", arr[0], arr[1], arr[2], arr[3], arr[4]);
	return 0;
}
