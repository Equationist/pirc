      PROGRAM CTRLFLOW
      INTEGER I, J, S, K, N, LBL, R1, R2, R3
      DOUBLE PRECISION X

C     Basic DO loop + zero-trip DO + negative step
      S = 0
      DO 10 I = 1, 10
        S = S + I
   10 CONTINUE
      DO 20 I = 10, 1
        S = S + 999
   20 CONTINUE
      DO 30 I = 10, 2, -2
        S = S + I
   30 CONTINUE
      WRITE(*, 100) S
  100 FORMAT('do_sum:', I4)

C     Nested DO loops sharing a single CONTINUE label
      S = 0
      DO 40 I = 1, 4
        DO 40 J = 1, 3
          S = S + I * 10 + J
   40 CONTINUE
      WRITE(*, 101) S
  101 FORMAT('nested:', I5)

C     DO WHILE loop
      K = 1
      N = 0
      DO WHILE (K .LT. 100)
        K = K * 2
        N = N + 1
      END DO
      WRITE(*, 102) K, N
  102 FORMAT('while:', I4, I3)

C     IF / ELSE IF (with complicated ABS/MIN/MAX conds) / ELSE
      R1 = 0
      DO 50 I = -2, 2
        IF (I .LT. -1) THEN
          R1 = R1 + 1
        ELSE IF (IABS(I) .EQ. 1 .AND. MIN(I, 0) .LT. 0) THEN
          R1 = R1 + 10
        ELSE IF (I .EQ. 0) THEN
          R1 = R1 + 100
        ELSE IF (MAX(I, 1) .EQ. 1) THEN
          R1 = R1 + 1000
        ELSE
          R1 = R1 + 10000
        END IF
   50 CONTINUE
      WRITE(*, 103) R1
  103 FORMAT('ifchain:', I6)

C     Arithmetic IF (3-way and 2-way)
      R2 = 0
      DO 60 I = -1, 1
        IF (I) 61, 62, 63
   61   R2 = R2 + 1
        GOTO 60
   62   R2 = R2 + 10
        GOTO 60
   63   R2 = R2 + 100
   60 CONTINUE
      WRITE(*, 104) R2
  104 FORMAT('arif:', I4)

C     Computed GOTO
      R3 = 0
      DO 70 I = 1, 4
        GOTO (71, 72, 73), I
        R3 = R3 + 1000
        GOTO 70
   71   R3 = R3 + 1
        GOTO 70
   72   R3 = R3 + 20
        GOTO 70
   73   R3 = R3 + 300
   70 CONTINUE
      WRITE(*, 105) R3
  105 FORMAT('cgoto:', I5)

C     Assigned GOTO
      X = 0.0D0
      ASSIGN 81 TO LBL
      GOTO LBL
   81 X = X + 5.0D0
      ASSIGN 82 TO LBL
      GOTO LBL, (81, 82)
   82 X = X + 7.0D0
      WRITE(*, 106) X
  106 FORMAT('agoto:', F5.1)
      END
