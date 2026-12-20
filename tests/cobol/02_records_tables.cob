       IDENTIFICATION DIVISION.
       PROGRAM-ID. TEST-RECORDS-TABLES.
       DATA DIVISION.
       WORKING-STORAGE SECTION.
       01  SRC-REC.
           05  EMP-ID      PIC 9(4) VALUE 1042.
           05  EMP-NAME    PIC X(6) VALUE "ALICE".
           05  EMP-EXTRA   PIC X(3) VALUE "XYZ".
       01  DST-REC.
           05  EMP-NAME    PIC X(6) VALUE SPACES.
           05  EMP-ID      PIC 9(4) VALUE 0.
           05  EMP-OTHER   PIC X(2) VALUE "OK".
       01  DATE-RAW        PIC X(8) VALUE "20261220".
       01  DATE-PARTS REDEFINES DATE-RAW.
           05  D-YEAR      PIC 9(4).
           05  D-MON       PIC 9(2).
           05  D-DAY       PIC 9(2).
       66  D-MM-DD RENAMES D-MON THRU D-DAY.

       01  PACK-GRP.
           05  P-VAL       PIC S9(5)V99 COMP-3 VALUE -123.45.
           05  P-DISP      PIC S9(4) SIGN IS LEADING SEPARATE
                           VALUE -42.
       77  P-OUT           PIC S9(5)V99 VALUE 0.
       77  F-VAL           PIC 9 COMP-2 VALUE 0.
       77  ED-1            PIC Z,ZZ9.99-.
       77  ED-2            PIC $$,$$9.99.
       77  ED-3            PIC ZZZ9 BLANK WHEN ZERO.

       01  MAT-TBL.
           05  MAT-ROW OCCURS 3 TIMES.
               10  MAT-CELL OCCURS 3 TIMES PIC S9(4) COMP.
       01  SRCH-TBL.
           05  S-ENTRY OCCURS 4 TIMES INDEXED BY S-IDX.
               10  S-KEY   PIC X(3).
               10  S-VAL   PIC 9(3).
       77  I               PIC S9(9) COMP VALUE 0.
       77  J               PIC S9(9) COMP VALUE 0.
       77  SUM2D           PIC S9(9) COMP VALUE 0.
       77  FOUND-V         PIC 9(3) VALUE 0.
       PROCEDURE DIVISION.
       MAIN-PARA.
           MOVE CORRESPONDING SRC-REC TO DST-REC.
           DISPLAY "CORR=" EMP-NAME OF DST-REC ":" EMP-ID OF DST-REC
               ":" EMP-OTHER.

           DISPLAY "REDEF=" D-YEAR "-" D-MON "-" D-DAY " REN=" D-MM-DD.

           ADD 200.55 TO P-VAL GIVING P-OUT.
           DISPLAY "BCD=" P-OUT " SSEP=" P-DISP.

           COMPUTE F-VAL = 3.5 * 4.0 + 1.25.
           DISPLAY "FLT=" F-VAL.

           MOVE -1234.50 TO ED-1.
           MOVE 85.25 TO ED-2.
           MOVE 0 TO ED-3.
           DISPLAY "ED=[" ED-1 "][" ED-2 "][" ED-3 "]".

           MOVE 0 TO SUM2D.
           PERFORM VARYING I FROM 1 BY 1 UNTIL I > 3
               AFTER J FROM 1 BY 1 UNTIL J > 3
               COMPUTE MAT-CELL(I, J) = I * 10 + J
               ADD MAT-CELL(I, J) TO SUM2D
           END-PERFORM.
           DISPLAY "MAT=" SUM2D " C23=" MAT-CELL(2, 3).

           MOVE "AAA" TO S-KEY(1). MOVE 111 TO S-VAL(1).
           MOVE "BBB" TO S-KEY(2). MOVE 222 TO S-VAL(2).
           MOVE "CCC" TO S-KEY(3). MOVE 333 TO S-VAL(3).
           MOVE "DDD" TO S-KEY(4). MOVE 444 TO S-VAL(4).
           SET S-IDX TO 1.
           SEARCH S-ENTRY
               AT END MOVE 999 TO FOUND-V
               WHEN S-KEY(S-IDX) = "CCC"
                   MOVE S-VAL(S-IDX) TO FOUND-V
           END-SEARCH.
           DISPLAY "SRCH=" FOUND-V.

           INITIALIZE DST-REC.
           DISPLAY "INIT=[" EMP-NAME OF DST-REC "]["
               EMP-ID OF DST-REC "]".
           STOP RUN.
