C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: SPARSKIT-style CSR SpMV (AMUX) + Conjugate Gradient
C     on a 2D 5-point Poisson PDE grid (128x128 = 16384 unknowns, ~81408 nonzeros).
      SUBROUTINE AMUX(N, X, Y, A, JA, IA)
      IMPLICIT NONE
      INTEGER N, JA(*), IA(N+1), I, K
      DOUBLE PRECISION X(*), Y(*), A(*), T
      DO 20 I = 1, N
         T = 0.0D0
         DO 10 K = IA(I), IA(I+1) - 1
            T = T + A(K) * X(JA(K))
   10    CONTINUE
         Y(I) = T
   20 CONTINUE
      RETURN
      END

      PROGRAM BSPARS
      IMPLICIT NONE
      INTEGER NX, N, NNZMAX, NSAMP, I, J, ROW, K, IT, S, R
      PARAMETER (NX = 128, N = NX*NX, NNZMAX = 5*N, NSAMP = 5)
      INTEGER IA(N+1), JA(NNZMAX)
      DOUBLE PRECISION A(NNZMAX), X(N), B(N), RES(N), P(N), AP(N)
      DOUBLE PRECISION RZOLD, RZNEW, PAP, ALPHA, BETA, CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      EXTERNAL F77CLK, AMUX

C     Assemble 2D 5-point Laplacian in CSR format
      K = 1
      DO 20 J = 1, NX
         DO 10 I = 1, NX
            ROW = (J - 1) * NX + I
            IA(ROW) = K
            IF (J .GT. 1) THEN
               A(K) = -1.0D0
               JA(K) = ROW - NX
               K = K + 1
            END IF
            IF (I .GT. 1) THEN
               A(K) = -1.0D0
               JA(K) = ROW - 1
               K = K + 1
            END IF
            A(K) = 4.05D0
            JA(K) = ROW
            K = K + 1
            IF (I .LT. NX) THEN
               A(K) = -1.0D0
               JA(K) = ROW + 1
               K = K + 1
            END IF
            IF (J .LT. NX) THEN
               A(K) = -1.0D0
               JA(K) = ROW + NX
               K = K + 1
            END IF
            B(ROW) = DSIN(DBLE(I) * 0.05D0) * DCOS(DBLE(J) * 0.07D0)
   10    CONTINUE
   20 CONTINUE
      IA(N + 1) = K

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         DO 80 R = 1, 2
            DO 30 I = 1, N
               X(I) = 0.0D0
               RES(I) = B(I)
               P(I) = B(I)
   30       CONTINUE
            RZOLD = 0.0D0
            DO 35 I = 1, N
               RZOLD = RZOLD + RES(I) * RES(I)
   35       CONTINUE
            DO 70 IT = 1, 80
               CALL AMUX(N, P, AP, A, JA, IA)
               PAP = 0.0D0
               DO 40 I = 1, N
                  PAP = PAP + P(I) * AP(I)
   40          CONTINUE
               ALPHA = RZOLD / PAP
               RZNEW = 0.0D0
               DO 50 I = 1, N
                  X(I) = X(I) + ALPHA * P(I)
                  RES(I) = RES(I) - ALPHA * AP(I)
                  RZNEW = RZNEW + RES(I) * RES(I)
   50          CONTINUE
               BETA = RZNEW / RZOLD
               DO 60 I = 1, N
                  P(I) = RES(I) + BETA * P(I)
   60          CONTINUE
               RZOLD = RZNEW
   70       CONTINUE
   80    CONTINUE
         T1 = F77CLK()
         IF (S .GE. 1) TIMES(S) = (T1 - T0) * 1000.0D0
  100 CONTINUE

      CHKSUM = 0.0D0
      DO 110 I = 1, N
         CHKSUM = CHKSUM + X(I) * DBLE(MOD(I, 97) - 48)
  110 CONTINUE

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
  900 FORMAT('BENCH=f77_sparskit MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
