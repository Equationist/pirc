C Copyright (c) 2026 Ummon Karpe
C SPDX-License-Identifier: MIT
C
C Embedded Fortran 77 MCU Kernel 3:
C   Fixed-Point Q15 Motor SVPWM + Quarter-Wave Sine LUT + 5-Tap Median Filter
C   Zero-float microcontroller control kernel in Fortran 77: table interpolation,
C   Clarke/Park transforms, 6-sector SVPWM duties, and PI actuator regulation.

      INTEGER FUNCTION F77MOT()
      INTEGER SINLUT(33), WIN(5)
      COMMON /MOTLUT/ SINLUT
      INTEGER STEP, THETA, SEED, IA, IB, IALP, IBET, SN, CS
      INTEGER ID, IQ, ERRD, ERRQ, INTD, INTQ, VD, VQ, VALP, VBET
      INTEGER TA, TB, TC, MED, S1, S2
      INTEGER SINQ15, Q15MUL, SAT16, MED5, MIXS1, MIXS2

      CALL MOTINI()
      DO 5 STEP = 1, 5
          WIN(STEP) = 1800 + STEP * 5
    5 CONTINUE
      INTD = 0
      INTQ = 0
      THETA = 0
      SEED = 21947
      S1 = 1
      S2 = 0

      DO 100 STEP = 1, 140
          SEED = MOD(SEED * 1103 + 7919, 65521)
          THETA = MOD(THETA + 731, 65536)

          IA = SINQ15(THETA) / 2 + (MOD(SEED, 256) - 128)
          IB = SINQ15(MOD(THETA + 43691, 65536)) / 2

          IALP = IA
          IBET = SAT16(((IA + 2 * IB) * 18919) / 32768)

          SN = SINQ15(THETA)
          CS = SINQ15(MOD(THETA + 16384, 65536))

          ID = SAT16(Q15MUL(IALP, CS) + Q15MUL(IBET, SN))
          IQ = SAT16(Q15MUL(IBET, CS) - Q15MUL(IALP, SN))

          ERRD = -ID
          ERRQ = 12000 - IQ
          INTD = INTD + ERRD / 16
          INTQ = INTQ + ERRQ / 16
          IF (INTD .GT. 24000) INTD = 24000
          IF (INTD .LT. -24000) INTD = -24000
          IF (INTQ .GT. 24000) INTQ = 24000
          IF (INTQ .LT. -24000) INTQ = -24000

          VD = SAT16(ERRD / 2 + INTD)
          VQ = SAT16(ERRQ / 2 + INTQ)

          VALP = SAT16(Q15MUL(VD, CS) - Q15MUL(VQ, SN))
          VBET = SAT16(Q15MUL(VD, SN) + Q15MUL(VQ, CS))

          CALL SVPWM(VALP, VBET, TA, TB, TC)

          WIN(MOD(STEP - 1, 5) + 1) = 1600 + MOD(SEED * 3, 1024)
          MED = MED5(WIN)

          S1 = MIXS1(S1, TA + TB * 17 + TC * 31 + MED)
          S2 = MIXS2(S2, S1)
  100 CONTINUE

      F77MOT = S2 * 65536 + S1
      RETURN
      END

      SUBROUTINE MOTINI()
      INTEGER SINLUT(33)
      COMMON /MOTLUT/ SINLUT
      SINLUT(1)  =     0
      SINLUT(2)  =  1608
      SINLUT(3)  =  3212
      SINLUT(4)  =  4808
      SINLUT(5)  =  6393
      SINLUT(6)  =  7962
      SINLUT(7)  =  9512
      SINLUT(8)  = 11039
      SINLUT(9)  = 12539
      SINLUT(10) = 14010
      SINLUT(11) = 15446
      SINLUT(12) = 16846
      SINLUT(13) = 18204
      SINLUT(14) = 19519
      SINLUT(15) = 20787
      SINLUT(16) = 22005
      SINLUT(17) = 23170
      SINLUT(18) = 24279
      SINLUT(19) = 25329
      SINLUT(20) = 26319
      SINLUT(21) = 27245
      SINLUT(22) = 28105
      SINLUT(23) = 28898
      SINLUT(24) = 29621
      SINLUT(25) = 30273
      SINLUT(26) = 30852
      SINLUT(27) = 31356
      SINLUT(28) = 31785
      SINLUT(29) = 32137
      SINLUT(30) = 32412
      SINLUT(31) = 32609
      SINLUT(32) = 32728
      SINLUT(33) = 32767
      RETURN
      END

      INTEGER FUNCTION SAT16(X)
      INTEGER X
      IF (X .GT. 32767) THEN
          SAT16 = 32767
      ELSEIF (X .LT. -32768) THEN
          SAT16 = -32768
      ELSE
          SAT16 = X
      ENDIF
      RETURN
      END

      INTEGER FUNCTION Q15MUL(A, B)
      INTEGER A, B, SAT16
      Q15MUL = SAT16((A * B) / 32768)
      RETURN
      END

      INTEGER FUNCTION SINQ15(ANG)
      INTEGER ANG, QUAD, POS, IDX, FRAC, Y0, Y1, V
      INTEGER SINLUT(33)
      COMMON /MOTLUT/ SINLUT
      QUAD = ANG / 16384
      POS  = MOD(ANG, 16384)
      IF (MOD(QUAD, 2) .EQ. 1) POS = 16384 - POS
      IDX  = POS / 512
      FRAC = MOD(POS, 512)
      IF (IDX .GE. 32) THEN
          V = SINLUT(33)
      ELSE
          Y0 = SINLUT(IDX + 1)
          Y1 = SINLUT(IDX + 2)
          V = Y0 + ((Y1 - Y0) * FRAC) / 512
      ENDIF
      IF (QUAD .GE. 2) V = -V
      SINQ15 = V
      RETURN
      END

      SUBROUTINE SVPWM(VALP, VBET, TA, TB, TC)
      INTEGER VALP, VBET, TA, TB, TC
      INTEGER VA, VB, VC, VMIN, VMAX, VCOM, DA, DB, DC
      VA = VBET
      VB = (VALP * 28378 - VBET * 16384) / 32768
      VC = (-VALP * 28378 - VBET * 16384) / 32768
      VMIN = VA
      IF (VB .LT. VMIN) VMIN = VB
      IF (VC .LT. VMIN) VMIN = VC
      VMAX = VA
      IF (VB .GT. VMAX) VMAX = VB
      IF (VC .GT. VMAX) VMAX = VC
      VCOM = (VMIN + VMAX) / 2
      DA = 2048 + ((VA - VCOM) * 2047) / 32768
      DB = 2048 + ((VB - VCOM) * 2047) / 32768
      DC = 2048 + ((VC - VCOM) * 2047) / 32768
      IF (DA .LT. 0) DA = 0
      IF (DA .GT. 4095) DA = 4095
      IF (DB .LT. 0) DB = 0
      IF (DB .GT. 4095) DB = 4095
      IF (DC .LT. 0) DC = 0
      IF (DC .GT. 4095) DC = 4095
      TA = DA
      TB = DB
      TC = DC
      RETURN
      END

      INTEGER FUNCTION MED5(W)
      INTEGER W(5), A(5), I, J, T
      DO 10 I = 1, 5
          A(I) = W(I)
   10 CONTINUE
      DO 30 I = 2, 5
          T = A(I)
          J = I - 1
   20     IF (J .GE. 1) THEN
              IF (A(J) .GT. T) THEN
                  A(J + 1) = A(J)
                  J = J - 1
                  GOTO 20
              ENDIF
          ENDIF
          A(J + 1) = T
   30 CONTINUE
      MED5 = A(3)
      RETURN
      END

      INTEGER FUNCTION MIXS1(S1, V)
      INTEGER S1, V, T
      T = MOD(V, 65521)
      IF (T .LT. 0) T = T + 65521
      MIXS1 = MOD(S1 + T, 65521)
      RETURN
      END

      INTEGER FUNCTION MIXS2(S2, S1)
      INTEGER S2, S1
      MIXS2 = MOD(S2 + S1, 32749)
      RETURN
      END
