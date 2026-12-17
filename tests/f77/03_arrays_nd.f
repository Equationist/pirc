      PROGRAM ARRAYS
      INTEGER A(-2:2), B(3, 4), C(4, 2), D(3, 2)
      INTEGER CUBE(2, 3, 2)
      INTEGER I, J, K, S
      DOUBLE PRECISION V(5), SUMV

C     Negative lower bound 1D array
      DO 10 I = -2, 2
        A(I) = I * I + 1
   10 CONTINUE
      WRITE(*, 100) (A(I), I = -2, 2)
  100 FORMAT('neg1d:', 5I3)

C     2D matrices + adjustable dimension MATMUL
      DO 20 J = 1, 4
        DO 20 I = 1, 3
          B(I, J) = I + J
   20 CONTINUE
      DO 25 J = 1, 2
        DO 25 I = 1, 4
          C(I, J) = I * J
   25 CONTINUE
      CALL IMATMUL(3, 2, 4, B, C, D)
      WRITE(*, 101) ((D(I, J), J = 1, 2), I = 1, 3)
  101 FORMAT('matmul:', 6I4)

C     3D array indexing
      S = 0
      DO 30 K = 1, 2
        DO 30 J = 1, 3
          DO 30 I = 1, 2
            CUBE(I, J, K) = I * 100 + J * 10 + K
            S = S + CUBE(I, J, K)
   30 CONTINUE
      WRITE(*, 102) CUBE(2, 3, 2), S
  102 FORMAT('cube:', I4, I6)

C     Assumed-size dummy array
      DO 40 I = 1, 5
        V(I) = DBLE(I) * 1.5D0
   40 CONTINUE
      CALL ASUM(V, 5, SUMV)
      WRITE(*, 103) SUMV
  103 FORMAT('asum:', F6.2)
      END

      SUBROUTINE IMATMUL(M, N, K, A, B, C)
      INTEGER M, N, K
      INTEGER A(M, K), B(K, N), C(M, N)
      INTEGER I, J, L, T
      DO 10 J = 1, N
        DO 10 I = 1, M
          T = 0
          DO 5 L = 1, K
            T = T + A(I, L) * B(L, J)
    5     CONTINUE
          C(I, J) = T
   10 CONTINUE
      END

      SUBROUTINE ASUM(X, N, RES)
      INTEGER N, I
      DOUBLE PRECISION X(*), RES, S
      S = 0.0D0
      DO 10 I = 1, N
        S = S + X(I)
   10 CONTINUE
      RES = S
      END
