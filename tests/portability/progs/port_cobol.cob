      * Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
      * Cross-platform freestanding portability probe for Multics COBOL
      * (cobol-pir). Sets RES = 42 on full pass, or 1..8 identifying the
      * failing sub-check. Zero runtime/OS dependencies.
       IDENTIFICATION DIVISION.
       PROGRAM-ID. PORT-COBOL IS INITIAL.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       01  VEC-A.
           05  A-EL OCCURS 6 TIMES PIC S9(9) COMP.
       01  MAT-M.
           05  M-ROW OCCURS 3 TIMES.
               10  M-CELL OCCURS 3 TIMES PIC S9(9) COMP.
       77  I           PIC S9(9) COMP VALUE 0.
       77  J           PIC S9(9) COMP VALUE 0.
       77  S1          PIC S9(9) COMP VALUE 0.
       77  S2          PIC S9(9) COMP VALUE 0.
       77  S3          PIC S9(9) COMP VALUE 0.
       77  N6          PIC S9(9) COMP VALUE 6.
       77  N3          PIC S9(9) COMP VALUE 3.
       77  U           PIC S9(9) COMP VALUE 25.
       77  V           PIC S9(9) COMP VALUE 0.
       77  F-IN        PIC S9(9) COMP VALUE 6.
       77  F-OUT       PIC S9(9) COMP VALUE 0.
       77  A0          PIC S9(9) COMP VALUE 1.
       77  A1          PIC S9(9) COMP VALUE -2.
       77  A2          PIC S9(9) COMP VALUE 3.
       77  A3          PIC S9(9) COMP VALUE -4.
       77  A4          PIC S9(9) COMP VALUE 5.
       77  A5          PIC S9(9) COMP VALUE -6.
       77  A6          PIC S9(9) COMP VALUE 7.
       77  A7          PIC S9(9) COMP VALUE -8.
       77  A8          PIC S9(9) COMP VALUE 9.
       77  A9          PIC S9(9) COMP VALUE -10.
       01  BCD-GRP.
           05  B-VAL   PIC S9(5)V99 COMP-3 VALUE -12.35.
           05  D-RAW   PIC X(4) VALUE "2026".
       01  D-REDEF REDEFINES BCD-GRP.
           05  FILLER  PIC X(4).
           05  D-NUM   PIC 9(4).
       77  DEC-OUT     PIC S9(5)V99 VALUE 0.
       77  Q-VAL       PIC S9(9) COMP VALUE 0.
       77  R-VAL       PIC S9(9) COMP VALUE 0.
       77  PW-VAL      PIC S9(9) COMP VALUE 0.
       77  P1          PIC S9(9) COMP VALUE 0.
       77  P2          PIC S9(9) COMP VALUE 0.
       77  T1          PIC S9(9) COMP VALUE 0.
       77  T2          PIC S9(9) COMP VALUE 0.
       77  SC-VAL      PIC 9(3) VALUE 85.
           88  IN-RANGE VALUE 80 THRU 89.
       77  W-ACC       PIC S9(9) COMP VALUE 0.
       77  GO-X        PIC S9(9) COMP VALUE 2.
       77  GO-R        PIC S9(9) COMP VALUE 0.
       77  EV-R        PIC S9(9) COMP VALUE 0.
       LINKAGE SECTION.
       01  RES         PIC S9(9) COMP.
       PROCEDURE DIVISION USING RES.
       MAIN-PARA.
      * Check 1: 1D OCCURS indexing, mutation, and CALL by-ref table arg
           PERFORM VARYING I FROM 1 BY 1 UNTIL I > 6
               COMPUTE A-EL(I) = I * 10
           END-PERFORM.
           MOVE 0 TO S1.
           CALL "MUTATE-VEC" USING VEC-A N6 S1.
           IF S1 NOT = 210 GO TO FAIL-1.
           IF A-EL(1) NOT = 111 GO TO FAIL-1.
           IF A-EL(6) NOT = 66 GO TO FAIL-1.

      * Check 2: 2D OCCURS matrix stride, nested PERFORM VARYING AFTER
           PERFORM VARYING I FROM 1 BY 1 UNTIL I > 3
               AFTER J FROM 1 BY 1 UNTIL J > 3
               COMPUTE M-CELL(I, J) = I * 10 + J
           END-PERFORM.
           MOVE 0 TO S2.
           CALL "SUM-MAT" USING MAT-M N3 S2.
           IF S2 NOT = 198 GO TO FAIL-2.

      * Check 3: 11-argument calling convention (forces stack spill)
           MOVE 0 TO S3.
           CALL "SUM10" USING A0 A1 A2 A3 A4 A5 A6 A7 A8 A9 S3.
           IF S3 NOT = -55 GO TO FAIL-3.

      * Check 4: BY REFERENCE vs BY CONTENT isolation & RETURN-CODE
           MOVE 25 TO U.
           MOVE 0 TO V.
           CALL "ISO-TEST" USING BY REFERENCE U BY CONTENT U
                                 BY REFERENCE V.
           IF U NOT = 125 GO TO FAIL-4.
           IF V NOT = 75 GO TO FAIL-4.
           IF RETURN-CODE NOT = 7 GO TO FAIL-4.

      * Check 5: Recursive subprogram with LOCAL-STORAGE (6! = 720)
           MOVE 6 TO F-IN.
           MOVE 0 TO F-OUT.
           CALL "FACT-REC" USING F-IN F-OUT.
           IF F-OUT NOT = 720 GO TO FAIL-5.

      * Check 6: Signed/fixed-point decimal, COMP-3 BCD, REDEFINES, DIV/REM, **
           ADD 20.00 TO B-VAL GIVING DEC-OUT.
           IF DEC-OUT NOT = 7.65 GO TO FAIL-6.
           IF D-NUM NOT = 2026 GO TO FAIL-6.
           DIVIDE 23 BY 5 GIVING Q-VAL REMAINDER R-VAL.
           IF Q-VAL NOT = 4 OR R-VAL NOT = 3 GO TO FAIL-6.
           COMPUTE PW-VAL = 2 ** 3 + 3 ** 2 + 5 ** 0.
           IF PW-VAL NOT = 18 GO TO FAIL-6.

      * Check 7: Persistent static WS global + PERFORM loops + level-88
           CALL "PERSIST-CTR" USING P1.
           CALL "PERSIST-CTR" USING P2.
           IF P1 NOT = 15 OR P2 NOT = 20 GO TO FAIL-7.
           MOVE 0 TO T1.
           PERFORM VARYING I FROM 10 BY -2 UNTIL I < 2
               ADD I TO T1
           END-PERFORM.
           IF T1 NOT = 30 GO TO FAIL-7.
           MOVE 0 TO T2.
           MOVE 1 TO I.
           PERFORM WITH TEST AFTER UNTIL I > 5
               ADD I TO T2
               ADD 1 TO I
           END-PERFORM.
           IF T2 NOT = 15 GO TO FAIL-7.
           IF NOT IN-RANGE GO TO FAIL-7.

      * Check 8: GO TO DEPENDING (switch.i32) + nested PERFORM THRU + EVALUATE
           MOVE 0 TO W-ACC.
           PERFORM P-ONE THRU P-TWO 3 TIMES.
           IF W-ACC NOT = 333 GO TO FAIL-8.
           MOVE 0 TO GO-R.
           GO TO G-1 G-2 G-3 DEPENDING ON GO-X.
       G-1.
           MOVE 10 TO GO-R.
           GO TO G-DONE.
       G-2.
           MOVE 20 TO GO-R.
           GO TO G-DONE.
       G-3.
           MOVE 30 TO GO-R.
       G-DONE.
           IF GO-R NOT = 20 GO TO FAIL-8.
           EVALUATE GO-R
               WHEN 10 MOVE 1 TO EV-R
               WHEN 15 THRU 25 MOVE 9 TO EV-R
               WHEN OTHER MOVE 0 TO EV-R
           END-EVALUATE.
           IF EV-R NOT = 9 GO TO FAIL-8.

           MOVE 42 TO RES.
           EXIT PROGRAM.

       P-ONE.
           ADD 10 TO W-ACC.
           PERFORM P-SUB.
       P-TWO.
           ADD 1 TO W-ACC.
       P-SUB.
           ADD 100 TO W-ACC.

       FAIL-1.
           MOVE 1 TO RES.
           EXIT PROGRAM.
       FAIL-2.
           MOVE 2 TO RES.
           EXIT PROGRAM.
       FAIL-3.
           MOVE 3 TO RES.
           EXIT PROGRAM.
       FAIL-4.
           MOVE 4 TO RES.
           EXIT PROGRAM.
       FAIL-5.
           MOVE 5 TO RES.
           EXIT PROGRAM.
       FAIL-6.
           MOVE 6 TO RES.
           EXIT PROGRAM.
       FAIL-7.
           MOVE 7 TO RES.
           EXIT PROGRAM.
       FAIL-8.
           MOVE 8 TO RES.
           EXIT PROGRAM.
       END PROGRAM PORT-COBOL.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. MUTATE-VEC IS INITIAL.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       77  I           PIC S9(9) COMP VALUE 0.
       LINKAGE SECTION.
       01  L-VEC.
           05  L-EL OCCURS 6 TIMES PIC S9(9) COMP.
       01  L-N         PIC S9(9) COMP.
       01  L-SUM       PIC S9(9) COMP.
       PROCEDURE DIVISION USING L-VEC L-N L-SUM.
           MOVE 0 TO L-SUM.
           PERFORM VARYING I FROM 1 BY 1 UNTIL I > L-N
               ADD L-EL(I) TO L-SUM
               ADD I TO L-EL(I)
           END-PERFORM.
           ADD 100 TO L-EL(1).
           EXIT PROGRAM.
       END PROGRAM MUTATE-VEC.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. SUM-MAT IS INITIAL.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       77  I           PIC S9(9) COMP VALUE 0.
       77  J           PIC S9(9) COMP VALUE 0.
       LINKAGE SECTION.
       01  L-MAT.
           05  L-ROW OCCURS 3 TIMES.
               10  L-CELL OCCURS 3 TIMES PIC S9(9) COMP.
       01  L-N         PIC S9(9) COMP.
       01  L-TOT       PIC S9(9) COMP.
       PROCEDURE DIVISION USING L-MAT L-N L-TOT.
           MOVE 0 TO L-TOT.
           PERFORM VARYING I FROM 1 BY 1 UNTIL I > L-N
               AFTER J FROM 1 BY 1 UNTIL J > L-N
               ADD L-CELL(I, J) TO L-TOT
           END-PERFORM.
           EXIT PROGRAM.
       END PROGRAM SUM-MAT.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. SUM10 IS INITIAL.
       DATA DIVISION.
       LINKAGE SECTION.
       01  L0          PIC S9(9) COMP.
       01  L1          PIC S9(9) COMP.
       01  L2          PIC S9(9) COMP.
       01  L3          PIC S9(9) COMP.
       01  L4          PIC S9(9) COMP.
       01  L5          PIC S9(9) COMP.
       01  L6          PIC S9(9) COMP.
       01  L7          PIC S9(9) COMP.
       01  L8          PIC S9(9) COMP.
       01  L9          PIC S9(9) COMP.
       01  L-OUT       PIC S9(9) COMP.
       PROCEDURE DIVISION USING L0 L1 L2 L3 L4 L5 L6 L7 L8 L9 L-OUT.
           COMPUTE L-OUT = L0 * 1 + L1 * 2 + L2 * 3 + L3 * 4 + L4 * 5
                         + L5 * 6 + L6 * 7 + L7 * 8 + L8 * 9 + L9 * 10.
           EXIT PROGRAM.
       END PROGRAM SUM10.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. ISO-TEST IS INITIAL.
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
       END PROGRAM ISO-TEST.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. FACT-REC IS RECURSIVE.
       DATA DIVISION.
       LOCAL-STORAGE SECTION.
       77  NM1         PIC S9(9) COMP VALUE 0.
       77  SRES        PIC S9(9) COMP VALUE 0.
       LINKAGE SECTION.
       01  L-N         PIC S9(9) COMP.
       01  L-RES       PIC S9(9) COMP.
       PROCEDURE DIVISION USING L-N L-RES.
           IF L-N <= 1
               MOVE 1 TO L-RES
           ELSE
               COMPUTE NM1 = L-N - 1
               CALL "FACT-REC" USING NM1 SRES
               COMPUTE L-RES = L-N * SRES
           END-IF.
           GOBACK.
       END PROGRAM FACT-REC.

       IDENTIFICATION DIVISION.
       PROGRAM-ID. PERSIST-CTR.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       77  CTR         PIC S9(9) COMP VALUE 10.
       LINKAGE SECTION.
       01  L-OUT       PIC S9(9) COMP.
       PROCEDURE DIVISION USING L-OUT.
           ADD 5 TO CTR.
           MOVE CTR TO L-OUT.
           EXIT PROGRAM.
       END PROGRAM PERSIST-CTR.
