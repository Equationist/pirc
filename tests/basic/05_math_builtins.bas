10 REM 05_math_builtins.bas - Native & runtime math functions
20 PRINT "ABS="; ABS(-7.5); ABS(3)
30 PRINT "SQR="; SQR(16); SQR(2.25)
40 PRINT "INT="; INT(3.7); INT(-3.2)
50 PRINT "CLG="; CLG(3.2); CLG(-3.7)
60 PRINT "SGN="; SGN(-5); SGN(0); SGN(9)
70 PRINT "MAX="; MAX(3, 9, -2, 7)
80 PRINT "MIN="; MIN(3, 9, -2, 7)
90 PRINT "MOD="; MOD(17, 5); MOD(-1, 5)
100 PRINT "TRIG="; INT(SIN(0) * 1000 + 0.5); INT(COS(0) * 1000 + 0.5); INT(EXP(0) * 1000 + 0.5); INT(LOG(1) * 1000 + 0.5)
110 END
