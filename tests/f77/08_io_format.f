      PROGRAM IOTEST
      CHARACTER*40 BUF
      INTEGER A, B, C, IFMT, U, N, VALS(4), OUTV(4), I
      DOUBLE PRECISION X, Y
      LOGICAL EX, OP

C     Internal file formatted WRITE and READ
      WRITE(BUF, 100) 42, 3.25D0, 'OK'
  100 FORMAT(I5, F7.2, 1X, A2)
      WRITE(*, 101) BUF(1:15)
  101 FORMAT('intw:[', A15, ']')

      READ(BUF, 100) A, X
      WRITE(*, 102) A, X
  102 FORMAT('intr:', I3, F6.2)

C     Internal file list-directed READ
      BUF = '10, 20, 30'
      READ(BUF, *) A, B, C
      WRITE(*, 103) A + B + C
  103 FORMAT('intld:', I3)

C     Assigned FORMAT
      ASSIGN 104 TO IFMT
  104 FORMAT('asgfmt:', I3, ' / ', I3)
      WRITE(*, IFMT) 7, 8

C     Format reversion & Hollerith
      WRITE(*, 105) 1, 2, 3, 4
  105 FORMAT(3Hhr:, 2I3)

C     Scratch file formatted write + rewind + read with END=
      U = 11
      OPEN(UNIT=U, STATUS='SCRATCH')
      INQUIRE(UNIT=U, OPENED=OP, EXIST=EX)
      WRITE(*, 106) OP, EX
  106 FORMAT('inq:', 2L2)

      WRITE(U, 107) 100, 2.5D0
      WRITE(U, 107) 200, 4.5D0
  107 FORMAT(I5, F6.1)
      REWIND(U)
      N = 0
      Y = 0.0D0
   10 READ(U, 107, END=20) A, X
      N = N + A
      Y = Y + X
      GOTO 10
   20 CLOSE(U)
      WRITE(*, 108) N, Y
  108 FORMAT('seq:', I4, F5.1)

C     Unformatted binary scratch file write + rewind + read
      U = 12
      OPEN(UNIT=U, STATUS='SCRATCH', FORM='UNFORMATTED')
      DO 30 I = 1, 4
        VALS(I) = I * 111
   30 CONTINUE
      WRITE(U) VALS
      REWIND(U)
      READ(U) OUTV
      CLOSE(U)
      WRITE(*, 109) (OUTV(I), I = 1, 4)
  109 FORMAT('unf:', 4I4)
      END
