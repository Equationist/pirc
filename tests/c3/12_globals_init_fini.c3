module test12;

extern fn int printf(char* fmt, ...);

int g_counter = 100;
const int G_CONST = 7;
tlocal int tls_val = 50;
int init_seq = 0;

fn void init_first() @init(100)
{
	init_seq = init_seq * 10 + 1;
}

fn void init_second() @init(200)
{
	init_seq = init_seq * 10 + 2;
}

fn void fini_first() @finalizer(100)
{
	printf("fini: 100\n");
}

fn void fini_second() @finalizer(200)
{
	printf("fini: 200\n");
}

fn int next_static()
{
	static int s = 10;
	s += 5;
	return s;
}

fn int main()
{
	g_counter += G_CONST;
	tls_val += 25;
	int s1 = next_static();
	int s2 = next_static();
	printf("globals: %d %d %d %d %d\n", g_counter, tls_val, init_seq, s1, s2);
	return 0;
}
