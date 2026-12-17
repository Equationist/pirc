      PROGRAM AUDIT_FILES_DIRECT
C     Regression tests for Fortran 77 file OPEN/CLOSE, direct-access,
C     update-stream sync, BACKSPACE, ENDFILE, and INQUIRE.

      INTEGER X, X2, IOS, D1, D2, D3, V1, V2, R1, R2, R3
      INTEGER U1, U2, A, B, UN, EOFHIT
      CHARACTER*3 ST
      CHARACTER*4 PAD1, PAD2
      CHARACTER*11 FM
      COMMON /NNBLK/ ST, PAD1, FM, PAD2
      CHARACTER*8 DR1, DR2
      CHARACTER*16 QFM, QAC, QFMTED
      LOGICAL EX, OP, NM, OP2, NM2, EX3, OP3, EX4

C     1. STATUS='UNKNOWN' non-truncation & STATUS='NEW' rejection
      OPEN(10, FILE='f77_audit_u1.dat', STATUS='UNKNOWN')
      WRITE(10, *) 42
      CLOSE(10)

      X = 0
      OPEN(10, FILE='f77_audit_u1.dat')
      READ(10, *) X
      IOS = 0
      OPEN(11, FILE='f77_audit_u1.dat', STATUS='NEW', IOSTAT=IOS)
      REWIND(10)
      X2 = 0
      READ(10, *) X2
      CLOSE(10, STATUS='DELETE')
      WRITE(6, '(A, I3, L2, I3)') 'unk_new:', X, (IOS .GT. 0), X2

C     2. Non-NUL CHARACTER variables in OPEN(STATUS=ST, FORM=FM)
      OPEN(12, FILE='f77_audit_u2.dat', FORM='UNFORMATTED')
      WRITE(12) 777
      CLOSE(12)

      ST = 'OLD'
      PAD1 = 'XXXX'
      FM = 'UNFORMATTED'
      PAD2 = 'YYYY'
      IOS = -1
      X = 0
      OPEN(12, FILE='f77_audit_u2.dat', STATUS=ST, FORM=FM,
     $     IOSTAT=IOS)
      READ(12) X
      CLOSE(12, STATUS='DELETE')
      WRITE(6, '(A, I2, I4)') 'nonnul:', IOS, X

C     3. Direct-access I/O (ACCESS='DIRECT', RECL=, REC=)
C     3a. Unformatted direct: write 3, 1, 2; read 1, 2, 3
      OPEN(20, FILE='f77_audit_du.dat', ACCESS='DIRECT',
     $     FORM='UNFORMATTED', RECL=4)
      WRITE(20, REC=3) 300
      WRITE(20, REC=1) 100
      WRITE(20, REC=2) 200
      READ(20, REC=1) D1
      READ(20, REC=2) D2
      READ(20, REC=3) D3
      CLOSE(20, STATUS='DELETE')
      WRITE(6, '(A, 3I4)') 'dir_unf:', D1, D2, D3

C     3b. Formatted direct: write 1, 2 of RECL=8; read 2, 1
      OPEN(21, FILE='f77_audit_df.dat', ACCESS='DIRECT',
     $     FORM='FORMATTED', RECL=8)
      WRITE(21, '(A8)', REC=1) 'REC_ONE '
      WRITE(21, '(A8)', REC=2) 'REC_TWO '
      READ(21, '(A8)', REC=2) DR2
      READ(21, '(A8)', REC=1) DR1
      CLOSE(21, STATUS='DELETE')
      WRITE(6, '(A, A8, A, A8, A)') 'dir_fmt:[', DR2, '][', DR1, ']'

C     4. Update-stream read->write sync + BACKSPACE + ENDFILE
C     4a. Formatted scratch file
      OPEN(30, STATUS='SCRATCH')
      WRITE(30, '(I5)') 111
      WRITE(30, '(I5)') 222
      REWIND(30)
      READ(30, '(I5)') V1
      BACKSPACE(30)
      READ(30, '(I5)') V2
      WRITE(30, '(I5)') 999
      ENDFILE(30)
      REWIND(30)
      READ(30, '(I5)') R1
      READ(30, '(I5)') R2
      EOFHIT = 0
      R3 = -1
      READ(30, '(I5)', END=40) R3
      GOTO 41
   40 EOFHIT = 1
   41 CLOSE(30)
      WRITE(6, '(A, 5I4)') 'upd_fmt:', V1, V2, R1, R2, EOFHIT

C     4b. Unformatted scratch file + BACKSPACE + short-record read
      OPEN(31, STATUS='SCRATCH', FORM='UNFORMATTED')
      WRITE(31) 10
      WRITE(31) 20
      REWIND(31)
      READ(31) U1
      BACKSPACE(31)
      READ(31) U2
      IOS = 0
      A = 0
      B = 0
      READ(31, IOSTAT=IOS) A, B
      CLOSE(31)
      WRITE(6, '(A, 2I3, L2)') 'upd_unf:', U1, U2, (IOS .GT. 0)

C     5. INQUIRE, CLOSE cleanup, and unit > 100
      OPEN(150, FILE='f77_audit_inq.dat')
      EX = .FALSE.
      OP = .FALSE.
      UN = -1
      INQUIRE(FILE='f77_audit_inq.dat', EXIST=EX, OPENED=OP,
     $        NUMBER=UN)
      QFM = ' '
      QAC = ' '
      QFMTED = ' '
      NM = .FALSE.
      INQUIRE(UNIT=150, FORM=QFM, ACCESS=QAC, FORMATTED=QFMTED,
     $        NAMED=NM)
      CLOSE(150, STATUS='DELETE')

      OP2 = .TRUE.
      NM2 = .TRUE.
      INQUIRE(UNIT=150, OPENED=OP2, NAMED=NM2)
      EX3 = .TRUE.
      OP3 = .TRUE.
      INQUIRE(UNIT=-1, EXIST=EX3, OPENED=OP3)
      EX4 = .TRUE.
      INQUIRE(FILE='f77_audit_inq.dat', EXIST=EX4)

      WRITE(6, '(A, 2L2, I4)') 'inq1:', EX, OP, UN
      WRITE(6, '(A, A9, A, A10, A, A3, A, L2)')
     $      'inq2:[', QFM(1:9), '][', QAC(1:10), '][', QFMTED(1:3),
     $      ']', NM
      WRITE(6, '(A, 5L2)') 'inq3:', OP2, NM2, EX3, OP3, EX4

      END
