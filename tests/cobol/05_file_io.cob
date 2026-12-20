       IDENTIFICATION DIVISION.
       PROGRAM-ID. TEST-FILE-IO.
       ENVIRONMENT DIVISION.
       INPUT-OUTPUT SECTION.
       FILE-CONTROL.
           SELECT OUT-FILE ASSIGN TO "/tmp/cobol_pir_test_io.txt"
               ORGANIZATION IS LINE SEQUENTIAL
               FILE STATUS IS F-STAT.
           SELECT IN-FILE ASSIGN TO "/tmp/cobol_pir_test_io.txt"
               ORGANIZATION IS LINE SEQUENTIAL
               FILE STATUS IS F-STAT.
       DATA DIVISION.
       FILE SECTION.
       FD  OUT-FILE.
       01  OUT-REC     PIC X(16).
       FD  IN-FILE.
       01  IN-REC      PIC X(16).
       WORKING-STORAGE SECTION.
       77  F-STAT      PIC 9(2) VALUE 0.
       77  WS-LINE     PIC X(16) VALUE SPACES.
       77  EOF-FLAG    PIC 9 VALUE 0.
       77  LINE-CNT    PIC 9(2) VALUE 0.
       PROCEDURE DIVISION.
           OPEN OUTPUT OUT-FILE.
           MOVE "LINE ONE" TO OUT-REC.
           WRITE OUT-REC.
           MOVE "LINE TWO" TO OUT-REC.
           WRITE OUT-REC.
           MOVE "LINE THREE" TO OUT-REC.
           WRITE OUT-REC.
           CLOSE OUT-FILE.

           OPEN INPUT IN-FILE.
           PERFORM UNTIL EOF-FLAG = 1
               READ IN-FILE INTO WS-LINE
                   AT END MOVE 1 TO EOF-FLAG
                   NOT AT END
                       ADD 1 TO LINE-CNT
                       DISPLAY "R" LINE-CNT "=" WS-LINE(1:10)
               END-READ
           END-PERFORM.
           CLOSE IN-FILE.
           DISPLAY "TOTAL=" LINE-CNT " STAT=" F-STAT.
           STOP RUN.
