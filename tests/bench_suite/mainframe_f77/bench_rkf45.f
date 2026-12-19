C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib ODE RKF45 (Shampine & Watts adaptive
C     Runge-Kutta-Fehlberg 4(5) integrator on Arenstorf 3-body orbit + Lorenz).
      SUBROUTINE ARENST(T, Y, YP)
      IMPLICIT NONE
      DOUBLE PRECISION T, Y(4), YP(4)
      DOUBLE PRECISION MU, MUP, R1, R2, D1, D2
      MU  = 0.012277471D0
      MUP = 1.0D0 - MU
      R1 = (Y(1) + MU) * (Y(1) + MU) + Y(2) * Y(2)
      R2 = (Y(1) - MUP) * (Y(1) - MUP) + Y(2) * Y(2)
      D1 = R1 * DSQRT(R1)
      D2 = R2 * DSQRT(R2)
      YP(1) = Y(3)
      YP(2) = Y(4)
      YP(3) = Y(1) + 2.0D0 * Y(4) - MUP * (Y(1) + MU) / D1
     $        - MU * (Y(1) - MUP) / D2
      YP(4) = Y(2) - 2.0D0 * Y(3) - MUP * Y(2) / D1
     $        - MU * Y(2) / D2
      RETURN
      END

      SUBROUTINE LORENZ(T, Y, YP)
      IMPLICIT NONE
      DOUBLE PRECISION T, Y(3), YP(3)
      YP(1) = 10.0D0 * (Y(2) - Y(1))
      YP(2) = Y(1) * (28.0D0 - Y(3)) - Y(2)
      YP(3) = Y(1) * Y(2) - (8.0D0 / 3.0D0) * Y(3)
      RETURN
      END

      PROGRAM BRKF45
      IMPLICIT NONE
      INTEGER NSAMP, S, R, I, K, IFLAG, IWORK(5), STEP
      PARAMETER (NSAMP = 5)
      DOUBLE PRECISION Y4(4), Y3(3), WORK(27)
      DOUBLE PRECISION T, TOUT, RELERR, ABSERR, CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      EXTERNAL ARENST, LORENZ, RKF45, F77CLK

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0

C        Part 1: Arenstorf restricted 3-body periodic orbit
         DO 50 R = 1, 90
            Y4(1) = 0.994D0
            Y4(2) = 0.0D0
            Y4(3) = 0.0D0
            Y4(4) = -2.0015851063790825D0 + 1.0D-5 * DBLE(MOD(R, 7))
            T = 0.0D0
            RELERR = 1.0D-9
            ABSERR = 1.0D-9
            IFLAG = 1
            DO 40 STEP = 1, 20
               TOUT = DBLE(STEP) * 0.85326085D0
   35          CALL RKF45(ARENST, 4, Y4, T, TOUT, RELERR, ABSERR,
     $                    IFLAG, WORK, IWORK)
               IF (IFLAG .EQ. 4) GOTO 35
               IF (IFLAG .EQ. 3) GOTO 35
   40       CONTINUE
            CHKSUM = CHKSUM + Y4(1) + Y4(2) + 0.1D0 * (Y4(3) + Y4(4))
   50    CONTINUE

C        Part 2: Coupled 3D Lorenz attractor integration
         DO 70 R = 1, 90
            Y3(1) = 1.0D0 + 0.01D0 * DBLE(MOD(R, 11))
            Y3(2) = 1.0D0
            Y3(3) = 1.0D0
            T = 0.0D0
            RELERR = 1.0D-8
            ABSERR = 1.0D-8
            IFLAG = 1
            DO 65 STEP = 1, 15
               TOUT = DBLE(STEP) * 0.5D0
   62          CALL RKF45(LORENZ, 3, Y3, T, TOUT, RELERR, ABSERR,
     $                    IFLAG, WORK, IWORK)
               IF (IFLAG .EQ. 4) GOTO 62
               IF (IFLAG .EQ. 3) GOTO 62
   65       CONTINUE
            CHKSUM = CHKSUM + 0.01D0 * (Y3(1) + Y3(2) + Y3(3))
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
  900 FORMAT('BENCH=f77_rkf45 MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
