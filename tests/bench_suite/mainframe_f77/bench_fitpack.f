C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib Dierckx FITPACK (CURFIT + SPLEV
C     smoothing cubic B-spline approximation and dense evaluation).
      PROGRAM BFITP
      IMPLICIT NONE
      INTEGER M, NEST, LWRK, MEVAL, NSAMP, S, R, I, J, K, N, IER, IOPT
      PARAMETER (M = 200, NEST = 208, K = 3, MEVAL = 600, NSAMP = 5)
      PARAMETER (LWRK = M * (K + 1) + NEST * (7 + 3 * K))
      INTEGER IWRK(NEST)
      REAL X(M), Y(M), W(M), T(NEST), C(NEST), WRK(LWRK)
      REAL XE(MEVAL), YE(MEVAL), XB, XEND, SFAC, FP, XI, PHASE
      DOUBLE PRECISION CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      EXTERNAL CURFIT, SPLEV, F77CLK

      XB = 0.0
      XEND = 10.0
      DO 10 I = 1, M
         X(I) = 10.0 * REAL(I - 1) / REAL(M - 1)
         W(I) = 1.0
   10 CONTINUE
      DO 15 I = 1, MEVAL
         XE(I) = 10.0 * REAL(I - 1) / REAL(MEVAL - 1)
   15 CONTINUE

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 60 R = 1, 70
            PHASE = 0.07 * REAL(MOD(R, 19))
            DO 20 I = 1, M
               XI = X(I)
               Y(I) = SIN(1.7 * XI + PHASE)
     $                + 0.45 * COS(3.9 * XI - 0.5 * PHASE)
     $                + 0.15 * EXP(-0.25 * XI)
     $                + 0.02 * REAL(MOD(I * 17 + R * 13, 11) - 5)
   20       CONTINUE

            IOPT = 0
            SFAC = 0.5 + 0.25 * REAL(MOD(R, 5))
            CALL CURFIT(IOPT, M, X, Y, W, XB, XEND, K, SFAC, NEST,
     $                  N, T, C, FP, WRK, LWRK, IWRK, IER)
            CALL SPLEV(T, N, C, K, XE, YE, MEVAL, IER)

            DO 30 I = 1, MEVAL, 5
               CHKSUM = CHKSUM + DBLE(YE(I))
   30       CONTINUE
            CHKSUM = CHKSUM + DBLE(FP) * 0.1D0
   60    CONTINUE
         T1 = F77CLK()
         IF (S .GE. 1) TIMES(S) = (T1 - T0) * 1000.0D0
  100 CONTINUE

      DO 140 I = 2, NSAMP
         TMP = TIMES(I)
         J = I - 1
  130    IF (J .GE. 1) THEN
            IF (TIMES(J) .GT. TMP) THEN
               TIMES(J+1) = TIMES(J)
               J = J - 1
               GOTO 130
            END IF
         END IF
         TIMES(J+1) = TMP
  140 CONTINUE
      MEDMS = TIMES((NSAMP + 1) / 2)
      MINMS = TIMES(1)

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM * 10.0D0)
  900 FORMAT('BENCH=f77_fitpack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
