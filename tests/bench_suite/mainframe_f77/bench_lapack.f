C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib LAPACK blocked Level-3 BLAS linear
C     algebra (DPOTRF/DPOTRS Cholesky and DGETRF/DGETRS LU factorization).
      PROGRAM BLAPCK
      IMPLICIT NONE
      INTEGER N, NRHS, NSAMP, S, R, I, J, K, INFO, IPIV(160)
      PARAMETER (N = 160, NRHS = 8, NSAMP = 5)
      DOUBLE PRECISION A(N, N), A0(N, N), B(N, NRHS), B0(N, NRHS)
      DOUBLE PRECISION SPD(N, N), CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      EXTERNAL DPOTRF, DPOTRS, DGETRF, DGETRS, F77CLK

C     Build deterministic SPD and general diagonally-dominant matrices
      DO 20 J = 1, N
         DO 10 I = 1, N
            A0(I, J) = DSIN(DBLE(I) * 0.13D0 + DBLE(J) * 0.29D0)
            SPD(I, J) = DCOS(DBLE(I - J) * 0.09D0) / (1.0D0 +
     $                  0.05D0 * DBLE((I - J) * (I - J)))
            IF (I .EQ. J) THEN
               A0(I, J) = A0(I, J) + 25.0D0
               SPD(I, J) = SPD(I, J) + 30.0D0
            END IF
   10    CONTINUE
         DO 15 K = 1, NRHS
            B0(J, K) = DCOS(DBLE(J * K) * 0.07D0)
   15    CONTINUE
   20 CONTINUE

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 60 R = 1, 10
C           1. Blocked Cholesky DPOTRF + DPOTRS
            DO 32 J = 1, N
               DO 31 I = 1, N
                  A(I, J) = SPD(I, J)
   31          CONTINUE
               DO 33 K = 1, NRHS
                  B(J, K) = B0(J, K) + 0.01D0 * DBLE(R)
   33          CONTINUE
   32       CONTINUE
            CALL DPOTRF('L', N, A, N, INFO)
            IF (INFO .NE. 0) STOP 1
            CALL DPOTRS('L', N, NRHS, A, N, B, N, INFO)
            IF (INFO .NE. 0) STOP 2
            DO 36 K = 1, NRHS
               DO 35 I = 1, N
                  CHKSUM = CHKSUM + B(I, K)
   35          CONTINUE
   36       CONTINUE

C           2. Blocked LU DGETRF + DGETRS
            DO 42 J = 1, N
               DO 41 I = 1, N
                  A(I, J) = A0(I, J)
   41          CONTINUE
               DO 43 K = 1, NRHS
                  B(J, K) = B0(J, K)
   43          CONTINUE
   42       CONTINUE
            CALL DGETRF(N, N, A, N, IPIV, INFO)
            IF (INFO .NE. 0) STOP 3
            CALL DGETRS('N', N, NRHS, A, N, IPIV, B, N, INFO)
            IF (INFO .NE. 0) STOP 4
            DO 46 K = 1, NRHS
               DO 45 I = 1, N
                  CHKSUM = CHKSUM + B(I, K)
   45          CONTINUE
   46       CONTINUE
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
  900 FORMAT('BENCH=f77_lapack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
