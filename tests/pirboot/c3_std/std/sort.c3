module std::sort;

struct RawIntList
{
	usz size;
	usz capacity;
	int* entries;
}

fn void quicksort(void* list_ptr)
{
	RawIntList* lst = (RawIntList*)list_ptr;
	usz n = lst.size;
	int* a = lst.entries;
	for (usz i = 1; i < n; i++)
	{
		int key = a[i];
		usz j = i;
		while (j > 0 && a[j - 1] > key)
		{
			a[j] = a[j - 1];
			j--;
		}
		a[j] = key;
	}
}
