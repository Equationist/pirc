       IDENTIFICATION DIVISION.
       PROGRAM-ID. CALLER-MAIN.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       77  U           PIC S9(9) COMP VALUE 25.
       77  V           PIC S9(9) COMP VALUE 0.
       77  F-IN        PIC S9(9) COMP VALUE 6.
       77  F-OUT       PIC S9(9) COMP VALUE 0.
       77  P1          PIC S9(9) COMP VALUE 0.
       77  P2          PIC S9(9) COMP VALUE 0.
       01  VEC-REC.
           05  V-EL OCCURS 4 TIMES PIC S9(9) COMP.
       77  V-SUM       PIC S9(9) COMP VALUE 0.
       PROCEDURE DIVISION.
           CALL "ISO-SUB" USING BY REFERENCE U BY CONTENT U
                                BY REFERENCE V.
           DISPLAY "ISO=" U " " V " RC=" RETURN-CODE.

           CALL "FACT-SUB" USING F-IN F-OUT.
           DISPLAY "FACT=" F-OUT.

           CALL "PERSIST-SUB" USING P1.
           CALL "PERSIST-SUB" USING P2.
           DISPLAY "PERSIST=" P1 " " P2.

           MOVE 10 TO V-EL(1). MOVE 20 TO V-EL(2).
           MOVE 30 TO V-EL(3). MOVE 40 TO V-EL(4).
           CALL "SUM-VEC" USING VEC-REC V-SUM.
           DISPLAY "VEC=" V-SUM " E1=" V-EL(1).
           STOP RUN.
       END PROGRAM CALLER-MAIN.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. ISO-SUB IS INITIAL.
       DATA DIVISION.
       LINKAGE SECTION.
       01  L-X         PIC S9(9) COMP.
       01  L-Y         PIC S9(9) COMP.
       01  L-Z         PIC S9(9) COMP.
       PROCEDURE DIVISION USING L-X L-Y L-Z.
           ADD 100 TO L-X.
           ADD 50 TO L-Y.
           MOVE L-Y TO L-Z.
           MOVE 7 TO RETURN-CODE.
           EXIT PROGRAM.
       END PROGRAM ISO-SUB.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. FACT-SUB IS RECURSIVE.
       DATA DIVISION.
       LOCAL-STORAGE SECTION.
       77  N-MINUS-1   PIC S9(9) COMP VALUE 0.
       77  SUB-RES     PIC S9(9) COMP VALUE 0.
       LINKAGE SECTION.
       01  L-N         PIC S9(9) COMP.
       01  L-RES       PIC S9(9) COMP.
       PROCEDURE DIVISION USING L-N L-RES.
           IF L-N <= 1
               MOVE 1 TO L-RES
           ELSE
               COMPUTE N-MINUS-1 = L-N - 1
               CALL "FACT-SUB" USING N-MINUS-1 SUB-RES
               COMPUTE L-RES = L-N * SUB-RES
           END-IF.
           GOBACK.
       END PROGRAM FACT-SUB.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. PERSIST-SUB.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       77  COUNTER     PIC S9(9) COMP VALUE 10.
       LINKAGE SECTION.
       01  L-OUT       PIC S9(9) COMP.
       PROCEDURE DIVISION USING L-OUT.
           ADD 5 TO COUNTER.
           MOVE COUNTER TO L-OUT.
           EXIT PROGRAM.
       END PROGRAM PERSIST-SUB.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. SUM-VEC IS INITIAL.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       77  I           PIC S9(9) COMP VALUE 0.
       LINKAGE SECTION.
       01  L-VEC.
           05  L-EL OCCURS 4 TIMES PIC S9(9) COMP.
       01  L-SUM       PIC S9(9) COMP.
       PROCEDURE DIVISION USING L-VEC L-SUM.
           MOVE 0 TO L-SUM.
           PERFORM VARYING I FROM 1 BY 1 UNTIL I > 4
               ADD L-EL(I) TO L-SUM
           END-PERFORM.
           MOVE 999 TO L-EL(1).
           EXIT PROGRAM.
       END PROGRAM SUM-VEC.
