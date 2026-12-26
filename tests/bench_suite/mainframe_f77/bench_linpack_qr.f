C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib LINPACK Cholesky (DPOFA/DPOSL) +
C     Householder QR with column pivoting (DQRDC/DQRSL) on double-precision
C     SPD and overdetermined least-squares systems.
      PROGRAM BLINQR
      IMPLICIT NONE
      INTEGER NSPD, NR, NC, NSAMP, I, J, K, R, S, INFO
      PARAMETER (NSPD = 200, NR = 240, NC = 120, NSAMP = 5)
      DOUBLE PRECISION AS0(NSPD, NSPD), AS(NSPD, NSPD), BS(NSPD)
      DOUBLE PRECISION X0(NR, NC), X(NR, NC)
      DOUBLE PRECISION QRAUX(NC), WORK(NC)
      DOUBLE PRECISION Y(NR), QY(NR), QTY(NR), BQR(NC), RSD(NR), XB(NR)
      INTEGER JPVT(NC)
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS
      DOUBLE PRECISION F77CLK, CHKSUM
      EXTERNAL F77CLK, DPOFA, DPOSL, DQRDC, DQRSL

C     Build diagonally dominant symmetric positive-definite matrix AS0
      DO 20 J = 1, NSPD
         DO 10 I = 1, J
            TMP = DBLE(MOD(I * 19 + J * 23, 89) - 44) / 200.0D0
            AS0(I, J) = TMP
            AS0(J, I) = TMP
   10    CONTINUE
         AS0(J, J) = AS0(J, J) + 18.0D0
   20 CONTINUE

C     Build well-conditioned full-rank overdetermined matrix X0 (NR x NC)
      DO 35 J = 1, NC
         DO 30 I = 1, NR
            X0(I, J) = DBLE(MOD(I * 13 + J * 37, 97) - 48) / 100.0D0
            IF (I .EQ. J) X0(I, J) = X0(I, J) + 6.0D0
   30    CONTINUE
   35 CONTINUE

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0

C        1. LINPACK Cholesky DPOFA + multi-RHS DPOSL (20 reps x 200x200)
         DO 60 R = 1, 20
            DO 45 J = 1, NSPD
               DO 40 I = 1, J
                  AS(I, J) = AS0(I, J)
   40          CONTINUE
               AS(J, J) = AS(J, J) + DBLE(R) * 0.05D0
   45       CONTINUE
            CALL DPOFA(AS, NSPD, NSPD, INFO)
            IF (INFO .NE. 0) STOP 1
            DO 55 K = 1, 4
               DO 50 I = 1, NSPD
                  BS(I) = DBLE(MOD(I * 7 + R * 3 + K * 11, 53) - 26)
     $                    * 0.1D0
   50          CONTINUE
               CALL DPOSL(AS, NSPD, NSPD, BS)
               DO 52 I = 1, NSPD
                  CHKSUM = CHKSUM + (DABS(BS(I)) + BS(I) * 0.3D0)
     $                     * DBLE(I) * 0.01D0
   52          CONTINUE
   55       CONTINUE
   60    CONTINUE

C        2. LINPACK Householder QR DQRDC (with pivoting) + DQRSL (14 reps)
         DO 90 R = 1, 14
            DO 70 J = 1, NC
               JPVT(J) = 0
               DO 65 I = 1, NR
                  X(I, J) = X0(I, J)
   65          CONTINUE
               X(J, J) = X(J, J) + DBLE(R) * 0.02D0
   70       CONTINUE
            CALL DQRDC(X, NR, NR, NC, QRAUX, JPVT, WORK, 1)
            DO 75 I = 1, NR
               Y(I) = DBLE(MOD(I * 17 + R * 29, 71) - 35) * 0.1D0
   75       CONTINUE
            CALL DQRSL(X, NR, NR, NC, QRAUX, Y, QY, QTY, BQR, RSD, XB,
     $                 11111, INFO)
            IF (INFO .NE. 0) STOP 2
            DO 80 J = 1, NC
               CHKSUM = CHKSUM + (DABS(BQR(J)) + BQR(J) * 0.25D0)
     $                  * DBLE(JPVT(J)) * 0.05D0
   80       CONTINUE
            DO 85 I = 1, NR
               CHKSUM = CHKSUM + DABS(RSD(I)) * 0.02D0
     $                  + XB(I) * 0.01D0
   85       CONTINUE
   90    CONTINUE

         T1 = F77CLK()
         IF (S .GE. 1) TIMES(S) = (T1 - T0) * 1000.0D0
  100 CONTINUE

      DO 140 I = 2, NSAMP
         TMP = TIMES(I)
         K = I - 1
  130    IF (K .GE. 1) THEN
            IF (TIMES(K) .GT. TMP) THEN
               TIMES(K + 1) = TIMES(K)
               K = K - 1
               GOTO 130
            END IF
         END IF
         TIMES(K + 1) = TMP
  140 CONTINUE
      MEDMS = TIMES((NSAMP + 1) / 2)
      MINMS = TIMES(1)

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM * 100.0D0)
  900 FORMAT('BENCH=f77_linpack_qr MEDIAN_MS=', F10.3, ' MIN_MS=',
     $       F10.3, ' CHK=', I12)
      END
