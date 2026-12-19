C Copyright (c) 2026 Ummon Karpe
C SPDX-License-Identifier: MIT
C
C Embedded Fortran 77 MCU Kernel 2:
C   Single-Precision (REAL) 4-Stage Biquad IIR Cascade + 32-Point Radix-2 FFT
C   Exercises bare-metal MCU f32 hardware FPU (Cortex-M4F, RV32IMAFC) vs
C   soft-float (Cortex-M0, RV32IMAC) with zero libm transcendentals.

      INTEGER FUNCTION F77FFT()
      INTEGER NFFT, NBIQ, R, I, K, J, LEN, HALF, STEP
      PARAMETER (NFFT = 32, NBIQ = 4)
      REAL XR(NFFT), XI(NFFT)
      REAL B0(NBIQ), B1(NBIQ), B2(NBIQ), A1(NBIQ), A2(NBIQ)
      REAL S1B(NBIQ), S2B(NBIQ)
      REAL TW_R(16), TW_I(16)
      REAL X, Y, WR, WI, TR, TI, ANG, PI, S_SIN, S_COS
      INTEGER S1, S2, QI, MIXS1, MIXS2

      PI = 3.14159265
C     Precompute 16 twiddle factors using polynomial sin/cos (no libm)
      DO 10 K = 1, 16
          ANG = -2.0 * PI * REAL(K - 1) / REAL(NFFT)
          TW_R(K) = S_COS(ANG)
          TW_I(K) = S_SIN(ANG)
   10 CONTINUE

      B0(1) = 0.2512
      B1(1) = 0.5024
      B2(1) = 0.2512
      A1(1) = -0.1716
      A2(1) = 0.1764
      B0(2) = 0.1980
      B1(2) = 0.3960
      B2(2) = 0.1980
      A1(2) = -0.3510
      A2(2) = 0.1430
      B0(3) = 0.1425
      B1(3) = 0.2850
      B2(3) = 0.1425
      A1(3) = -0.5820
      A2(3) = 0.1520
      B0(4) = 0.0950
      B1(4) = 0.1900
      B2(4) = 0.0950
      A1(4) = -0.7410
      A2(4) = 0.1210
      DO 15 K = 1, NBIQ
          S1B(K) = 0.0
          S2B(K) = 0.0
   15 CONTINUE

      S1 = 1
      S2 = 0

      DO 100 R = 1, 12
C         Synthesize 32-sample input frame
          DO 20 I = 1, NFFT
              XR(I) = REAL(MOD(I * 37 + R * 53, 128) - 64) * 0.015625
              XI(I) = 0.0
   20     CONTINUE

C         4-stage transposed direct-form-II biquad cascade
          DO 35 K = 1, NBIQ
              DO 30 I = 1, NFFT
                  X = XR(I)
                  Y = B0(K) * X + S1B(K)
                  S1B(K) = B1(K) * X - A1(K) * Y + S2B(K)
                  S2B(K) = B2(K) * X - A2(K) * Y
                  XR(I) = Y
   30         CONTINUE
   35     CONTINUE

C         Bit-reversal permutation for 32-point FFT
          J = 1
          DO 45 I = 1, NFFT - 1
              IF (I .LT. J) THEN
                  TR = XR(I)
                  XR(I) = XR(J)
                  XR(J) = TR
                  TI = XI(I)
                  XI(I) = XI(J)
                  XI(J) = TI
              ENDIF
              K = NFFT / 2
   42         IF (K .GE. 1 .AND. J .GT. K) THEN
                  J = J - K
                  K = K / 2
                  GOTO 42
              ENDIF
              J = J + K
   45     CONTINUE

C         Cooley-Tukey radix-2 butterfly stages
          LEN = 2
   50     IF (LEN .LE. NFFT) THEN
              HALF = LEN / 2
              STEP = NFFT / LEN
              DO 65 I = 1, NFFT, LEN
                  DO 60 K = 0, HALF - 1
                      WR = TW_R(K * STEP + 1)
                      WI = TW_I(K * STEP + 1)
                      TR = WR * XR(I + K + HALF) - WI * XI(I + K + HALF)
                      TI = WR * XI(I + K + HALF) + WI * XR(I + K + HALF)
                      XR(I + K + HALF) = XR(I + K) - TR
                      XI(I + K + HALF) = XI(I + K) - TI
                      XR(I + K) = XR(I + K) + TR
                      XI(I + K) = XI(I + K) + TI
   60             CONTINUE
   65         CONTINUE
              LEN = LEN * 2
              GOTO 50
          ENDIF

          DO 80 I = 1, NFFT, 2
              QI = INT((XR(I) * XR(I) + XI(I) * XI(I)) * 1000.0)
              S1 = MIXS1(S1, QI)
              S2 = MIXS2(S2, S1)
   80     CONTINUE
  100 CONTINUE

      F77FFT = S2 * 65536 + S1
      RETURN
      END

      REAL FUNCTION S_SIN(X)
      REAL X, T, X2
      T = X
   10 IF (T .GT. 3.14159265) THEN
          T = T - 6.28318530
          GOTO 10
      ENDIF
   20 IF (T .LT. -3.14159265) THEN
          T = T + 6.28318530
          GOTO 20
      ENDIF
      X2 = T * T
      S_SIN = T * (1.0 - X2 * (0.16666667 - X2 * (0.00833333
     $        - X2 * 0.00019841)))
      RETURN
      END

      REAL FUNCTION S_COS(X)
      REAL X, S_SIN
      S_COS = S_SIN(X + 1.57079632)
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
