module test15;
import std::io;
import std::collections::list;
import std::sort;

fn void main()
{
	List { int } nums;
	nums.init(mem);
	defer nums.free();

	nums.push(42);
	nums.push(7);
	nums.push(19);
	nums.push(3);
	nums.push(25);

	quicksort(&nums);

	io::printf("sorted:");
	foreach (v : nums)
	{
		io::printf(" %d", v);
	}
	io::printfn(" (len=%d)", nums.len());

	DString ds;
	ds.init(mem);
	defer ds.free();
	ds.appendf("sum=%d", nums[0] + nums[4]);
	io::printfn("dstr: %s", ds.str_view());
}
