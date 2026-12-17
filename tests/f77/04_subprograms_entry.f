      PROGRAM SUBPROGS
      EXTERNAL SQUARE
      INTRINSIC DCOS
      DOUBLE PRECISION APPLY, SQUARE, DCOS, R1, R2
      INTEGER COUNTER, A, B, RES, EADD, EMUL, ESUM

C     Pass-by-reference swap
      A = 11
      B = 22
      CALL SWAP(A, B)
      WRITE(*, 100) A, B
  100 FORMAT('swap:', I3, I3)

C     SAVE state across calls
      WRITE(*, 101) COUNTER(5), COUNTER(3), COUNTER(2)
  101 FORMAT('save:', 3I3)

C     Dummy procedure arguments (user function + intrinsic!)
      R1 = APPLY(SQUARE, 6.0D0)
      R2 = APPLY(DCOS, 0.0D0)
      WRITE(*, 102) R1, R2
  102 FORMAT('hof:', F6.1, F5.1)

C     Alternate returns
      RES = 0
      CALL ALTRET(1, *10, *20)
      RES = RES + 1000
      GOTO 30
   10 RES = RES + 1
      GOTO 30
   20 RES = RES + 2
   30 CALL ALTRET(2, *11, *21)
      RES = RES + 1000
      GOTO 31
   11 RES = RES + 10
      GOTO 31
   21 RES = RES + 20
   31 CALL ALTRET(0, *12, *22)
      RES = RES + 300
      GOTO 32
   12 RES = RES + 100
      GOTO 32
   22 RES = RES + 200
   32 WRITE(*, 103) RES
  103 FORMAT('altret:', I4)

C     Multiple ENTRY points
      WRITE(*, 104) EADD(3, 4), EMUL(3, 4), ESUM(10)
  104 FORMAT('entry:', 3I4)
      END

      SUBROUTINE SWAP(X, Y)
      INTEGER X, Y, T
      T = X
      X = Y
      Y = T
      END

      INTEGER FUNCTION COUNTER(DELTA)
      INTEGER DELTA, ACC
      SAVE ACC
      DATA ACC /0/
      ACC = ACC + DELTA
      COUNTER = ACC
      END

      DOUBLE PRECISION FUNCTION SQUARE(X)
      DOUBLE PRECISION X
      SQUARE = X * X
      END

      DOUBLE PRECISION FUNCTION APPLY(F, X)
      DOUBLE PRECISION F, X
      EXTERNAL F
      APPLY = F(X)
      END

      SUBROUTINE ALTRET(WHICH, *, *)
      INTEGER WHICH
      IF (WHICH .EQ. 1) RETURN 1
      IF (WHICH .EQ. 2) RETURN 2
      RETURN
      END

      INTEGER FUNCTION EADD(A, B)
      INTEGER A, B, C, EMUL, ESUM
      EADD = A + B
      RETURN
      ENTRY EMUL(A, B)
      EMUL = A * B
      RETURN
      ENTRY ESUM(C)
      ESUM = C * (C + 1) / 2
      RETURN
      END
