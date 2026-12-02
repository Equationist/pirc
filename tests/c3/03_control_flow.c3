module test03;

extern fn int printf(char* fmt, ...);

fn int classify(int n)
{
	switch (n)
	{
		case 0:
			return 100;
		case 1..5:
			return n * 10;
		case 6:
			nextcase 2;
		case 7:
			nextcase;
		case 8:
			return 888;
		default:
			return -1;
	}
}

fn int expr_switch(int x)
{
	switch
	{
		case x < 0: return -10;
		case x == 0: return 0;
		case x < 10: return 10;
		default: return 100;
	}
}

fn int main()
{
	int sum = 0;
	for (int i = 1; i <= 10; i++)
	{
		if (i == 3) continue;
		if (i == 9) break;
		sum += i;
	}

	int w = 5;
	int fact = 1;
	while (w > 1)
	{
		fact *= w;
		w--;
	}

	int do_cnt = 0;
	do
	{
		do_cnt++;
	} while (do_cnt < 4);

	int outer_hits = 0;
	for OUTER: (int i = 0; i < 5; i++)
	{
		for (int j = 0; j < 5; j++)
		{
			outer_hits++;
			if (i == 2 && j == 1) break OUTER;
		}
	}

	int[4] arr = { 10, 20, 30, 40 };
	int fe_sum = 0;
	foreach (idx, val : arr)
	{
		fe_sum += (int)idx * val;
	}
	int rev_first = 0;
	foreach_r (val : arr)
	{
		if (rev_first == 0) rev_first = val;
	}

	int t1 = (sum > 20) ? 1 : 0;
	int elvis = 0 ?: 77;
	int elvis2 = 55 ?: 77;

	printf("loops: %d %d %d %d %d %d\n", sum, fact, do_cnt, outer_hits, fe_sum, rev_first);
	printf("switch: %d %d %d %d %d %d %d\n", classify(0), classify(3), classify(6), classify(7), classify(8), classify(99), expr_switch(5));
	printf("ternary: %d %d %d\n", t1, elvis, elvis2);
	return 0;
}
