C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib L-BFGS (Jorge Nocedal large-scale
C     limited-memory BFGS quasi-Newton unconstrained optimization on
C     coupled extended Rosenbrock & regularized trigonometric problems).
      PROGRAM BLBFGS
      IMPLICIT NONE
      INTEGER NDIM, MSAVE, NWORK, NSAMP, S, R, I, J, K
      INTEGER IPRINT(2), IFLAG, ICALL, N, M, MP, LP
      PARAMETER (NDIM = 400, MSAVE = 7, NSAMP = 5)
      PARAMETER (NWORK = NDIM * (2 * MSAVE + 1) + 2 * MSAVE)
      DOUBLE PRECISION X(NDIM), G(NDIM), DIAG(NDIM), W(NWORK)
      DOUBLE PRECISION F, EPS, XTOL, GTOL, STPMIN, STPMAX
      DOUBLE PRECISION T1V, T2V, CREG, CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      LOGICAL DIAGCO
      EXTERNAL LB2, LBFGS, F77CLK
      COMMON /LB3/ MP, LP, GTOL, STPMIN, STPMAX

      N = NDIM
      M = MSAVE
      IPRINT(1) = -1
      IPRINT(2) = 0
      DIAGCO = .FALSE.
      EPS = 1.0D-6
      XTOL = 1.0D-16

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 70 R = 1, 20
            CREG = 0.05D0 + 0.01D0 * DBLE(R)
            DO 10 J = 1, N, 2
               X(J) = -1.2D0 + 0.02D0 * DBLE(MOD(J + R, 11))
               X(J + 1) = 1.0D0 - 0.01D0 * DBLE(MOD(J, 7))
   10       CONTINUE
            IFLAG = 0
            ICALL = 0
   20       CONTINUE
            F = 0.0D0
            DO 30 J = 1, N, 2
               T1V = 1.0D0 - X(J)
               T2V = 1.0D1 * (X(J + 1) - X(J) * X(J))
               G(J + 1) = 2.0D1 * T2V + CREG * DSIN(X(J + 1))
               G(J) = -2.0D0 * (X(J) * G(J + 1) - X(J) * CREG
     $                 * DSIN(X(J + 1)) + T1V) + CREG * DSIN(X(J))
               F = F + T1V * T1V + T2V * T2V
     $               + CREG * (2.0D0 - DCOS(X(J)) - DCOS(X(J + 1)))
   30       CONTINUE
            CALL LBFGS(N, M, X, F, G, DIAGCO, DIAG, IPRINT, EPS, XTOL,
     $                 W, IFLAG)
            IF (IFLAG .LE. 0) GOTO 50
            ICALL = ICALL + 1
            IF (ICALL .LT. 400) GOTO 20
   50       CONTINUE
            DO 60 J = 1, N
               CHKSUM = CHKSUM + X(J)
   60       CONTINUE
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
  900 FORMAT('BENCH=f77_lbfgs MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
