      PROGRAM AUDIT_CODEGEN
      COMMON /FWDC/ FWDOK
      LOGICAL FWDOK

      DOUBLE PRECISION D
      REAL X, ARR(4), RX
      INTEGER N, NSH, I, R4, CG1, CG2
      INTEGER CNT1, CNT2, CNT3, CNT4
      INTEGER IMIN, IS1, IM1, APPLY2
      INTEGER*1 B1
      INTEGER*8 X8, K8, ONE8, R8A, R8B, R8C
      CHARACTER*1 C
      CHARACTER*2 SA, SB
      CHARACTER*6 PSTR
      COMPLEX C0, CMIX, CZERO
      DOUBLE COMPLEX Z1, Z2, Z3, Z4, Z5, Z6, Z7, ZA, ZB, ZC
      DOUBLE PRECISION DP05
      REAL R2
      LOGICAL OK1, OK2, OK3, OKB, OKZ, OKM1, OKM2, OKM3, OKM4
      LOGICAL OKM5, OKM6, OKM7, OKM8
      INTEGER ELIF_TEST, RT_ISHFT
      INTRINSIC MOD

      PARAMETER (ONE8 = 1)
      PARAMETER (PSTR = 'ABC' // 'DEF')

C     1. Float bit-pattern emit_cast (D=1.5, IF(D.GT.1.0), SIN(1.0))
      D = 1.5
      X = 0.0
      IF (D .GT. 1.0) X = SIN(1.0)
      WRITE(*, 100) D, X
  100 FORMAT('fcast:', F5.2, F8.5)

C     2. CHAR(expr) in OPCONV & emit_lvalue
      N = 321
      C = CHAR(N)
      OK1 = (CHAR(N) .EQ. C) .AND. (C .EQ. 'A')
      N = 64
      OK2 = (CHAR(N + 1) .EQ. 'A')
      B1 = -128
      C = CHAR(B1)
      OK3 = (CHAR(B1) .EQ. C) .AND. (ICHAR(C) .EQ. 128)
      WRITE(*, 101) OK1, OK2, OK3
  101 FORMAT('char:', 3L2)

C     3. P1_ENDELSE complex ELSE IF without ELSE (taken & not-taken)
      SA = 'AA'
      SB = 'BB'
      I = ELIF_TEST(SA, SB)
      SB = 'CC'
      N = ELIF_TEST(SA, SB)
      SA = 'XX'
      NSH = ELIF_TEST(SA, SB)
      WRITE(*, 102) I, N, NSH
  102 FORMAT('elif:', 3I2)

C     4. Shift-count & bitwise intrinsics
      NSH = 32
      OKB = BTEST(1, 32)
      OKZ = (Z'FFFFFFFF' .EQ. -1)
      WRITE(*, 103) ISHFTC(1, 4), ISHFTC(1, -1), ISHFT(42, 32),
     $              RT_ISHFT(42, NSH), OKB, RSHIFT(-1, 1), OKZ
  103 FORMAT('bits:', I3, I12, 2I2, L2, I11, L2)

C     5. INTEGER*8 literals, literal pool non-collision & computed GOTO
      X8 = 5000000000
      CALL SHOW4(1, R4)
      K8 = 1
      CALL SHOW8(K8, R8A)
      CALL SHOW8(ONE8, R8B)
      CALL SHOW8(5000000000, R8C)
      K8 = 4294967297
      CG1 = 9
      GOTO (110, 120), K8
      GOTO 125
  110 CG1 = 1
      GOTO 125
  120 CG1 = 2
  125 CONTINUE
      K8 = 2
      CG2 = 9
      GOTO (130, 140), K8
      GOTO 145
  130 CG2 = 1
      GOTO 145
  140 CG2 = 2
  145 CONTINUE
      WRITE(*, 104) X8, R4, R8A, R8B, R8C, CG1, CG2
  104 FORMAT('i8:', I11, I2, 2I2, I11, 2I2)

C     6. DO loop wraparound & REAL DO trip count
      CNT1 = 0
      DO 210 I = 2147483646, 2147483647, 1
        CNT1 = CNT1 + 1
  210 CONTINUE
      CNT2 = 0
      DO 220 I = -2147483647, -2147483648, -1
        CNT2 = CNT2 + 1
  220 CONTINUE
      CNT3 = 0
      DO 230 B1 = 126, 127, 1
        CNT3 = CNT3 + 1
  230 CONTINUE
      CNT4 = 0
      DO 240 RX = 0.0, 1.0, 0.1
        CNT4 = CNT4 + 1
  240 CONTINUE
      WRITE(*, 105) CNT1, CNT2, CNT3, CNT4
  105 FORMAT('dowrap:', 3I2, I3)

C     7. Prolog adjustable-array bound calling fn with constant arg
      ARR(1) = 0.0
      CALL ADJBND(ARR, 4)
      WRITE(*, 106) ARR(1)
  106 FORMAT('adjbnd:', F5.1)

C     8. Forward call to later-defined same-TU proc with differing args
      FWDOK = .FALSE.
      CALL FWDSUB('ABCD')
      WRITE(*, 107) FWDOK
  107 FORMAT('fwdcall:', L2)

C     9. Complex / math runtime accuracy & edge cases
      CZERO = CMPLX(0.0, 0.0)
      R2 = 2.0
      C0 = CZERO ** R2
      OKM1 = (REAL(C0) .EQ. 0.0) .AND. (AIMAG(C0) .EQ. 0.0)

      ZA = DCMPLX(1.0D308, 1.0D308)
      DP05 = 0.5D0
      Z1 = ZA ** DP05
      OKM2 = (ABS(DBLE(Z1) / 1.09868411346781D154 - 1.0D0) .LT. 1.0D-6)
     $ .AND. (ABS(DIMAG(Z1) / 4.55089860562227D153 - 1.0D0) .LT. 1.0D-6)

      ZB = DCMPLX(1.0D308, 0.0D0)
      Z2 = ZB / ZA
      OKM3 = (ABS(DBLE(Z2) - 0.5D0) .LT. 1.0D-12)
     $ .AND. (ABS(DIMAG(Z2) + 0.5D0) .LT. 1.0D-12)

      ZC = DCMPLX(2.0D0, 2.0D0)
      Z3 = ZA / ZC
      OKM4 = (ABS(DBLE(Z3) / 5.0D307 - 1.0D0) .LT. 1.0D-12)
     $ .AND. (ABS(DIMAG(Z3)) .LT. 1.0D295)

      Z4 = ZSQRT(ZB)
      OKM5 = (ABS(DBLE(Z4) / 1.0D154 - 1.0D0) .LT. 1.0D-12)
     $ .AND. (DIMAG(Z4) .EQ. 0.0D0)

      ZA = DCMPLX(1.5D308, 1.5D308)
      Z5 = ZLOG(ZA)
      OKM6 = (ABS(DBLE(Z5) - 709.9478D0) .LT. 1.0D-3)
     $ .AND. (ABS(DIMAG(Z5) - 0.78539816D0) .LT. 1.0D-5)

      ZA = DCMPLX(1.0D0, 1.0D-8)
      Z6 = ZLOG(ZA)
      OKM7 = (ABS(DBLE(Z6) - 5.0D-17) .LT. 1.0D-18)
     $ .AND. (ABS(DIMAG(Z6) - 1.0D-8) .LT. 1.0D-14)

      ZA = DCMPLX(800.0D0, 0.0D0)
      Z7 = ZEXP(ZA)
      OKM8 = (DBLE(Z7) .GT. 1.0D308) .AND. (DIMAG(Z7) .EQ. 0.0D0)

      IMIN = -2147483647 - 1
      IS1 = ISIGN(IMIN, -1)
      IM1 = APPLY2(MOD, IMIN, -1)

      CMIX = -(1, 2.0)

      WRITE(*, 108) OKM1, OKM2, OKM3, OKM4, OKM5, OKM6, OKM7, OKM8
  108 FORMAT('cmath:', 8L2)
      WRITE(*, 109) IS1, IM1, REAL(CMIX), AIMAG(CMIX), PSTR
  109 FORMAT('edge:', I12, I2, 2F5.1, ' [', A6, ']')
      END

      INTEGER FUNCTION ELIF_TEST(A, B)
      CHARACTER*2 A, B
      ELIF_TEST = 0
      IF (A .EQ. 'XX') THEN
        ELIF_TEST = 1
      ELSE IF (A // B .EQ. 'AABB') THEN
        ELIF_TEST = 2
      END IF
      END

      INTEGER FUNCTION RT_ISHFT(V, S)
      INTEGER V, S
      RT_ISHFT = ISHFT(V, S)
      END

      SUBROUTINE SHOW4(V, OUTV)
      INTEGER V, OUTV
      OUTV = V
      END

      SUBROUTINE SHOW8(V, OUTV)
      INTEGER*8 V, OUTV
      OUTV = V
      END

      INTEGER FUNCTION ID(K)
      INTEGER K
      ID = K
      END

      SUBROUTINE ADJBND(A, N)
      INTEGER N, ID
      REAL A(ID(1):N)
      A(1) = 42.0
      END

      SUBROUTINE FWDSUB(X)
      COMMON /FWDC/ FWDOK
      LOGICAL FWDOK
      INTEGER X
      IF (X .NE. 0) FWDOK = .TRUE.
      END

      INTEGER FUNCTION APPLY2(F, A, B)
      INTEGER F, A, B
      EXTERNAL F
      APPLY2 = F(A, B)
      END
