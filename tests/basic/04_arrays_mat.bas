10 REM 04_arrays_mat.bas - 1D/2D arrays and MAT linear algebra
20 DIM A(2, 2), B(2, 2), C(2, 2), T(2, 2), U(3), V(3)
30 DATA 1, 2, 3, 4
40 MAT READ A
50 MAT B = IDN
60 MAT C = A + B
70 PRINT "ADD="; C(1, 1); C(1, 2); C(2, 1); C(2, 2)
80 MAT C = (2) * A
90 PRINT "SMUL="; C(1, 1); C(1, 2); C(2, 1); C(2, 2)
100 MAT C = A * A
110 PRINT "MMUL="; C(1, 1); C(1, 2); C(2, 1); C(2, 2)
120 MAT T = TRN(A)
130 PRINT "TRN="; T(1, 1); T(1, 2); T(2, 1); T(2, 2)
140 MAT C = INV(A)
150 PRINT "DET="; DET
160 MAT T = A * C
170 PRINT "AINV="; INT(T(1, 1) + 0.5); INT(T(1, 2) + 0.5); INT(T(2, 1) + 0.5); INT(T(2, 2) + 0.5)
180 U(1) = 1 \ U(2) = 2 \ U(3) = 3
190 V(1) = 4 \ V(2) = 5 \ V(3) = 6
200 MAT D = U * V
210 PRINT "DOT="; D
220 MAT U = CON
230 MAT V = ZER
240 PRINT "CONZER="; U(1); U(3); V(1); V(3)
250 END
