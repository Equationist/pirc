IMPLEMENTATION MODULE M2SA; (* NW 17.8.83 / 23.3.85; HS 31.5.86 / 21.3.91 *)
                            (* PIR v1.0.0 refactoring, 2026               *)

  FROM FileSystem IMPORT File, ReadChar;
  FROM Terminal IMPORT WriteErrString, WriteErr, WriteErrInt, WriteErrLn;
  FROM M2DA IMPORT MaxDouble, rngchk, ovflchk;
  IMPORT M2RT;

  CONST KW = 43; (* number of keywords *)
        maxDig = 17;
        maxExp = 308;
        maxBuf = 30;
        IdBufLim = IdBufLeng - 260;
        MaxOptionLevel = 10;

  VAR ch:     CHAR; (* current character *)
      id0, id1: INTEGER; (* indices of identifier buffer *)
      pow:    ARRAY [0..8] OF LONGREAL;
      keyTab: ARRAY [0..KW-1] OF RECORD sym: Symbol; ind: INTEGER END;
      rOptions, vOptions: ARRAY [0..MaxOptionLevel] OF BOOLEAN;
      K:      INTEGER;
      rIndex, vIndex: INTEGER;
      lastErrLine, lastErrCol: INTEGER;
      curFile: ARRAY [0..255] OF CHAR;
      pendingEllipsis: BOOLEAN;

  PROCEDURE NextCh;
  BEGIN
    ReadChar(source, ch);
    IF ch = 12C THEN
      INC(curLine);
      curCol := 0;
    ELSIF ch = 15C THEN
      (* ignore CR in CRLF; handle standalone CR as space *)
    ELSIF ch # 0C THEN
      INC(curCol);
    END;
  END NextCh;

  PROCEDURE Mark(n: INTEGER);
  BEGIN
    scanerr := TRUE;
    IF (curLine # lastErrLine) OR (curCol - lastErrCol > 2) THEN
      lastErrLine := curLine;
      lastErrCol := curCol;
      INC(errCount);
      WriteErrString(curFile);
      WriteErr(":");
      WriteErrInt(LONG(curLine));
      WriteErr(":");
      WriteErrInt(LONG(curCol));
      WriteErrString(": error ");
      WriteErrInt(LONG(n));
      WriteErrLn;
    END;
  END Mark;

  PROCEDURE Diff(i, j: INTEGER): INTEGER;
    VAR k: INTEGER;
  BEGIN
    IF IdBuf[i] # IdBuf[j] THEN
      RETURN ORD(IdBuf[i]) - ORD(IdBuf[j])
    END;
    k := ORD(IdBuf[i]) - 1; INC(i); INC(j);
    IF k <= 0 THEN RETURN 0 END;
    LOOP
      IF k = 0 THEN RETURN 0
      ELSIF IdBuf[i] # IdBuf[j] THEN
        RETURN ORD(IdBuf[i]) - ORD(IdBuf[j])
      ELSE INC(i); INC(j); DEC(k)
      END
    END
  END Diff;

  PROCEDURE KeepId;
  BEGIN
    IF id1 < IdBufLim THEN id := id1 ELSE Mark(91) END
  END KeepId;

  PROCEDURE String(termCh: CHAR);
    VAR overflow: BOOLEAN;
  BEGIN
    IF id >= IdBufLim THEN Mark(91) END;
    id1 := id + 1; overflow := FALSE;
    LOOP NextCh;
      IF ch = termCh THEN EXIT END;
      IF ch < " " THEN Mark(45); EXIT END;
      IF (id1 - id < 255) & (id1 < IdBufLeng) THEN
        IdBuf[id1] := ch; INC(id1)
      ELSE
        overflow := TRUE
      END
    END;
    NextCh;
    IF overflow THEN Mark(146) END;
    IF id < IdBufLeng THEN
      IdBuf[id] := CHR(id1 - id) (* length + 1 *)
    END;
    IF (id < IdBufLeng) & (IdBuf[id] = 2C) THEN
      sym := number; numtyp := 3; intval := ORD(IdBuf[id + 1])
    ELSE sym := string;
      IF (id < IdBufLeng) & (IdBuf[id] = 1C) THEN (* empty string *)
        IF id1 < IdBufLeng THEN
          IdBuf[id1] := 0C; INC(id1); IdBuf[id] := 2C
        END
      END
    END
  END String;

  PROCEDURE Identifier;
    VAR k, l, m: INTEGER; cap, overflow: BOOLEAN;
  BEGIN
    IF id >= IdBufLim THEN Mark(91) END;
    id1 := id + 1; cap := TRUE; overflow := FALSE;
    REPEAT
      IF (id1 - id < 255) & (id1 < IdBufLeng) THEN
        IdBuf[id1] := ch; INC(id1)
      ELSE
        overflow := TRUE
      END;
      cap := cap AND (ch <= "Z") AND (ch >= "A");
      NextCh
    UNTIL ((CAP(ch) < "A") OR ("Z" < CAP(ch))) &
          ((ch < "0") OR ("9" < ch)) & (ch # "_");
    IF overflow THEN Mark(91) END;
    IF id < IdBufLeng THEN
      IdBuf[id] := CHR(id1 - id) (* length + 1 *)
    END;
    IF cap & (NOT overflow) & (id < IdBufLeng) THEN
      k := 0; l := KW;
      REPEAT m := (k + l) DIV 2;
        IF Diff(id, keyTab[m].ind) <= 0 THEN l := m ELSE k := m + 1 END
      UNTIL k >= l;
      IF (k < KW) & (Diff(id, keyTab[k].ind) = 0) THEN sym := keyTab[k].sym
      ELSE sym := ident
      END
    ELSE sym := ident
    END
  END Identifier;

  PROCEDURE Number;
    VAR i, j, l, d, e, sig, expAdj, netExp: INTEGER;
        x: LONGREAL;
        d1: LONGINT;
        neg: BOOLEAN;
        lastCh: CHAR;
        dig: ARRAY [0..maxBuf] OF CHAR;

    PROCEDURE Ten(e: INTEGER): LONGREAL;
      VAR k: INTEGER; u: LONGREAL;
    BEGIN k := 0; u := FLOATD(1);
      WHILE e > 0 DO
        IF ODD(e) THEN u := pow[k] * u END;
        e := e DIV 2; INC(k)
      END;
      RETURN u
    END Ten;

    PROCEDURE ScanDecimal(start, stop: INTEGER; VAR val: LONGINT);
      VAR k, dg: INTEGER;
          ovf: BOOLEAN;
    BEGIN
      val := 0D; ovf := FALSE;
      k := start;
      WHILE k < stop DO
        dg := ORD(dig[k]) - 60B;
        IF dg < 10 THEN
          IF (NOT ovf) & ((MaxDouble - LONG(dg)) DIV 10D >= val) THEN
            val := val * 10D + LONG(dg)
          ELSE
            ovf := TRUE
          END
        ELSE
          Mark(29); val := 0D; ovf := FALSE
        END;
        INC(k)
      END;
      IF ovf THEN Mark(41); val := 0D END
    END ScanDecimal;

  BEGIN sym := number; i := 0; l := 0;
    REPEAT dig[i] := ch; INC(l);
      IF i < maxBuf THEN INC(i) END;
      NextCh
    UNTIL (ch < "0") OR (("9" < ch) & (CAP(ch) < "A")) OR ("Z" < CAP(ch));
    IF l > maxBuf THEN Mark(46) END;
    lastCh := ch; j := 0;
    WHILE (j < i) & (dig[j] = "0") DO INC(j) END;
    IF ch = "." THEN NextCh;
      IF ch = "." THEN
        lastCh := 0C; pendingEllipsis := TRUE; NextCh
      END
    END;
    IF lastCh = "." THEN (* decimal point *)
      x := FLOATD(0); sig := 0; expAdj := 0;
      WHILE j < i DO
        IF (dig[j] < "0") OR (dig[j] > "9") THEN
          Mark(40)
        ELSIF sig < maxDig THEN
          x := x * FLOATD(10) + FLOATD(ORD(dig[j]) - 60B);
          INC(sig)
        ELSE
          IF expAdj < 1000 THEN INC(expAdj) END
        END;
        INC(j)
      END;
      WHILE ("0" <= ch) & (ch <= "9") DO
        IF (sig = 0) & (ch = "0") THEN
          IF expAdj > -1000 THEN DEC(expAdj) END
        ELSIF sig < maxDig THEN
          x := x * FLOATD(10) + FLOATD(ORD(ch) - 60B);
          INC(sig);
          IF expAdj > -1000 THEN DEC(expAdj) END
        END;
        NextCh
      END;
      e := 0; neg := FALSE; numtyp := 4;
      IF (ch = "E") OR (ch = "D") THEN
        IF ch = "D" THEN numtyp := 5 END;
        NextCh;
        IF ch = "-" THEN
          neg := TRUE; NextCh
        ELSIF ch = "+" THEN NextCh
        END;
        IF (ch < "0") OR (ch > "9") THEN
          Mark(40)
        ELSE
          WHILE ("0" <= ch) & (ch <= "9") DO
            d := ORD(ch) - 60B;
            IF e < 1000 THEN
              e := e * 10 + d
            END;
            NextCh
          END
        END
      END;
      IF neg THEN netExp := expAdj - e ELSE netExp := expAdj + e END;
      IF sig > 0 THEN
        IF netExp > maxExp THEN
          Mark(41); x := FLOATD(0)
        ELSIF netExp > 0 THEN
          x := x * Ten(netExp)
        ELSIF netExp < 0 THEN
          IF netExp >= -maxExp THEN
            x := x / Ten(-netExp)
          ELSIF netExp >= -340 THEN
            x := x / Ten(maxExp);
            x := x / Ten(-netExp - maxExp)
          ELSE
            x := FLOATD(0)
          END
        END;
        IF numtyp = 5 THEN
          IF x > M2RT.BitsToLongReal(2146435071D, -1D) THEN
            Mark(41); x := FLOATD(0)
          END
        ELSE
          IF x > LONG(M2RT.BitsToReal(2139095039D)) THEN
            Mark(41); x := FLOATD(0)
          END
        END
      END;
      IF numtyp = 5 THEN lrlval := x
      ELSE realval := SHORT(x)
      END
    ELSE (* integer *)
      lastCh := dig[i - 1];
      IF lastCh = "B" THEN DEC(i); (* octal *)
        numtyp := 2; intval := 0; dblval := 0D;
        IF (i - j > 11) OR ((i - j = 11) & (dig[j] > "3")) THEN
          Mark(29)
        ELSE
          WHILE j < i DO
            d := ORD(dig[j]) - 60B;
            IF d < 10B THEN
              IF dblval >= 268435456D THEN
                dblval := (dblval - 268435456D) * 8D - MaxDouble - 1D + LONG(d)
              ELSE
                dblval := dblval * 8D + LONG(d)
              END
            ELSE Mark(29); dblval := 0D
            END;
            INC(j)
          END;
          IF (dblval >= 0D) & (dblval <= 65535D) THEN
            numtyp := 1;
            IF dblval >= 32768D THEN intval := SHORT(dblval - 65536D)
            ELSE intval := SHORT(dblval)
            END
          END
        END
      ELSIF lastCh = "H" THEN DEC(i); (* hexadecimal *)
        numtyp := 2; intval := 0; dblval := 0D;
        IF i <= j + 8 THEN
          WHILE j < i DO
            d := ORD(dig[j]) - 60B;
            IF d > 26B THEN Mark(29); d := 0
            ELSIF d > 9 THEN d := d - 7
            END;
            IF dblval >= 134217728D THEN
              dblval := (dblval - 134217728D) * 16D - MaxDouble - 1D + LONG(d)
            ELSE
              dblval := dblval * 16D + LONG(d)
            END;
            INC(j)
          END;
          IF (dblval >= 0D) & (dblval <= 65535D) THEN
            numtyp := 1;
            IF dblval >= 32768D THEN intval := SHORT(dblval - 65536D)
            ELSE intval := SHORT(dblval)
            END
          END
        ELSE Mark(29)
        END
      ELSIF lastCh = "D" THEN DEC(i); (* LONGINT decimal *)
        numtyp := 2;
        ScanDecimal(j, i, dblval)
      ELSIF lastCh = "C" THEN DEC(i); (* character constant *)
        numtyp := 3; intval := 0;
        WHILE j < i DO
          d := ORD(dig[j]) - 60B;
          IF (d < 10B) & (intval < 40B) THEN
            intval := 10B * intval + d
          ELSE
            Mark(29); intval := 0
          END;
          INC(j)
        END
      ELSE (* decimal *)
        ScanDecimal(j, i, d1);
        IF (d1 >= 0D) & (d1 <= 32767D) THEN numtyp := 1; intval := SHORT(d1)
        ELSE numtyp := 2; dblval := d1
        END
      END
    END
  END Number;

  PROCEDURE GetSym;

    PROCEDURE TestOption;

      PROCEDURE MakeOption(VAR stack: ARRAY OF BOOLEAN; VAR index: INTEGER;
                           VAR option: BOOLEAN);
      BEGIN
        NextCh;
        IF ch = "+" THEN
          stack[index] := option; option := TRUE;
          IF index < MaxOptionLevel THEN INC(index) END;
        ELSIF ch = "-" THEN
          stack[index] := option; option := FALSE;
          IF index < MaxOptionLevel THEN INC(index) END;
        ELSIF ch = "=" THEN
          IF index > 0 THEN
            DEC(index);
            option := stack[index]
          END
        ELSE
          Mark(230)
        END;
      END MakeOption;

    BEGIN
      IF ch = "R" THEN MakeOption(rOptions, rIndex, rngchk)
      ELSIF ch = "V" THEN MakeOption(vOptions, vIndex, ovflchk)
      ELSE
        (* ignore unknown pragmas gracefully *)
      END
    END TestOption;

    PROCEDURE Comment;
    BEGIN NextCh;
      IF ch = "$" THEN NextCh; TestOption END;
      REPEAT
        WHILE (ch # "*") & (ch > 0C) DO
          IF ch = "(" THEN NextCh;
            IF ch = "*" THEN Comment END
          ELSE NextCh
          END
        END;
        NextCh
      UNTIL (ch = ")") OR (ch = 0C);
      IF ch > 0C THEN NextCh ELSE Mark(42) END
    END Comment;

  BEGIN
    IF pendingEllipsis THEN
      pendingEllipsis := FALSE;
      sym := ellipsis;
      RETURN
    END;
    LOOP
      LOOP (* ignore control characters & whitespace *)
        IF ch <= " " THEN
          IF ch = 0C THEN ch := " "; EXIT ELSE NextCh END;
        ELSIF ch > 177C THEN NextCh
        ELSE EXIT
        END
      END;
      IF ch = "(" THEN
        NextCh;
        IF ch = "*" THEN Comment
        ELSE sym := lparen; EXIT
        END
      ELSE
        CASE ch OF
            " "  : sym := eof; ch := 0C |
            "!"  : sym := null; NextCh |
            '"'  : String('"') |
            "#"  : sym := neq; NextCh  |
            "$"  : sym := null; NextCh |
            "%"  : sym := null; NextCh |
            "&"  : sym := and; NextCh  |
            "'"  : String("'") |
            ")"  : sym := rparen; NextCh |
            "*"  : sym := times; NextCh |
            "+"  : sym := plus; NextCh  |
            ","  : sym := comma; NextCh |
            "-"  : sym := minus; NextCh |
            "."  : NextCh;
                   IF ch = "." THEN NextCh; sym := ellipsis
                   ELSE sym := period
                   END |
            "/"  : sym := slash; NextCh |
            "0".."9": Number |
            ":"  : NextCh;
                   IF ch = "=" THEN NextCh; sym := becomes
                   ELSE sym := colon
                   END |
            ";"  : sym := semicolon; NextCh |
            "<"  : NextCh;
                   IF ch = "=" THEN NextCh; sym := leq
                   ELSIF ch = ">" THEN NextCh; sym := neq
                   ELSE sym := lss
                   END |
            "="  : sym := eql; NextCh   |
            ">"  : NextCh;
                   IF ch = "=" THEN NextCh; sym := geq
                   ELSE sym := gtr
                   END |
            "?"  : sym := null; NextCh  |
            "@"  : sym := null; NextCh  |
            "A".."Z": Identifier       |
            "["  : sym := lbrak; NextCh |
            "\"  : sym := null; NextCh  |
            "]"  : sym := rbrak; NextCh |
            "^"  : sym := arrow; NextCh |
            "_"  : Identifier          |
            "`"  : sym := null; NextCh  |
            "a".."z": Identifier       |
            "{"  : sym := lbrace; NextCh |
            "|"  : sym := bar; NextCh   |
            "}"  : sym := rbrace; NextCh |
            "~"  : sym := not; NextCh   |
            177C : sym := null; NextCh
        END;
        EXIT
      END
    END
  END GetSym;

  PROCEDURE Enter(name: ARRAY OF CHAR): INTEGER;
    VAR j, l, hi: INTEGER;
  BEGIN
    hi := HIGH(name);
    l := 0;
    WHILE (l <= hi) & (name[l] # 0C) DO INC(l) END;
    id1 := id;
    IF id1 + l + 1 < IdBufLeng THEN
      IdBuf[id] := CHR(l + 1); INC(id);
      FOR j := 0 TO l - 1 DO IdBuf[id] := name[j]; INC(id) END
    END;
    RETURN id1
  END Enter;

  PROCEDURE InitScanner(filename: ARRAY OF CHAR);
    VAR i, hi: INTEGER;
  BEGIN
    ch := " ";
    scanerr := FALSE;
    errCount := 0;
    curLine := 1;
    curCol := 0;
    lastErrLine := -1;
    lastErrCol := -10;
    IF id0 = 0 THEN
      id0 := id;
    ELSE
      id := id0;
    END;
    hi := HIGH(filename);
    i := 0;
    WHILE (i <= hi) & (i < 255) & (filename[i] # 0C) DO
      curFile[i] := filename[i];
      INC(i);
    END;
    curFile[i] := 0C;
    rIndex := 0; vIndex := 0;
    pendingEllipsis := FALSE;
  END InitScanner;

  PROCEDURE EnterKW(s: Symbol; name: ARRAY OF CHAR);
  BEGIN
    keyTab[K].sym := s;
    keyTab[K].ind := Enter(name);
    INC(K);
  END EnterKW;

BEGIN
  K := 0; IdBuf[0] := 1C; id := 1; id0 := 0;
  pendingEllipsis := FALSE;
  pow[0] := FLOATD(10);
  pow[1] := pow[0] * pow[0];
  pow[2] := pow[1] * pow[1];
  pow[3] := pow[2] * pow[2];
  pow[4] := pow[3] * pow[3];
  pow[5] := pow[4] * pow[4];
  pow[6] := pow[5] * pow[5];
  pow[7] := pow[6] * pow[6];
  pow[8] := pow[7] * pow[7];
  EnterKW(by, "BY");
  EnterKW(do, "DO");
  EnterKW(if, "IF");
  EnterKW(in, "IN");
  EnterKW(of, "OF");
  EnterKW(or, "OR");
  EnterKW(to, "TO");
  EnterKW(and, "AND");
  EnterKW(div, "DIV");
  EnterKW(end, "END");
  EnterKW(for, "FOR");
  EnterKW(mod, "MOD");
  EnterKW(not, "NOT");
  EnterKW(rem, "REM");
  EnterKW(set, "SET");
  EnterKW(var, "VAR");
  EnterKW(case, "CASE");
  EnterKW(code, "CODE");
  EnterKW(else, "ELSE");
  EnterKW(exit, "EXIT");
  EnterKW(from, "FROM");
  EnterKW(loop, "LOOP");
  EnterKW(then, "THEN");
  EnterKW(type, "TYPE");
  EnterKW(with, "WITH");
  EnterKW(array, "ARRAY");
  EnterKW(begin, "BEGIN");
  EnterKW(const, "CONST");
  EnterKW(elsif, "ELSIF");
  EnterKW(until, "UNTIL");
  EnterKW(while, "WHILE");
  EnterKW(export, "EXPORT");
  EnterKW(import, "IMPORT");
  EnterKW(module, "MODULE");
  EnterKW(record, "RECORD");
  EnterKW(repeat, "REPEAT");
  EnterKW(return, "RETURN");
  EnterKW(forward, "FORWARD");
  EnterKW(pointer, "POINTER");
  EnterKW(procedure, "PROCEDURE");
  EnterKW(qualified, "QUALIFIED");
  EnterKW(definition, "DEFINITION");
  EnterKW(implementation, "IMPLEMENTATION");
END M2SA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
