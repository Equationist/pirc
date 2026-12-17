      PROGRAM CHARTEST
      CHARACTER*10 S1, S2, S3
      CHARACTER*6 ARR(3)
      CHARACTER*12 GREET, OUT
      INTEGER I

      S1 = 'HELLO'
      S2 = 'WORLD'
      S3 = S1(1:5) // ' ' // S2(1:4)
      WRITE(*, 100) S3, LEN(S3), INDEX(S3, 'WOR')
  100 FORMAT('cat:[', A10, '] len=', I2, ' idx=', I2)

C     Overlapping self-concatenation
      S1 = 'ABCDEF    '
      S1 = S1(4:6) // S1(1:3)
      WRITE(*, 101) S1
  101 FORMAT('ovlp:[', A10, ']')

C     ICHAR / CHAR
      WRITE(*, 102) ICHAR('A'), CHAR(66)
  102 FORMAT('chr:', I3, ' ', A1)

C     Character comparisons (trailing spaces ignored)
      WRITE(*, 103) ('ABC' .EQ. 'ABC   '), ('ABC' .LT. 'ABD'),
     $              LGT('B', 'A'), LLE('AA', 'AA ')
  103 FORMAT('cmp:', 4L2)

C     Character arrays & CHARACTER*(*) dummy arg & CHARACTER function
      ARR(1) = 'ONE'
      ARR(2) = 'TWO'
      ARR(3) = 'THREE'
      DO 10 I = 1, 3
        CALL SHOWSTR(ARR(I), I)
   10 CONTINUE

      OUT = GREET('PIR')
      WRITE(*, 104) OUT
  104 FORMAT('fn:[', A12, ']')
      END

      SUBROUTINE SHOWSTR(S, IDX)
      CHARACTER*(*) S
      INTEGER IDX
      WRITE(*, 200) IDX, LEN(S), S
  200 FORMAT('arr', I1, ':', I1, '[', A, ']')
      END

      CHARACTER*12 FUNCTION GREET(WHO)
      CHARACTER*(*) WHO
      GREET = 'HI ' // WHO // '!'
      END
