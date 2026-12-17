      PROGRAM NOALIAS_BLAS
      PARAMETER (N = 64)
      DOUBLE PRECISION X(N), Y(N), A(4, 4), B(4, 4), C(4, 4)
      DOUBLE PRECISION DDOT, DOT, SUMY, TRACE
      INTEGER I, J

      DO 10 I = 1, N
        X(I) = DBLE(I) * 0.5D0
        Y(I) = DBLE(N - I) * 0.25D0
   10 CONTINUE

      CALL DAXPY(N, 2.0D0, X, Y)
      DOT = DDOT(N, X, Y)

      SUMY = 0.0D0
      DO 20 I = 1, N
        SUMY = SUMY + Y(I)
   20 CONTINUE
      WRITE(*, 100) SUMY, DOT
  100 FORMAT('daxpy:', F10.2, F12.2)

      DO 30 J = 1, 4
        DO 30 I = 1, 4
          A(I, J) = DBLE(I + J)
          B(I, J) = DBLE(I * J)
          C(I, J) = 0.0D0
   30 CONTINUE

      CALL DGEMM(4, 4, 4, 1.0D0, A, B, 0.0D0, C)
      TRACE = 0.0D0
      DO 40 I = 1, 4
        TRACE = TRACE + C(I, I)
   40 CONTINUE
      WRITE(*, 101) TRACE, C(1, 4), C(4, 1)
  101 FORMAT('dgemm:', F8.1, F8.1, F8.1)
      END

      SUBROUTINE DAXPY(N, DA, DX, DY)
      INTEGER N, I
      DOUBLE PRECISION DA, DX(N), DY(N)
      DO 10 I = 1, N
        DY(I) = DY(I) + DA * DX(I)
   10 CONTINUE
      END

      DOUBLE PRECISION FUNCTION DDOT(N, DX, DY)
      INTEGER N, I
      DOUBLE PRECISION DX(N), DY(N), S
      S = 0.0D0
      DO 10 I = 1, N
        S = S + DX(I) * DY(I)
   10 CONTINUE
      DDOT = S
      END

      SUBROUTINE DGEMM(M, N, K, ALPHA, A, B, BETA, C)
      INTEGER M, N, K, I, J, L
      DOUBLE PRECISION ALPHA, BETA
      DOUBLE PRECISION A(M, K), B(K, N), C(M, N), S
      DO 30 J = 1, N
        DO 20 I = 1, M
          S = 0.0D0
          DO 10 L = 1, K
            S = S + A(I, L) * B(L, J)
   10     CONTINUE
          C(I, J) = ALPHA * S + BETA * C(I, J)
   20   CONTINUE
   30 CONTINUE
      END
