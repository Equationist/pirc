      PROGRAM ARITH
      IMPLICIT DOUBLE PRECISION (D)
      PARAMETER (PI = 3.14159265D0, NMAX = 10)
      INTEGER*1 I1
      INTEGER*2 I2
      INTEGER I4, J, K
      INTEGER*8 I8
      REAL R1, R2
      LOGICAL L1, L2
      DOUBLE PRECISION POLY, X
      POLY(X) = 2.0D0 * X * X + 3.0D0 * X + 1.0D0

      I1 = 100
      I2 = 30000
      I4 = -17
      I8 = 1000000
      I8 = I8 * 1000000

      WRITE(*, 100) I1, I2, I4 / 5, MOD(I4, 5), IABS(I4)
  100 FORMAT('ints:', I4, I6, I4, I4, I4)

      J = 2 ** 10
      K = (-3) ** 3
      WRITE(*, 101) J, K, ISIGN(7, -1), IDIM(10, 4), IDIM(4, 10)
  101 FORMAT('pow_sign_dim:', I5, I4, I3, I3, I3)

      WRITE(*, 102) MIN(9, 3, 7, 1, 5), MAX(9, 3, 7, 1, 5)
  102 FORMAT('minmax:', I3, I3)

      R1 = 2.5
      R2 = 1.5
      D1 = DPROD(R1, R2)
      D2 = 2.0D0 ** (-3)
      D3 = 9.0D0 ** 0.5D0
      WRITE(*, 103) D1, D2, D3, POLY(4.0D0)
  103 FORMAT('fp:', F6.2, F6.3, F6.2, F6.1)

      WRITE(*, 104) NINT(2.6), NINT(-2.6), INT(3.9), AINT(-3.9)
  104 FORMAT('round:', I3, I4, I3, F5.1)

      WRITE(*, 105) DSQRT(16.0D0), DABS(-7.25D0), DMOD(10.5D0, 3.0D0),
     $              DSIGN(5.0D0, -2.0D0), DDIM(8.5D0, 3.0D0)
  105 FORMAT('dintr:', F5.1, F6.2, F5.1, F5.1, F5.1)

      L1 = (5 .GT. 3) .AND. .NOT. (2 .EQ. 4)
      L2 = L1 .EQV. (1 .NE. 2)
      WRITE(*, 106) L1, L2, (L1 .NEQV. L2)
  106 FORMAT('log:', 3L2)

      WRITE(*, 107) I8
  107 FORMAT('i8:', I14)
      STOP
      END
