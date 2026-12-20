C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib EISPACK Golub-Reinsch SVD +
C     unsymmetric QR eigensolver (BALANC/ELMHES/ELTRAN/HQR2/BALBAK).
      PROGRAM BEISPK
      IMPLICIT NONE
      INTEGER M, N, NE, NSAMP, S, R, I, J, K, IERR, LOW, IGH
      PARAMETER (M = 96, N = 72, NE = 80, NSAMP = 5)
      INTEGER IWORK(NE)
      DOUBLE PRECISION A0(M, N), A(M, N), U(M, N), V(N, N)
      DOUBLE PRECISION W(N), RV1(N)
      DOUBLE PRECISION H0(NE, NE), H(NE, NE), Z(NE, NE)
      DOUBLE PRECISION WR(NE), WI(NE), SCALE(NE)
      DOUBLE PRECISION CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      EXTERNAL SVD, BALANC, ELMHES, ELTRAN, HQR2, BALBAK, F77CLK

      DO 20 J = 1, N
         DO 10 I = 1, M
            A0(I, J) = DSIN(DBLE(I) * 0.17D0 - DBLE(J) * 0.23D0)
     $                 + 0.3D0 * DCOS(DBLE(I + J) * 0.11D0)
   10    CONTINUE
   20 CONTINUE

      DO 25 J = 1, NE
         DO 24 I = 1, NE
            H0(I, J) = DSIN(DBLE(I) * 0.19D0 + DBLE(J) * 0.31D0)
     $                 * (1.0D0 / (1.0D0 + 0.1D0 * DBLE(IABS(I - J))))
            IF (I .EQ. J) H0(I, J) = H0(I, J) + 2.5D0
   24    CONTINUE
   25 CONTINUE

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 60 R = 1, 4
C           1. Golub-Reinsch SVD (96x72)
            DO 32 J = 1, N
               DO 31 I = 1, M
                  A(I, J) = A0(I, J) + 0.002D0 * DBLE(R)
   31          CONTINUE
   32       CONTINUE
            CALL SVD(M, M, N, A, W, .TRUE., U, .TRUE., V, IERR, RV1)
            IF (IERR .NE. 0) STOP 1
            DO 35 I = 1, N
               CHKSUM = CHKSUM + W(I)
   35       CONTINUE

C           2. Unsymmetric QR eigenproblem (80x80)
            DO 42 J = 1, NE
               DO 41 I = 1, NE
                  H(I, J) = H0(I, J) + 0.001D0 * DBLE(R)
   41          CONTINUE
   42       CONTINUE
            CALL BALANC(NE, NE, H, LOW, IGH, SCALE)
            CALL ELMHES(NE, NE, LOW, IGH, H, IWORK)
            CALL ELTRAN(NE, NE, LOW, IGH, H, IWORK, Z)
            CALL HQR2(NE, NE, LOW, IGH, H, WR, WI, Z, IERR)
            IF (IERR .NE. 0) STOP 2
            CALL BALBAK(NE, NE, LOW, IGH, SCALE, NE, Z)
            DO 45 I = 1, NE
               CHKSUM = CHKSUM + WR(I) + DABS(WI(I))
   45       CONTINUE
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
  900 FORMAT('BENCH=f77_eispack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
