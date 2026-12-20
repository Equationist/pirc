C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib SLATEC FNLIB (Wayne Fullerton
C     double-precision special functions: Bessel J0/J1/Y0/Y1, Gamma,
C     Error functions ERF/ERFC, and Airy Ai via Chebyshev series &
C     asymptotic expansions).
      PROGRAM BSLATC
      IMPLICIT NONE
      INTEGER NSAMP, S, R, I, K
      PARAMETER (NSAMP = 5)
      DOUBLE PRECISION X, Y, ACC, CHKSUM
      DOUBLE PRECISION DBESJ0, DBESJ1, DBESY0, DBESY1
      DOUBLE PRECISION DGAMMA, DERF, DERFC, DAI
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      EXTERNAL DBESJ0, DBESJ1, DBESY0, DBESY1, DGAMMA, DERF, DERFC, DAI
      EXTERNAL F77CLK

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 70 R = 1, 25
            ACC = 0.0D0
            DO 40 I = 1, 1600
               X = 0.15D0 + 0.015D0 * DBLE(I) + 0.002D0 * DBLE(R)
               ACC = ACC + DBESJ0(X) + DBESJ1(X)
     $                   + DBESY0(X) + DBESY1(X)
               Y = 0.25D0 + 0.003D0 * DBLE(I)
               ACC = ACC + DERF(Y) + DERFC(Y)
               IF (Y .LT. 4.8D0) THEN
                  ACC = ACC + 0.05D0 * DGAMMA(Y)
               END IF
               ACC = ACC + DAI(0.01D0 * DBLE(I) - 6.0D0)
   40       CONTINUE
            CHKSUM = CHKSUM + ACC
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

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM * 10.0D0)
  900 FORMAT('BENCH=f77_slatec MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
