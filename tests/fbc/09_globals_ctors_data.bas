' Test 09: Globals, static initializers (structs/arrays/ptrs/strings), module CONSTRUCTOR/DESTRUCTOR

type Entry
    as long id
    as zstring * 12 label
    as double weight
end type

dim shared as integer g_init_log = 0

sub my_mod_ctor() constructor
    g_init_log = 1234
end sub

dim shared as long g_nums(0 to 3) = { 10, 20, 30, 40 }
dim shared as long ptr g_ptr_to_2 = @g_nums(2)
dim shared as Entry g_entries(0 to 1) = { (1, "alpha", 1.5), (2, "beta", 2.25) }

print "ctor_log="; g_init_log
print "g_ptr="; *g_ptr_to_2; " g_nums(0)="; g_nums(0); " g_nums(3)="; g_nums(3)
print "e0="; g_entries(0).id; ":"; g_entries(0).label; ":"; clng(g_entries(0).weight * 100)
print "e1="; g_entries(1).id; ":"; g_entries(1).label; ":"; clng(g_entries(1).weight * 100)
