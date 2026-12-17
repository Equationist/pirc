' Test 15: DATA / READ / RESTORE static descriptor chains (verified via HIR + Linux ELF codegen)

data 7, "hello", 3.5
my_data:
data 99, "world", -1.25

dim as integer di
dim as string ds
dim as double df
read di, ds, df
print "data1="; di; ","; ds; ","; clng(df * 100)
read di, ds, df
print "data2="; di; ","; ds; ","; clng(df * 100)
restore my_data
read di, ds, df
print "data3="; di; ","; ds; ","; clng(df * 100)
