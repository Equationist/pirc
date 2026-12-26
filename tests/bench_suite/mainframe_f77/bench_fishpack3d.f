C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib FISHPACK 3D (NCAR Adams, Swarztrauber
C     & Sweet HW3CRT/POIS3D/POS3D1 direct 3D elliptic Helmholtz/Poisson PDE
C     solver on a 48x48x48 Cartesian grid with FFTPACK RFFT/COST transforms
C     and Z-direction tridiagonal sweeps).
      PROGRAM BFISH3
      IMPLICIT NONE
      INTEGER L, M, N, LDIMF, MDIMF, LWORK, NSAMP, S, R, I, J, K
      INTEGER IERROR, KK
      PARAMETER (L = 48, M = 48, N = 48)
      PARAMETER (LDIMF = L + 1, MDIMF = M + 1, LWORK = 2048)
      PARAMETER (NSAMP = 5)
      REAL XS, XF, YS, YF, ZS, ZF, DX, DY, DZ, X, Y, Z, PI
      REAL ELMBDA, PERTRB
      REAL F(LDIMF, MDIMF, N + 1)
      REAL BDXS(MDIMF, N + 1), BDXF(MDIMF, N + 1)
      REAL BDYS(LDIMF, N + 1), BDYF(LDIMF, N + 1)
      REAL BDZS(LDIMF, M + 1), BDZF(LDIMF, M + 1)
      REAL W(LWORK)
      DOUBLE PRECISION CHKSUM, T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS
      DOUBLE PRECISION F77CLK
      EXTERNAL HW3CRT, F77CLK

      PI = 3.14159265E0
      XS = 0.0E0
      XF = 1.0E0
      YS = 0.0E0
      YF = 1.0E0
      ZS = 0.0E0
      ZF = 1.0E0
      DX = (XF - XS) / REAL(L)
      DY = (YF - YS) / REAL(M)
      DZ = (ZF - ZS) / REAL(N)

      DO 10 J = 1, M + 1
         DO 11 K = 1, N + 1
            BDXS(J, K) = 0.0E0
            BDXF(J, K) = 0.0E0
   11    CONTINUE
   10 CONTINUE
      DO 12 I = 1, L + 1
         DO 13 K = 1, N + 1
            BDYS(I, K) = 0.0E0
            BDYF(I, K) = 0.0E0
   13    CONTINUE
   12 CONTINUE
      DO 14 I = 1, L + 1
         DO 15 J = 1, M + 1
            BDZS(I, J) = 0.0E0
            BDZF(I, J) = 0.0E0
   15    CONTINUE
   14 CONTINUE

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 70 R = 1, 8
            ELMBDA = -1.0E0 - REAL(R) * 0.5E0
            DO 30 K = 1, N + 1
               Z = ZS + REAL(K - 1) * DZ
               DO 25 J = 1, M + 1
                  Y = YS + REAL(J - 1) * DY
                  DO 20 I = 1, L + 1
                     X = XS + REAL(I - 1) * DX
                     IF (MOD(R, 2) .EQ. 1) THEN
                        IF (K .EQ. 1 .OR. K .EQ. N + 1) THEN
                           F(I, J, K) = 0.0E0
                        ELSE
                           F(I, J, K) = COS(2.0E0 * PI * X)
     $                                * COS(PI * Y) * SIN(PI * Z)
     $                                + 0.15E0 * SIN(2.0E0 * PI * X)
     $                                * SIN(PI * Z)
                        END IF
                     ELSE
                        F(I, J, K) = COS(PI * X)
     $                             * COS(2.0E0 * PI * Y)
     $                             * COS(2.0E0 * PI * Z)
     $                             + 0.2E0 * COS(2.0E0 * PI * Y)
     $                             * SIN(2.0E0 * PI * Z)
                     END IF
   20             CONTINUE
   25          CONTINUE
   30       CONTINUE

            IF (MOD(R, 2) .EQ. 1) THEN
C              Periodic X (RFFT), Neumann Y (COST), Dirichlet Z (TRID)
               CALL HW3CRT(XS, XF, L, 0, BDXS, BDXF,
     $                     YS, YF, M, 3, BDYS, BDYF,
     $                     ZS, ZF, N, 1, BDZS, BDZF,
     $                     ELMBDA, LDIMF, MDIMF, F, PERTRB, IERROR, W)
            ELSE
C              Neumann X (COST), Periodic Y (RFFT), Periodic Z (NPEROD=0)
               CALL HW3CRT(XS, XF, L, 3, BDXS, BDXF,
     $                     YS, YF, M, 0, BDYS, BDYF,
     $                     ZS, ZF, N, 0, BDZS, BDZF,
     $                     ELMBDA, LDIMF, MDIMF, F, PERTRB, IERROR, W)
            END IF
            IF (IERROR .NE. 0) STOP 1

            DO 50 K = 2, N, 4
               DO 45 J = 2, M, 4
                  DO 40 I = 2, L, 4
                     CHKSUM = CHKSUM + (ABS(DBLE(F(I, J, K)))
     $                        + DBLE(F(I, J, K)) * 0.25D0)
     $                        * DBLE(I + 2 * J + 3 * K) * 0.01D0
   40             CONTINUE
   45          CONTINUE
   50       CONTINUE
   70    CONTINUE
         T1 = F77CLK()
         IF (S .GE. 1) TIMES(S) = (T1 - T0) * 1000.0D0
  100 CONTINUE

      DO 140 I = 2, NSAMP
         TMP = TIMES(I)
         KK = I - 1
  130    IF (KK .GE. 1) THEN
            IF (TIMES(KK) .GT. TMP) THEN
               TIMES(KK + 1) = TIMES(KK)
               KK = KK - 1
               GOTO 130
            END IF
         END IF
         TIMES(KK + 1) = TMP
  140 CONTINUE
      MEDMS = TIMES((NSAMP + 1) / 2)
      MINMS = TIMES(1)

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM * 100.0D0)
  900 FORMAT('BENCH=f77_fishpack3d MEDIAN_MS=', F10.3, ' MIN_MS=',
     $       F10.3, ' CHK=', I12)
      END
