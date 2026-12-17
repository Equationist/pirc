      BLOCK DATA INITBD
      COMMON /SHARED/ X, Y, ARR(4)
      INTEGER X, Y, ARR
      DATA X /10/, Y /20/, ARR /1, 2, 3, 4/
      END

      PROGRAM COMEQV
      COMMON /SHARED/ A, B, V(4)
      INTEGER A, B, V
      COMMON // G1, G2
      INTEGER G1, G2

      INTEGER D(5), I
      CHARACTER*8 MSG
      INTEGER EA(4), E1, E2, E3, E4
      INTEGER EB(3), EB2
      EQUIVALENCE (EA(1), E1), (EA(2), E2), (EA(3), E3), (EA(4), E4)
      EQUIVALENCE (EB(2), EB2)
      DATA (D(I), I = 1, 5) /2*7, 3*9/
      DATA MSG /'FORTRAN'/
      DATA EB /100, 200, 300/

      G1 = 42
      G2 = 99
      CALL BUMPCOM

      WRITE(*, 100) A, B, (V(I), I = 1, 4)
  100 FORMAT('common:', 6I4)
      WRITE(*, 101) G1, G2
  101 FORMAT('blank:', 2I4)
      WRITE(*, 102) (D(I), I = 1, 5), MSG
  102 FORMAT('data:', 5I3, ' [', A8, ']')

      EA(1) = 11
      EA(2) = 22
      EA(3) = 33
      EA(4) = 44
      E3 = 77
      WRITE(*, 103) E1, E2, EA(3), E4
  103 FORMAT('equiv:', 4I3)
      WRITE(*, 104) EB(1), EB2, EB(3)
  104 FORMAT('eqvdata:', 3I4)
      END

      SUBROUTINE BUMPCOM
      COMMON /SHARED/ P, Q, W(4)
      INTEGER P, Q, W, I
      COMMON // U, Z
      INTEGER U, Z
      P = P + 5
      DO 10 I = 1, 4
        W(I) = W(I) * 10
   10 CONTINUE
      Z = Z + 1
      END
