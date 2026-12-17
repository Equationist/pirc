      PROGRAM CPLXTEST
      COMPLEX C1, C2, C3, CADD
      DOUBLE COMPLEX Z1, Z2, Z3, Z4, ZARR(3)
      DOUBLE PRECISION PI

      PI = 3.141592653589793D0
      C1 = (3.0, 4.0)
      C2 = CMPLX(1.0, -2.0)
      C3 = C1 * C2
      WRITE(*, 100) REAL(C3), AIMAG(C3), CABS(C1)
  100 FORMAT('cmul:', F6.1, F6.1, F5.1)

      C3 = CADD(C1, CONJG(C2))
      WRITE(*, 101) REAL(C3), AIMAG(C3)
  101 FORMAT('cadd:', F5.1, F5.1)

      Z1 = DCMPLX(1.0D0, 1.0D0)
      Z2 = DCMPLX(2.0D0, -1.0D0)
      Z3 = Z1 / Z2
      WRITE(*, 102) DBLE(Z3), DIMAG(Z3)
  102 FORMAT('zdiv:', F6.2, F6.2)

      Z4 = Z1 ** 4
      WRITE(*, 103) DBLE(Z4), DIMAG(Z4)
  103 FORMAT('zpow:', F6.1, F6.1)

C     Euler identity: exp(i * pi) = (-1, 0)
      Z3 = ZEXP(DCMPLX(0.0D0, PI))
      WRITE(*, 104) DBLE(Z3), DIMAG(Z3)
  104 FORMAT('zeuler:', F6.2, F6.2)

C     ZSQRT((3, 4)) = (2, 1)
      ZARR(1) = DCMPLX(3.0D0, 4.0D0)
      ZARR(2) = ZSQRT(ZARR(1))
      ZARR(3) = DCONJG(ZARR(2))
      WRITE(*, 105) DBLE(ZARR(2)), DIMAG(ZARR(2)),
     $              DBLE(ZARR(3)), DIMAG(ZARR(3))
  105 FORMAT('zsqrt:', 4F5.1)
      END

      COMPLEX FUNCTION CADD(A, B)
      COMPLEX A, B
      CADD = A + B
      END
