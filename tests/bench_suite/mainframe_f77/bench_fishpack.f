C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib FISHPACK (NCAR Swarztrauber & Sweet
C     HWSCRT/GENBUN direct 2D elliptic Helmholtz/Poisson PDE solver via
C     cyclic reduction on a 128x128 Cartesian grid).
      PROGRAM BFISHP
      IMPLICIT NONE
      INTEGER M, N, IDIMF, LWORK, NSAMP, S, R, I, J, K, IERROR
      PARAMETER (M = 128, N = 128, IDIMF = M + 1, LWORK = 4096)
      PARAMETER (NSAMP = 5)
      REAL A, B, C, D, ELMBDA, PERTRB, DX, DY, X, Y, PI
      REAL F(IDIMF, N + 1), BDA(N + 1), BDB(N + 1)
      REAL BDC(M + 1), BDD(M + 1), W(LWORK)
      DOUBLE PRECISION CHKSUM, T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS
      DOUBLE PRECISION F77CLK
      EXTERNAL HWSCRT, F77CLK

      PI = 3.14159265E0
      A = 0.0E0
      B = 1.0E0
      C = 0.0E0
      D = 1.0E0
      DX = (B - A) / REAL(M)
      DY = (D - C) / REAL(N)

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 70 R = 1, 20
            ELMBDA = -REAL(R) * 0.5E0
            DO 20 J = 1, N + 1
               Y = C + REAL(J - 1) * DY
               BDA(J) = 0.0E0
               BDB(J) = SIN(PI * Y) * 0.25E0
               DO 15 I = 1, M + 1
                  X = A + REAL(I - 1) * DX
                  F(I, J) = -2.0E0 * PI * PI * SIN(PI * X) * SIN(PI * Y)
     $                      + 0.1E0 * COS(2.0E0 * PI * X) * SIN(PI * Y)
   15          CONTINUE
   20       CONTINUE
            DO 25 I = 1, M + 1
               BDC(I) = 0.0E0
               BDD(I) = 0.0E0
   25       CONTINUE

C           Dirichlet on X (MBDCND=1), Dirichlet on Y (NBDCND=1)
            CALL HWSCRT(A, B, M, 1, BDA, BDB, C, D, N, 1, BDC, BDD,
     $                  ELMBDA, F, IDIMF, PERTRB, IERROR, W)
            IF (IERROR .NE. 0) STOP 1

            DO 40 J = 2, N, 4
               DO 35 I = 2, M, 4
                  CHKSUM = CHKSUM + DBLE(F(I, J))
   35          CONTINUE
   40       CONTINUE
   70    CONTINUE
         T1 = F77CLK()
         IF (S .GE. 1) TIMES(S) = (T1 - T0) * 1000.0D0
  100 CONTINUE

      DO 140 I = 2, NSAMP
         TMP = TIMES(I)
         K = I - 1
  130    IF (K .GE. 1) THEN
            IF (TIMES(K) .GT. TMP) THEN
               TIMES(K+1) = TIMES(K)
               K = K - 1
               GOTO 130
            END IF
         END IF
         TIMES(K+1) = TMP
  140 CONTINUE
      MEDMS = TIMES((NSAMP + 1) / 2)
      MINMS = TIMES(1)

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM * 100.0D0)
  900 FORMAT('BENCH=f77_fishpack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
