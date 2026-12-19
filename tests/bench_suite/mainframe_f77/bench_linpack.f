C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib LINPACK (DGEFA/DGESL) + EISPACK (TQL2)
      PROGRAM BLINP
      IMPLICIT NONE
      INTEGER N, NEIG, NSAMP, I, J, R, S, K, INFO, IERR
      PARAMETER (N = 200, NEIG = 220, NSAMP = 5)
      DOUBLE PRECISION A(N,N), A0(N,N), B(N)
      INTEGER IPVT(N)
      DOUBLE PRECISION D(NEIG), E(NEIG), Z(NEIG,NEIG)
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS
      DOUBLE PRECISION F77CLK, CHKSUM
      EXTERNAL F77CLK, DGEFA, DGESL, TQL2

      DO 20 J = 1, N
         DO 10 I = 1, N
            A0(I,J) = DBLE(MOD(I*17 + J*31, 101) - 50) / 100.0D0
            IF (I .EQ. J) A0(I,J) = A0(I,J) + 12.0D0
   10    CONTINUE
   20 CONTINUE

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
C        1. LINPACK LU factorization + triangular solve (6 reps x 200x200)
         DO 60 R = 1, 6
            DO 35 J = 1, N
               DO 30 I = 1, N
                  A(I,J) = A0(I,J)
   30          CONTINUE
               B(J) = DBLE(J + R) * 0.01D0
   35       CONTINUE
            CALL DGEFA(A, N, N, IPVT, INFO)
            CALL DGESL(A, N, N, IPVT, B, 0)
            DO 40 I = 1, N
               CHKSUM = CHKSUM + B(I) * DBLE(I)
   40       CONTINUE
   60    CONTINUE

C        2. EISPACK TQL2 symmetric tridiagonal eigensolver (2 reps x 220x220)
         DO 85 R = 1, 2
            DO 75 J = 1, NEIG
               D(J) = 2.0D0 + 0.01D0 * DBLE(MOD(J * 7 + R, 19))
               E(J) = -0.5D0
               DO 70 I = 1, NEIG
                  Z(I,J) = 0.0D0
   70          CONTINUE
               Z(J,J) = 1.0D0
   75       CONTINUE
            E(1) = 0.0D0
            CALL TQL2(NEIG, NEIG, D, E, Z, IERR)
            DO 80 I = 1, NEIG
               CHKSUM = CHKSUM + D(I) * 0.1D0 + Z(I,1)
   80       CONTINUE
   85    CONTINUE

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
  900 FORMAT('BENCH=f77_linpack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
