C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib ODEPACK (LLNL Alan Hindmarsh DLSODE
C     stiff BDF ODE integrator with dense Jacobian & Newton iteration on
C     Robertson chemical kinetics and Van der Pol stiff oscillator).
      SUBROUTINE FROB(NEQ, T, Y, YDOT)
      IMPLICIT NONE
      INTEGER NEQ
      DOUBLE PRECISION T, Y(3), YDOT(3)
      YDOT(1) = -0.04D0 * Y(1) + 1.0D4 * Y(2) * Y(3)
      YDOT(3) = 3.0D7 * Y(2) * Y(2)
      YDOT(2) = -YDOT(1) - YDOT(3)
      RETURN
      END

      SUBROUTINE JROB(NEQ, T, Y, ML, MU, PD, NRPD)
      IMPLICIT NONE
      INTEGER NEQ, ML, MU, NRPD
      DOUBLE PRECISION T, Y(3), PD(NRPD, 3)
      PD(1, 1) = -0.04D0
      PD(1, 2) = 1.0D4 * Y(3)
      PD(1, 3) = 1.0D4 * Y(2)
      PD(2, 1) = 0.04D0
      PD(2, 2) = -1.0D4 * Y(3) - 6.0D7 * Y(2)
      PD(2, 3) = -1.0D4 * Y(2)
      PD(3, 1) = 0.0D0
      PD(3, 2) = 6.0D7 * Y(2)
      PD(3, 3) = 0.0D0
      RETURN
      END

      SUBROUTINE FVDP(NEQ, T, Y, YDOT)
      IMPLICIT NONE
      INTEGER NEQ
      DOUBLE PRECISION T, Y(2), YDOT(2), MUVAL
      COMMON /VDPPAR/ MUVAL
      YDOT(1) = Y(2)
      YDOT(2) = MUVAL * (1.0D0 - Y(1) * Y(1)) * Y(2) - Y(1)
      RETURN
      END

      SUBROUTINE JVDP(NEQ, T, Y, ML, MU, PD, NRPD)
      IMPLICIT NONE
      INTEGER NEQ, ML, MU, NRPD
      DOUBLE PRECISION T, Y(2), PD(NRPD, 2), MUVAL
      COMMON /VDPPAR/ MUVAL
      PD(1, 1) = 0.0D0
      PD(1, 2) = 1.0D0
      PD(2, 1) = -2.0D0 * MUVAL * Y(1) * Y(2) - 1.0D0
      PD(2, 2) = MUVAL * (1.0D0 - Y(1) * Y(1))
      RETURN
      END

      PROGRAM BODEPK
      IMPLICIT NONE
      INTEGER NSAMP, S, R, I, K, ITOL, ITASK, ISTATE, IOPT, LRW, LIW
      INTEGER MF, NEQ, IOUT, IWORK(30)
      PARAMETER (NSAMP = 5, LRW = 80, LIW = 30)
      DOUBLE PRECISION Y(3), T, TOUT, RTOL, ATOL(3), RWORK(LRW)
      DOUBLE PRECISION MUVAL, CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      COMMON /VDPPAR/ MUVAL
      EXTERNAL FROB, JROB, FVDP, JVDP, DLSODE, F77CLK

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0

C        1. Stiff Robertson chemical kinetics across 10 decades of time
         DO 40 R = 1, 180
            NEQ = 3
            Y(1) = 1.0D0
            Y(2) = 0.0D0
            Y(3) = 0.0D0
            T = 0.0D0
            TOUT = 0.4D0
            ITOL = 2
            RTOL = 1.0D-6
            ATOL(1) = 1.0D-8
            ATOL(2) = 1.0D-12
            ATOL(3) = 1.0D-8
            ITASK = 1
            ISTATE = 1
            IOPT = 1
            RWORK(5) = 0.0D0
            RWORK(6) = 0.0D0
            RWORK(7) = 0.0D0
            IWORK(5) = 0
            IWORK(6) = 5000
            IWORK(7) = 0
            IWORK(8) = 0
            IWORK(9) = 0
            IWORK(10) = 0
            MF = 21
            DO 30 IOUT = 1, 9
               CALL DLSODE(FROB, NEQ, Y, T, TOUT, ITOL, RTOL, ATOL,
     $                     ITASK, ISTATE, IOPT, RWORK, LRW, IWORK, LIW,
     $                     JROB, MF)
               IF (ISTATE .LT. 0) STOP 1
               CHKSUM = CHKSUM + Y(1) + Y(2) * 1.0D4 + Y(3)
               TOUT = TOUT * 10.0D0
   30       CONTINUE
   40    CONTINUE

C        2. Stiff Van der Pol oscillator (mu = 200..400, BDF with Jacobian)
         DO 60 R = 1, 40
            MUVAL = 200.0D0 + 4.0D0 * DBLE(R)
            NEQ = 2
            Y(1) = 2.0D0
            Y(2) = 0.0D0
            T = 0.0D0
            TOUT = 50.0D0
            ITOL = 1
            RTOL = 1.0D-8
            ATOL(1) = 1.0D-10
            ITASK = 1
            ISTATE = 1
            IOPT = 1
            RWORK(5) = 0.0D0
            RWORK(6) = 0.0D0
            RWORK(7) = 0.0D0
            IWORK(5) = 0
            IWORK(6) = 5000
            IWORK(7) = 0
            IWORK(8) = 0
            IWORK(9) = 0
            IWORK(10) = 0
            MF = 21
            DO 50 IOUT = 1, 4
               CALL DLSODE(FVDP, NEQ, Y, T, TOUT, ITOL, RTOL, ATOL,
     $                     ITASK, ISTATE, IOPT, RWORK, LRW, IWORK, LIW,
     $                     JVDP, MF)
               IF (ISTATE .LT. 0) STOP 2
               CHKSUM = CHKSUM + Y(1) + 0.01D0 * Y(2)
               TOUT = TOUT + 50.0D0
   50       CONTINUE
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

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM * 10.0D0)
  900 FORMAT('BENCH=f77_odepack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
