      PROGRAM REALFLAGS
      REAL ADD1, R
      R = ADD1(2.5)
      WRITE(*, 100) R
  100 FORMAT('realfn:', F5.2)
      END

      REAL FUNCTION ADD1(X)
      REAL X
      ADD1 = X + 1.25
      END
