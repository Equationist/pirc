MODULE ORB;   (* NW 25.6.2014 / 17.9.2018  in Oberon-07       *)
              (* Refactored for PIR v1.0.0 CLI compiler, 2026  *)
  IMPORT Files, ORS;
  (* Definition of data types Object and Type, which together form the data structure
     called "symbol table". Contains procedures for creation of Objects, and for search:
     NewObj, thisObj, thisimport, thisfield (and OpenScope, CloseScope).
     Handling of import and export, i.e. reading and writing of "symbol files" is done by
     procedures Import and Export. This module contains the list of standard identifiers,
     with which the symbol table (universe), and that of the pseudo-module SYSTEM are
     initialized. *)

  CONST versionkey* = 3; maxTypTab = 256; maxMods = 64;
    (* class values *)
    Head* = 0;
    Const* = 1; Var* = 2; Par* = 3; Fld* = 4; Typ* = 5;
    SProc* = 6; SFunc* = 7; Mod* = 8;

    (* form values *)
    Byte* = 1; Bool* = 2; Char* = 3; Int* = 4; Real* = 5; Set* = 6;
    Pointer* = 7; NilTyp* = 8; NoTyp* = 9; Proc* = 10;
    String* = 11; Array* = 12; Record* = 13; Addr* = 14;

  TYPE
    Object* = POINTER TO ObjDesc;
    Module* = POINTER TO ModDesc;
    Type* = POINTER TO TypeDesc;

    ObjDesc* = RECORD
      class*, exno*: BYTE;
      expo*, rdo*: BOOLEAN;   (* exported / read-only *)
      lev*: INTEGER;
      next*, dsc*: Object;
      type*: Type;
      name*: ORS.Ident;
      val*: LONGINT
    END ;

    ModDesc* = RECORD (ObjDesc)
      orgname*: ORS.Ident
    END ;

    TypeDesc* = RECORD
      form*, ref*, mno*: INTEGER;  (* ref is only used for import/export *)
      nofpar*: INTEGER;  (* for procedures: param count; for records: extension level *)
      len*: LONGINT;     (* for arrays: len < 0 => open array; for records: TD id *)
      align*: LONGINT;   (* natural alignment in bytes *)
      dsc*, typobj*: Object;
      base*: Type;       (* for arrays, records, pointers, proc return type *)
      size*: LONGINT     (* in bytes *)
    END ;

  VAR
    topScope*, universe*, system*: Object;
    byteType*, boolType*, charType*: Type;
    intType*, realType*, setType*, nilType*, noType*, strType*, addrType*: Type;
    PtrSize*: LONGINT;
    nofmod, Ref: INTEGER;
    typtab: ARRAY maxTypTab OF Type;
    modList: ARRAY maxMods OF Module;

  PROCEDURE SetPtrSize*(sz: LONGINT);
  BEGIN
    IF (sz # 2) & (sz # 4) & (sz # 8) THEN sz := 8 END ;
    PtrSize := sz;
    nilType.size := sz; nilType.align := sz;
    addrType.size := sz; addrType.align := sz
  END SetPtrSize;

  PROCEDURE TypeAlign*(t: Type): LONGINT;
    VAR a: LONGINT;
  BEGIN
    IF t = NIL THEN a := 1
    ELSIF t.form IN {Byte, Bool, Char, String} THEN a := 1
    ELSIF t.form = Int THEN
      IF t.size = 1 THEN a := 1 ELSE a := 4 END
    ELSIF t.form IN {Real, Set} THEN a := 4
    ELSIF t.form IN {Pointer, NilTyp, Proc, Addr} THEN a := PtrSize
    ELSIF t.form = Array THEN
      IF t.len < 0 THEN a := PtrSize ELSE a := TypeAlign(t.base) END
    ELSIF t.form = Record THEN
      IF t.align > 0 THEN a := t.align ELSE a := 1 END
    ELSE a := 1
    END ;
    RETURN a
  END TypeAlign;

  PROCEDURE AlignUp*(val, align: LONGINT): LONGINT;
    VAR res: LONGINT;
  BEGIN
    IF align <= 1 THEN res := val
    ELSE res := ((val + align - 1) DIV align) * align
    END ;
    RETURN res
  END AlignUp;

  PROCEDURE FindModByNo*(mno: INTEGER): Module;
    VAR res: Module;
  BEGIN
    IF (mno >= 1) & (mno < nofmod) & (mno < maxMods) THEN res := modList[mno]
    ELSE res := NIL
    END ;
    RETURN res
  END FindModByNo;

  PROCEDURE NofMods*(): INTEGER;
  BEGIN RETURN nofmod - 1
  END NofMods;

  PROCEDURE NewObj*(VAR obj: Object; id: ORS.Ident; class: INTEGER);
    VAR new, x: Object;
  BEGIN x := topScope;
    WHILE (x.next # NIL) & (x.next.name # id) DO x := x.next END ;
    IF x.next = NIL THEN
      NEW(new); new.name := id; new.class := class; new.next := NIL;
      new.rdo := FALSE; new.expo := FALSE; new.exno := 0; new.dsc := NIL;
      x.next := new; obj := new
    ELSE obj := x.next; ORS.Mark("mult def")
    END
  END NewObj;

  PROCEDURE thisObj*(): Object;
    VAR s, x: Object;
  BEGIN s := topScope;
    REPEAT x := s.next;
      WHILE (x # NIL) & (x.name # ORS.id) DO x := x.next END ;
      s := s.dsc
    UNTIL (x # NIL) OR (s = NIL);
    RETURN x
  END thisObj;

  PROCEDURE thisimport*(mod: Object): Object;
    VAR obj: Object;
  BEGIN
    IF mod.rdo THEN
      IF mod.name[0] # 0X THEN
        obj := mod.dsc;
        WHILE (obj # NIL) & (obj.name # ORS.id) DO obj := obj.next END
      ELSE obj := NIL
      END
    ELSE obj := NIL
    END ;
    RETURN obj
  END thisimport;

  PROCEDURE thisfield*(rec: Type): Object;
    VAR fld: Object;
  BEGIN fld := rec.dsc;
    WHILE (fld # NIL) & (fld.name # ORS.id) DO fld := fld.next END ;
    RETURN fld
  END thisfield;

  PROCEDURE OpenScope*;
    VAR s: Object;
  BEGIN NEW(s); s.class := Head; s.dsc := topScope; s.next := NIL; topScope := s
  END OpenScope;

  PROCEDURE CloseScope*;
  BEGIN topScope := topScope.dsc
  END CloseScope;

  (* ------------------------------- Import --------------------------------- *)

  PROCEDURE MakeFileName*(VAR FName: ORS.Ident; name, ext: ARRAY OF CHAR);
    VAR i, j: INTEGER;
  BEGIN i := 0; j := 0;
    WHILE (i < ORS.IdLen - 5) & (i < LEN(name)) & (name[i] > 0X) DO
      FName[i] := name[i]; INC(i)
    END ;
    WHILE (j < LEN(ext)) & (ext[j] # 0X) & (i < ORS.IdLen - 1) DO
      FName[i] := ext[j]; INC(i); INC(j)
    END ;
    FName[i] := 0X
  END MakeFileName;

  PROCEDURE ThisModule(name, orgname: ORS.Ident; non: BOOLEAN; key: LONGINT): Object;
    VAR mod: Module; obj, obj1: Object;
  BEGIN obj1 := topScope; obj := obj1.next;  (* search for module *)
    WHILE (obj # NIL) & (obj.name # name) DO obj1 := obj; obj := obj1.next END ;
    IF obj = NIL THEN  (* insert new module *)
      NEW(mod); mod.class := Mod; mod.rdo := FALSE;
      mod.name := name; mod.orgname := orgname; mod.val := key;
      mod.lev := nofmod;
      IF nofmod < maxMods THEN modList[nofmod] := mod END ;
      INC(nofmod); mod.type := noType; mod.dsc := NIL; mod.next := NIL;
      obj1.next := mod; obj := mod
    ELSE (* module already present *)
      IF non THEN ORS.Mark("invalid import order") END
    END ;
    RETURN obj
  END ThisModule;

  PROCEDURE Read(VAR R: Files.Rider; VAR x: INTEGER);
    VAR b: BYTE;
  BEGIN Files.ReadByte(R, b);
    IF b < 80H THEN x := b ELSE x := b - 100H END
  END Read;

  PROCEDURE InType(VAR R: Files.Rider; thismod: Object; VAR T: Type);
    VAR key: LONGINT;
      ref, class, form, np, readonly: INTEGER;
      fld, par, obj, mod: Object;
      t: Type;
      name, modname: ORS.Ident;
  BEGIN Files.ReadNum(R, ref);
    IF ref < 0 THEN
      IF (ref > -maxTypTab) & (typtab[-ref] # NIL) THEN T := typtab[-ref]  (* already read *)
      ELSE ORS.Mark("invalid symbol file"); T := intType
      END
    ELSE NEW(t); T := t;
      IF (ref > 0) & (ref < maxTypTab) THEN typtab[ref] := t END ;
      t.mno := thismod.lev; t.align := 1;
      Read(R, form); t.form := form;
      IF form = Pointer THEN
        InType(R, thismod, t.base); t.size := PtrSize; t.align := PtrSize
      ELSIF form = Array THEN
        InType(R, thismod, t.base); Files.ReadNum(R, t.len); Files.ReadNum(R, t.size);
        IF t.len < 0 THEN t.align := PtrSize ELSE t.align := TypeAlign(t.base) END
      ELSIF form = Record THEN
        InType(R, thismod, t.base);
        IF t.base.form = NoTyp THEN t.base := NIL; obj := NIL ELSE obj := t.base.dsc END ;
        Files.ReadNum(R, t.len);    (* TD id *)
        Files.ReadNum(R, t.nofpar); (* ext level *)
        Files.ReadNum(R, t.size);
        Files.ReadNum(R, t.align);
        Read(R, class);
        WHILE class # 0 DO  (* fields *)
          NEW(fld); fld.class := class; Files.ReadString(R, fld.name);
          IF fld.name[0] # 0X THEN fld.expo := TRUE; InType(R, thismod, fld.type)
          ELSE fld.expo := FALSE; fld.type := nilType
          END ;
          Files.ReadNum(R, fld.val); fld.next := obj; obj := fld; Read(R, class)
        END ;
        t.dsc := obj
      ELSIF form = Proc THEN
        InType(R, thismod, t.base);
        obj := NIL; np := 0; Read(R, class);
        WHILE class # 0 DO  (* parameters *)
          NEW(par); par.class := class; Read(R, readonly); par.rdo := readonly = 1;
          InType(R, thismod, par.type); par.next := obj; obj := par; INC(np); Read(R, class)
        END ;
        t.dsc := obj; t.nofpar := np; t.size := PtrSize; t.align := PtrSize
      END ;
      Files.ReadString(R, modname);
      IF modname[0] # 0X THEN  (* re-import *)
        Files.ReadInt(R, key); Files.ReadString(R, name);
        mod := ThisModule(modname, modname, FALSE, key);
        obj := mod.dsc;  (* search type *)
        WHILE (obj # NIL) & (obj.name # name) DO obj := obj.next END ;
        IF obj # NIL THEN T := obj.type
        ELSE
          NEW(obj); obj.name := name; obj.class := Typ;
          obj.next := mod.dsc; mod.dsc := obj; obj.type := t;
          t.mno := mod.lev; t.typobj := obj; T := t
        END ;
        IF (ref > 0) & (ref < maxTypTab) THEN typtab[ref] := T END
      END
    END
  END InType;

  PROCEDURE Import*(VAR modid, modid1: ORS.Ident);
    VAR key: LONGINT; class, k: INTEGER;
      obj: Object; t: Type;
      thismod: Object;
      modname, fname: ORS.Ident;
      F: Files.File; R: Files.Rider;
  BEGIN key := 0;
    IF modid1 = "SYSTEM" THEN
      thismod := ThisModule(modid, modid1, TRUE, key); DEC(nofmod);
      IF (nofmod >= 1) & (nofmod < maxMods) THEN modList[nofmod] := NIL END ;
      thismod.lev := 0; thismod.dsc := system; thismod.rdo := TRUE
    ELSE MakeFileName(fname, modid1, ".smb"); F := Files.Old(fname);
      IF F # NIL THEN
        Files.Set(R, F, 0); Files.ReadInt(R, key); Files.ReadInt(R, key);
        Files.ReadString(R, modname);
        thismod := ThisModule(modid, modid1, TRUE, key); thismod.rdo := TRUE;
        Read(R, class); (* version key *)
        IF class # versionkey THEN ORS.Mark("wrong version") END ;
        Read(R, class);
        WHILE class # 0 DO
          NEW(obj); obj.class := class; Files.ReadString(R, obj.name);
          InType(R, thismod, obj.type); obj.lev := -thismod.lev;
          IF class = Typ THEN
            t := obj.type; t.typobj := obj; Files.ReadNum(R, k);  (* fixup pointer bases *)
            WHILE k # 0 DO
              IF (k > 0) & (k < maxTypTab) & (typtab[k] # NIL) THEN typtab[k].base := t
              ELSE ORS.Mark("invalid symbol file")
              END ;
              Files.ReadNum(R, k)
            END
          ELSE
            IF class = Const THEN
              IF obj.type.form = Real THEN Files.ReadInt(R, obj.val)
              ELSE Files.ReadNum(R, obj.val)
              END
            ELSIF class = Var THEN Files.ReadNum(R, obj.val); obj.rdo := TRUE
            END
          END ;
          obj.next := thismod.dsc; thismod.dsc := obj; Read(R, class)
        END ;
        Files.Close(F)
      ELSE ORS.Mark("import not available")
      END
    END
  END Import;

  (* -------------------------------- Export --------------------------------- *)

  PROCEDURE Write(VAR R: Files.Rider; x: INTEGER);
  BEGIN Files.WriteByte(R, x)
  END Write;

  PROCEDURE OutType(VAR R: Files.Rider; t: Type);
    VAR obj, mod, fld, stopFld: Object;

    PROCEDURE OutPar(VAR R: Files.Rider; par: Object; n: INTEGER);
      VAR cl: INTEGER;
    BEGIN
      IF n > 0 THEN
        OutPar(R, par.next, n - 1); cl := par.class;
        Write(R, cl);
        IF par.rdo THEN Write(R, 1) ELSE Write(R, 0) END ;
        OutType(R, par.type)
      END
    END OutPar;

    PROCEDURE OutFields(VAR R: Files.Rider; fld, stop: Object);
    BEGIN
      IF (fld # NIL) & (fld # stop) THEN
        OutFields(R, fld.next, stop);
        IF fld.expo THEN
          Write(R, Fld); Files.WriteString(R, fld.name);
          OutType(R, fld.type); Files.WriteNum(R, fld.val)
        END
      END
    END OutFields;

  BEGIN
    IF t.ref > 0 THEN (* type was already output *) Files.WriteNum(R, -t.ref)
    ELSE obj := t.typobj;
      IF (obj # NIL) & (Ref < maxTypTab) THEN Files.WriteNum(R, Ref); t.ref := Ref; INC(Ref)
      ELSE (* anonymous or table full *)
        IF obj # NIL THEN ORS.Mark("too many exported types") END ;
        Files.WriteNum(R, 0)
      END ;
      Write(R, t.form);
      IF t.form = Pointer THEN OutType(R, t.base)
      ELSIF t.form = Array THEN
        OutType(R, t.base); Files.WriteNum(R, t.len); Files.WriteNum(R, t.size)
      ELSIF t.form = Record THEN
        IF t.base # NIL THEN OutType(R, t.base); stopFld := t.base.dsc
        ELSE OutType(R, noType); stopFld := NIL
        END ;
        Files.WriteNum(R, t.len);    (* TD id *)
        Files.WriteNum(R, t.nofpar); (* ext level *)
        Files.WriteNum(R, t.size);
        Files.WriteNum(R, t.align);
        OutFields(R, t.dsc, stopFld);
        Write(R, 0)
      ELSIF t.form = Proc THEN
        OutType(R, t.base); OutPar(R, t.dsc, t.nofpar); Write(R, 0)
      END ;
      IF (t.mno > 0) & (obj # NIL) THEN  (* re-export, output origin module & name *)
        mod := FindModByNo(t.mno);
        IF mod # NIL THEN
          Files.WriteString(R, mod(Module).orgname);
          Files.WriteInt(R, mod.val);
          Files.WriteString(R, obj.name)
        ELSE ORS.Mark("re-export not found"); Write(R, 0)
        END
      ELSE Write(R, 0)
      END
    END
  END OutType;

  PROCEDURE Export*(VAR modid: ORS.Ident; VAR newSF: BOOLEAN; VAR key: LONGINT);
    VAR x, sum: LONGINT;
      obj, obj0: Object;
      filename: ORS.Ident;
      F: Files.File; R: Files.Rider;
  BEGIN Ref := Addr + 1; MakeFileName(filename, modid, ".smb");
    F := Files.New(filename);
    IF F = NIL THEN ORS.Mark("cannot create symbol file")
    ELSE
      Files.Set(R, F, 0);
      Files.WriteInt(R, 0); (* placeholder *)
      Files.WriteInt(R, 0); (* placeholder for key *)
      Files.WriteString(R, modid); Write(R, versionkey);
      obj := topScope.next;
      WHILE obj # NIL DO
        IF obj.expo THEN
          Write(R, obj.class); Files.WriteString(R, obj.name);
          OutType(R, obj.type);
          IF obj.class = Typ THEN
            IF obj.type.form = Record THEN
              obj0 := topScope.next;  (* fixups for previously declared pointer types *)
              WHILE obj0 # obj DO
                IF (obj0.type # NIL) & (obj0.type.form = Pointer) &
                   (obj0.type.base = obj.type) & (obj0.type.ref > 0) THEN
                  Files.WriteNum(R, obj0.type.ref)
                END ;
                obj0 := obj0.next
              END
            END ;
            Files.WriteNum(R, 0)
          ELSIF obj.class = Const THEN
            IF obj.type.form = Proc THEN Files.WriteNum(R, obj.exno)
            ELSIF obj.type.form = Real THEN Files.WriteInt(R, obj.val)
            ELSE Files.WriteNum(R, obj.val)
            END
          ELSIF obj.class = Var THEN Files.WriteNum(R, obj.val)
          END
        END ;
        obj := obj.next
      END ;
      REPEAT Write(R, 0) UNTIL Files.Length(F) MOD 4 = 0;
      FOR Ref := Addr + 1 TO maxTypTab - 1 DO typtab[Ref] := NIL END ;
      Files.Set(R, F, 0); sum := 0; Files.ReadInt(R, x);
      WHILE ~R.eof DO sum := sum + x; Files.ReadInt(R, x) END ;
      key := sum; newSF := TRUE;
      Files.Set(R, F, 4); Files.WriteInt(R, sum);
      Files.Register(F)
    END
  END Export;

  PROCEDURE Init*;
    VAR i: INTEGER;
  BEGIN topScope := universe; nofmod := 1;
    FOR i := 0 TO maxMods - 1 DO modList[i] := NIL END ;
    FOR i := Addr + 1 TO maxTypTab - 1 DO typtab[i] := NIL END
  END Init;

  PROCEDURE type(ref, form: INTEGER; size, align: LONGINT): Type;
    VAR tp: Type;
  BEGIN NEW(tp); tp.form := form; tp.size := size; tp.align := align;
    tp.ref := ref; tp.base := NIL; tp.dsc := NIL; tp.typobj := NIL;
    tp.mno := 0; tp.nofpar := 0; tp.len := 0;
    typtab[ref] := tp; RETURN tp
  END type;

  PROCEDURE enter(name: ARRAY OF CHAR; cl: INTEGER; tp: Type; n: LONGINT);
    VAR obj: Object;
  BEGIN NEW(obj); obj.name := name; obj.class := cl; obj.type := tp;
    obj.val := n; obj.dsc := NIL; obj.rdo := FALSE; obj.expo := FALSE; obj.lev := 0;
    IF cl = Typ THEN tp.typobj := obj END ;
    obj.next := system; system := obj
  END enter;

BEGIN
  PtrSize := 8;
  byteType := type(Byte, Int, 1, 1);
  boolType := type(Bool, Bool, 1, 1);
  charType := type(Char, Char, 1, 1);
  intType  := type(Int, Int, 4, 4);
  realType := type(Real, Real, 4, 4);
  setType  := type(Set, Set, 4, 4);
  nilType  := type(NilTyp, NilTyp, PtrSize, PtrSize);
  noType   := type(NoTyp, NoTyp, 4, 4);
  strType  := type(String, String, 8, 1);
  addrType := type(Addr, Addr, PtrSize, PtrSize);

  (* Initialize universe with Oberon-07 data types and standard procedures/functions;
     LONGINT is synonym to INTEGER, LONGREAL to REAL. *)
  system := NIL;  (* n = procno*10 + nofpar *)
  enter("ROR", SFunc, intType, 92);
  enter("ASR", SFunc, intType, 82);
  enter("LSL", SFunc, intType, 72);
  enter("LEN", SFunc, intType, 61);
  enter("CHR", SFunc, charType, 51);
  enter("ORD", SFunc, intType, 41);
  enter("FLT", SFunc, realType, 31);
  enter("FLOOR", SFunc, intType, 21);
  enter("ODD", SFunc, boolType, 11);
  enter("ABS", SFunc, intType, 1);
  enter("UNPK", SProc, noType, 72);
  enter("PACK", SProc, noType, 62);
  enter("NEW", SProc, noType, 51);
  enter("ASSERT", SProc, noType, 41);
  enter("EXCL", SProc, noType, 32);
  enter("INCL", SProc, noType, 22);
  enter("DEC", SProc, noType, 11);
  enter("INC", SProc, noType, 1);
  enter("SET", Typ, setType, 0);
  enter("BOOLEAN", Typ, boolType, 0);
  enter("BYTE", Typ, byteType, 0);
  enter("CHAR", Typ, charType, 0);
  enter("LONGREAL", Typ, realType, 0);
  enter("REAL", Typ, realType, 0);
  enter("LONGINT", Typ, intType, 0);
  enter("INTEGER", Typ, intType, 0);
  topScope := NIL; OpenScope; topScope.next := system; universe := topScope;

  system := NIL;  (* initialize pseudo-module SYSTEM *)
  enter("ADDRESS", Typ, addrType, 0);
  enter("SIZE", SFunc, intType, 181);
  enter("ADR", SFunc, addrType, 171);
  enter("VAL", SFunc, intType, 162);
  enter("BIT", SFunc, boolType, 142);
  enter("COPY", SProc, noType, 123);
  enter("PUT", SProc, noType, 112);
  enter("GET", SProc, noType, 102)
END ORB.
