      PROGRAM AUDIT_IO_FORMAT
C     Regression tests for Fortran 77 I/O formatting & list-directed I/O

      CHARACTER*80 BUF
      CHARACTER*220 BIGBUF
      CHARACTER*200 BIGC
      CHARACTER*300 S300
      CHARACTER*3 C3, S3
      CHARACTER*20 S20
      INTEGER IA(3), IB(4), N1, N2, N3, A, B, I, IOS, EOFHIT
      REAL RX, RY
      DOUBLE PRECISION DX
      COMPLEX C1
      DOUBLE COMPLEX Z1
      LOGICAL*1 L1A, L1B
      LOGICAL*2 L2A, L2B
      LOGICAL OKBIG, OK300

C     1. Inline format literal in PRINT / WRITE
      PRINT '(A)', 'INLINE_OK'
      WRITE(6, '(A, I4)') 'W=', 42

C     2. Automatic local CHARACTER array used as FORMAT (under -a)
      CALL AUTOFMT(77)

C     3. List-directed READ (*)
C     3a. COMPLEX and DOUBLE COMPLEX
      BUF = '(1.5, 2.5)'
      READ(BUF, *) C1
      BUF = '( 1.0D1 , -2.0D0 )'
      READ(BUF, *) Z1
      WRITE(6, '(A, 2F5.1, 2F6.1)') 'ld_cmplx:',
     $      REAL(C1), AIMAG(C1), DBLE(Z1), DIMAG(Z1)

C     3b. Repeat counts and null repeat counts
      BUF = '3*7'
      READ(BUF, *) IA
      IB(1) = 10
      IB(2) = 20
      IB(3) = 30
      IB(4) = 40
      BUF = '1, 2*, 9'
      READ(BUF, *) IB
      WRITE(6, '(A, 3I3, A, 4I3)') 'ld_rep:',
     $      IA(1), IA(2), IA(3), ' /', IB(1), IB(2), IB(3), IB(4)

C     3c. Null values leaving 2nd var unchanged
      N1 = 10
      N2 = 20
      N3 = 30
      BUF = '1, , 3'
      READ(BUF, *) N1, N2, N3
      WRITE(6, '(A, 3I3)') 'ld_null:', N1, N2, N3

C     3d. Slash termination leaving remaining vars unchanged
      N1 = 10
      N2 = 20
      N3 = 30
      BUF = '5 /'
      READ(BUF, *) N1, N2, N3
      WRITE(6, '(A, 3I3)') 'ld_slash:', N1, N2, N3

C     3e. LOGICAL*1 and LOGICAL*2 reading .TRUE. and .FALSE.
      BUF = '.TRUE., .FALSE., .FALSE., .TRUE.'
      READ(BUF, *) L1A, L1B, L2A, L2B
      WRITE(6, '(A, 4L2)') 'ld_log:', L1A, L1B, L2A, L2B

C     3f. Long CHARACTER*200 list-directed read (> 127 bytes)
      BIGBUF = ' '
      BIGBUF(1:1) = ''''
      DO 10 I = 2, 151
        BIGBUF(I:I) = 'A'
   10 CONTINUE
      BIGBUF(2:2) = 'S'
      BIGBUF(151:151) = 'E'
      BIGBUF(152:152) = ''''
      BIGC = ' '
      READ(BIGBUF, *) BIGC
      OKBIG = (BIGC(1:1) .EQ. 'S') .AND. (BIGC(150:150) .EQ. 'E')
      DO 20 I = 2, 149
        IF (BIGC(I:I) .NE. 'A') OKBIG = .FALSE.
   20 CONTINUE
      DO 30 I = 151, 200
        IF (BIGC(I:I) .NE. ' ') OKBIG = .FALSE.
   30 CONTINUE
      WRITE(6, '(A, L2)') 'ld_longc:', OKBIG

C     4. Formatted READ
C     4a. Implied decimal d
      S20 = '12345'
      READ(S20, '(F5.2)') RX
C     4b. Sign-only exponent
      S20 = '1.5-3'
      READ(S20, '(E5.1)') RY
      WRITE(6, '(A, F7.2, F8.4)') 'fr_dec:', RX, RY

C     4c. BN and BZ blank control
      S20 = ' 1 2 '
      READ(S20, '(BN, I5)') N1
      S20 = '12   '
      READ(S20, '(BZ, I5)') N2
      WRITE(6, '(A, I4, I6)') 'fr_bnbz:', N1, N2

C     4d. Aw rightmost len chars when w > len
      S20 = 'ABCDEFGH'
      READ(S20, '(A6)') C3
      WRITE(6, '(A, A, A)') 'fr_aw:[', C3, ']'

C     4e. Slash / EOF propagation
      S20 = '   10   20'
      A = 0
      B = 99
      EOFHIT = 0
      READ(S20, '(I5, /, I5)', END=99) A, B
      GOTO 100
   99 EOFHIT = 1
  100 WRITE(6, '(A, 3I4)') 'fr_eof:', EOFHIT, A, B

C     5. Formatted WRITE
C     5a. Format reversion (ANSI F77 13.3): HDR: only on line 1
      WRITE(6, 500) 1, 2, 3, 4
  500 FORMAT('HDR:', (2I4))

C     5b. Tab descriptors T and TL (TL2 must not parse as L2)
      WRITE(6, '(A, T10, A)') 'HI', 'OK'
      WRITE(6, '(I5, TL2, A2)') 12345, 'XY'

C     5c. Scale factor kP, Ew.d, Ew.dEe, SP, (SI5)
      DX = 123.45D0
      WRITE(6, '(A, E12.4, A)') 'e12:[', DX, ']'
      WRITE(6, '(A, 1PE12.4, A)') '1pe:[', DX, ']'
      WRITE(6, '(A, 2PF8.2, A)') '2pf:[', 1.2345D0, ']'
      WRITE(6, '(A, E14.4E3, A)') 'e3:[', DX, ']'
      WRITE(6, '(A, SP, I5, A)') 'sp:[', 42, ']'
      WRITE(S20, '(SI5)') 42
      WRITE(6, '(A, A5, A)') 'si5:[', S20(1:5), ']'

C     5d. * overflow fill and large widths
      WRITE(6, '(A, I3, A)') 'ovfi:[', 12345, ']'
      WRITE(6, '(A, F10.2, A)') 'ovff:[', 1.0D300, ']'
      S300 = 'X'
      WRITE(S300, '(I300)') 42
      OK300 = (S300(299:300) .EQ. '42')
      DO 40 I = 1, 298
        IF (S300(I:I) .NE. ' ') OK300 = .FALSE.
   40 CONTINUE
      WRITE(6, '(A, L2)') 'w300:', OK300

C     5e. Trailing literals and repeated groups
      WRITE(6, '((I3), '' DONE'')') 7
      WRITE(6, '(2(''HI''))')

C     5f. Internal file overflow error (IOSTAT > 0)
      IOS = 0
      S3 = '   '
      WRITE(S3, '(I5)', IOSTAT=IOS) 12345
      WRITE(6, '(A, L2)') 'intovf:', (IOS .GT. 0)

      END

      SUBROUTINE AUTOFMT(VAL)
      INTEGER VAL
      CHARACTER*4 LFMT(2)
      LFMT(1) = '(I5)'
      LFMT(2) = '    '
      WRITE(6, LFMT) VAL
      END
