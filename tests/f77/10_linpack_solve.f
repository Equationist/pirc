      PROGRAM SCISOLVE
      EXTERNAL FUNC1
      DOUBLE PRECISION A(3, 3), B(3), SIMPSON, FUNC1, AREA
      INTEGER I, BV, B1, B2, B3, B4

C     Solve 3x3 linear system A*x = b via Gaussian elimination with pivoting:
C       2x +  y -  z =  8
C      -3x -  y + 2z = -11
C      -2x +  y + 2z = -3
C     Exact solution: x = 2, y = 3, z = -1
      A(1, 1) =  2.0D0
      A(1, 2) =  1.0D0
      A(1, 3) = -1.0D0
      A(2, 1) = -3.0D0
      A(2, 2) = -1.0D0
      A(2, 3) =  2.0D0
      A(3, 1) = -2.0D0
      A(3, 2) =  1.0D0
      A(3, 3) =  2.0D0
      B(1) =   8.0D0
      B(2) = -11.0D0
      B(3) =  -3.0D0

      CALL GAUSS(3, A, B)
      WRITE(*, 100) (B(I), I = 1, 3)
  100 FORMAT('gauss:', 3F6.2)

C     Simpson's rule integral of sin(x) from 0 to pi = 2.0
      AREA = SIMPSON(FUNC1, 0.0D0, 3.141592653589793D0, 100)
      WRITE(*, 101) AREA
  101 FORMAT('simp:', F8.5)

C     Bit manipulation intrinsics
      BV = 0
      BV = IBSET(BV, 3)
      BV = IBSET(BV, 5)
      B1 = IAND(BV, 40)
      B2 = IBCLR(BV, 3)
      B3 = ISHFT(5, 2)
      B4 = IBITS(255, 2, 4)
      WRITE(*, 102) BV, B1, B2, B3, B4, BTEST(BV, 5), BTEST(BV, 4)
  102 FORMAT('bits:', 5I4, 2L2)
      END

      SUBROUTINE GAUSS(N, A, B)
      INTEGER N, I, J, K, PIV
      DOUBLE PRECISION A(N, N), B(N), MAXV, TMP, FAC

      DO 40 K = 1, N - 1
        PIV = K
        MAXV = DABS(A(K, K))
        DO 10 I = K + 1, N
          IF (DABS(A(I, K)) .GT. MAXV) THEN
            MAXV = DABS(A(I, K))
            PIV = I
          END IF
   10   CONTINUE
        IF (PIV .NE. K) THEN
          DO 15 J = K, N
            TMP = A(K, J)
            A(K, J) = A(PIV, J)
            A(PIV, J) = TMP
   15     CONTINUE
          TMP = B(K)
          B(K) = B(PIV)
          B(PIV) = TMP
        END IF
        DO 30 I = K + 1, N
          FAC = A(I, K) / A(K, K)
          DO 20 J = K + 1, N
            A(I, J) = A(I, J) - FAC * A(K, J)
   20     CONTINUE
          B(I) = B(I) - FAC * B(K)
   30   CONTINUE
   40 CONTINUE

      DO 60 I = N, 1, -1
        TMP = B(I)
        DO 50 J = I + 1, N
          TMP = TMP - A(I, J) * B(J)
   50   CONTINUE
        B(I) = TMP / A(I, I)
   60 CONTINUE
      END

      DOUBLE PRECISION FUNCTION FUNC1(X)
      DOUBLE PRECISION X
      FUNC1 = DSIN(X)
      END

      DOUBLE PRECISION FUNCTION SIMPSON(F, A, B, N)
      DOUBLE PRECISION F, A, B, H, S, X
      EXTERNAL F
      INTEGER N, I
      H = (B - A) / DBLE(N)
      S = F(A) + F(B)
      DO 10 I = 1, N - 1
        X = A + DBLE(I) * H
        IF (MOD(I, 2) .EQ. 1) THEN
          S = S + 4.0D0 * F(X)
        ELSE
          S = S + 2.0D0 * F(X)
        END IF
   10 CONTINUE
      SIMPSON = S * H / 3.0D0
      END
