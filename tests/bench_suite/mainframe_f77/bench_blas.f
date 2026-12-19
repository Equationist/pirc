C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib Reference BLAS (L1/L2/L3)
C     Paired 1-to-1 with mainframe_c/bench_cblas.c.
      PROGRAM BBLAS
      IMPLICIT NONE
      INTEGER NMAT, NVEC, NSAMP, I, J, R, S, K
      PARAMETER (NMAT = 192, NVEC = 65536, NSAMP = 5)
      DOUBLE PRECISION DA(NMAT,NMAT), DB(NMAT,NMAT), DC(NMAT,NMAT)
      DOUBLE PRECISION DL(NMAT,NMAT), DX(NVEC), DY(NVEC)
      REAL SA(NMAT,NMAT), SB(NMAT,NMAT), SC(NMAT,NMAT)
      DOUBLE PRECISION VA, VB, DOTACC, SUMD, SUMS, T0, T1, TIMES(NSAMP)
      DOUBLE PRECISION TMP, MEDMS, MINMS, F77CLK, DDOT
      EXTERNAL F77CLK, DDOT, DAXPY, DGEMV, DGEMM, SGEMM, DTRSM

      DO 20 J = 1, NMAT
         DO 10 I = 1, NMAT
            VA = DBLE(MOD((I-1)*13 + (J-1)*7, 97) - 48) / 97.0D0
            VB = DBLE(MOD((I-1)*5 + (J-1)*11, 89) - 44) / 89.0D0
            DA(I,J) = VA
            DB(I,J) = VB
            IF (I .EQ. J) THEN
               DL(I,J) = 4.0D0
            ELSE IF (I .GT. J) THEN
               DL(I,J) = VA * 0.01D0
            ELSE
               DL(I,J) = 0.0D0
            END IF
            SA(I,J) = REAL(VA)
            SB(I,J) = REAL(VB)
   10    CONTINUE
   20 CONTINUE
      DO 30 I = 1, NVEC
         DX(I) = DBLE(MOD((I-1)*17, 101) - 50) / 101.0D0
   30 CONTINUE

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         DO 45 J = 1, NMAT
            DO 40 I = 1, NMAT
               DC(I,J) = 0.0D0
               SC(I,J) = 0.0E0
   40       CONTINUE
   45    CONTINUE
         DO 50 I = 1, NVEC
            DY(I) = 0.5D0
   50    CONTINUE

         DOTACC = 0.0D0
         DO 60 R = 1, 40
            CALL DAXPY(NVEC, 1.0001D0, DX, 1, DY, 1)
            DOTACC = DOTACC + DDOT(NVEC, DX, 1, DY, 1)
   60    CONTINUE

         DO 70 R = 1, 40
            CALL DGEMV('N', NMAT, NMAT, 1.0D0, DA, NMAT, DX, 1,
     $                 0.5D0, DY, 1)
   70    CONTINUE

         DO 80 R = 1, 2
            CALL DGEMM('N', 'N', NMAT, NMAT, NMAT, 1.0D0, DA, NMAT,
     $                 DB, NMAT, 0.25D0, DC, NMAT)
   80    CONTINUE

         DO 85 R = 1, 4
            CALL SGEMM('N', 'N', NMAT, NMAT, NMAT, 1.0E0, SA, NMAT,
     $                 SB, NMAT, 0.25E0, SC, NMAT)
   85    CONTINUE

         CALL DTRSM('L', 'L', 'N', 'N', NMAT, NMAT, 1.0D0,
     $              DL, NMAT, DC, NMAT)

         T1 = F77CLK()
         IF (S .GE. 1) TIMES(S) = (T1 - T0) * 1000.0D0
  100 CONTINUE

      SUMD = DOTACC * 1.0D-6
      SUMS = 0.0D0
      DO 120 J = 1, NMAT
         DO 110 I = 1, NMAT
            SUMD = SUMD + DC(I,J)
            SUMS = SUMS + DBLE(SC(I,J))
  110    CONTINUE
  120 CONTINUE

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

      WRITE(*, 900) MEDMS, MINMS,
     $              NINT(SUMD * 100.0D0) + NINT(SUMS * 10.0D0)
  900 FORMAT('BENCH=f77_blas MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
