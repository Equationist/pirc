C Copyright (c) 2026 Ummon Karpe
C SPDX-License-Identifier: MIT
C
C Embedded Fortran 77 MCU Kernel:
C   12-Tap Fixed-Point Q12 FIR Filter + 4x4 State-Space Update
C   Exercises COMMON blocks, 1D/2D column-major arrays, nested DO loops,
C   SUBROUTINE/FUNCTION calls, IF/ELSEIF/ELSE, MOD, and -C bounds checks.

      INTEGER FUNCTION F77EMB()
      INTEGER H(12), DLINE(12), AMAT(4, 4), XST(4)
      COMMON /DSPCOEF/ H, AMAT
      COMMON /DSPST/ DLINE, XST
      INTEGER S1, S2, T, XIN, YOUT, K, CLAMP
      INTEGER MIXS1, MIXS2

      CALL DSPINI()
      S1 = 1
      S2 = 0

      DO 100 T = 1, 96
C         Piecewise deterministic sensor waveform in Q12
          IF (MOD(T, 4) .EQ. 0) THEN
              XIN = MOD(T * 211 + 37, 2048) - 1024
          ELSEIF (MOD(T, 4) .EQ. 1) THEN
              XIN = 900 - MOD(T * 173, 1800)
          ELSEIF (MOD(T, 4) .EQ. 2) THEN
              XIN = -750 + MOD(T * 131, 1500)
          ELSE
              XIN = MOD(T * 97 + 503, 1600) - 800
          ENDIF

          CALL FIRSTP(XIN, YOUT)
          CALL MATUPD(YOUT)

          S1 = MIXS1(S1, YOUT)
          S2 = MIXS2(S2, S1)
          DO 90 K = 1, 4
              S1 = MIXS1(S1, XST(K))
              S2 = MIXS2(S2, S1)
   90     CONTINUE
  100 CONTINUE

      DO 110 K = 1, 12
          S1 = MIXS1(S1, CLAMP(DLINE(K), -4096, 4096))
          S2 = MIXS2(S2, S1)
  110 CONTINUE

      F77EMB = S2 * 65536 + S1
      RETURN
      END

      SUBROUTINE DSPINI()
      INTEGER H(12), DLINE(12), AMAT(4, 4), XST(4)
      COMMON /DSPCOEF/ H, AMAT
      COMMON /DSPST/ DLINE, XST
      INTEGER I, J

C     Symmetric 12-tap low-pass FIR coefficients (sum = 4096, Q12)
      H(1)  =  96
      H(2)  = 192
      H(3)  = 320
      H(4)  = 416
      H(5)  = 480
      H(6)  = 544
      H(7)  = 544
      H(8)  = 480
      H(9)  = 416
      H(10) = 320
      H(11) = 192
      H(12) =  96

      DO 10 I = 1, 12
          DLINE(I) = 0
   10 CONTINUE

C     Diagonally dominant 4x4 state transition matrix (Q10)
      DO 30 J = 1, 4
          DO 20 I = 1, 4
              IF (I .EQ. J) THEN
                  AMAT(I, J) = 768 - I * 32
              ELSEIF (I .LT. J) THEN
                  AMAT(I, J) = 48 + (I + J) * 8
              ELSE
                  AMAT(I, J) = -(36 + (I - J) * 12)
              ENDIF
   20     CONTINUE
          XST(J) = (J - 2) * 128
   30 CONTINUE
      RETURN
      END

      SUBROUTINE FIRSTP(XIN, YOUT)
      INTEGER XIN, YOUT
      INTEGER H(12), DLINE(12), AMAT(4, 4), XST(4)
      COMMON /DSPCOEF/ H, AMAT
      COMMON /DSPST/ DLINE, XST
      INTEGER K, ACC, CLAMP

      DO 10 K = 12, 2, -1
          DLINE(K) = DLINE(K - 1)
   10 CONTINUE
      DLINE(1) = XIN

      ACC = 0
      DO 20 K = 1, 12
          ACC = ACC + H(K) * DLINE(K)
   20 CONTINUE
      YOUT = CLAMP(ACC / 4096, -4096, 4096)
      RETURN
      END

      SUBROUTINE MATUPD(UIN)
      INTEGER UIN
      INTEGER H(12), DLINE(12), AMAT(4, 4), XST(4)
      COMMON /DSPCOEF/ H, AMAT
      COMMON /DSPST/ DLINE, XST
      INTEGER XNEW(4), I, J, ACC, CLAMP

      DO 20 I = 1, 4
          ACC = 0
          DO 10 J = 1, 4
              ACC = ACC + AMAT(I, J) * XST(J)
   10     CONTINUE
          ACC = ACC / 1024 + (UIN * (5 - I)) / 16
          XNEW(I) = CLAMP(ACC, -8192, 8192)
   20 CONTINUE

      DO 30 I = 1, 4
          XST(I) = XNEW(I)
   30 CONTINUE
      RETURN
      END

      INTEGER FUNCTION CLAMP(V, LO, HI)
      INTEGER V, LO, HI
      IF (V .LT. LO) THEN
          CLAMP = LO
      ELSEIF (V .GT. HI) THEN
          CLAMP = HI
      ELSE
          CLAMP = V
      ENDIF
      RETURN
      END

      INTEGER FUNCTION MIXS1(S1, VAL)
      INTEGER S1, VAL, V
      V = MOD(VAL, 65521)
      IF (V .LT. 0) V = V + 65521
      MIXS1 = MOD(S1 + V, 65521)
      RETURN
      END

      INTEGER FUNCTION MIXS2(S2, S1)
      INTEGER S2, S1
      MIXS2 = MOD(S2 + S1, 32749)
      RETURN
      END
