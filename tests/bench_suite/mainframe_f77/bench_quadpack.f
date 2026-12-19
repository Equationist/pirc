C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib QUADPACK (DQAGS adaptive Gauss-Kronrod
C     21-point quadrature with Wynn epsilon extrapolation).
      DOUBLE PRECISION FUNCTION FQ1(X)
      IMPLICIT NONE
      DOUBLE PRECISION X, OMEGA, ALPHA
      COMMON /QPARAM/ OMEGA, ALPHA
      IF (X .LE. 0.0D0) THEN
         FQ1 = 0.0D0
      ELSE
         FQ1 = DCOS(OMEGA * X) / DSQRT(X)
      END IF
      RETURN
      END

      DOUBLE PRECISION FUNCTION FQ2(X)
      IMPLICIT NONE
      DOUBLE PRECISION X, OMEGA, ALPHA
      COMMON /QPARAM/ OMEGA, ALPHA
      IF (X .LE. 0.0D0) THEN
         FQ2 = 0.0D0
      ELSE
         FQ2 = DLOG(X) / (1.0D0 + ALPHA * X * X)
      END IF
      RETURN
      END

      DOUBLE PRECISION FUNCTION FQ3(X)
      IMPLICIT NONE
      DOUBLE PRECISION X, OMEGA, ALPHA, D
      COMMON /QPARAM/ OMEGA, ALPHA
      D = X - 0.37D0
      FQ3 = 1.0D0 / (D * D + ALPHA * ALPHA)
      RETURN
      END

      DOUBLE PRECISION FUNCTION FQ4(X)
      IMPLICIT NONE
      DOUBLE PRECISION X, OMEGA, ALPHA
      COMMON /QPARAM/ OMEGA, ALPHA
      FQ4 = DEXP(-ALPHA * X) * DSIN(OMEGA * X)
      RETURN
      END

      PROGRAM BQUAD
      IMPLICIT NONE
      INTEGER LIMIT, LENW, NSAMP, S, R, I, K, NEVAL, IER, LAST
      PARAMETER (LIMIT = 200, LENW = 4 * LIMIT, NSAMP = 5)
      INTEGER IWORK(LIMIT)
      DOUBLE PRECISION WORK(LENW), A, B, EPSABS, EPSREL, RES, ABSERR
      DOUBLE PRECISION OMEGA, ALPHA, CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      DOUBLE PRECISION FQ1, FQ2, FQ3, FQ4
      COMMON /QPARAM/ OMEGA, ALPHA
      EXTERNAL FQ1, FQ2, FQ3, FQ4, DQAGS, F77CLK

      EPSABS = 1.0D-10
      EPSREL = 1.0D-10

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 60 R = 1, 700
            OMEGA = 5.0D0 + 0.35D0 * DBLE(MOD(R, 37))
            ALPHA = 0.02D0 + 0.005D0 * DBLE(MOD(R, 29))

            A = 0.0D0
            B = 1.0D0
            CALL DQAGS(FQ1, A, B, EPSABS, EPSREL, RES, ABSERR,
     $                 NEVAL, IER, LIMIT, LENW, LAST, IWORK, WORK)
            CHKSUM = CHKSUM + RES

            CALL DQAGS(FQ2, A, B, EPSABS, EPSREL, RES, ABSERR,
     $                 NEVAL, IER, LIMIT, LENW, LAST, IWORK, WORK)
            CHKSUM = CHKSUM + RES

            CALL DQAGS(FQ3, A, B, EPSABS, EPSREL, RES, ABSERR,
     $                 NEVAL, IER, LIMIT, LENW, LAST, IWORK, WORK)
            CHKSUM = CHKSUM + RES * 0.01D0

            A = 0.0D0
            B = 3.141592653589793D0
            CALL DQAGS(FQ4, A, B, EPSABS, EPSREL, RES, ABSERR,
     $                 NEVAL, IER, LIMIT, LENW, LAST, IWORK, WORK)
            CHKSUM = CHKSUM + RES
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

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM * 1000.0D0)
  900 FORMAT('BENCH=f77_quadpack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
