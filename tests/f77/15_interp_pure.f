      INTEGER FUNCTION PURE_CHECK()
      INTEGER N, I, J, SUMI
      DOUBLE PRECISION X(16), Y(16), S, DDOT_P
      N = 16
      DO 10 I = 1, N
        X(I) = DBLE(I)
        Y(I) = DBLE(N - I + 1)
   10 CONTINUE
      CALL DAXPY_P(N, 2.0D0, X, Y)
      S = DDOT_P(N, X, Y)
      SUMI = INT(S)
      DO 20 I = 1, 4
        DO 20 J = 1, 4
          SUMI = SUMI + I * J
   20 CONTINUE
      PURE_CHECK = SUMI
      END

      SUBROUTINE DAXPY_P(N, A, X, Y)
      INTEGER N, I
      DOUBLE PRECISION A, X(N), Y(N)
      DO 10 I = 1, N
        Y(I) = Y(I) + A * X(I)
   10 CONTINUE
      END

      DOUBLE PRECISION FUNCTION DDOT_P(N, X, Y)
      INTEGER N, I
      DOUBLE PRECISION X(N), Y(N), ACC
      ACC = 0.0D0
      DO 10 I = 1, N
        ACC = ACC + X(I) * Y(I)
   10 CONTINUE
      DDOT_P = ACC
      END
