10 REM Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
20 REM Cross-platform freestanding portability probe for Multics BASIC (basic-pir).
30 REM Sets R = 42 on full pass, or 1..8 identifying the failing sub-check.
40 SUB "port_basic": R
50 REM Check 1: 1D array indexing, mutation, and SUB by-ref array arg
60 DIM A(6), M(3, 3)
70 FOR I = 1 TO 6
80 A(I) = I * 10
90 NEXT I
100 S1 = 0
110 CALL "mutate_vec": A(), 6, S1
120 IF S1 <> 210 THEN 901
130 IF A(1) <> 111 THEN 901
140 IF A(6) <> 66 THEN 901
150 REM Check 2: 2D array stride, indexing, and SUB 2D array arg
160 FOR I = 1 TO 3
170 FOR J = 1 TO 3
180 M(I, J) = I * 10 + J
190 NEXT J
200 NEXT I
210 S2 = 0
220 CALL "sum_mat": M(,), 3, S2
230 IF S2 <> 198 THEN 902
240 REM Check 3: 10-argument calling convention (forces stack spill on all ABIs)
250 S3 = 0
260 CALL "sum10": 1, -2, 3, -4, 5, -6, 7, -8, 9, -10, S3
270 IF S3 <> -55 THEN 903
280 REM Check 4: By-ref variable vs isolated expression temp in CALL
290 U = 25 \ V = 0
300 CALL "iso_test": U, U + 0, V
310 IF U <> 125 THEN 904
320 IF V <> 75 THEN 904
330 REM Check 5: DEF FN (1-line closure, multi-line locals, recursion)
340 K = 10
350 DEF FNA(X, Y) = X * X + Y * Y + K
360 IF FNA(3, 4) <> 35 THEN 905
370 K = 50
380 IF FNA(3, 4) <> 75 THEN 905
390 DEF FNF(N)
400 IF N <= 1 THEN 430
410 FNF = N * FNF(N - 1)
420 GOTO 440
430 FNF = 1
440 FNEND
450 IF FNF(6) <> 720 THEN 905
460 REM Check 6: Signed/float arithmetic, ABS, SGN, MAX, MIN, powers
470 P = 2 ^ 3 + 3 ^ 2 + 5 ^ 0
480 IF P <> 18 THEN 906
490 IF ABS(-17.5) <> 17.5 THEN 906
500 IF SGN(-9) + SGN(0) + SGN(4) <> 0 THEN 906
510 IF MAX(3, 19, -4, 12) <> 19 THEN 906
520 IF MIN(3, 19, -4, 12) <> -4 THEN 906
530 Q = 1000000 * 1000 + 42
540 IF Q - 1000000000 <> 42 THEN 906
550 REM Check 7: FOR/NEXT (fast i32 +1, negative step, dynamic step, 0-iter)
560 T1 = 0
570 FOR I = 1 TO 10 \ T1 = T1 + I \ NEXT I
580 IF T1 <> 55 THEN 907
590 IF I <> 11 THEN 907
600 T2 = 0
610 FOR I = 10 TO 2 STEP -2 \ T2 = T2 + I \ NEXT I
620 IF T2 <> 30 THEN 907
630 D = 3 \ T3 = 0
640 FOR I = 1 TO 10 STEP D \ T3 = T3 + I \ NEXT I
650 IF T3 <> 22 THEN 907
660 T4 = 7
670 FOR I = 5 TO 1 \ T4 = 99 \ NEXT I
680 IF T4 <> 7 THEN 907
690 REM Check 8: ON GOTO (switch.i32) + nested GOSUB/RETURN + ON GOSUB
700 W = 0
710 FOR I = 1 TO 4
720 ON I GOSUB 800, 810, 820, 830
730 NEXT I
740 IF W <> 4326 THEN 908
750 G = 0
760 X = 2
770 ON X GOTO 780, 785, 790
780 G = 10 \ GOTO 795
785 G = 20 \ GOTO 795
790 G = 30
795 IF G <> 20 THEN 908
796 R = 42
797 GOTO 999
800 W = W + 1 \ GOSUB 840 \ RETURN
810 W = W + 20 \ RETURN
820 W = W + 300 \ RETURN
830 W = W + 4000 \ RETURN
840 W = W + 5 \ RETURN
901 R = 1 \ GOTO 999
902 R = 2 \ GOTO 999
903 R = 3 \ GOTO 999
904 R = 4 \ GOTO 999
905 R = 5 \ GOTO 999
906 R = 6 \ GOTO 999
907 R = 7 \ GOTO 999
908 R = 8
999 SUBEND
1000 SUB "mutate_vec": V(), N, O
1010 O = 0
1020 FOR I = 1 TO N
1030 O = O + V(I)
1040 V(I) = V(I) + I
1050 NEXT I
1060 V(1) = V(1) + 100
1070 SUBEND
1100 SUB "sum_mat": G(,), N, T
1110 T = 0
1120 FOR I = 1 TO N
1130 FOR J = 1 TO N
1140 T = T + G(I, J)
1150 NEXT J
1160 NEXT I
1170 SUBEND
1200 SUB "sum10": A0, A1, A2, A3, A4, A5, A6, A7, A8, A9, S
1210 S = A0 * 1 + A1 * 2 + A2 * 3 + A3 * 4 + A4 * 5 + A5 * 6 + A6 * 7 + A7 * 8 + A8 * 9 + A9 * 10
1220 SUBEND
1300 SUB "iso_test": X, Y, Z
1310 X = X + 100
1320 Y = Y + 50
1330 Z = Y
1340 SUBEND
