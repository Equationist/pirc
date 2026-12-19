C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib MINPACK (LMDIF1 nonlinear least squares)
      SUBROUTINE FCN(M, N, X, FVEC, IFLAG)
      IMPLICIT NONE
      INTEGER M, N, IFLAG, I
      DOUBLE PRECISION X(N), FVEC(M), T, YOBS
      DO 10 I = 1, M
         T = DBLE(I - 1) * 0.1D0
         YOBS = 0.3754D0 + 1.9358D0 * DEXP(-0.1286D0 * T)
     $          - 1.4647D0 * DEXP(-0.2216D0 * T)
         FVEC(I) = (X(1) + X(2) * DEXP(-X(4) * T)
     $              + X(3) * DEXP(-X(5) * T)) - YOBS
   10 CONTINUE
      RETURN
      END

      PROGRAM BMINP
      IMPLICIT NONE
      INTEGER M, N, LWA, NSAMP, I, R, S, K, INFO
      PARAMETER (M = 40, N = 5, LWA = M*N + 5*N + M, NSAMP = 5)
      INTEGER IWA(N)
      DOUBLE PRECISION X(N), FVEC(M), WA(LWA), TOL, CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      EXTERNAL FCN, LMDIF1, F77CLK

      TOL = 1.0D-10
      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 60 R = 1, 80
            X(1) = 0.5D0 + 0.001D0 * DBLE(MOD(R, 17))
            X(2) = 1.5D0
            X(3) = -1.0D0
            X(4) = 0.1D0
            X(5) = 0.2D0
            CALL LMDIF1(FCN, M, N, X, FVEC, TOL, INFO, IWA, WA, LWA)
            DO 40 I = 1, N
               CHKSUM = CHKSUM + X(I)
   40       CONTINUE
   60    CONTINUE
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
  900 FORMAT('BENCH=f77_minpack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
