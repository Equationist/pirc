       IDENTIFICATION DIVISION.
       PROGRAM-ID. TEST-ARITH-CTRL.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       77  A           PIC S9(9) COMP VALUE 13.
       77  B           PIC S9(9) COMP VALUE 5.
       77  C           PIC S9(9) COMP VALUE 0.
       77  R           PIC S9(9) COMP VALUE 0.
       77  PRICE       PIC S9(5)V99 VALUE 12.35.
       77  QTY         PIC 9(3) VALUE 4.
       77  TOTAL       PIC S9(7)V99 VALUE 0.
       77  DIV-RND     PIC 9(4)V99 VALUE 0.
       77  TINY        PIC 9(2) VALUE 50.
       77  SE-HIT      PIC 9 VALUE 0.
       77  I           PIC S9(9) COMP VALUE 0.
       77  J           PIC S9(9) COMP VALUE 0.
       77  ACC         PIC S9(9) COMP VALUE 0.
       77  SCORE       PIC 9(3) VALUE 85.
           88  GRADE-A VALUE 90 THRU 100.
           88  GRADE-B VALUE 80 THRU 89.
           88  GRADE-C VALUE 70 THRU 79.
       77  G-OUT       PIC X(1) VALUE SPACE.
       77  EV-OUT      PIC 9(2) VALUE 0.
       77  GO-IDX      PIC 9 VALUE 2.
       77  GO-OUT      PIC 9(2) VALUE 0.
       77  P-ACC       PIC S9(9) COMP VALUE 0.
       PROCEDURE DIVISION.
       MAIN-PARA.
           ADD A B GIVING C.
           SUBTRACT B FROM A GIVING R.
           DISPLAY "ADD=" C " SUB=" R.

           MULTIPLY PRICE BY QTY GIVING TOTAL.
           DISPLAY "DEC=" TOTAL.

           DIVIDE 10 BY 3 GIVING DIV-RND ROUNDED.
           DISPLAY "RND=" DIV-RND.

           DIVIDE 23 BY 5 GIVING C REMAINDER R.
           DISPLAY "DIV=" C " REM=" R.

           COMPUTE C = (2 ** 3) + (3 * 4) - 5.
           DISPLAY "CMP=" C.

           ADD 90 TO TINY ON SIZE ERROR MOVE 1 TO SE-HIT
               NOT ON SIZE ERROR MOVE 2 TO SE-HIT
           END-ADD.
           DISPLAY "SE=" SE-HIT " TINY=" TINY.

           IF GRADE-B
               MOVE "B" TO G-OUT
           END-IF.
           SET GRADE-A TO TRUE.
           IF SCORE = 90 AND GRADE-A
               DISPLAY "C88=" G-OUT " " SCORE
           END-IF.

           EVALUATE TRUE
               WHEN SCORE >= 90
                   MOVE 11 TO EV-OUT
               WHEN OTHER
                   MOVE 99 TO EV-OUT
           END-EVALUATE.
           IF EV-OUT = 11 OR 22
               DISPLAY "EV=" EV-OUT
           END-IF.

           MOVE 0 TO ACC.
           PERFORM VARYING I FROM 1 BY 1 UNTIL I > 4
               AFTER J FROM 1 BY 1 UNTIL J > 3
               COMPUTE ACC = ACC + (I * 10 + J)
           END-PERFORM.
           DISPLAY "VARY=" ACC.

           MOVE 0 TO ACC.
           MOVE 1 TO I.
           PERFORM WITH TEST AFTER UNTIL I > 5
               ADD I TO ACC
               ADD 1 TO I
           END-PERFORM.
           DISPLAY "AFTER=" ACC.

           MOVE 0 TO P-ACC.
           PERFORM P-ONE THRU P-TWO 3 TIMES.
           DISPLAY "PERF=" P-ACC.

           GO TO G-1 G-2 G-3 DEPENDING ON GO-IDX.
       G-1.
           MOVE 10 TO GO-OUT.
           GO TO G-DONE.
       G-2.
           MOVE 20 TO GO-OUT.
           GO TO G-DONE.
       G-3.
           MOVE 30 TO GO-OUT.
       G-DONE.
           DISPLAY "GOTO=" GO-OUT.
           STOP RUN.

       P-ONE.
           ADD 10 TO P-ACC.
           PERFORM P-SUB.
       P-TWO.
           ADD 1 TO P-ACC.
       P-SUB.
           ADD 100 TO P-ACC.
