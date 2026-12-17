IMPLEMENTATION MODULE M2RA; (* JG 2.11.85 / NW 17.12.85 *)
                            (* PIR v1.0.0 refactoring, 2026 *)

  FROM SYSTEM IMPORT ADDRESS, WORD, VAL;
  FROM FileSystem IMPORT File, Response, Close,
    ReadChar, WriteChar, ReadWord, WriteWord;
  FROM FileUtil IMPORT ExtLookup;
  FROM M2SA IMPORT IdBuf, IdBufLeng, id, Diff, Mark;
  FROM M2DA IMPORT ObjClass, Object, ObjPtr, StrForm, Structure, StrPtr,
    Parameter, ParPtr, PDesc, Key, KeyPtr, undftyp, booltyp, chartyp, inttyp,
    cardtyp, dbltyp, lwordtyp, realtyp, lrltyp, stringtyp, bytetyp, wordtyp,
    addrtyp, bitstyp, proctyp, notyp, mainmod, ALLOCATE, ResetHeap;
  FROM M2LA IMPORT AllocString;
  IMPORT M2RT;

  CONST REFFILE = 335B; (* PIR SBM symbol file version *)
    CTL = -5000B; anchor = 0; ModTag = 1; ProcTag = 2; RefTag = 3; linkage = 4;
    STR = -6000B; enum = 0; range = 1; pointer = 2; set = 3; procTyp = 4;
          funcTyp = 5; array = 6; dynarr = 7; record = 8; opaque = 9;
    CMP = -7000B; parref = 0; par = 1; field = 2;
    OBJ = -10000B; varref = 0; var = 1; const = 2; string = 3; type = 4;
          proc = 5; func = 6; module = 7;
    maxM = 64; minS = 32; maxS = 1024;

  VAR CurStr: INTEGER;
      f: File; err: BOOLEAN;
      Temps, Fields: ObjPtr;
      Params, lastPar: ParPtr;
      mark: ADDRESS;
      markId: INTEGER;

  PROCEDURE WriteLong(VAR fl: File; v: LONGINT);
    VAR hi, lo: INTEGER;
        u, uhi, ulo: LONGINT;
  BEGIN
    IF v >= 0D THEN
      uhi := v DIV 65536D;
      ulo := v MOD 65536D;
    ELSE
      u := v + 2147483647D + 1D; (* v + 2^31 in [0..2^31-1] *)
      uhi := (u DIV 65536D) - 32768D;
      ulo := u MOD 65536D;
    END;
    IF ulo >= 32768D THEN ulo := ulo - 65536D END;
    hi := SHORT(uhi);
    lo := SHORT(ulo);
    WriteWord(fl, VAL(WORD, hi));
    WriteWord(fl, VAL(WORD, lo));
  END WriteLong;

  PROCEDURE ReadLong(VAR fl: File): LONGINT;
    VAR w0, w1: WORD;
        hi, lo: INTEGER;
        ulo, uhi: LONGINT;
  BEGIN
    ReadWord(fl, w0);
    ReadWord(fl, w1);
    hi := VAL(INTEGER, w0);
    lo := VAL(INTEGER, w1);
    ulo := LONG(lo);
    IF ulo < 0D THEN ulo := ulo + 65536D END;
    IF hi >= 0 THEN
      RETURN LONG(hi) * 65536D + ulo
    ELSE
      uhi := LONG(hi) + 32768D;
      RETURN (uhi * 65536D + ulo) - 2147483647D - 1D
    END;
  END ReadLong;

  PROCEDURE ReadInt(VAR fl: File; VAR v: INTEGER);
    VAR w: WORD;
  BEGIN
    ReadWord(fl, w);
    v := VAL(INTEGER, w);
  END ReadInt;

  PROCEDURE WriteInt(VAR fl: File; v: INTEGER);
  BEGIN
    WriteWord(fl, VAL(WORD, v));
  END WriteInt;

  PROCEDURE ReadId;
    VAR i, L: INTEGER; ch: CHAR;
  BEGIN i := id;
    ReadChar(f, ch);
    L := ORD(ch) - 1;
    IF f.eof OR (L < 0) THEN
      err := TRUE; Mark(86);
      IF i < IdBufLeng THEN IdBuf[i] := 1C END;
      RETURN
    END;
    IF i + L + 1 >= IdBufLeng THEN
      err := TRUE; Mark(91);
      IF i < IdBufLeng THEN IdBuf[i] := 1C END;
      RETURN
    END;
    IdBuf[i] := ch; INC(i);
    WHILE L > 0 DO
      ReadChar(f, ch);
      IF f.eof THEN
        err := TRUE; Mark(86);
        IdBuf[id] := 1C;
        RETURN
      END;
      IdBuf[i] := ch; INC(i); DEC(L)
    END;
    id := i
  END ReadId;

  PROCEDURE InitRef;
  BEGIN
    WITH mainmod^ DO left := NIL; right := NIL; next := NIL END;
    ALLOCATE(ModList, SIZE(Object)); ALLOCATE(Temps, SIZE(Object));
    ALLOCATE(Fields, SIZE(Object)); ALLOCATE(Params, SIZE(Parameter));
    WITH ModList^ DO class := Header;
      next := mainmod; last := mainmod; left := NIL; right := NIL
    END;
    ModNo := 1;
    WITH Temps^ DO class := Header;
      next := NIL; last := Temps; left := NIL; right := NIL
    END;
    WITH Fields^ DO class := Header;
      next := NIL; last := Fields; left := NIL; right := NIL
    END;
    Params^.next := NIL; lastPar := Params
  END InitRef;

  PROCEDURE FindModByNo(mno: INTEGER): ObjPtr;
    VAR obj: ObjPtr;
  BEGIN
    obj := ModList^.next;
    WHILE obj # NIL DO
      IF obj^.modno = mno THEN RETURN obj END;
      obj := obj^.next;
    END;
    RETURN mainmod
  END FindModByNo;

  PROCEDURE Insert(root, obj: ObjPtr): ObjPtr;
    VAR ob0, ob1: ObjPtr; d: INTEGER;
  BEGIN ob0 := root; ob1 := ob0^.right; d := 1;
    LOOP
      IF ob1 # NIL THEN
        d := Diff(obj^.name, ob1^.name);
        IF d < 0 THEN ob0 := ob1; ob1 := ob0^.left
        ELSIF d > 0 THEN ob0 := ob1; ob1 := ob0^.right
        ELSE EXIT
        END
      ELSE ob1 := obj;
        IF d < 0 THEN ob0^.left := ob1 ELSE ob0^.right := ob1 END;
        ob1^.left := NIL; ob1^.right := NIL; EXIT
      END
    END;
    RETURN ob1
  END Insert;

  PROCEDURE MarkHeap;
  BEGIN
    markId := id; ALLOCATE(mark, 0);
  END MarkHeap;

  PROCEDURE Reset;
  BEGIN
    id := markId; ResetHeap(mark)
  END Reset;

  PROCEDURE InRef(VAR filename: ARRAY OF CHAR; VAR hdr: ObjPtr;
                  VAR adr, pno: INTEGER);
    VAR GlbMod: ARRAY [0..maxM] OF ObjPtr;
        Struct: ARRAY [0..maxS] OF StrPtr;
        CurMod, FileType, block, m, p, s: INTEGER;
        newobj, obj: ObjPtr;
        newpar: ParPtr; newstr: StrPtr;
        ch: CHAR; ok, alreadyLoaded: BOOLEAN;
        lo, hi: LONGINT;
        bt: StrPtr;
        k: INTEGER;

    PROCEDURE ValidStr(idx: INTEGER): BOOLEAN;
    BEGIN
      RETURN ((idx >= 1) & (idx <= 15)) OR ((idx >= minS) & (idx < CurStr))
    END ValidStr;

  BEGIN
    ExtLookup(f, filename, FALSE, ok);
    IF ok THEN ReadInt(f, FileType);
      IF (NOT f.eof) & (FileType = REFFILE) THEN
        Struct[1]  := undftyp;  Struct[2]  := booltyp;  Struct[3] := chartyp;
        Struct[4]  := inttyp;   Struct[5]  := cardtyp;  Struct[6] := dbltyp;
        Struct[7]  := realtyp;  Struct[8]  := lrltyp;   Struct[9] := bitstyp;
        Struct[10] := proctyp;  Struct[11] := stringtyp;
        Struct[12] := addrtyp;  Struct[13] := bytetyp;  Struct[14] := wordtyp;
        Struct[15] := lwordtyp;
        CurMod := 0; CurStr := minS; err := FALSE; alreadyLoaded := FALSE;
        Fields^.right := NIL; Fields^.next := NIL; Fields^.last := Fields;
        Params^.next := NIL; lastPar := Params;
        MarkHeap;
        LOOP ReadInt(f, block);
          IF f.eof THEN err := TRUE; Mark(86); EXIT END;
          IF block < CMP THEN block := block - OBJ;
            IF (block < 0) OR (block > module) THEN err := TRUE; Mark(86); EXIT END;
            ALLOCATE(newobj, SIZE(Object)); m := 0;
            WITH newobj^ DO next := NIL;
              CASE block OF
                var    : class := Var; ReadInt(f, s);
                         IF ValidStr(s) & (CurMod > 0) THEN
                           typ := Struct[s];
                           varpar := FALSE; vmod := GlbMod[0]^.right^.modno;
                           ReadInt(f, vlev); ReadInt(f, vadr)
                         ELSE err := TRUE; Mark(86)
                         END
              | const  : class := Const; ReadInt(f, s); ReadInt(f, m);
                         IF ValidStr(s) & (m >= 0) & (m < CurMod) THEN
                           typ := Struct[s];
                           ReadChar(f, ch);
                           conval.I := 0; conval.D := 0D; conval.R := 0.0;
                           conval.X := FLOATD(0); conval.B := FALSE;
                           conval.Ch := 0C; conval.S := {}; conval.prev := NIL;
                           conval.D0 := 0; conval.D1 := 0; conval.D2 := 0; conval.D3 := 0;
                           bt := typ;
                           WHILE bt^.form = Range DO bt := bt^.RBaseTyp END;
                           CASE ORD(ch) OF
                             2: ReadChar(f, ch);
                                conval.Ch := ch;
                                conval.B := ch # 0C;
                                conval.I := ORD(ch);
                                conval.D := LONG(ORD(ch));
                           | 3: ReadInt(f, k);
                                conval.I := k;
                                conval.D := LONG(k);
                                conval.S := VAL(BITSET, k);
                           | 5: lo := ReadLong(f);
                                conval.D := lo;
                                IF bt^.form = Real THEN
                                  conval.R := M2RT.BitsToReal(lo);
                                END;
                           | 9: hi := ReadLong(f);
                                lo := ReadLong(f);
                                conval.X := M2RT.BitsToLongReal(hi, lo);
                           ELSE
                             err := TRUE; Mark(86);
                           END
                         ELSE err := TRUE; Mark(86)
                         END
              | string : class := Const; ReadInt(f, s);
                         IF ValidStr(s) & (CurMod > 0) THEN
                           typ := Struct[s];
                           conval.D2 := id; ReadId;
                           IF NOT err THEN AllocString(conval.D2, conval.D0, conval.D1) END
                         ELSE err := TRUE; Mark(86)
                         END
              | type   : class := Typ; ReadInt(f, s); ReadInt(f, m);
                         IF ValidStr(s) & (m >= 0) & (m < CurMod) THEN
                           typ := Struct[s];
                           IF typ^.strobj = NIL THEN typ^.strobj := newobj END;
                           mod := GlbMod[m]^.right
                         ELSE err := TRUE; Mark(86)
                         END
              | proc, func : class := Proc;
                         IF CurMod > 0 THEN
                           IF block = func THEN
                             ReadInt(f, s);
                             IF ValidStr(s) THEN typ := Struct[s]
                             ELSE err := TRUE; Mark(86)
                             END
                           ELSE typ := notyp
                           END;
                           IF NOT err THEN
                             ALLOCATE(pd, SIZE(PDesc));
                             ReadInt(f, pd^.num); ReadInt(f, pd^.lev);
                             ReadInt(f, pd^.adr); ReadInt(f, pd^.size);
                             pd^.forward := FALSE; pd^.exp := TRUE;
                             pd^.inLocalMod := FALSE;
                             firstLocal := NIL; firstParam := Params^.next;
                             Params^.next := NIL; lastPar := Params;
                             pmod := GlbMod[0]^.right^.modno
                           END
                         ELSE err := TRUE; Mark(86)
                         END
              ELSE err := TRUE; Mark(86)
              END;
              IF err THEN EXIT END;
              name := id; ReadId;
              IF err THEN EXIT END;
              exported := TRUE;
              obj := Insert(GlbMod[m]^.right, newobj);
              IF obj = newobj THEN (* new object *)
                GlbMod[m]^.last^.next := newobj; GlbMod[m]^.last := newobj;
                IF (class = Const) & (typ^.form = Enum) & (typ^.strobj = NIL) THEN
                  conval.prev := typ^.ConstLink; typ^.ConstLink := newobj
                END;
                MarkHeap
              ELSE
                IF (class = Typ) & (obj^.class = Typ) THEN Struct[s] := obj^.typ END;
                Reset
              END
            END
          ELSIF block < STR THEN block := block - CMP;
            IF (block < 0) OR (block > field) THEN err := TRUE; Mark(86); EXIT END;
            IF block = field THEN
              ReadInt(f, s);
              IF NOT ValidStr(s) THEN err := TRUE; Mark(86); EXIT END;
              ALLOCATE(newobj, SIZE(Object));
              WITH newobj^ DO
                class := Field; next := NIL;
                typ := Struct[s];
                ReadInt(f, offset); name := id; ReadId
              END;
              IF err THEN EXIT END;
              obj := Insert(Fields, newobj);
              IF obj = newobj THEN
                Fields^.last^.next := newobj; Fields^.last := newobj
              END
            ELSE (* parameter *)
              ReadInt(f, s);
              IF NOT ValidStr(s) THEN err := TRUE; Mark(86); EXIT END;
              ALLOCATE(newpar, SIZE(Parameter));
              WITH newpar^ DO
                name := 0; next := NIL; typ := Struct[s];
                varpar := block = parref;
                lastPar^.next := newpar; lastPar := newpar
              END
            END
          ELSIF block < CTL THEN block := block - STR;
            IF (block < 0) OR (block > opaque) THEN err := TRUE; Mark(86); EXIT END;
            ALLOCATE(newstr, SIZE(Structure));
            WITH newstr^ DO
              strobj := NIL; ReadInt(f, size); ref := 0;
              CASE block OF
                enum    : form := Enum; ReadInt(f, NofConst);
                          ConstLink := NIL
              | range   : form := Range;
                          ReadInt(f, s);
                          IF ValidStr(s) THEN RBaseTyp := Struct[s]
                          ELSE err := TRUE; Mark(86)
                          END;
                          ReadInt(f, min); ReadInt(f, max)
              | pointer : form := Pointer; PBaseTyp := NIL;
                          BaseId := 0
              | set     : form := Set; ReadInt(f, s);
                          IF ValidStr(s) THEN SBaseTyp := Struct[s]
                          ELSE err := TRUE; Mark(86)
                          END
              | procTyp, funcTyp : form := ProcTyp;
                          IF block = funcTyp THEN
                            ReadInt(f, s);
                            IF ValidStr(s) THEN resTyp := Struct[s]
                            ELSE err := TRUE; Mark(86)
                            END
                          ELSE resTyp := notyp
                          END;
                          firstPar := Params^.next;
                          Params^.next := NIL; lastPar := Params
              | array   : form := Array; ReadInt(f, s);
                          IF ValidStr(s) THEN ElemTyp := Struct[s]
                          ELSE err := TRUE; Mark(86)
                          END;
                          dyn := FALSE;
                          ReadInt(f, s);
                          IF ValidStr(s) THEN IndexTyp := Struct[s]
                          ELSE err := TRUE; Mark(86)
                          END
              | dynarr  : form := Array; ReadInt(f, s);
                          IF ValidStr(s) THEN ElemTyp := Struct[s]
                          ELSE err := TRUE; Mark(86)
                          END;
                          dyn := TRUE;
                          IndexTyp := NIL
              | record  : form := Record;
                          firstFld := Fields^.right; Fields^.right := NIL;
                          Fields^.next := NIL; Fields^.last := Fields
              | opaque  : form := Opaque
              END
            END;
            IF err THEN EXIT END;
            IF CurStr > maxS THEN err := TRUE; Mark(98); EXIT END;
            Struct[CurStr] := newstr;
            CurStr := CurStr + 1;
            MarkHeap
          ELSIF block < 0 THEN block := block - CTL;
            IF block = linkage THEN ReadInt(f, s); ReadInt(f, p);
              IF (NOT ValidStr(s)) OR (NOT ValidStr(p)) OR
                 (Struct[p]^.form # Pointer) THEN
                err := TRUE; Mark(86); EXIT
              END;
              IF Struct[p]^.PBaseTyp = NIL THEN
                Struct[p]^.PBaseTyp := Struct[s]
              END
            ELSIF block = ModTag THEN ReadInt(f, m)
            ELSIF block = anchor THEN
              ALLOCATE(newobj, SIZE(Object));
              WITH newobj^ DO
                class := Module; typ := notyp; exported := FALSE;
                left := NIL; right := NIL;
                ALLOCATE(key, SIZE(Key));
                ReadInt(f, key^.k0); ReadInt(f, key^.k1); ReadInt(f, key^.k2);
                firstObj := NIL; root := NIL; name := id; ReadId
              END;
              IF err THEN EXIT END;
              IF CurMod > maxM THEN err := TRUE; Mark(96); EXIT END;
              ALLOCATE(GlbMod[CurMod], SIZE(Object));
              MarkHeap;
              WITH GlbMod[CurMod]^ DO
                class := Header; kind := Module; typ := NIL;
                next := NIL; left := NIL; last := GlbMod[CurMod];
                obj := ModList^.next;
                WHILE (obj # NIL) & (Diff(obj^.name, newobj^.name) # 0) DO
                  obj := obj^.next
                END;
                IF obj # NIL THEN GlbMod[CurMod]^.right := obj;
                  IF (CurMod = 0) & (obj = mainmod) THEN
                    obj^.key^ := newobj^.key^
                  ELSIF (CurMod = 0) & (obj^.root # NIL) THEN
                    alreadyLoaded := TRUE; CurMod := 1; EXIT
                  END;
                  Reset
                ELSE GlbMod[CurMod]^.right := newobj;
                  newobj^.next := NIL; newobj^.modno := ModNo; INC(ModNo);
                  ModList^.last^.next := newobj; ModList^.last := newobj;
                  MarkHeap
                END
              END;
              CurMod := CurMod + 1
            ELSIF block = RefTag THEN
              ReadInt(f, adr); ReadInt(f, pno); EXIT
            ELSE err := TRUE; Mark(86); EXIT
            END
          ELSE err := TRUE; Mark(86); EXIT
          END
        END;
        IF NOT err & (CurMod # 0) THEN
          hdr := GlbMod[0];
          IF NOT alreadyLoaded THEN
            hdr^.right^.root := hdr^.right^.right;
            m := 0;
            WHILE m < CurMod DO
              IF GlbMod[m]^.next # NIL THEN
                IF GlbMod[m]^.right^.firstObj = NIL THEN
                  GlbMod[m]^.right^.firstObj := GlbMod[m]^.next
                ELSE
                  obj := GlbMod[m]^.right^.firstObj;
                  WHILE obj^.next # NIL DO obj := obj^.next END;
                  obj^.next := GlbMod[m]^.next
                END
              END;
              INC(m)
            END
          END
        ELSE hdr := NIL
        END
      ELSE Mark(86); hdr := NIL
      END;
      Close(f)
    ELSE Mark(88); hdr := NIL
    END
  END InRef;

  PROCEDURE WriteId(i: INTEGER);
    VAR L: INTEGER;
  BEGIN L := ORD(IdBuf[i]);
    REPEAT WriteChar(RefFile, IdBuf[i]); INC(i); DEC(L)
    UNTIL L = 0
  END WriteId;

  PROCEDURE OpenRef;
    VAR obj: ObjPtr;
  BEGIN WriteInt(RefFile, REFFILE);
    obj := ModList^.next;
    WHILE obj # NIL DO
      WriteInt(RefFile, CTL + anchor);
      WITH obj^ DO WriteInt(RefFile, key^.k0);
        WriteInt(RefFile, key^.k1); WriteInt(RefFile, key^.k2);
        WriteId(name)
      END;
      obj := obj^.next
    END;
    CurStr := minS;
  END OpenRef;

  PROCEDURE OutPar(prm: ParPtr);
  BEGIN
    WHILE prm # NIL DO
      WITH prm^ DO
        IF varpar THEN WriteInt(RefFile, CMP + parref)
        ELSE WriteInt(RefFile, CMP + par)
        END;
        WriteInt(RefFile, typ^.ref)
      END;
      prm := prm^.next
    END
  END OutPar;

  PROCEDURE OutStr(str: StrPtr);
    VAR obj: ObjPtr; par: ParPtr;

    PROCEDURE OutFldStrs(fld: ObjPtr);
    BEGIN
      WHILE fld # NIL DO
        IF fld^.typ^.ref = 0 THEN OutStr(fld^.typ) END;
        fld := fld^.next
      END
    END OutFldStrs;

    PROCEDURE OutFlds(fld: ObjPtr);
    BEGIN
      WHILE fld # NIL DO
        WITH fld^ DO
          WriteInt(RefFile, CMP + field); WriteInt(RefFile, typ^.ref);
          WriteInt(RefFile, offset); WriteId(name)
        END;
        fld := fld^.next
      END
    END OutFlds;

  BEGIN
    WITH str^ DO
      CASE form OF
        Enum    : WriteInt(RefFile, STR + enum); WriteInt(RefFile, size);
                  WriteInt(RefFile, NofConst)
      | Range   : IF RBaseTyp^.ref = 0 THEN OutStr(RBaseTyp) END;
                  WriteInt(RefFile, STR + range); WriteInt(RefFile, size);
                  WriteInt(RefFile, RBaseTyp^.ref);
                  WriteInt(RefFile, min); WriteInt(RefFile, max)
      | Pointer : ALLOCATE(obj, SIZE(Object));
                  WITH obj^ DO left := NIL; next := NIL;
                    class := Temp; typ := PBaseTyp; baseref := CurStr;
                    Temps^.last^.next := obj; Temps^.last := obj
                  END;
                  WriteInt(RefFile, STR + pointer); WriteInt(RefFile, size)
      | Set     : IF SBaseTyp^.ref = 0 THEN OutStr(SBaseTyp) END;
                  WriteInt(RefFile, STR + set); WriteInt(RefFile, size);
                  WriteInt(RefFile, SBaseTyp^.ref)
      | ProcTyp : par := firstPar;
                  WHILE par # NIL DO
                    IF par^.typ^.ref = 0 THEN OutStr(par^.typ) END;
                    par := par^.next
                  END;
                  IF (resTyp # notyp) & (resTyp^.ref = 0) THEN OutStr(resTyp) END;
                  OutPar(firstPar);
                  IF resTyp # notyp THEN
                    WriteInt(RefFile, STR + funcTyp); WriteInt(RefFile, size);
                    WriteInt(RefFile, resTyp^.ref)
                  ELSE WriteInt(RefFile, STR + procTyp); WriteInt(RefFile, size)
                  END
      | Array   : IF ElemTyp^.ref = 0 THEN OutStr(ElemTyp) END;
                  IF dyn THEN WriteInt(RefFile, STR + dynarr);
                    WriteInt(RefFile, size); WriteInt(RefFile, ElemTyp^.ref)
                  ELSE
                    IF IndexTyp^.ref = 0 THEN OutStr(IndexTyp) END;
                    WriteInt(RefFile, STR + array); WriteInt(RefFile, size);
                    WriteInt(RefFile, ElemTyp^.ref);
                    WriteInt(RefFile, IndexTyp^.ref)
                  END
      | Record  : OutFldStrs(firstFld); OutFlds(firstFld);
                  WriteInt(RefFile, STR + record); WriteInt(RefFile, size)
      | Opaque  : WriteInt(RefFile, STR + opaque); WriteInt(RefFile, size)
      ELSE
      END;
      IF CurStr > maxS THEN Mark(98); ref := 1
      ELSE ref := CurStr; INC(CurStr)
      END
    END
  END OutStr;

  PROCEDURE OutExt(str: StrPtr);
    VAR obj: ObjPtr; par: ParPtr;

    PROCEDURE OutFlds(fld: ObjPtr);
    BEGIN
      WHILE fld # NIL DO
        IF fld^.typ^.ref = 0 THEN OutExt(fld^.typ) END;
        fld := fld^.next
      END
    END OutFlds;

  BEGIN
    WITH str^ DO
      CASE form OF
        Range   : IF RBaseTyp^.ref = 0 THEN OutExt(RBaseTyp) END
      | Set     : IF SBaseTyp^.ref = 0 THEN OutExt(SBaseTyp) END
      | ProcTyp : par := firstPar;
                  WHILE par # NIL DO
                    IF par^.typ^.ref = 0 THEN OutExt(par^.typ) END;
                    par := par^.next
                  END;
                  IF (resTyp # notyp) & (resTyp^.ref = 0) THEN OutExt(resTyp) END
      | Array   : IF ElemTyp^.ref = 0 THEN OutExt(ElemTyp) END;
                  IF (NOT dyn) & (IndexTyp # NIL) & (IndexTyp^.ref = 0) THEN OutExt(IndexTyp) END
      | Record  : OutFlds(firstFld)
      ELSE
      END;
      IF (strobj # NIL) & (strobj^.mod^.modno # 0) THEN
        IF ref = 0 THEN OutStr(str) END;
        IF form = Enum THEN obj := ConstLink;
          WHILE obj # NIL DO
            WriteInt(RefFile, OBJ + const);
            WriteInt(RefFile, ref);
            WriteInt(RefFile, strobj^.mod^.modno);
            WriteChar(RefFile, 2C); WriteChar(RefFile, obj^.conval.Ch);
            WriteId(obj^.name);
            obj := obj^.conval.prev
          END
        END;
        WriteInt(RefFile, OBJ + type);
        WriteInt(RefFile, ref);
        WriteInt(RefFile, strobj^.mod^.modno);
        WriteId(strobj^.name)
      END
    END
  END OutExt;

  PROCEDURE OutObj(obj: ObjPtr);
    VAR par: ParPtr;
        bt: StrPtr;
  BEGIN
    WITH obj^ DO
      CASE class OF
        Module : WriteInt(RefFile, OBJ + module); WriteInt(RefFile, modno)
      | Proc   : par := firstParam;
                 WHILE par # NIL DO
                   IF par^.typ^.ref = 0 THEN OutExt(par^.typ) END;
                   par := par^.next
                 END;
                 IF (typ # notyp) & (typ^.ref = 0) THEN OutExt(typ) END;
                 par := firstParam;
                 WHILE par # NIL DO
                   IF par^.typ^.ref = 0 THEN OutStr(par^.typ) END;
                   par := par^.next
                 END;
                 IF (typ # notyp) & (typ^.ref = 0) THEN OutStr(typ) END;
                 OutPar(firstParam);
                 IF typ # notyp THEN
                   WriteInt(RefFile, OBJ + func); WriteInt(RefFile, typ^.ref)
                 ELSE WriteInt(RefFile, OBJ + proc)
                 END;
                 WriteInt(RefFile, pd^.num); WriteInt(RefFile, pd^.lev);
                 WriteInt(RefFile, pd^.adr); WriteInt(RefFile, pd^.size)
      | Const  : IF typ^.ref = 0 THEN OutExt(typ) END;
                 IF typ^.ref = 0 THEN OutStr(typ) END;
                 IF typ^.form = String THEN
                   WriteInt(RefFile, OBJ + string);
                   WriteInt(RefFile, typ^.ref); WriteId(conval.D2)
                 ELSE
                   WriteInt(RefFile, OBJ + const);
                   WriteInt(RefFile, typ^.ref);
                   WriteInt(RefFile, 0); (* main *)
                   bt := typ;
                   WHILE bt^.form = Range DO bt := bt^.RBaseTyp END;
                   CASE bt^.form OF
                     Bool:
                       WriteChar(RefFile, 2C);
                       IF conval.B THEN WriteChar(RefFile, 1C)
                       ELSE WriteChar(RefFile, 0C) END;
                   | Byte, Char, Enum:
                       WriteChar(RefFile, 2C);
                       WriteChar(RefFile, conval.Ch);
                   | Int, Word:
                       WriteChar(RefFile, 3C);
                       WriteInt(RefFile, conval.I);
                   | Set:
                       WriteChar(RefFile, 3C);
                       WriteInt(RefFile, VAL(INTEGER, conval.S));
                   | Double, LWord, Addr:
                       WriteChar(RefFile, 5C);
                       WriteLong(RefFile, conval.D);
                   | Real:
                       WriteChar(RefFile, 5C);
                       WriteLong(RefFile, M2RT.RealToBits(conval.R));
                   | LongReal:
                       WriteChar(RefFile, 11C);
                       WriteLong(RefFile, M2RT.LongRealHi(conval.X));
                       WriteLong(RefFile, M2RT.LongRealLo(conval.X));
                   ELSE
                       WriteChar(RefFile, 3C);
                       WriteInt(RefFile, 0);
                   END;
                 END
      | Typ    : IF typ^.ref = 0 THEN OutExt(typ) END;
                 IF typ^.ref = 0 THEN OutStr(typ) END;
                 WriteInt(RefFile, OBJ + type);
                 WriteInt(RefFile, typ^.ref); WriteInt(RefFile, 0)
      | Var    : IF typ^.ref = 0 THEN OutExt(typ) END;
                 IF typ^.ref = 0 THEN OutStr(typ) END;
                 IF varpar THEN WriteInt(RefFile, OBJ + varref)
                 ELSE WriteInt(RefFile, OBJ + var)
                 END;
                 WriteInt(RefFile, typ^.ref);
                 WriteInt(RefFile, vlev); WriteInt(RefFile, vadr)
      | Code, Temp: RETURN
      END;
      WriteId(name)
    END
  END OutObj;

  PROCEDURE OutLink;
    VAR obj: ObjPtr;
  BEGIN obj := Temps^.next;
    WHILE obj # NIL DO
      WITH obj^ DO
        IF typ^.ref = 0 THEN OutExt(typ) END;
        IF typ^.ref = 0 THEN OutStr(typ) END;
        WriteInt(RefFile, CTL + linkage);
        WriteInt(RefFile, typ^.ref);
        WriteInt(RefFile, baseref)
      END;
      obj := obj^.next
    END;
    Temps^.next := NIL; Temps^.last := Temps
  END OutLink;

  PROCEDURE OutUnit(unit: ObjPtr);
    VAR lev0, obj: ObjPtr;
  BEGIN ALLOCATE(lev0, 0);
    IF unit^.class = Proc THEN obj := unit^.firstLocal;
      WHILE obj # NIL DO OutObj(obj); obj := obj^.next END;
      OutLink;
      WriteInt(RefFile, CTL + ProcTag);
      WriteInt(RefFile, unit^.pd^.num);
    ELSIF unit^.class = Module THEN obj := unit^.firstObj;
      WHILE obj # NIL DO OutObj(obj); obj := obj^.next END;
      OutLink;
      WriteInt(RefFile, CTL + ModTag);
      WriteInt(RefFile, unit^.modno)
    END;
    ResetHeap(lev0)
  END OutUnit;

  PROCEDURE CloseRef(adr, pno: INTEGER);
  BEGIN
    WriteInt(RefFile, CTL + RefTag);
    WriteInt(RefFile, adr); WriteInt(RefFile, pno);
  END CloseRef;

BEGIN
  undftyp^.ref  := 1;  booltyp^.ref := 2;  chartyp^.ref := 3;  inttyp^.ref := 4;
  cardtyp^.ref  := 5;  dbltyp^.ref  := 6;  realtyp^.ref := 7;  lrltyp^.ref := 8;
  bitstyp^.ref  := 9;  proctyp^.ref := 10; stringtyp^.ref := 11;
  addrtyp^.ref  := 12; bytetyp^.ref := 13; wordtyp^.ref := 14;
  lwordtyp^.ref := 15;
END M2RA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
