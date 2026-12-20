10 REM 03_funcs_subs.bas - DEF FN (1-line, multi-line, closure, recursive), SUB/CALL
20 K = 10
30 DEF FNA(X, Y) = X * X + Y * Y + K
40 PRINT "FNA="; FNA(3, 4)
50 K = 100
60 PRINT "FNA2="; FNA(3, 4)
70 REM Multi-line DEF FN with locals
80 DEF FNS(N) I, T
90 T = 0
100 FOR I = 1 TO N
110 T = T + I
120 NEXT I
130 FNS = T
140 FNEND
150 PRINT "FNS="; FNS(10)
160 REM Recursive DEF FN (factorial)
170 DEF FNF(N)
180 IF N <= 1 THEN 210
190 FNF = N * FNF(N - 1)
200 GOTO 220
210 FNF = 1
220 FNEND
230 PRINT "FNF="; FNF(6)
240 REM String DEF FN
250 DEF FNG$(W$) = "[" & W$ & "]"
260 PRINT "FNG="; FNG$("BASIC")
270 REM SUB calls with scalar by-ref, expr copy, and 1D/2D array args
280 DIM A(5), M(2, 2)
290 FOR I = 1 TO 5 \ A(I) = I * 10 \ NEXT I
300 M(1, 1) = 2 \ M(1, 2) = 3 \ M(2, 1) = 4 \ M(2, 2) = 5
310 U = 7 \ V = 0
320 CALL "addmul": U, 3, V
330 PRINT "SUB_SCALAR="; U; V
340 S = 0
350 CALL "sumvec": A(), 5, S
360 PRINT "SUB_VEC="; S; "A1="; A(1)
370 T = 0
380 CALL "summat": M(,), 2, T
390 PRINT "SUB_MAT="; T
400 END
500 SUB "addmul": X, Y, R
510 R = (X + Y) * 2
520 X = X + 100
530 SUBEND
600 SUB "sumvec": V(), N, O
610 O = 0
620 FOR I = 1 TO N
630 O = O + V(I)
640 NEXT I
650 V(1) = 999
660 SUBEND
700 SUB "summat": G(,), N, T
710 T = 0
720 FOR I = 1 TO N
730 FOR J = 1 TO N
740 T = T + G(I, J)
750 NEXT J
760 NEXT I
770 SUBEND
