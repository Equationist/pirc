C Copyright (c) 2026 Ummon Karpe
C SPDX-License-Identifier: MIT
C
C Embedded Fortran 77 MCU Benchmark: Netlib Single-Precision LINPACK + BLAS
C   Upstream: Netlib LINPACK (SGEFA, SGESL) + Reference BLAS (SAXPY, SDOT,
C   SSCAL, ISAMAX), Public Domain. Exercises dense 20x20 LU factorization
C   and triangular solve in single-precision REAL on bare-metal MCUs.

      INTEGER FUNCTION F77LIN()
      INTEGER N, LDA, I, J, R, INFO, IPVT(20), S1, S2, QI
      PARAMETER (N = 20, LDA = 20)
      REAL A(LDA, N), B(N), XREF(N), ERR
      EXTERNAL SGEFA, SGESL

      S1 = 1
      S2 = 0

      DO 50 R = 1, 6
         DO 20 J = 1, N
            DO 10 I = 1, N
               IF (I .EQ. J) THEN
                  A(I, J) = 12.0 + 0.1 * REAL(MOD(I + R, 7))
               ELSE
                  A(I, J) = 0.05 * REAL(MOD(I * 7 + J * 13 + R, 11) - 5)
               END IF
   10       CONTINUE
            XREF(J) = 1.0 + 0.05 * REAL(J) - 0.02 * REAL(R)
   20    CONTINUE

         DO 30 I = 1, N
            B(I) = 0.0
            DO 25 J = 1, N
               B(I) = B(I) + A(I, J) * XREF(J)
   25       CONTINUE
   30    CONTINUE

         CALL SGEFA(A, LDA, N, IPVT, INFO)
         IF (INFO .NE. 0) THEN
            F77LIN = -1
            RETURN
         END IF
         CALL SGESL(A, LDA, N, IPVT, B, 0)

         ERR = 0.0
         DO 40 I = 1, N
            ERR = ERR + ABS(B(I) - XREF(I))
            QI = INT(B(I) * 1000.0 + 0.5)
            IF (QI .LT. 0) QI = -QI
            S1 = MOD(S1 + MOD(QI, 65521), 65521)
            S2 = MOD(S2 + S1, 32749)
   40    CONTINUE
         IF (ERR .GT. 0.01) THEN
            F77LIN = -2
            RETURN
         END IF
   50 CONTINUE

      F77LIN = S2 * 65536 + S1
      RETURN
      END
