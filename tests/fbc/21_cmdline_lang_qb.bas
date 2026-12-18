' Regression test for #cmdline "-lang qb" triggering parser restart with QB dialect.
#cmdline "-lang qb"

DEFINT A-Z
X = 12
Y = 30
PRINT "lang="; __FB_LANG__; " sum="; X + Y
