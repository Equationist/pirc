      PROGRAM EDGECASES
      COMMON /EQC/ CA(4)
      INTEGER CA, CB
      EQUIVALENCE (CA(2), CB)

C     Sparse & multi-type DATA
      REAL RARR(5)
      DOUBLE PRECISION DARR(3)
      COMPLEX CARR(2)
      DOUBLE COMPLEX ZARR(2)
      LOGICAL LARR(3)
      CHARACTER*4 WORDS(2, 2)
      INTEGER I, J, CNT
      DOUBLE PRECISION X, SUMX
      INTEGER M_INT
      DOUBLE PRECISION M_DBL
      COMPLEX M_CMP, CVAL

      DATA RARR(1), RARR(4) /1.5, 4.5/
      DATA DARR /1.25D0, 2.5D0, 3.75D0/
      DATA CARR /(1.0, 2.0), (3.0, -4.0)/
      DATA ZARR /(5.0D0, -6.0D0), (7.0D0, 8.0D0)/
      DATA LARR /.TRUE., .FALSE., .TRUE./
      DATA WORDS /'AA  ', 'BB  ', 'CC  ', 'DD  '/

C     1. EQUIVALENCE onto COMMON
      DO 10 I = 1, 4
        CA(I) = I * 10
   10 CONTINUE
      CB = 99
      WRITE(*, 100) CA(1), CA(2), CA(3), CA(4)
  100 FORMAT('eqc:', 4I3)

C     2. Sparse & complex/logical DATA
      WRITE(*, 101) RARR(1), RARR(2), RARR(4), DARR(2)
  101 FORMAT('rdata:', 4F5.2)
      WRITE(*, 102) REAL(CARR(1)), AIMAG(CARR(2)),
     $              DBLE(ZARR(1)), DIMAG(ZARR(2)), LARR(1), LARR(2)
  102 FORMAT('cdata:', 4F5.1, 2L2)

C     3. 2D CHARACTER array
      WRITE(*, 103) ((WORDS(I, J)(1:2), J = 1, 2), I = 1, 2)
  103 FORMAT('c2d:', 4A3)

C     4. DOUBLE PRECISION DO loop
      SUMX = 0.0D0
      CNT = 0
      DO 20 X = 0.0D0, 1.0D0, 0.25D0
        SUMX = SUMX + X
        CNT = CNT + 1
   20 CONTINUE
      WRITE(*, 104) CNT, SUMX
  104 FORMAT('fpdo:', I2, F5.2)

C     5. Multitype ENTRY points (INTEGER, DOUBLE PRECISION, COMPLEX)
      CVAL = M_CMP(2.0, 3.0)
      WRITE(*, 105) M_INT(7), M_DBL(3.5D0), REAL(CVAL), AIMAG(CVAL)
  105 FORMAT('mentry:', I3, F5.1, 2F5.1)

C     6. Bare SAVE subroutine
      CALL BARE_SAVE(10, I)
      CALL BARE_SAVE(25, J)
      WRITE(*, 106) I, J
  106 FORMAT('bsave:', 2I3)

C     7. Passing literal constants by reference
      CALL LITREF(12, 3.5D0, 'XYZ')

C     8. List-directed PRINT *
      PRINT *, 'ld:', 123, .TRUE., .FALSE.
      END

      INTEGER FUNCTION M_INT(K)
      INTEGER K
      DOUBLE PRECISION X, M_DBL
      REAL A, B
      COMPLEX M_CMP
      M_INT = K * 3
      RETURN
      ENTRY M_DBL(X)
      M_DBL = X * 2.0D0
      RETURN
      ENTRY M_CMP(A, B)
      M_CMP = CMPLX(A + 1.0, B - 1.0)
      RETURN
      END

      SUBROUTINE BARE_SAVE(INC, OUTV)
      INTEGER INC, OUTV, TOTAL
      SAVE
      DATA TOTAL /0/
      TOTAL = TOTAL + INC
      OUTV = TOTAL
      END

      SUBROUTINE LITREF(N, D, S)
      INTEGER N
      DOUBLE PRECISION D
      CHARACTER*(*) S
      WRITE(*, 200) N, D, LEN(S), S
  200 FORMAT('litref:', I3, F5.1, I2, ' [', A, ']')
      END
