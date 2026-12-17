      PROGRAM ANIST
C     Regression tests for bugs & adjacent edge cases found via NIST F78 audit
      CHARACTER*80 LINE, BUF, ARR(3)*16, S1*6, S2*6
      CHARACTER*10 F1, F2, F3, F4, F5, F6
      REAL R(9), X, Y
      INTEGER I, IOS, A, B, C, CNT, V, REC(12), N1, N2, N3
      INTEGER U1, U2, U3

C     1. Formatted real input with blank/sign/dot-only zero mantissa (FM110)
      LINE = ' .  +  - +. -.  +.E00  .D+00   E+00   .+2'
      DO 10 I = 1, 9
        R(I) = 99.0
   10 CONTINUE
      READ(LINE, 100, IOSTAT=IOS) (R(I), I = 1, 9)
  100 FORMAT(5F3.1, 4E7.2)
      A = 0
      DO 11 I = 1, 9
        IF (R(I) .EQ. 0.0) A = A + 1
   11 CONTINUE
      WRITE(*, 101) IOS, A
  101 FORMAT('freal0:', I3, I3)

C     1b. Invalid formatted & list-directed inputs must still fail cleanly
      LINE = ' ++  +.E  ABC  ..'
      READ(LINE(1:3), '(F3.1)', IOSTAT=N1) X
      READ(LINE(5:8), '(F4.1)', IOSTAT=N2) X
      READ(LINE(10:13), '(F4.1)', IOSTAT=N3) X
      READ('  +  ', '(I5)', IOSTAT=A) B
      READ(' . ', *, IOSTAT=C) X
      WRITE(*, 102) (N1 .NE. 0), (N2 .NE. 0), (N3 .NE. 0),
     1              (A .NE. 0), (C .NE. 0)
  102 FORMAT('freal_err:', 5L2)

C     2. ANSI F77 negative-zero suppression in formatted F/E output (FM406)
      X = -0.0001
      Y = 0.0
      Y = -Y
      WRITE(F1, '(F4.1)') X
      WRITE(F2, '(SP,F4.1)') X
      WRITE(F3, '(F2.1)') X
      WRITE(F4, '(F3.0)') X
      WRITE(F5, '(E10.3)') Y
      WRITE(F6, '(E8.0)') -1.5
      WRITE(*, 103) F1(1:4), F2(1:4), F3(1:2), F4(1:3), F5(1:10),
     1              F6(1:8)
  103 FORMAT('negz:[', A4, '][', A4, '][', A2, '][', A3, '][',
     1       A10, '][', A8, ']')

C     3. Implicit unit opened by ENDFILE before unformatted I/O + BACKSPACE (FM411)
      U1 = 31
      REWIND U1
      ENDFILE U1
      REWIND U1
      A = 0
      READ(U1, END=20) V
      A = 1
   20 REWIND U1
      DO 21 I = 1, 10
        WRITE(U1) I, I * 10
   21 CONTINUE
C     Empty unformatted record (#11)
      WRITE(U1)
      ENDFILE U1
C     BACKSPACE after ENDFILE must position BEFORE endfile, not over rec #11
      BACKSPACE U1
      WRITE(U1) 12, 120
      ENDFILE U1
      REWIND U1
      CNT = 0
      B = 0
   22 IF (CNT .EQ. 10) THEN
        READ(U1, END=23)
        CNT = CNT + 1
        GOTO 22
      END IF
      READ(U1, END=23) V, C
      CNT = CNT + 1
      REC(CNT) = V
      B = B + C
      GOTO 22
   23 CLOSE(U1, STATUS='DELETE')
      WRITE(*, 104) A, CNT, REC(10), REC(12), B
  104 FORMAT('unf_ef:', 5I5)

C     3b. Formatted EOF + BACKSPACE + append, and mid-file overwrite truncation
      U2 = 32
      OPEN(UNIT=U2, STATUS='SCRATCH', FORM='FORMATTED')
      WRITE(U2, '(I4)') 10
      WRITE(U2, '(I4)') 20
      WRITE(U2, '(I4)') 30
      ENDFILE U2
      BACKSPACE U2
      WRITE(U2, '(I4)') 40
      REWIND U2
      CNT = 0
      B = 0
   30 READ(U2, '(I4)', END=31) V
      CNT = CNT + 1
      B = B + V
      GOTO 30
   31 BACKSPACE U2
      WRITE(U2, '(I4)') 50
      REWIND U2
      A = 0
   32 READ(U2, '(I4)', END=33) V
      A = A + V
      GOTO 32
C     Mid-file overwrite: read 1 rec, write 1 rec, rewind -> must truncate tail
   33 REWIND U2
      READ(U2, '(I4)') V
      WRITE(U2, '(I4)') 99
      REWIND U2
      C = 0
      N1 = 0
   34 READ(U2, '(I4)', END=35) V
      C = C + 1
      N1 = N1 + V
      GOTO 34
   35 CLOSE(U2)
      WRITE(*, 105) CNT, B, A, C, N1
  105 FORMAT('fmt_pos:', 5I5)

C     3c. Form mismatch detection (formatted I/O on unformatted unit & vice versa)
      U3 = 33
      OPEN(UNIT=U3, STATUS='SCRATCH', FORM='UNFORMATTED')
      WRITE(U3, '(I4)', IOSTAT=N1) 7
      CLOSE(U3)
      OPEN(UNIT=U3, STATUS='SCRATCH', FORM='FORMATTED')
      WRITE(U3, IOSTAT=N2) 7
      CLOSE(U3)
      WRITE(*, 106) (N1 .NE. 0), (N2 .NE. 0)
  106 FORMAT('form_err:', 2L2)

C     4. List-directed output spacing, leading blank, uppercase E, -0.0 (FM905/907)
      WRITE(BUF, *) 'AB', 'CD'
      WRITE(*, '(A,A6,A)') 'ld1:[', BUF(1:6), ']'
      WRITE(BUF, *) -3, 15.25, 'HELLO', .TRUE.
      WRITE(*, '(A,A17,A)') 'ld2:[', BUF(1:17), ']'
      WRITE(BUF, *) 2.5E-11, Y
      WRITE(*, '(A,A11,A)') 'ld3:[', BUF(1:11), ']'

C     5. List-directed input: cross-record quoted string & cross-record comma (FM923)
      ARR(1) = '''ABCDEF''    ''UVW'
      ARR(2) = 'XYZ''            '
      ARR(3) = '                '
      READ(ARR, *) S1, S2
      WRITE(*, '(A,A6,1X,A6,A)') 'ldq:[', S1, S2, ']'

      ARR(1) = '10              '
      ARR(2) = ', 20            '
      ARR(3) = '                '
      A = 0
      B = 0
      READ(ARR, *) A, B
      ARR(1) = '10,             '
      ARR(2) = ', 30            '
      C = 77
      N1 = 0
      N2 = 0
      READ(ARR, *) N1, C, N2
      WRITE(*, 107) A, B, N1, C, N2
  107 FORMAT('ldc:', 5I4)
      END
