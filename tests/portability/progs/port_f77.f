C Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
C Cross-platform portability probe for Fortran 77 (f77-pir).
C Returns 42 on full pass, or 1..8 identifying the failing sub-check.

      INTEGER FUNCTION PORTTEST()
      INTEGER VAL, TAIL, HALF, TAG, FLAG
      COMMON /PLAYOUT/ TAG, VAL, HALF, FLAG, TAIL
      INTEGER GTAB(4), GACC
      COMMON /PGLOB/ GTAB, GACC
      INTEGER MAT(2, 4), I, J, S, SW, K
      INTEGER SUM10, SUMMAT, DEEP1, DISP, CHKAR
      INTEGER EA(2), EB
      EQUIVALENCE (EA(1), EB)

C     1. COMMON block layout & cross-subroutine mutation
      TAG  = -17
      VAL  = 1193046
      HALF = -321
      FLAG = 99
      TAIL = -77777
      CALL MUTREC()
      IF (TAG .NE. 23 .OR. VAL .NE. 1194046 .OR. HALF .NE. 456 .OR.
     $    FLAG .NE. 7 .OR. TAIL .NE. -78000) THEN
          PORTTEST = 1
          RETURN
      ENDIF

C     2. 2D column-major array stride & by-ref passing
      DO 20 J = 1, 4
          MAT(1, J) = J * 1000
          MAT(2, J) = J * 10
   20 CONTINUE
      IF (SUMMAT(MAT, 4) .NE. 10100) THEN
          PORTTEST = 2
          RETURN
      ENDIF

C     3. 10-argument calling convention (forces stack spill on all ABIs)
      S = SUM10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10)
      IF (S .NE. -55) THEN
          PORTTEST = 3
          RETURN
      ENDIF

C     4. EQUIVALENCE memory aliasing & by-ref isolation check
      EA(1) = 100
      EA(2) = -30
      EB = EB + 10
      IF (EA(1) .NE. 110 .OR. EA(2) .NE. -30) THEN
          PORTTEST = 4
          RETURN
      ENDIF

C     5. Multi-level call chain preserving live locals across 10-arg calls
      IF (DEEP1(5, 10) .NE. 195) THEN
          PORTTEST = 5
          RETURN
      ENDIF

C     6. Signed integer division / MOD & negative operands
      IF (CHKAR(-17, 5) .EQ. 0) THEN
          PORTTEST = 6
          RETURN
      ENDIF

C     7. DATA-initialized COMMON array & cross-call mutation
      GTAB(1) = 11
      GTAB(2) = -22
      GTAB(3) = 33
      GTAB(4) = -44
      GACC = 100
      CALL BUMPGL(1, 5)
      CALL BUMPGL(2, 10)
      CALL BUMPGL(4, 44)
      IF (GACC .NE. 104 .OR.
     $    GTAB(1) + GTAB(2) + GTAB(3) + GTAB(4) .NE. -19) THEN
          PORTTEST = 7
          RETURN
      ENDIF

C     8. Computed GOTO dispatch table
      SW = 0
      DO 80 K = 0, 10
          SW = SW + DISP(K)
   80 CONTINUE
      IF (SW .NE. 129) THEN
          PORTTEST = 8
          RETURN
      ENDIF

      PORTTEST = 42
      RETURN
      END

      SUBROUTINE MUTREC()
      INTEGER TAG, VAL, HALF, FLAG, TAIL
      COMMON /PLAYOUT/ TAG, VAL, HALF, FLAG, TAIL
      IF (TAG .NE. -17 .OR. VAL .NE. 1193046 .OR. HALF .NE. -321 .OR.
     $    FLAG .NE. 99 .OR. TAIL .NE. -77777) THEN
          VAL = -1
          RETURN
      ENDIF
      TAG  = 23
      VAL  = VAL + 1000
      HALF = 456
      FLAG = 7
      TAIL = TAIL - 223
      RETURN
      END

      INTEGER FUNCTION SUMMAT(M, N)
      INTEGER N, M(2, N), J, TOT
      TOT = 0
      DO 10 J = 1, N
          TOT = TOT + M(1, J) + M(2, J)
   10 CONTINUE
      SUMMAT = TOT
      RETURN
      END

      INTEGER FUNCTION SUM10(A0, A1, A2, A3, A4, A5, A6, A7, A8, A9)
      INTEGER A0, A1, A2, A3, A4, A5, A6, A7, A8, A9
      SUM10 = A0*1 + A1*2 + A2*3 + A3*4 + A4*5 +
     $        A5*6 + A6*7 + A7*8 + A8*9 + A9*10
      RETURN
      END

      INTEGER FUNCTION DEEP3(N, X)
      INTEGER N, X, A, B, C, SUM10
      A = X + N * 3
      B = X - N * 2
      C = SUM10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10)
      DEEP3 = (X + 2) + ((X + 1) + 8) + A * 2 - B + (C + 55)
      RETURN
      END

      INTEGER FUNCTION DEEP2(N, X)
      INTEGER N, X, A, B, C, SUB, SUM10, DEEP3
      A = X + N * 3
      B = X - N * 2
      C = SUM10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10)
      SUB = DEEP3(N - 1, X + 1)
      DEEP2 = SUB + A * 2 - B + (C + 55)
      RETURN
      END

      INTEGER FUNCTION DEEP1(N, X)
      INTEGER N, X, A, B, C, SUB, SUM10, DEEP2
      INTEGER A2, B2, C2, SUB2
      A = X + N * 3
      B = X - N * 2
      C = SUM10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10)
      A2 = (X + 1) + (N - 1) * 3
      B2 = (X + 1) - (N - 1) * 2
      C2 = SUM10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10)
      SUB2 = DEEP2(N - 2, X + 2)
      SUB = SUB2 + A2 * 2 - B2 + (C2 + 55)
      DEEP1 = SUB + A * 2 - B + (C + 55)
      RETURN
      END

      INTEGER FUNCTION CHKAR(NV, DV)
      INTEGER NV, DV
      IF (NV / DV .NE. -3 .OR. MOD(NV, DV) .NE. -2) THEN
          CHKAR = 0
          RETURN
      ENDIF
      CHKAR = 1
      RETURN
      END

      SUBROUTINE BUMPGL(IDX, DELTA)
      INTEGER IDX, DELTA
      INTEGER GTAB(4), GACC
      COMMON /PGLOB/ GTAB, GACC
      GACC = GACC + GTAB(IDX) + DELTA
      GTAB(IDX) = GTAB(IDX) + 1
      RETURN
      END

      INTEGER FUNCTION DISP(K)
      INTEGER K
      IF (K .LT. 0 .OR. K .GT. 10) THEN
          DISP = K * 2
          RETURN
      ENDIF
      GOTO (10, 20, 30, 90, 90, 40, 90, 90, 90, 90, 50), K + 1
   10 DISP = 3
      RETURN
   20 DISP = 7
      RETURN
   30 DISP = -5
      RETURN
   40 DISP = 19
      RETURN
   50 DISP = 31
      RETURN
   90 DISP = K * 2
      RETURN
      END
