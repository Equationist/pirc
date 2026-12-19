C     ANSI Fortran 77 XERBLA error handler for Netlib Reference BLAS
C     (avoids the Fortran 90 LEN_TRIM intrinsic added in LAPACK 3.x xerbla.f).
      SUBROUTINE XERBLA(SRNAME, INFO)
      CHARACTER*(*) SRNAME
      INTEGER INFO
      WRITE(*, 9999) SRNAME, INFO
      STOP
 9999 FORMAT(' ** XERBLA: ', A, ' param ', I4)
      END
