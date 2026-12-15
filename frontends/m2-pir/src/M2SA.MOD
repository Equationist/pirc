IMPLEMENTATION MODULE M2SA; (* NW 17.8.83 / 23.3.85; HS 31.5.86 / 21.3.91 *)
                            (* PIR v1.0.0 refactoring, 2026               *)

  FROM FileSystem IMPORT File, ReadChar;
  FROM Terminal IMPORT WriteErrString, WriteErr, WriteErrInt, WriteErrLn;
  FROM M2DA IMPORT MaxInt, rngchk, ovflchk;

  CONST KW = 43; (* number of keywords *)
        maxDig = 15;
        maxExp = 308;
        maxBuf = 30;
        IdBufLim = IdBufLeng - 100;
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
    LOOP
      IF k = 0 THEN RETURN 0
      ELSIF IdBuf[i] # IdBuf[j] THEN
        RETURN ORD(IdBuf[i]) - ORD(IdBuf[j])
      ELSE INC(i); INC(j); DEC(k)
      END
    END
  END Diff;

  PROCEDURE KeepId;
  BEGIN id := id1
  END KeepId;

  PROCEDURE String(termCh: CHAR);
  BEGIN id1 := id + 1;
    IF id1 > IdBufLim THEN Mark(91); id1 := 1 END;
    LOOP NextCh;
      IF ch = termCh THEN EXIT END;
      IF ch < " " THEN Mark(45); EXIT END;
      IdBuf[id1] := ch; INC(id1)
    END;
    NextCh;
    IF id1 - id <= ORD(MAX(CHAR)) THEN
      IdBuf[id] := CHR(id1 - id); (* length + 1 *)
    ELSE
      IdBuf[id] := MAX(CHAR);
      Mark(146);
    END;
    IF IdBuf[id] = 2C THEN
      sym := number; numtyp := 3; intval := ORD(IdBuf[id + 1])
    ELSE sym := string;
      IF IdBuf[id] = 1C THEN (* empty string *)
        IdBuf[id1] := 0C; INC(id1); IdBuf[id] := 2C
      END
    END
  END String;

  PROCEDURE Identifier;
    VAR k, l, m: INTEGER; cap: BOOLEAN;
  BEGIN id1 := id + 1; cap := TRUE;
    IF id1 > IdBufLim THEN Mark(91); id1 := 1 END;
    REPEAT
      IdBuf[id1] := ch;
      cap := cap AND (ch <= "Z") AND (ch >= "A");
      INC(id1); NextCh
    UNTIL ((CAP(ch) < "A") OR ("Z" < CAP(ch))) &
          ((ch < "0") OR ("9" < ch)) & (ch # "_");
    IdBuf[id] := CHR(id1 - id); (* length + 1 *)
    IF cap THEN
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
    VAR i, j, l, d, e: INTEGER;
        x, f: LONGREAL;
        d0, d1: LONGINT;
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
        lastCh := 0C; ch := 177C (* ellipsis *)
      END
    END;
    IF lastCh = "." THEN (* decimal point *)
      x := FLOATD(0); l := 0;
      WHILE j < i DO
        IF l < maxDig THEN
          IF dig[j] > "9" THEN Mark(40) END;
          x := x * FLOATD(10) + FLOATD(ORD(dig[j]) - 60B);
          INC(l)
        ELSE Mark(41)
        END;
        INC(j)
      END;
      l := 0; f := FLOATD(0);
      WHILE ("0" <= ch) & (ch <= "9") DO
        IF l < maxDig THEN
          f := f * FLOATD(10) + FLOATD(ORD(ch) - 60B);
          INC(l)
        END;
        NextCh
      END;
      x := f / Ten(l) + x; e := 0; neg := FALSE; numtyp := 4;
      IF (ch = "E") OR (ch = "D") THEN
        IF ch = "D" THEN numtyp := 5 END;
        NextCh;
        IF ch = "-" THEN
          neg := TRUE; NextCh
        ELSIF ch = "+" THEN NextCh
        END;
        WHILE ("0" <= ch) & (ch <= "9") DO
          d := ORD(ch) - 60B;
          IF (MaxInt - d) DIV 10 >= e THEN
            e := e * 10 + d;
          END;
          NextCh
        END
      END;
      IF neg THEN
        IF e <= maxExp THEN x := x / Ten(e) ELSE x := FLOATD(0) END
      ELSE
        IF e <= maxExp THEN f := Ten(e);
          x := f * x
        ELSE Mark(41)
        END
      END;
      IF numtyp = 5 THEN lrlval := x
      ELSE realval := SHORT(x)
      END
    ELSE (* integer *)
      lastCh := dig[i - 1];
      IF lastCh = "B" THEN DEC(i); (* octal *)
        numtyp := 2; intval := 0; dblval := 0D;
        WHILE j < i DO
          d := ORD(dig[j]) - 60B;
          IF d < 10B THEN
            dblval := dblval * 8D + LONG(d);
            intval := intval * 8 + d;
          ELSE Mark(29); intval := 0; dblval := 0D;
          END;
          INC(j)
        END;
        IF (dblval >= 0D) & (dblval <= 65535D) THEN numtyp := 1 END
      ELSIF lastCh = "H" THEN DEC(i); (* hexadecimal *)
        IF i <= j + 4 THEN
          numtyp := 1; intval := 0;
          WHILE j < i DO
            d := ORD(dig[j]) - 60B;
            IF d > 26B THEN Mark(29); d := 0
            ELSIF d > 9 THEN d := d - 7
            END;
            intval := 10H * intval + d; INC(j)
          END
        ELSIF i <= j + 8 THEN
          numtyp := 2; dblval := 0D;
          REPEAT d := ORD(dig[j]) - 60B;
            IF d > 26B THEN Mark(29); d := 0
            ELSIF d > 9 THEN d := d - 7
            END;
            dblval := dblval * 16D + LONG(d); INC(j)
          UNTIL j = i
        ELSE Mark(29); numtyp := 2; dblval := 0D
        END
      ELSIF lastCh = "D" THEN DEC(i); (* LONGINT decimal *)
        numtyp := 2; d1 := 0D;
        WHILE j < i DO
          d := ORD(dig[j]) - 60B;
          IF d < 10 THEN
            d1 := d1 + d1; d0 := d1 + d1; d1 := d0 + d0 + d1 + LONG(d)
          ELSE Mark(29); d1 := 0D
          END;
          INC(j)
        END;
        dblval := d1
      ELSIF lastCh = "C" THEN DEC(i); (* character constant *)
        numtyp := 3; intval := 0;
        WHILE j < i DO
          d := ORD(dig[j]) - 60B; intval := 10B * intval + d;
          IF (d >= 10B) OR (intval >= 400B) THEN
            Mark(29); intval := 0
          END;
          INC(j)
        END
      ELSE (* decimal *)
        d1 := 0D;
        WHILE j < i DO
          d := ORD(dig[j]) - 60B;
          IF d < 10 THEN
            d1 := d1 + d1; d0 := d1 + d1; d1 := d0 + d0 + d1 + LONG(d)
          ELSE Mark(29); d1 := 0D
          END;
          INC(j)
        END;
        IF d1 <= 32767D THEN numtyp := 1; intval := SHORT(d1)
        ELSE numtyp := 2; dblval := d1 END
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
      REPEAT
        IF ch = "$" THEN NextCh; TestOption END;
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
    LOOP (* ignore control characters & whitespace *)
      IF ch <= " " THEN
        IF ch = 0C THEN ch := " "; EXIT ELSE NextCh END;
      ELSIF ch > 177C THEN NextCh
      ELSE EXIT
      END
    END;
    CASE ch OF
        " "  : sym := eof; ch := 0C |
        "!"  : sym := null; NextCh |
        '"'  : String('"') |
        "#"  : sym := neq; NextCh  |
        "$"  : sym := null; NextCh |
        "%"  : sym := null; NextCh |
        "&"  : sym := and; NextCh  |
        "'"  : String("'") |
        "("  : NextCh;
               IF ch = "*" THEN Comment; GetSym
               ELSE sym := lparen
               END |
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
        177C : sym := ellipsis; NextCh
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
  END InitScanner;

  PROCEDURE EnterKW(s: Symbol; name: ARRAY OF CHAR);
  BEGIN
    keyTab[K].sym := s;
    keyTab[K].ind := Enter(name);
    INC(K);
  END EnterKW;

BEGIN
  K := 0; IdBuf[0] := 1C; id := 1; id0 := 0;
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
