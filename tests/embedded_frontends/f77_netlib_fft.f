C Copyright (c) 2026 Ummon Karpe
C SPDX-License-Identifier: MIT
C
C Embedded Fortran 77 MCU Benchmark: Netlib Single-Precision FFTPACK
C   Upstream: Netlib NCAR FFTPACK (RFFTI, RFFTF, RFFTB + mixed-radix 2/3/4/5
C   passes), Public Domain. Exercises real mixed-radix 60-pt and 64-pt FFT
C   and inverse FFT round-trip in bare-metal MCU SRAM.

      INTEGER FUNCTION F77FPK()
      INTEGER N60, N64, I, R, S1, S2, QI
      PARAMETER (N60 = 60, N64 = 64)
      REAL X60(N60), REF60(N60), W60(2 * N60 + 15)
      REAL X64(N64), REF64(N64), W64(2 * N64 + 15)
      REAL INV60, INV64, ERR
      EXTERNAL RFFTI, RFFTF, RFFTB

      CALL RFFTI(N60, W60)
      CALL RFFTI(N64, W64)
      INV60 = 1.0 / REAL(N60)
      INV64 = 1.0 / REAL(N64)

      S1 = 1
      S2 = 0

      DO 40 R = 1, 8
         DO 10 I = 1, N60
            REF60(I) = 0.01 * REAL(MOD(I * 19 + R * 7, 37) - 18)
            X60(I) = REF60(I)
   10    CONTINUE
         CALL RFFTF(N60, X60, W60)
         DO 15 I = 1, N60
            QI = INT(ABS(X60(I)) * 100.0 + 0.5)
            S1 = MOD(S1 + MOD(QI, 65521), 65521)
            S2 = MOD(S2 + S1, 32749)
   15    CONTINUE
         CALL RFFTB(N60, X60, W60)
         ERR = 0.0
         DO 18 I = 1, N60
            ERR = ERR + ABS(X60(I) * INV60 - REF60(I))
   18    CONTINUE
         IF (ERR .GT. 0.05) THEN
            F77FPK = -1
            RETURN
         END IF

         DO 20 I = 1, N64
            REF64(I) = 0.01 * REAL(MOD(I * 23 + R * 11, 41) - 20)
            X64(I) = REF64(I)
   20    CONTINUE
         CALL RFFTF(N64, X64, W64)
         DO 25 I = 1, N64
            QI = INT(ABS(X64(I)) * 100.0 + 0.5)
            S1 = MOD(S1 + MOD(QI, 65521), 65521)
            S2 = MOD(S2 + S1, 32749)
   25    CONTINUE
         CALL RFFTB(N64, X64, W64)
         ERR = 0.0
         DO 28 I = 1, N64
            ERR = ERR + ABS(X64(I) * INV64 - REF64(I))
   28    CONTINUE
         IF (ERR .GT. 0.05) THEN
            F77FPK = -2
            RETURN
         END IF
   40 CONTINUE

      F77FPK = S2 * 65536 + S1
      RETURN
      END
