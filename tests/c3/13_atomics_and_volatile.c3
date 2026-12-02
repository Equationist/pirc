module test13;

extern fn int printf(char* fmt, ...);

fn int main()
{
	int x = 10;
	$$atomic_store(&x, 20, false, 6, 4);
	int v1 = $$atomic_load(&x, false, 6, 4);
	int old_add = $$atomic_fetch_add(&x, 15, false, 6, 4);
	int old_sub = $$atomic_fetch_sub(&x, 5, false, 6, 4);
	int old_or  = $$atomic_fetch_or(&x, 0x100, false, 6, 4);
	int old_and = $$atomic_fetch_and(&x, 0xFF, false, 6, 4);
	int old_cas1 = $$compare_exchange(&x, 30, 99, false, false, 6, 6, 4);
	int old_cas2 = $$compare_exchange(&x, 30, 77, false, false, 6, 6, 4);
	$$fence(6);

	int vol = 0;
	$$volatile_store(&vol, 123);
	int vv = $$volatile_load(&vol);

	char[8] buf = { 0, 0, 0, 0, 0, 0, 0, 0 };
	$$unaligned_store((int*)(&buf[1]), 0x11223344, 1, false);
	int uv = $$unaligned_load((int*)(&buf[1]), 1, false);

	printf("atomic: %d %d %d %d %d %d %d %d\n", v1, old_add, old_sub, old_or, old_and, old_cas1, old_cas2, x);
	printf("vol_unaligned: %d %x\n", vv, uv);
	return 0;
}
