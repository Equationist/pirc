program BlaiseStage0;

{ Stage-0 Blaise (Object Pascal) -> PIR v1.0.0 HIR mini-compiler.
  Written in the boot/blaise.pml bootstrap subset.
  CLI: blaise_s0 <input.pas> [-o <out.pir>] [--target=<triple>] }

{ ========================================================================= }
{ External C Runtime Declarations                                           }
{ ========================================================================= }

function c_fopen(path, mode: PChar): Pointer; external 'c' name 'fopen';
function c_fseek(fp: Pointer; off: Int64; whence: Int32): Int32; external 'c' name 'fseek';
function c_ftell(fp: Pointer): Int64; external 'c' name 'ftell';
function c_fread(buf: Pointer; sz, cnt: Int64; fp: Pointer): Int64; external 'c' name 'fread';
function c_fwrite(buf: Pointer; sz, cnt: Int64; fp: Pointer): Int64; external 'c' name 'fwrite';
function c_fclose(fp: Pointer): Int32; external 'c' name 'fclose';
function c_fflush(fp: Pointer): Int32; external 'c' name 'fflush';
function c_fdopen(fd: Int32; mode: PChar): Pointer; external 'c' name 'fdopen';
function c_fprintf(fp: Pointer; fmt: PChar): Int32; external 'c' name 'fprintf'; varargs;
function c_snprintf(buf: PChar; cap: Int64; fmt: PChar): Int32; external 'c' name 'snprintf'; varargs;
function c_realloc(p: Pointer; sz: Int64): Pointer; external 'c' name 'realloc';
function c_memcpy(dst, src: Pointer; n: Int64): Pointer; external 'c' name 'memcpy';
function c_strcmp(a, b: PChar): Int32; external 'c' name 'strcmp';
function c_strlen(s: PChar): Int64; external 'c' name 'strlen';
procedure c_exit(code: Int32); external 'c' name 'exit';

{ ========================================================================= }
{ Pool Capacities & Constants                                               }
{ ========================================================================= }

const
  SEEK_SET = 0;
  SEEK_END = 2;

  MAX_STR_POOL  = 67108864;
  MAX_TYPES     = 65536;
  MAX_FIELDS    = 131072;
  MAX_EXPRS     = 4194304;
  MAX_STMTS     = 2097152;
  MAX_CASE_ARMS = 65536;
  MAX_CASE_PATS = 131072;
  MAX_PARAMS    = 131072;
  MAX_LOCALS    = 262144;
  MAX_FUNCS     = 65536;
  MAX_GLOBALS   = 32768;
  MAX_CONSTS    = 131072;
  MAX_SYMS      = 131072;
  MAX_STRLITS   = 131072;
  MAX_EXTERNS   = 4096;
  MAX_LOOPS     = 64;
  MAX_UNITS     = 512;
  MAX_UPATHS    = 64;
  MAX_IPATHS    = 64;
  MAX_DEFINES   = 256;
  MAX_PROPS     = 16384;
  MAX_VMETHODS  = 65536;
  MAX_IMPLS     = 4096;
  MAX_SIGS      = 2048;
  MAX_GENERICS  = 256;
  MAX_SPEC_INST = 512;
  HASH_BUCKETS  = 65536;

  { Token kinds }
  TK_EOF        = 0;
  TK_IDENT      = 1;
  TK_INT        = 2;
  TK_FLOAT      = 3;
  TK_STR        = 4;
  { Punctuators & operators }
  TK_LPAREN     = 10;
  TK_RPAREN     = 11;
  TK_LBRACK     = 12;
  TK_RBRACK     = 13;
  TK_DOT        = 14;
  TK_DOTDOT     = 15;
  TK_COMMA      = 16;
  TK_COLON      = 17;
  TK_SEMI       = 18;
  TK_ASSIGN     = 19;
  TK_CARET      = 20;
  TK_AT         = 21;
  TK_PLUS       = 22;
  TK_MINUS      = 23;
  TK_STAR       = 24;
  TK_SLASH      = 25;
  TK_EQ         = 26;
  TK_NE         = 27;
  TK_LT         = 28;
  TK_LE         = 29;
  TK_GT         = 30;
  TK_GE         = 31;
  TK_ARROW      = 32;
  TK_SYMDIF     = 33;
  TK_STARSTAR   = 34;
  { Keywords (strictly reserved words; directives are contextual) }
  TK_PROGRAM    = 40;
  TK_USES       = 41;
  TK_TYPE       = 42;
  TK_RECORD     = 43;
  TK_PACKED     = 44;
  TK_VAR        = 45;
  TK_CONST      = 46;
  TK_OUT        = 47;
  TK_PROCEDURE  = 48;
  TK_FUNCTION   = 49;
  TK_BEGIN      = 50;
  TK_END        = 51;
  TK_IF         = 52;
  TK_THEN       = 53;
  TK_ELSE       = 54;
  TK_WHILE      = 55;
  TK_DO         = 56;
  TK_REPEAT     = 57;
  TK_UNTIL      = 58;
  TK_FOR        = 59;
  TK_TO         = 60;
  TK_DOWNTO     = 61;
  TK_CASE       = 62;
  TK_OF         = 63;
  TK_AND        = 64;
  TK_OR         = 65;
  TK_XOR        = 66;
  TK_NOT        = 67;
  TK_DIV        = 68;
  TK_MOD        = 69;
  TK_SHL        = 70;
  TK_SHR        = 71;
  TK_TRUE       = 72;
  TK_FALSE      = 73;
  TK_NIL        = 74;
  TK_ARRAY      = 78;
  TK_BREAK      = 79;
  TK_CONTINUE   = 80;
  TK_EXIT       = 81;
  TK_UNIT       = 83;
  TK_INTERFACE  = 84;
  TK_IMPL       = 85;
  TK_INIT       = 86;
  TK_FINI       = 87;
  TK_CLASS      = 88;
  TK_CONSTRUCTOR = 89;
  TK_DESTRUCTOR = 90;
  TK_PROPERTY   = 91;
  TK_INHERITED  = 92;
  TK_TRY        = 93;
  TK_EXCEPT     = 94;
  TK_FINALLY    = 95;
  TK_RAISE      = 96;
  TK_SET        = 97;
  TK_IN         = 98;
  TK_IS         = 99;
  TK_AS         = 100;
  TK_WITH       = 101;
  TK_THREADVAR  = 102;
  TK_OBJECT     = 103;
  TK_LABEL      = 104;
  TK_GOTO       = 105;
  TK_FILE       = 106;
  TK_BITPACKED  = 107;
  TK_OTHERWISE  = 108;

  { Type kinds }
  TY_VOID       = 0;
  TY_BOOL       = 1;
  TY_I8         = 2;
  TY_U8         = 3;
  TY_I16        = 4;
  TY_U16        = 5;
  TY_I32        = 6;
  TY_U32        = 7;
  TY_I64        = 8;
  TY_U64        = 9;
  TY_F32        = 10;
  TY_F64        = 11;
  TY_PTR        = 12;
  TY_STR        = 13;
  TY_ENUM       = 14;
  TY_RECORD     = 15;
  TY_ARRAY      = 16;
  TY_SLICE      = 17; { open array / slice (16B) in standalone, or dynarray (8B ptr) in BlaiseRt }
  TY_ALIAS_REF  = 18; { unresolved named type reference }
  TY_CLASS      = 19; { reference type (8B ptr to instance; inst layout has vtable at +0) }
  TY_INTF       = 20; { fat pointer (16B: [0] obj ptr, [8] itab ptr) }
  TY_SET        = 21; { bitset: <=64 bits -> u64 (8B), >64 bits -> jumbo [N x i8] }
  TY_DYNARR     = 22; { dynamic array (8B ptr with 32B header before data) }
  TY_FUNCPTR    = 23; { plain function pointer (8B ptr) }
  TY_METHPTR    = 24; { method pointer of object (16B: [0] fn, [8] self) }
  TY_CLOSURE    = 25; { reference to function/proc (16B: [0] fn, [8] env) }
  TY_SHORTSTR   = 26; { ShortString / string[N]: inline [N+1 x i8], byte 0 = len }
  TY_SUBRANGE   = 27; { ordinal subrange lo..hi (backed by int scalar, bounds in ArrLo/ArrLen) }
  TY_OBJECT     = 28; { Turbo Pascal value-type object with optional parent & methods }
  TY_CLASSREF   = 29; { class of T (8B pointer to VMT) }
  TY_FILE       = 30; { 64-byte opaque File / Text handle record }
  TY_USTR       = 31; { UnicodeString / WideString (8B ptr to u16 chars with 24B header) }

  { Builtin type IDs }
  TID_VOID      = 0;
  TID_BOOL      = 1;
  TID_I8        = 2;
  TID_U8        = 3;
  TID_I16       = 4;
  TID_U16       = 5;
  TID_I32       = 6;
  TID_U32       = 7;
  TID_I64       = 8;
  TID_U64       = 9;
  TID_F32       = 10;
  TID_F64       = 11;
  TID_PTR_VOID  = 12;
  TID_PCHAR     = 13;
  TID_STR       = 14;
  TID_TOBJECT   = 15;
  TID_SHORTSTR  = 18; { ShortString (256B: len + 255 chars) }
  TID_USTR      = 19; { UnicodeString / WideString }
  TID_FILE      = 20; { untyped File (64B) }
  TID_TEXT      = 21; { Text / TextFile (64B) }
  TID_SET64     = 22; { small set (<=64 bits, i64) }
  TID_SET256    = 23; { jumbo set (256 bits, 32B) }
  TID_FUNCPTR   = 24; { generic function pointer (8B) }
  TID_METHPTR   = 25; { generic method pointer (16B) }
  TID_CHAR      = 26; { Pascal Char / AnsiChar (1B unsigned, distinct from Byte for '+' concat) }

  { Expr kinds }
  EK_INT        = 1;
  EK_FLOAT      = 2;
  EK_STR        = 3;
  EK_BOOL       = 4;
  EK_NIL        = 5;
  EK_IDENT      = 6;
  EK_UNOP       = 7;
  EK_BINOP      = 8;
  EK_CALL       = 9;
  EK_FIELD      = 10;
  EK_INDEX      = 11;
  EK_DEREF      = 12;
  EK_ADDROF     = 13;
  EK_BRACKET_LIT = 14; { [e1, e2..e3, ...] — set literal or open/dyn array literal }
  EK_RANGE      = 15; { lo..hi inside bracket literal }
  EK_IS         = 16; { expr is TypeName }
  EK_AS         = 17; { expr as TypeName }
  EK_INHERITED  = 18; { inherited [Meth(args)] }
  EK_ANON_FN    = 19; { anonymous function/closure -> FuncIdx in IVal }
  EK_PAREN_LIT  = 20; { (e1, e2, ...) typed const array initializer }
  EK_REC_LIT    = 21; { (f1: v1; f2: v2) typed const record initializer }

  { Unary ops }
  UOP_NEG       = 1;
  UOP_POS       = 2;
  UOP_NOT       = 3;

  { Binary ops }
  BOP_ADD       = 1;
  BOP_SUB       = 2;
  BOP_MUL       = 3;
  BOP_FDIV      = 4;
  BOP_DIV       = 5;
  BOP_MOD       = 6;
  BOP_AND       = 7;
  BOP_OR        = 8;
  BOP_XOR       = 9;
  BOP_SHL       = 10;
  BOP_SHR       = 11;
  BOP_EQ        = 12;
  BOP_NE        = 13;
  BOP_LT        = 14;
  BOP_LE        = 15;
  BOP_GT        = 16;
  BOP_GE        = 17;
  BOP_IN        = 18;
  BOP_SYMDIF    = 19;
  BOP_STARSTAR  = 20;

  { Stmt kinds }
  SK_NOP        = 0;
  SK_BLOCK      = 1;
  SK_ASSIGN     = 2;
  SK_EXPR       = 3;
  SK_IF         = 4;
  SK_WHILE      = 5;
  SK_REPEAT     = 6;
  SK_FOR        = 7;
  SK_CASE       = 8;
  SK_BREAK      = 9;
  SK_CONTINUE   = 10;
  SK_EXIT       = 11;
  SK_TRY_FIN    = 12; { S1 = try block, S2 = finally block }
  SK_TRY_EXC    = 13; { S1 = try block, S2 = except handler list (SK_EXC_ARM) or bare block, E1 = else block }
  SK_EXC_ARM    = 14; { NameOff = var name (-1 if none), Flag = exc type id (-1 if catch-all), S1 = body, Next = next arm }
  SK_RAISE      = 15; { E1 = exc expr (-1 for bare re-raise) }
  SK_FORIN      = 16; { NameOff = loop var, E1 = container expr, S1 = body }
  SK_WITH       = 17; { E1 = target expr, S1 = body }
  SK_VAR_DECL   = 18; { NameOff = var name, Flag = type id (-1 if infer), E1 = init expr (-1 if none) }
  SK_LABEL      = 19; { NameOff = label name }
  SK_GOTO       = 20; { NameOff = label name }

  { Symbol kinds }
  SYMK_LOCAL    = 1;
  SYMK_PARAM    = 2;
  SYMK_GLOBAL   = 3;
  SYMK_CONST    = 4;
  SYMK_CAPTURED = 5;

{ ========================================================================= }
{ Data Structures                                                           }
{ ========================================================================= }

type
  TStrBuf = record
    Data: PChar;
    Len: Int64;
    Cap: Int64;
  end;

  TToken = record
    Kind: Int32;
    Line: Int32;
    TextOff: Int32;   { offset into StrPool (raw or unescaped string) }
    CanonOff: Int32;  { offset into StrPool (lowercased ident) }
    IVal: Int64;
    IsBigU64: Int32;  { 1 if int literal > INT64_MAX }
  end;
  PToken = ^TToken;

  TField = record
    NameOff: Int32;   { canonical lowercase }
    TyId: Int32;
    Offset: Int64;
    UnionId: Int32;   { >0 if inside a variant record union }
    ArmId: Int32;     { variant arm id within UnionId }
    Next: Int32;      { -1 if end }
  end;
  PField = ^TField;

  TProp = record
    NameOff: Int32;
    TyId: Int32;
    IdxTyId: Int32;   { -1 if scalar property }
    ReadOff: Int32;   { field or getter method canonical name, -1 if none }
    WriteOff: Int32;  { field or setter method canonical name, -1 if none }
    IsDefault: Int32;
    Next: Int32;
  end;
  PProp = ^TProp;

  TVMethod = record
    NameOff: Int32;   { canonical lowercase method name }
    FuncIdx: Int32;   { implementing TFunc index, -1 if abstract }
    SlotIdx: Int32;   { vtable slot (0=typeinfo, 1=Destroy, 2=ToString, 3=AfterConstruction, 4+=user) or itab slot (0+) }
    RetTy: Int32;     { for interface method signatures }
    FirstParam: Int32;
    ParamCount: Int32;
    IsVirtual: Int32;
    IsOverride: Int32;
    IsAbstract: Int32;
    IsCtor: Int32;
    IsDtor: Int32;
    IsStatic: Int32;
    Next: Int32;
  end;
  PVMethod = ^TVMethod;

  TIntfImpl = record
    IntfTy: Int32;    { TY_INTF type id (resolved) }
    Next: Int32;
  end;
  PIntfImpl = ^TIntfImpl;

  TType = record
    Kind: Int32;
    NameOff: Int32;   { canonical lowercase, -1 if anon }
    RawNameOff: Int32;{ original case for ClassName RTTI }
    ElemTy: Int32;    { for PTR, ARRAY, SLICE, DYNARR, SET, ALIAS_REF target, FUNCPTR/METHPTR/CLOSURE ret }
    LoExpr: Int32;    { for ARRAY }
    HiExpr: Int32;    { for ARRAY }
    ArrLo: Int64;
    ArrLen: Int64;
    FirstField: Int32;{ for RECORD, CLASS }
    LastField: Int32;
    ParentTy: Int32;  { for CLASS/INTF inheritance, -1 if none }
    InstSize: Int64;  { for CLASS instance byte size (Size is 8 for pointer) }
    FirstProp: Int32; { for CLASS/INTF properties }
    LastProp: Int32;
    FirstVM: Int32;   { for CLASS/INTF virtual/interface methods }
    LastVM: Int32;
    FirstImpl: Int32; { for CLASS implemented interfaces }
    LastImpl: Int32;
    VTableCount: Int32;
    FirstParam: Int32;{ for FUNCPTR/METHPTR/CLOSURE param types }
    LastParam: Int32;
    ParamCount: Int32;
    IsPacked: Int32;
    IsForwardDecl: Int32; { 1 for `TFoo = class;` forward decl }
    SetBytes: Int32;  { for TY_SET: 8 if <=64 bits, else byte count }
    Size: Int64;
    Align: Int64;
    LayoutDone: Int32;
    UnitIdx: Int32;
    IsPrivate: Int32;
    OwnerFunc: Int32;
    HashNext: Int32;
  end;
  PType = ^TType;

  TExpr = record
    Kind: Int32;
    Line: Int32;
    Op: Int32;        { UOP_* or BOP_* }
    TextOff: Int32;   { raw string / float text / field name }
    CanonOff: Int32;  { canonical lowercase ident / field name }
    IVal: Int64;
    IsBigU64: Int32;
    A: Int32;         { lhs / operand / callee / base }
    B: Int32;         { rhs / first arg / index }
    Next: Int32;      { next arg in call arg list, -1 if end }
  end;
  PExpr = ^TExpr;

  TCasePat = record
    LoExpr: Int32;
    HiExpr: Int32;    { -1 if single value }
    Next: Int32;
  end;
  PCasePat = ^TCasePat;

  TCaseArm = record
    FirstPat: Int32;
    BodyStmt: Int32;
    Next: Int32;
  end;
  PCaseArm = ^TCaseArm;

  TStmt = record
    Kind: Int32;
    Line: Int32;
    E1: Int32;        { cond / lhs / expr / lo }
    E2: Int32;        { rhs / hi }
    S1: Int32;        { first child / then / body / first case arm }
    S2: Int32;        { else stmt / case else stmt }
    NameOff: Int32;   { for-loop var canonical name }
    Flag: Int32;      { 1 for downto in SK_FOR }
    Next: Int32;      { next stmt in block }
  end;
  PStmt = ^TStmt;

  TParam = record
    NameOff: Int32;   { canonical lowercase }
    TyId: Int32;
    ByRef: Int32;     { 1 for var/out }
    DefExpr: Int32;   { -1 if no default value }
    Next: Int32;
  end;
  PParam = ^TParam;

  TLocal = record
    NameOff: Int32;
    TyId: Int32;
    AliasOff: Int32;  { >=0 for `absolute otherVar` }
    Next: Int32;
  end;
  PLocal = ^TLocal;

  TFunc = record
    NameOff: Int32;   { canonical lowercase (or owner__meth) }
    MethOff: Int32;   { bare method name for owner methods, -1 if free }
    OwnerOff: Int32;  { canonical lowercase owner record/class name, -1 if none }
    LinkOff: Int32;   { external C link name (raw), -1 if none }
    EmitNameOff: Int32;{ unique PIR symbol name (without @) }
    FirstParam: Int32;
    LastParam: Int32;
    ParamCount: Int32;
    RetTy: Int32;
    FirstLocal: Int32;
    LastLocal: Int32;
    BodyStmt: Int32;  { -1 if extern/forward/abstract }
    IsExtern: Int32;
    IsVarargs: Int32;
    IsForward: Int32;
    IsCtor: Int32;
    IsDtor: Int32;
    IsStatic: Int32;
    IsVirtual: Int32;
    IsOverride: Int32;
    IsAbstract: Int32;
    IsOverload: Int32;
    IsClassOp: Int32;
    HasEnv: Int32;    { 1 if nested proc or closure taking hidden env ptr }
    ParentFunc: Int32;{ enclosing TFunc index for nested proc/closure, -1 if top-level }
    VSlot: Int32;     { resolved vtable slot if virtual/override, -1 otherwise }
    OpKind: Int32;    { >0 for global FPC operator overload (1=assign, 2=add, 3=sub, ...) }
    UnitIdx: Int32;
    IsPrivate: Int32;
    OwnerFunc: Int32;
    HashNext: Int32;
  end;
  PFunc = ^TFunc;

  TGlobal = record
    NameOff: Int32;
    TyId: Int32;
    InitExpr: Int32;  { -1 if zero-init, or EK_PAREN_LIT / EK_REC_LIT }
    IsConst: Int32;
    AliasOff: Int32;  { >=0 for `absolute otherVar` }
    UnitIdx: Int32;
    IsPrivate: Int32;
    OwnerFunc: Int32;
    HashNext: Int32;
  end;
  PGlobal = ^TGlobal;

  TConst = record
    NameOff: Int32;
    TyId: Int32;      { -1 if inferred }
    ExprId: Int32;
    ValKind: Int32;   { 0=int, 1=bool, 2=str, 3=float, 4=global-backed array/record }
    IVal: Int64;
    StrOff: Int32;
    StrLen: Int32;
    GlobalIdx: Int32; { for ValKind=4 }
    Resolved: Int32;
    UnitIdx: Int32;
    IsPrivate: Int32;
    OwnerFunc: Int32;
    HashNext: Int32;
  end;
  PConst = ^TConst;

  TStrLit = record
    StrOff: Int32;
    StrLen: Int32;
    SymId: Int32;
  end;
  PStrLit = ^TStrLit;

  TLoop = record
    BreakBlk: Int32;
    ContBlk: Int32;
  end;
  PLoop = ^TLoop;

  TGenericDef = record
    NameOff: Int32;     { canonical lowercase base name, e.g. 'tlist' }
    Kind: Int32;        { 0=type (class/record/intf/fn), 1=function/proc }
    ParamCount: Int32;
    ParamOffs: array[0..3] of Int32;
    TokStart: Int32;    { start offset in GenToks pool }
    TokLen: Int32;
    MethodCount: Int32;
    MethStart: array[0..63] of Int32; { token ranges for out-of-line methods }
    MethLen: array[0..63] of Int32;
  end;
  PGenericDef = ^TGenericDef;

  TSym = record
    NameOff: Int32;
    Kind: Int32;      { SYMK_* }
    TyId: Int32;
    SlotReg: Int32;   { %v<SlotReg> for local/spilled param, or -1 - arg_idx for byref/agg param }
    ByRef: Int32;
    GlobalIdx: Int32;
  end;
  PSym = ^TSym;

  TVal = record
    Reg: Int32;       { SSA %v<Reg>, or -1 - arg_idx for %arg_<idx>, or -1000 for %__ret }
    TyId: Int32;
    IsAddr: Int32;
    AlignOvr: Int64;
  end;

  TGenSpec = record
    GenIdx: Int32;
    MangledOff: Int32;  { e.g. 'tlist__int32' }
    ArgCount: Int32;
    ArgOffs: array[0..3] of Int32;
    ArgTys: array[0..3] of Int32;
    TyId: Int32;        { resulting type id (or func idx) }
    Instantiated: Int32;
  end;
  PGenSpec = ^TGenSpec;

{ ========================================================================= }
{ Global Compiler State                                                     }
{ ========================================================================= }

var
  ErrFp: Pointer;
  OutFp: Pointer;
  TargetTriple: PChar;
  CurFileName: PChar;
  UseBlaiseRt: Int32;
  UseFpcRt: Int32;
  CurShortStrMode: Int32;
  CurUnitIdx: Int32;
  CurEmitUnitIdx: Int32;
  ForceUnitIdx: Int32;
  NextUnionId: Int32;

  StrPool: PChar;
  StrPoolLen: Int64;

  Tokens: PToken;
  TokCount: Int32;
  TokCap: Int32;
  TokPos: Int32;

  Types: PType;
  TypeCount: Int32;
  Fields: PField;
  FieldCount: Int32;
  Props: PProp;
  PropCount: Int32;
  VMethods: PVMethod;
  VMethodCount: Int32;
  IntfImpls: PIntfImpl;
  IntfImplCount: Int32;

  Exprs: PExpr;
  ExprCount: Int32;
  Stmts: PStmt;
  StmtCount: Int32;
  CaseArms: PCaseArm;
  CaseArmCount: Int32;
  CasePats: PCasePat;
  CasePatCount: Int32;

  Params: PParam;
  ParamCount2: Int32;
  Locals: PLocal;
  LocalCount: Int32;
  Funcs: PFunc;
  FuncCount: Int32;
  Globals: PGlobal;
  GlobalCount: Int32;
  Consts: PConst;
  ConstCount: Int32;
  MainBodyStmt: Int32;

  Syms: PSym;
  SymCount: Int32;
  LocalSymBase: Int32;

  StrLits: PStrLit;
  StrLitCount: Int32;
  ExternNames: array[0..4095] of Int32;
  ExternCount: Int32;
  SigNames: array[0..2047] of Int32;
  SigCount: Int32;

  { Unit loader & preprocessor state }
  UnitPaths: array[0..63] of PChar;
  UnitPathCount: Int32;
  IncludePaths: array[0..63] of PChar;
  IncludePathCount: Int32;
  Defines: array[0..255] of Int32;
  DefineCount: Int32;
  UnitNames: array[0..511] of Int32;
  UnitState: array[0..511] of Int32; { 1=loading, 2=loaded }
  UnitInitStmts: array[0..511] of Int32;
  UnitFiniStmts: array[0..511] of Int32;
  UnitCount: Int32;
  UnitUsesFrom: array[0..16383] of Int16;
  UnitUsesTo: array[0..16383] of Int16;
  UnitUsesCount: Int32;
  InUnitInterface: Int32;
  CurParseFunc: Int32;
  LexIncludeDepth: Int32;
  LexCondDepth: Int32;
  LexActive: Boolean;
  LexCondActive: array[0..63] of Boolean;
  LexCondParent: array[0..63] of Boolean;
  LexCondTaken: array[0..63] of Boolean;

  { Generics & deferred anonymous functions state }
  Generics: PGenericDef;
  GenericCount: Int32;
  GenSpecs: PGenSpec;
  GenSpecCount: Int32;
  GenToks: PToken;
  GenTokCount: Int32;
  GenTokCap: Int32;
  DefAnonFunc: array[0..127] of Int32;
  DefAnonStart: array[0..127] of Int32;
  DefAnonLen: array[0..127] of Int32;
  DefAnonCount: Int32;

  { PIR output buffers }
  SigsBuf: TStrBuf;
  DataBuf: TStrBuf;
  ExternsBuf: TStrBuf;
  FuncsBuf: TStrBuf;
  CurAllocaBuf: TStrBuf;
  CurBodyBuf: TStrBuf;

  { Current function emission state }
  NextReg: Int32;
  NextBlk: Int32;
  BlockTerm: Int32;
  CurRetTy: Int32;
  CurRetIsAgg: Int32;
  CurOwnerTy: Int32;
  CurSelfReg: Int32;
  CurFuncIdx: Int32;
  CurExcReg: Int32;
  CurEnvReg: Int32;
  CurEnvPtrReg: Int32;
  UsesCliArgs: Int32;
  EmitCtorAsClass: Int32;

  Loops: array[0..63] of TLoop;
  LoopDepth: Int32;
  TryFinStmts: array[0..31] of Int32;
  TryDepth: Int32;
  WithSlot: array[0..15] of Int32;
  WithTy: array[0..15] of Int32;
  WithCount: Int32;

  { Closure capture metadata table }
  CapFunc: array[0..1023] of Int32;
  CapName: array[0..1023] of Int32;
  CapTy: array[0..1023] of Int32;
  CapSlot: array[0..1023] of Int32;
  CapCount: Int32;

{ ========================================================================= }
{ Error Handling & String Buffer Helpers                                    }
{ ========================================================================= }

procedure Fatal(msg: PChar);
begin
  c_fprintf(ErrFp, PChar('blaise_s0: error: %s%c'), msg, 10);
  c_exit(1);
end;

procedure FatalLine(line: Int32; msg: PChar);
begin
  if CurFileName <> nil then
    c_fprintf(ErrFp, PChar('%s:%d: error: %s%c'), CurFileName, line, msg, 10)
  else
    c_fprintf(ErrFp, PChar('blaise_s0:%d: error: %s%c'), line, msg, 10);
  c_exit(1);
end;

procedure FatalLineSym(line: Int32; msg, sym: PChar);
begin
  if CurFileName <> nil then
    c_fprintf(ErrFp, PChar('%s:%d: error: %s ''%s''%c'), CurFileName, line, msg, sym, 10)
  else
    c_fprintf(ErrFp, PChar('blaise_s0:%d: error: %s ''%s''%c'), line, msg, sym, 10);
  c_exit(1);
end;

procedure SbInit(var sb: TStrBuf);
begin
  sb.Cap := 4096;
  sb.Len := 0;
  sb.Data := PChar(GetMem(sb.Cap));
  sb.Data[0] := 0;
end;

procedure SbReset(var sb: TStrBuf);
begin
  sb.Len := 0;
  sb.Data[0] := 0;
end;

procedure SbEnsure(var sb: TStrBuf; extra: Int64);
var
  ncap: Int64;
begin
  if sb.Len + extra + 1 <= sb.Cap then Exit;
  ncap := sb.Cap;
  while sb.Len + extra + 1 > ncap do
    ncap := ncap * 2;
  sb.Data := PChar(c_realloc(Pointer(sb.Data), ncap));
  sb.Cap := ncap;
end;

procedure SbChar(var sb: TStrBuf; ch: Byte);
begin
  SbEnsure(sb, 1);
  sb.Data[sb.Len] := ch;
  sb.Len := sb.Len + 1;
  sb.Data[sb.Len] := 0;
end;

procedure SbNl(var sb: TStrBuf);
begin
  SbChar(sb, 10);
end;

procedure SbStrN(var sb: TStrBuf; s: PChar; n: Int64);
begin
  if n <= 0 then Exit;
  SbEnsure(sb, n);
  c_memcpy(Pointer(sb.Data + sb.Len), Pointer(s), n);
  sb.Len := sb.Len + n;
  sb.Data[sb.Len] := 0;
end;

procedure SbStr(var sb: TStrBuf; s: PChar);
begin
  SbStrN(sb, s, c_strlen(s));
end;

procedure SbInt(var sb: TStrBuf; v: Int64);
var
  tmp: array[0..31] of Byte;
  n: Int32;
begin
  n := c_snprintf(PChar(@tmp[0]), 32, PChar('%lld'), v);
  if n > 0 then
    SbStrN(sb, PChar(@tmp[0]), Int64(n));
end;

procedure SbReg(var sb: TStrBuf; r: Int32);
begin
  if r = -1000 then
    SbStr(sb, PChar('%__ret'))
  else if r < 0 then
  begin
    SbStr(sb, PChar('%arg_'));
    SbInt(sb, Int64(-(r + 1)));
  end
  else
  begin
    SbStr(sb, PChar('%v'));
    SbInt(sb, Int64(r));
  end;
end;

{ ========================================================================= }
{ String Pool Helpers                                                       }
{ ========================================================================= }

function ToLowerByte(c: Byte): Byte;
begin
  if (c >= 65) and (c <= 90) then
    Result := c + 32
  else
    Result := c;
end;

function PoolAt(off: Int32): PChar;
begin
  if off < 0 then
    Result := PChar('')
  else
    Result := StrPool + Int64(off);
end;

function PoolAddN(s: PChar; n: Int64): Int32;
var
  off: Int32;
begin
  if StrPoolLen + n + 1 >= MAX_STR_POOL then
    Fatal(PChar('string pool overflow'));
  off := Int32(StrPoolLen);
  if n > 0 then
    c_memcpy(Pointer(StrPool + StrPoolLen), Pointer(s), n);
  StrPool[StrPoolLen + n] := 0;
  StrPoolLen := StrPoolLen + n + 1;
  Result := off;
end;

function PoolAdd(s: PChar): Int32;
begin
  Result := PoolAddN(s, c_strlen(s));
end;

function PoolAddLowerN(s: PChar; n: Int64): Int32;
var
  off: Int32;
  i: Int64;
begin
  if StrPoolLen + n + 1 >= MAX_STR_POOL then
    Fatal(PChar('string pool overflow'));
  off := Int32(StrPoolLen);
  for i := 0 to n - 1 do
    StrPool[StrPoolLen + i] := ToLowerByte(s[i]);
  StrPool[StrPoolLen + n] := 0;
  StrPoolLen := StrPoolLen + n + 1;
  Result := off;
end;

function PoolAddLower(s: PChar): Int32;
begin
  Result := PoolAddLowerN(s, c_strlen(s));
end;

function PoolJoin2(aOff: Int32; sep: PChar; bOff: Int32): Int32;
var
  a, b: PChar;
  la, ls, lb: Int64;
  off: Int32;
begin
  a := PoolAt(aOff);
  b := PoolAt(bOff);
  la := c_strlen(a);
  ls := c_strlen(sep);
  lb := c_strlen(b);
  if StrPoolLen + la + ls + lb + 1 >= MAX_STR_POOL then
    Fatal(PChar('string pool overflow'));
  off := Int32(StrPoolLen);
  if la > 0 then c_memcpy(Pointer(StrPool + StrPoolLen), Pointer(a), la);
  StrPoolLen := StrPoolLen + la;
  if ls > 0 then c_memcpy(Pointer(StrPool + StrPoolLen), Pointer(sep), ls);
  StrPoolLen := StrPoolLen + ls;
  if lb > 0 then c_memcpy(Pointer(StrPool + StrPoolLen), Pointer(b), lb);
  StrPoolLen := StrPoolLen + lb;
  StrPool[StrPoolLen] := 0;
  StrPoolLen := StrPoolLen + 1;
  Result := off;
end;

function StrEq(a, b: PChar): Boolean;
begin
  Result := c_strcmp(a, b) = 0;
end;

function OffEq(aOff, bOff: Int32): Boolean;
begin
  if (aOff < 0) or (bOff < 0) then
    Result := False
  else
    Result := c_strcmp(PoolAt(aOff), PoolAt(bOff)) = 0;
end;

function OffEqStr(off: Int32; s: PChar): Boolean;
begin
  if off < 0 then
    Result := False
  else
    Result := c_strcmp(PoolAt(off), s) = 0;
end;

{ ========================================================================= }
{ Lexer                                                                     }
{ ========================================================================= }

function IsAlpha(c: Byte): Boolean;
begin
  Result := ((c >= 65) and (c <= 90)) or ((c >= 97) and (c <= 122)) or (c = 95);
end;

function IsDigit(c: Byte): Boolean;
begin
  Result := (c >= 48) and (c <= 57);
end;

function IsHexDigit(c: Byte): Boolean;
begin
  Result := IsDigit(c) or ((c >= 65) and (c <= 70)) or ((c >= 97) and (c <= 102));
end;

function HexVal(c: Byte): UInt64;
begin
  if (c >= 48) and (c <= 57) then Result := UInt64(c - 48)
  else if (c >= 65) and (c <= 70) then Result := UInt64(c - 55)
  else Result := UInt64(c - 87);
end;

function IsDefined(canon: PChar): Boolean;
var
  i: Int32;
begin
  for i := 0 to DefineCount - 1 do
  begin
    if OffEqStr(Defines[i], canon) then Exit(True);
  end;
  Result := False;
end;

procedure AddDefine(s: PChar);
var
  off: Int32;
begin
  off := PoolAddLower(s);
  if IsDefined(PoolAt(off)) then Exit;
  if DefineCount < MAX_DEFINES then
  begin
    Defines[DefineCount] := off;
    DefineCount := DefineCount + 1;
  end;
end;

procedure RemoveDefine(canon: PChar);
var
  i, j: Int32;
begin
  for i := 0 to DefineCount - 1 do
  begin
    if OffEqStr(Defines[i], canon) then
    begin
      for j := i to DefineCount - 2 do
        Defines[j] := Defines[j + 1];
      DefineCount := DefineCount - 1;
      Exit;
    end;
  end;
end;

function LookupKeyword(canon: PChar): Int32;
begin
  if StrEq(canon, PChar('program'))        then Exit(TK_PROGRAM);
  if StrEq(canon, PChar('unit'))           then Exit(TK_UNIT);
  if StrEq(canon, PChar('uses'))           then Exit(TK_USES);
  if StrEq(canon, PChar('interface'))      then Exit(TK_INTERFACE);
  if StrEq(canon, PChar('implementation')) then Exit(TK_IMPL);
  if StrEq(canon, PChar('initialization')) then Exit(TK_INIT);
  if StrEq(canon, PChar('finalization'))   then Exit(TK_FINI);
  if StrEq(canon, PChar('type'))           then Exit(TK_TYPE);
  if StrEq(canon, PChar('record'))         then Exit(TK_RECORD);
  if StrEq(canon, PChar('packed'))         then Exit(TK_PACKED);
  if StrEq(canon, PChar('class'))          then Exit(TK_CLASS);
  if StrEq(canon, PChar('var'))            then Exit(TK_VAR);
  if StrEq(canon, PChar('threadvar'))      then Exit(TK_THREADVAR);
  if StrEq(canon, PChar('const'))          then Exit(TK_CONST);
  if StrEq(canon, PChar('out'))            then Exit(TK_OUT);
  if StrEq(canon, PChar('procedure'))      then Exit(TK_PROCEDURE);
  if StrEq(canon, PChar('function'))       then Exit(TK_FUNCTION);
  if StrEq(canon, PChar('constructor'))    then Exit(TK_CONSTRUCTOR);
  if StrEq(canon, PChar('destructor'))     then Exit(TK_DESTRUCTOR);
  if StrEq(canon, PChar('property'))       then Exit(TK_PROPERTY);
  if StrEq(canon, PChar('inherited'))      then Exit(TK_INHERITED);
  if StrEq(canon, PChar('begin'))          then Exit(TK_BEGIN);
  if StrEq(canon, PChar('end'))            then Exit(TK_END);
  if StrEq(canon, PChar('if'))             then Exit(TK_IF);
  if StrEq(canon, PChar('then'))           then Exit(TK_THEN);
  if StrEq(canon, PChar('else'))           then Exit(TK_ELSE);
  if StrEq(canon, PChar('while'))          then Exit(TK_WHILE);
  if StrEq(canon, PChar('do'))             then Exit(TK_DO);
  if StrEq(canon, PChar('repeat'))         then Exit(TK_REPEAT);
  if StrEq(canon, PChar('until'))          then Exit(TK_UNTIL);
  if StrEq(canon, PChar('for'))            then Exit(TK_FOR);
  if StrEq(canon, PChar('to'))             then Exit(TK_TO);
  if StrEq(canon, PChar('downto'))         then Exit(TK_DOWNTO);
  if StrEq(canon, PChar('case'))           then Exit(TK_CASE);
  if StrEq(canon, PChar('of'))             then Exit(TK_OF);
  if StrEq(canon, PChar('try'))            then Exit(TK_TRY);
  if StrEq(canon, PChar('except'))         then Exit(TK_EXCEPT);
  if StrEq(canon, PChar('finally'))        then Exit(TK_FINALLY);
  if StrEq(canon, PChar('raise'))          then Exit(TK_RAISE);
  if StrEq(canon, PChar('with'))           then Exit(TK_WITH);
  if StrEq(canon, PChar('and'))            then Exit(TK_AND);
  if StrEq(canon, PChar('or'))             then Exit(TK_OR);
  if StrEq(canon, PChar('xor'))            then Exit(TK_XOR);
  if StrEq(canon, PChar('not'))            then Exit(TK_NOT);
  if StrEq(canon, PChar('div'))            then Exit(TK_DIV);
  if StrEq(canon, PChar('mod'))            then Exit(TK_MOD);
  if StrEq(canon, PChar('shl'))            then Exit(TK_SHL);
  if StrEq(canon, PChar('shr'))            then Exit(TK_SHR);
  if StrEq(canon, PChar('in'))             then Exit(TK_IN);
  if StrEq(canon, PChar('is'))             then Exit(TK_IS);
  if StrEq(canon, PChar('as'))             then Exit(TK_AS);
  if StrEq(canon, PChar('true'))           then Exit(TK_TRUE);
  if StrEq(canon, PChar('false'))          then Exit(TK_FALSE);
  if StrEq(canon, PChar('nil'))            then Exit(TK_NIL);
  if StrEq(canon, PChar('array'))          then Exit(TK_ARRAY);
  if StrEq(canon, PChar('set'))            then Exit(TK_SET);
  if StrEq(canon, PChar('break'))          then Exit(TK_BREAK);
  if StrEq(canon, PChar('continue'))       then Exit(TK_CONTINUE);
  if StrEq(canon, PChar('exit'))           then Exit(TK_EXIT);
  if UseFpcRt = 1 then
  begin
    if StrEq(canon, PChar('object'))       then Exit(TK_OBJECT);
    if StrEq(canon, PChar('label'))        then Exit(TK_LABEL);
    if StrEq(canon, PChar('goto'))         then Exit(TK_GOTO);
    if StrEq(canon, PChar('file'))         then Exit(TK_FILE);
    if StrEq(canon, PChar('bitpacked'))    then Exit(TK_BITPACKED);
    if StrEq(canon, PChar('otherwise'))    then Exit(TK_OTHERWISE);
  end;
  Result := TK_IDENT;
end;

procedure PushTok(kind, line, textOff, canonOff: Int32; ival: Int64; isBig: Int32);
var
  ncap: Int32;
begin
  if TokCount >= TokCap then
  begin
    ncap := TokCap * 2;
    if ncap < 4096 then ncap := 4096;
    Tokens := PToken(c_realloc(Pointer(Tokens), Int64(ncap) * SizeOf(TToken)));
    TokCap := ncap;
  end;
  Tokens[TokCount].Kind := kind;
  Tokens[TokCount].Line := line;
  Tokens[TokCount].TextOff := textOff;
  Tokens[TokCount].CanonOff := canonOff;
  Tokens[TokCount].IVal := ival;
  Tokens[TokCount].IsBigU64 := isBig;
  TokCount := TokCount + 1;
end;

procedure SbUtf8(var sb: TStrBuf; cp: UInt64);
begin
  if cp < 128 then
    SbChar(sb, Byte(cp))
  else if cp < 2048 then
  begin
    SbChar(sb, Byte(192 or (cp shr 6)));
    SbChar(sb, Byte(128 or (cp and 63)));
  end
  else if cp < 65536 then
  begin
    SbChar(sb, Byte(224 or (cp shr 12)));
    SbChar(sb, Byte(128 or ((cp shr 6) and 63)));
    SbChar(sb, Byte(128 or (cp and 63)));
  end
  else
  begin
    SbChar(sb, Byte(240 or (cp shr 18)));
    SbChar(sb, Byte(128 or ((cp shr 12) and 63)));
    SbChar(sb, Byte(128 or ((cp shr 6) and 63)));
    SbChar(sb, Byte(128 or (cp and 63)));
  end;
end;

{ Preprocessor expression evaluator for FPC $if / $elseif directives }
var
  PpBuf: PChar;
  PpLen: Int64;
  PpPos: Int64;

procedure PpSkipWs;
begin
  while (PpPos < PpLen) and ((PpBuf[PpPos] = 32) or (PpBuf[PpPos] = 9) or (PpBuf[PpPos] = 10) or (PpBuf[PpPos] = 13)) do
    PpPos := PpPos + 1;
end;

function PpEvalPrimary: Int64;
var
  st: Int64;
  idOff, argOff: Int32;
  v: Int64;
begin
  PpSkipWs();
  if PpPos >= PpLen then Exit(0);
  if PpBuf[PpPos] = 40 then { '(' }
  begin
    PpPos := PpPos + 1;
    v := PpEvalOr();
    PpSkipWs();
    if (PpPos < PpLen) and (PpBuf[PpPos] = 41) then PpPos := PpPos + 1;
    Exit(v);
  end;
  if PpBuf[PpPos] = 45 then { '-' }
  begin
    PpPos := PpPos + 1;
    Exit(-PpEvalPrimary());
  end;
  if PpBuf[PpPos] = 43 then { '+' }
  begin
    PpPos := PpPos + 1;
    Exit(PpEvalPrimary());
  end;
  if IsDigit(PpBuf[PpPos]) then
  begin
    v := 0;
    while (PpPos < PpLen) and IsDigit(PpBuf[PpPos]) do
    begin
      v := v * 10 + Int64(PpBuf[PpPos] - 48);
      PpPos := PpPos + 1;
    end;
    Exit(v);
  end;
  if (PpBuf[PpPos] = 36) and (PpPos + 1 < PpLen) and IsHexDigit(PpBuf[PpPos + 1]) then
  begin
    PpPos := PpPos + 1;
    v := 0;
    while (PpPos < PpLen) and IsHexDigit(PpBuf[PpPos]) do
    begin
      v := v * 16 + Int64(HexVal(PpBuf[PpPos]));
      PpPos := PpPos + 1;
    end;
    Exit(v);
  end;
  if IsAlpha(PpBuf[PpPos]) then
  begin
    st := PpPos;
    while (PpPos < PpLen) and (IsAlpha(PpBuf[PpPos]) or IsDigit(PpBuf[PpPos])) do
      PpPos := PpPos + 1;
    idOff := PoolAddLowerN(PpBuf + st, PpPos - st);
    if OffEqStr(idOff, PChar('not')) then
    begin
      if PpEvalPrimary() = 0 then Exit(1) else Exit(0);
    end;
    if OffEqStr(idOff, PChar('true')) then Exit(1);
    if OffEqStr(idOff, PChar('false')) then Exit(0);
    if OffEqStr(idOff, PChar('fpc_fullversion')) then Exit(30204);
    if OffEqStr(idOff, PChar('fpc_version')) then Exit(3);
    if OffEqStr(idOff, PChar('fpc_release')) then Exit(2);
    if OffEqStr(idOff, PChar('fpc_patch')) then Exit(4);
    if OffEqStr(idOff, PChar('defined')) or OffEqStr(idOff, PChar('undefined')) or
       OffEqStr(idOff, PChar('declared')) or OffEqStr(idOff, PChar('sizeof')) then
    begin
      PpSkipWs();
      if (PpPos < PpLen) and (PpBuf[PpPos] = 40) then PpPos := PpPos + 1;
      PpSkipWs();
      st := PpPos;
      while (PpPos < PpLen) and (IsAlpha(PpBuf[PpPos]) or IsDigit(PpBuf[PpPos]) or (PpBuf[PpPos] = 46)) do
        PpPos := PpPos + 1;
      argOff := PoolAddLowerN(PpBuf + st, PpPos - st);
      PpSkipWs();
      if (PpPos < PpLen) and (PpBuf[PpPos] = 41) then PpPos := PpPos + 1;
      if OffEqStr(idOff, PChar('defined')) then
      begin
        if IsDefined(PoolAt(argOff)) then Exit(1) else Exit(0);
      end;
      if OffEqStr(idOff, PChar('undefined')) then
      begin
        if IsDefined(PoolAt(argOff)) then Exit(0) else Exit(1);
      end;
      if OffEqStr(idOff, PChar('sizeof')) then
      begin
        if OffEqStr(argOff, PChar('pointer')) or OffEqStr(argOff, PChar('pint')) or
           OffEqStr(argOff, PChar('puint')) or OffEqStr(argOff, PChar('aint')) or
           OffEqStr(argOff, PChar('aword')) or OffEqStr(argOff, PChar('ptrint')) or
           OffEqStr(argOff, PChar('ptruint')) or OffEqStr(argOff, PChar('int64')) or
           OffEqStr(argOff, PChar('qword')) or OffEqStr(argOff, PChar('sizeint')) then Exit(8);
        if OffEqStr(argOff, PChar('longint')) or OffEqStr(argOff, PChar('integer')) or
           OffEqStr(argOff, PChar('dword')) or OffEqStr(argOff, PChar('cardinal')) then Exit(4);
        if OffEqStr(argOff, PChar('word')) or OffEqStr(argOff, PChar('smallint')) then Exit(2);
        if OffEqStr(argOff, PChar('byte')) or OffEqStr(argOff, PChar('shortint')) or
           OffEqStr(argOff, PChar('char')) or OffEqStr(argOff, PChar('boolean')) then Exit(1);
        Exit(8);
      end;
      { declared(sym): treat known builtins as declared }
      if IsDefined(PoolAt(argOff)) then Exit(1);
      Exit(0);
    end;
    { Bare identifier in $if: check if defined }
    if IsDefined(PoolAt(idOff)) then Exit(1);
    Exit(0);
  end;
  PpPos := PpPos + 1;
  Result := 0;
end;

function PpEvalCmp: Int64;
var
  lhs, rhs: Int64;
  c, c2: Byte;
begin
  lhs := PpEvalPrimary();
  PpSkipWs();
  if PpPos >= PpLen then Exit(lhs);
  c := PpBuf[PpPos];
  c2 := 0;
  if PpPos + 1 < PpLen then c2 := PpBuf[PpPos + 1];
  if (c = 60) and (c2 = 62) then begin PpPos := PpPos + 2; rhs := PpEvalPrimary(); if lhs <> rhs then Exit(1) else Exit(0); end;
  if (c = 60) and (c2 = 61) then begin PpPos := PpPos + 2; rhs := PpEvalPrimary(); if lhs <= rhs then Exit(1) else Exit(0); end;
  if (c = 62) and (c2 = 61) then begin PpPos := PpPos + 2; rhs := PpEvalPrimary(); if lhs >= rhs then Exit(1) else Exit(0); end;
  if c = 61 then begin PpPos := PpPos + 1; rhs := PpEvalPrimary(); if lhs = rhs then Exit(1) else Exit(0); end;
  if c = 60 then begin PpPos := PpPos + 1; rhs := PpEvalPrimary(); if lhs < rhs then Exit(1) else Exit(0); end;
  if c = 62 then begin PpPos := PpPos + 1; rhs := PpEvalPrimary(); if lhs > rhs then Exit(1) else Exit(0); end;
  Result := lhs;
end;

function PpEvalAnd: Int64;
var
  lhs, rhs, saved: Int64;
  idOff: Int32;
begin
  lhs := PpEvalCmp();
  while True do
  begin
    PpSkipWs();
    saved := PpPos;
    if (PpPos < PpLen) and IsAlpha(PpBuf[PpPos]) then
    begin
      while (PpPos < PpLen) and (IsAlpha(PpBuf[PpPos]) or IsDigit(PpBuf[PpPos])) do PpPos := PpPos + 1;
      idOff := PoolAddLowerN(PpBuf + saved, PpPos - saved);
      if OffEqStr(idOff, PChar('and')) then
      begin
        rhs := PpEvalCmp();
        if (lhs <> 0) and (rhs <> 0) then lhs := 1 else lhs := 0;
        Continue;
      end;
      PpPos := saved;
    end;
    Break;
  end;
  Result := lhs;
end;

function PpEvalOr: Int64;
var
  lhs, rhs, saved: Int64;
  idOff: Int32;
begin
  lhs := PpEvalAnd();
  while True do
  begin
    PpSkipWs();
    saved := PpPos;
    if (PpPos < PpLen) and IsAlpha(PpBuf[PpPos]) then
    begin
      while (PpPos < PpLen) and (IsAlpha(PpBuf[PpPos]) or IsDigit(PpBuf[PpPos])) do PpPos := PpPos + 1;
      idOff := PoolAddLowerN(PpBuf + saved, PpPos - saved);
      if OffEqStr(idOff, PChar('or')) then
      begin
        rhs := PpEvalAnd();
        if (lhs <> 0) or (rhs <> 0) then lhs := 1 else lhs := 0;
        Continue;
      end;
      if OffEqStr(idOff, PChar('xor')) then
      begin
        rhs := PpEvalAnd();
        if ((lhs <> 0) and (rhs = 0)) or ((lhs = 0) and (rhs <> 0)) then lhs := 1 else lhs := 0;
        Continue;
      end;
      PpPos := saved;
    end;
    Break;
  end;
  Result := lhs;
end;

function EvalPreprocExpr(buf: PChar; len: Int64): Boolean;
begin
  PpBuf := buf;
  PpLen := len;
  PpPos := 0;
  Result := PpEvalOr() <> 0;
end;

function LocateIncludeFile(incName: PChar; curFile: PChar): PChar;
var
  sb: TStrBuf;
  fp: Pointer;
  res, curDir: PChar;
  i, n: Int64;
begin
  SbInit(sb);
  { 1. Direct path if exists }
  fp := c_fopen(incName, PChar('rb'));
  if fp <> nil then
  begin
    c_fclose(fp);
    res := PoolAt(PoolAdd(incName));
    FreeMem(Pointer(sb.Data));
    Exit(res);
  end;
  { 2. Relative to current file's directory }
  if curFile <> nil then
  begin
    n := c_strlen(curFile);
    curDir := nil;
    for i := n - 1 downto 0 do
    begin
      if (curFile[i] = 47) or (curFile[i] = 92) then
      begin
        curDir := PoolAt(PoolAddN(curFile, i));
        Break;
      end;
    end;
    if curDir <> nil then
    begin
      SbReset(sb); SbStr(sb, curDir); SbChar(sb, 47); SbStr(sb, incName);
      fp := c_fopen(sb.Data, PChar('rb'));
      if fp <> nil then
      begin
        c_fclose(fp);
        res := PoolAt(PoolAddN(sb.Data, sb.Len));
        FreeMem(Pointer(sb.Data));
        Exit(res);
      end;
    end;
  end;
  { 3. IncludePaths (-Fi) }
  for i := 0 to Int64(IncludePathCount) - 1 do
  begin
    SbReset(sb); SbStr(sb, IncludePaths[i]); SbChar(sb, 47); SbStr(sb, incName);
    fp := c_fopen(sb.Data, PChar('rb'));
    if fp <> nil then
    begin
      c_fclose(fp);
      res := PoolAt(PoolAddN(sb.Data, sb.Len));
      FreeMem(Pointer(sb.Data));
      Exit(res);
    end;
  end;
  { 4. UnitPaths (-Fu / --unit-path) }
  for i := 0 to Int64(UnitPathCount) - 1 do
  begin
    SbReset(sb); SbStr(sb, UnitPaths[i]); SbChar(sb, 47); SbStr(sb, incName);
    fp := c_fopen(sb.Data, PChar('rb'));
    if fp <> nil then
    begin
      c_fclose(fp);
      res := PoolAt(PoolAddN(sb.Data, sb.Len));
      FreeMem(Pointer(sb.Data));
      Exit(res);
    end;
  end;
  FreeMem(Pointer(sb.Data));
  Result := nil;
end;

procedure LexSourceChunk(src: PChar; len: Int64);
var
  pos, start, dstart, astart, exprStart, exprEnd, fsize, nread: Int64;
  line, sline, kw: Int32;
  c, c2, ch: Byte;
  uval: UInt64;
  isBig: Int32;
  tOff, cOff, dOff, aOff, incNameOff: Int32;
  sbuf: TStrBuf;
  isFloat, parentAct, condRes: Boolean;
  incPath, incBuf, savedFile: PChar;
  fp: Pointer;
begin
  pos := 0;
  line := 1;
  SbInit(sbuf);

  while pos < len do
  begin
    c := src[pos];

    { Whitespace }
    if (c = 32) or (c = 9) or (c = 13) then
    begin
      pos := pos + 1;
      Continue;
    end;
    if c = 10 then
    begin
      line := line + 1;
      pos := pos + 1;
      Continue;
    end;

    { Line comment // }
    if (c = 47) and (pos + 1 < len) and (src[pos + 1] = 47) then
    begin
      pos := pos + 2;
      while (pos < len) and (src[pos] <> 10) do
        pos := pos + 1;
      Continue;
    end;

    { Compiler directive or block comment braces }
    if c = 123 then
    begin
      if (pos + 1 < len) and (src[pos + 1] = 36) then
      begin
        pos := pos + 2;
        while (pos < len) and ((src[pos] = 32) or (src[pos] = 9)) do pos := pos + 1;
        dstart := pos;
        while (pos < len) and (IsAlpha(src[pos]) or IsDigit(src[pos])) do pos := pos + 1;
        dOff := PoolAddLowerN(src + dstart, pos - dstart);
        { Handle single-letter switch like $H+ / $H- / $I+ / $I- immediately followed by + or - }
        if (pos - dstart = 1) and (pos < len) and ((src[pos] = 43) or (src[pos] = 45)) then
        begin
          ch := src[pos];
          while (pos < len) and (src[pos] <> 125) do
          begin
            if src[pos] = 10 then line := line + 1;
            pos := pos + 1;
          end;
          if pos < len then pos := pos + 1;
          if LexActive and (UseFpcRt = 1) and OffEqStr(dOff, PChar('h')) then
          begin
            if ch = 43 then CurShortStrMode := 0 else CurShortStrMode := 1;
          end;
          Continue;
        end;
        while (pos < len) and ((src[pos] = 32) or (src[pos] = 9)) do pos := pos + 1;
        exprStart := pos;
        astart := pos;
        while (pos < len) and (IsAlpha(src[pos]) or IsDigit(src[pos]) or (src[pos] = 46) or (src[pos] = 47) or (src[pos] = 45) or (src[pos] = 37)) do
          pos := pos + 1;
        aOff := PoolAddLowerN(src + astart, pos - astart);
        incNameOff := PoolAddN(src + astart, pos - astart);
        while (pos < len) and (src[pos] <> 125) do
        begin
          if src[pos] = 10 then line := line + 1;
          pos := pos + 1;
        end;
        exprEnd := pos;
        if pos < len then pos := pos + 1;

        if OffEqStr(dOff, PChar('ifdef')) then
        begin
          if LexCondDepth < 64 then
          begin
            LexCondParent[LexCondDepth] := LexActive;
            LexCondActive[LexCondDepth] := LexActive and IsDefined(PoolAt(aOff));
            LexCondTaken[LexCondDepth] := LexCondActive[LexCondDepth];
            LexActive := LexCondActive[LexCondDepth];
            LexCondDepth := LexCondDepth + 1;
          end;
        end
        else if OffEqStr(dOff, PChar('ifndef')) then
        begin
          if LexCondDepth < 64 then
          begin
            LexCondParent[LexCondDepth] := LexActive;
            LexCondActive[LexCondDepth] := LexActive and (not IsDefined(PoolAt(aOff)));
            LexCondTaken[LexCondDepth] := LexCondActive[LexCondDepth];
            LexActive := LexCondActive[LexCondDepth];
            LexCondDepth := LexCondDepth + 1;
          end;
        end
        else if OffEqStr(dOff, PChar('if')) then
        begin
          if LexCondDepth < 64 then
          begin
            LexCondParent[LexCondDepth] := LexActive;
            if LexActive then condRes := EvalPreprocExpr(src + exprStart, exprEnd - exprStart)
            else condRes := False;
            LexCondActive[LexCondDepth] := LexActive and condRes;
            LexCondTaken[LexCondDepth] := LexCondActive[LexCondDepth];
            LexActive := LexCondActive[LexCondDepth];
            LexCondDepth := LexCondDepth + 1;
          end;
        end
        else if OffEqStr(dOff, PChar('ifopt')) then
        begin
          if LexCondDepth < 64 then
          begin
            LexCondParent[LexCondDepth] := LexActive;
            condRes := False;
            if (exprEnd - exprStart >= 2) and ((src[exprStart] = 72) or (src[exprStart] = 104)) then
            begin
              if src[exprStart + 1] = 43 then condRes := (CurShortStrMode = 0)
              else condRes := (CurShortStrMode = 1);
            end;
            LexCondActive[LexCondDepth] := LexActive and condRes;
            LexCondTaken[LexCondDepth] := LexCondActive[LexCondDepth];
            LexActive := LexCondActive[LexCondDepth];
            LexCondDepth := LexCondDepth + 1;
          end;
        end
        else if OffEqStr(dOff, PChar('elseif')) then
        begin
          if LexCondDepth > 0 then
          begin
            parentAct := LexCondParent[LexCondDepth - 1];
            if parentAct and (not LexCondTaken[LexCondDepth - 1]) then
            begin
              condRes := EvalPreprocExpr(src + exprStart, exprEnd - exprStart);
              LexCondActive[LexCondDepth - 1] := condRes;
              if condRes then LexCondTaken[LexCondDepth - 1] := True;
            end
            else
              LexCondActive[LexCondDepth - 1] := False;
            LexActive := LexCondActive[LexCondDepth - 1];
          end;
        end
        else if OffEqStr(dOff, PChar('else')) or OffEqStr(dOff, PChar('elsec')) then
        begin
          if LexCondDepth > 0 then
          begin
            parentAct := LexCondParent[LexCondDepth - 1];
            LexCondActive[LexCondDepth - 1] := parentAct and (not LexCondTaken[LexCondDepth - 1]);
            LexCondTaken[LexCondDepth - 1] := True;
            LexActive := LexCondActive[LexCondDepth - 1];
          end;
        end
        else if OffEqStr(dOff, PChar('endif')) or OffEqStr(dOff, PChar('endc')) then
        begin
          if LexCondDepth > 0 then
          begin
            LexCondDepth := LexCondDepth - 1;
            LexActive := LexCondParent[LexCondDepth];
          end;
        end
        else if LexActive and OffEqStr(dOff, PChar('define')) then
          AddDefine(PoolAt(aOff))
        else if LexActive and OffEqStr(dOff, PChar('undef')) then
          RemoveDefine(PoolAt(aOff))
        else if LexActive and (UseFpcRt = 1) and OffEqStr(dOff, PChar('mode')) then
        begin
          if OffEqStr(aOff, PChar('delphi')) then CurShortStrMode := 0
          else if OffEqStr(aOff, PChar('objfpc')) or OffEqStr(aOff, PChar('fpc')) or OffEqStr(aOff, PChar('tp')) then
            CurShortStrMode := 1;
        end
        else if LexActive and (UseFpcRt = 1) and (OffEqStr(dOff, PChar('i')) or OffEqStr(dOff, PChar('include'))) then
        begin
          if OffEqStr(aOff, PChar('%date%')) then
          begin
            tOff := PoolAdd(PChar('2026/01/01'));
            PushTok(TK_STR, line, tOff, tOff, 10, 0);
          end
          else if OffEqStr(aOff, PChar('%time%')) then
          begin
            tOff := PoolAdd(PChar('00:00:00'));
            PushTok(TK_STR, line, tOff, tOff, 8, 0);
          end
          else if OffEqStr(aOff, PChar('%fpcversion%')) then
          begin
            tOff := PoolAdd(PChar('3.2.4'));
            PushTok(TK_STR, line, tOff, tOff, 5, 0);
          end
          else if OffEqStr(aOff, PChar('%fpctargetcpu%')) then
          begin
            if IsDefined(PChar('x86_64')) then begin tOff := PoolAdd(PChar('x86_64')); PushTok(TK_STR, line, tOff, tOff, 6, 0); end
            else begin tOff := PoolAdd(PChar('aarch64')); PushTok(TK_STR, line, tOff, tOff, 7, 0); end;
          end
          else if OffEqStr(aOff, PChar('%fpctargetos%')) or OffEqStr(aOff, PChar('%fpctarget%')) then
          begin
            if IsDefined(PChar('darwin')) then begin tOff := PoolAdd(PChar('darwin')); PushTok(TK_STR, line, tOff, tOff, 6, 0); end
            else begin tOff := PoolAdd(PChar('linux')); PushTok(TK_STR, line, tOff, tOff, 5, 0); end;
          end
          else if (exprEnd > exprStart) and (LexIncludeDepth < 16) then
          begin
            incPath := LocateIncludeFile(PoolAt(incNameOff), CurFileName);
            if incPath = nil then
              incPath := LocateIncludeFile(PoolAt(aOff), CurFileName);
            if incPath <> nil then
            begin
              fp := c_fopen(incPath, PChar('rb'));
              if fp <> nil then
              begin
                c_fseek(fp, 0, SEEK_END);
                fsize := c_ftell(fp);
                c_fseek(fp, 0, SEEK_SET);
                if fsize < 0 then fsize := 0;
                incBuf := PChar(GetMem(fsize + 1));
                nread := 0;
                if fsize > 0 then nread := c_fread(Pointer(incBuf), 1, fsize, fp);
                incBuf[nread] := 0;
                c_fclose(fp);
                savedFile := CurFileName;
                CurFileName := incPath;
                LexIncludeDepth := LexIncludeDepth + 1;
                LexSourceChunk(incBuf, nread);
                LexIncludeDepth := LexIncludeDepth - 1;
                CurFileName := savedFile;
                FreeMem(Pointer(incBuf));
              end;
            end;
          end;
        end;
        Continue;
      end;

      sline := line;
      pos := pos + 1;
      while (pos < len) and (src[pos] <> 125) do
      begin
        if src[pos] = 10 then line := line + 1;
        pos := pos + 1;
      end;
      if pos >= len then
        FatalLine(sline, PChar('unterminated brace comment'));
      pos := pos + 1;
      Continue;
    end;

    { Block comment (* ... *) }
    if (c = 40) and (pos + 1 < len) and (src[pos + 1] = 42) then
    begin
      sline := line;
      pos := pos + 2;
      while pos < len do
      begin
        if (src[pos] = 42) and (pos + 1 < len) and (src[pos + 1] = 41) then
        begin
          pos := pos + 2;
          Break;
        end;
        if src[pos] = 10 then line := line + 1;
        pos := pos + 1;
      end;
      Continue;
    end;

    { Skip inactive conditional compilation branch }
    if not LexActive then
    begin
      if c = 39 then
      begin
        pos := pos + 1;
        while pos < len do
        begin
          if src[pos] = 39 then
          begin
            pos := pos + 1;
            if (pos < len) and (src[pos] = 39) then pos := pos + 1
            else Break;
          end
          else
          begin
            if src[pos] = 10 then line := line + 1;
            pos := pos + 1;
          end;
        end;
        Continue;
      end;
      pos := pos + 1;
      Continue;
    end;

    { String literal '...' and/or #nn / #$hh / ^X char code runs }
    if (c = 39) or (c = 35) then
    begin
      sline := line;
      SbReset(sbuf);
      while (pos < len) and ((src[pos] = 39) or (src[pos] = 35) or
            ((UseFpcRt = 1) and (src[pos] = 94) and (pos + 1 < len) and IsAlpha(src[pos + 1]) and (sbuf.Len > 0))) do
      begin
        if src[pos] = 39 then
        begin
          pos := pos + 1;
          while pos < len do
          begin
            if src[pos] = 39 then
            begin
              if (pos + 1 < len) and (src[pos + 1] = 39) then
              begin
                SbChar(sbuf, 39);
                pos := pos + 2;
                Continue;
              end;
              pos := pos + 1;
              Break;
            end;
            if src[pos] = 10 then line := line + 1;
            SbChar(sbuf, src[pos]);
            pos := pos + 1;
          end;
        end
        else if src[pos] = 94 then
        begin
          pos := pos + 1;
          ch := src[pos];
          if (ch >= 97) and (ch <= 122) then ch := ch - 32;
          SbChar(sbuf, ch - 64);
          pos := pos + 1;
        end
        else
        begin
          pos := pos + 1; { skip '#' }
          uval := 0;
          if (pos < len) and (src[pos] = 36) then
          begin
            pos := pos + 1;
            while (pos < len) and IsHexDigit(src[pos]) do
            begin
              uval := uval * 16 + HexVal(src[pos]);
              pos := pos + 1;
            end;
          end
          else
          begin
            while (pos < len) and IsDigit(src[pos]) do
            begin
              uval := uval * 10 + UInt64(src[pos] - 48);
              pos := pos + 1;
            end;
          end;
          if UseFpcRt = 1 then
            SbChar(sbuf, Byte(uval and 255))
          else
            SbUtf8(sbuf, uval);
        end;
      end;
      tOff := PoolAddN(sbuf.Data, sbuf.Len);
      PushTok(TK_STR, sline, tOff, tOff, sbuf.Len, 0);
      Continue;
    end;

    { Binary %... and Octal &... integer literals in FPC mode }
    if (UseFpcRt = 1) and (c = 37) and (pos + 1 < len) and ((src[pos + 1] = 48) or (src[pos + 1] = 49)) then
    begin
      pos := pos + 1;
      uval := 0;
      while (pos < len) and ((src[pos] = 48) or (src[pos] = 49) or (src[pos] = 95)) do
      begin
        if src[pos] <> 95 then uval := uval * 2 + UInt64(src[pos] - 48);
        pos := pos + 1;
      end;
      isBig := 0;
      if uval > UInt64(9223372036854775807) then isBig := 1;
      PushTok(TK_INT, line, -1, -1, Int64(uval), isBig);
      Continue;
    end;
    if (UseFpcRt = 1) and (c = 38) and (pos + 1 < len) and (src[pos + 1] >= 48) and (src[pos + 1] <= 55) then
    begin
      pos := pos + 1;
      uval := 0;
      while (pos < len) and (src[pos] >= 48) and (src[pos] <= 55) do
      begin
        uval := uval * 8 + UInt64(src[pos] - 48);
        pos := pos + 1;
      end;
      isBig := 0;
      if uval > UInt64(9223372036854775807) then isBig := 1;
      PushTok(TK_INT, line, -1, -1, Int64(uval), isBig);
      Continue;
    end;

    { Hex integer literal $... }
    if (c = 36) and (pos + 1 < len) and IsHexDigit(src[pos + 1]) then
    begin
      pos := pos + 1;
      uval := 0;
      while (pos < len) and (IsHexDigit(src[pos]) or (src[pos] = 95)) do
      begin
        if src[pos] <> 95 then
          uval := uval * 16 + HexVal(src[pos]);
        pos := pos + 1;
      end;
      isBig := 0;
      if uval > UInt64(9223372036854775807) then isBig := 1;
      PushTok(TK_INT, line, -1, -1, Int64(uval), isBig);
      Continue;
    end;

    { Numeric literal: 0x.., 0b.., decimal int, or float }
    if IsDigit(c) then
    begin
      if (c = 48) and (pos + 1 < len) and ((src[pos + 1] = 120) or (src[pos + 1] = 88)) then
      begin
        pos := pos + 2;
        uval := 0;
        while (pos < len) and (IsHexDigit(src[pos]) or (src[pos] = 95)) do
        begin
          if src[pos] <> 95 then
            uval := uval * 16 + HexVal(src[pos]);
          pos := pos + 1;
        end;
        isBig := 0;
        if uval > UInt64(9223372036854775807) then isBig := 1;
        PushTok(TK_INT, line, -1, -1, Int64(uval), isBig);
        Continue;
      end;
      if (c = 48) and (pos + 1 < len) and ((src[pos + 1] = 98) or (src[pos + 1] = 66)) then
      begin
        pos := pos + 2;
        uval := 0;
        while (pos < len) and ((src[pos] = 48) or (src[pos] = 49) or (src[pos] = 95)) do
        begin
          if src[pos] <> 95 then
            uval := uval * 2 + UInt64(src[pos] - 48);
          pos := pos + 1;
        end;
        isBig := 0;
        if uval > UInt64(9223372036854775807) then isBig := 1;
        PushTok(TK_INT, line, -1, -1, Int64(uval), isBig);
        Continue;
      end;

      start := pos;
      uval := 0;
      while (pos < len) and (IsDigit(src[pos]) or (src[pos] = 95)) do
      begin
        if src[pos] <> 95 then
          uval := uval * 10 + UInt64(src[pos] - 48);
        pos := pos + 1;
      end;

      isFloat := False;
      if (pos + 1 < len) and (src[pos] = 46) and IsDigit(src[pos + 1]) then
      begin
        isFloat := True;
        pos := pos + 1;
        while (pos < len) and IsDigit(src[pos]) do
          pos := pos + 1;
      end;
      if (pos < len) and ((src[pos] = 101) or (src[pos] = 69)) then
      begin
        isFloat := True;
        pos := pos + 1;
        if (pos < len) and ((src[pos] = 43) or (src[pos] = 45)) then
          pos := pos + 1;
        while (pos < len) and IsDigit(src[pos]) do
          pos := pos + 1;
      end;

      if isFloat then
      begin
        tOff := PoolAddN(src + start, pos - start);
        PushTok(TK_FLOAT, line, tOff, tOff, 0, 0);
      end
      else
      begin
        isBig := 0;
        if uval > UInt64(9223372036854775807) then isBig := 1;
        PushTok(TK_INT, line, -1, -1, Int64(uval), isBig);
      end;
      Continue;
    end;

    { Identifier or keyword }
    if IsAlpha(c) then
    begin
      start := pos;
      while (pos < len) and (IsAlpha(src[pos]) or IsDigit(src[pos])) do
        pos := pos + 1;
      tOff := PoolAddN(src + start, pos - start);
      cOff := PoolAddLowerN(src + start, pos - start);
      kw := LookupKeyword(PoolAt(cOff));
      { In FPC $H- mode, bare `string` not followed by `[` means ShortString }
      if (UseFpcRt = 1) and (CurShortStrMode = 1) and (kw = TK_IDENT) and OffEqStr(cOff, PChar('string')) then
      begin
        dstart := pos;
        while (dstart < len) and ((src[dstart] = 32) or (src[dstart] = 9)) do dstart := dstart + 1;
        if (dstart >= len) or (src[dstart] <> 91) then
          cOff := PoolAdd(PChar('shortstring'));
      end;
      PushTok(kw, line, tOff, cOff, 0, 0);
      Continue;
    end;

    { Two-char operators }
    c2 := 0;
    if pos + 1 < len then c2 := src[pos + 1];

    if (c = 58) and (c2 = 61) then begin PushTok(TK_ASSIGN,   line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (c = 46) and (c2 = 46) then begin PushTok(TK_DOTDOT,   line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (c = 60) and (c2 = 62) then begin PushTok(TK_NE,       line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (c = 60) and (c2 = 61) then begin PushTok(TK_LE,       line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (c = 62) and (c2 = 61) then begin PushTok(TK_GE,       line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (UseFpcRt = 1) and (c = 60) and (c2 = 60) then begin PushTok(TK_SHL, line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (UseFpcRt = 1) and (c = 62) and (c2 = 62) then begin PushTok(TK_SHR, line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (c = 62) and (c2 = 60) then begin PushTok(TK_SYMDIF,   line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (c = 42) and (c2 = 42) then begin PushTok(TK_STARSTAR, line, -1, -1, 0, 0); pos := pos + 2; Continue; end;
    if (c = 45) and (c2 = 62) then begin PushTok(TK_ARROW,    line, -1, -1, 0, 0); pos := pos + 2; Continue; end;

    { Single-char punctuators/operators }
    pos := pos + 1;
    case c of
      40: PushTok(TK_LPAREN, line, -1, -1, 0, 0);
      41: PushTok(TK_RPAREN, line, -1, -1, 0, 0);
      91: PushTok(TK_LBRACK, line, -1, -1, 0, 0);
      93: PushTok(TK_RBRACK, line, -1, -1, 0, 0);
      46: PushTok(TK_DOT,    line, -1, -1, 0, 0);
      44: PushTok(TK_COMMA,  line, -1, -1, 0, 0);
      58: PushTok(TK_COLON,  line, -1, -1, 0, 0);
      59: PushTok(TK_SEMI,   line, -1, -1, 0, 0);
      94: PushTok(TK_CARET,  line, -1, -1, 0, 0);
      64: PushTok(TK_AT,     line, -1, -1, 0, 0);
      43: PushTok(TK_PLUS,   line, -1, -1, 0, 0);
      45: PushTok(TK_MINUS,  line, -1, -1, 0, 0);
      42: PushTok(TK_STAR,   line, -1, -1, 0, 0);
      47: PushTok(TK_SLASH,  line, -1, -1, 0, 0);
      61: PushTok(TK_EQ,     line, -1, -1, 0, 0);
      60: PushTok(TK_LT,     line, -1, -1, 0, 0);
      62: PushTok(TK_GT,     line, -1, -1, 0, 0);
    else
      FatalLine(line, PChar('unexpected character in lexer'));
    end;
  end;

  FreeMem(Pointer(sbuf.Data));
end;

procedure LexSource(src: PChar; len: Int64);
begin
  TokCount := 0;
  LexCondDepth := 0;
  LexActive := True;
  LexIncludeDepth := 0;
  if UseFpcRt = 1 then CurShortStrMode := 1 else CurShortStrMode := 0;
  LexSourceChunk(src, len);
  PushTok(TK_EOF, 0, -1, -1, 0, 0);
end;

{ ========================================================================= }
{ AST & Type Allocators                                                     }
{ ========================================================================= }

function NewType(kind: Int32): Int32;
var
  id: Int32;
begin
  if TypeCount >= MAX_TYPES then Fatal(PChar('too many types'));
  id := TypeCount;
  TypeCount := TypeCount + 1;
  Types[id].Kind := kind;
  Types[id].NameOff := -1;
  Types[id].RawNameOff := -1;
  Types[id].ElemTy := -1;
  Types[id].LoExpr := -1;
  Types[id].HiExpr := -1;
  Types[id].ArrLo := 0;
  Types[id].ArrLen := 0;
  Types[id].FirstField := -1;
  Types[id].LastField := -1;
  Types[id].ParentTy := -1;
  Types[id].InstSize := 8;
  Types[id].FirstProp := -1;
  Types[id].LastProp := -1;
  Types[id].FirstVM := -1;
  Types[id].LastVM := -1;
  Types[id].FirstImpl := -1;
  Types[id].LastImpl := -1;
  Types[id].VTableCount := 4;
  Types[id].FirstParam := -1;
  Types[id].LastParam := -1;
  Types[id].ParamCount := 0;
  Types[id].IsPacked := 0;
  Types[id].IsForwardDecl := 0;
  Types[id].SetBytes := 8;
  Types[id].Size := 0;
  Types[id].Align := 1;
  Types[id].LayoutDone := 0;
  Types[id].UnitIdx := CurUnitIdx;
  Types[id].IsPrivate := 1 - InUnitInterface;
  Types[id].OwnerFunc := CurParseFunc;
  Result := id;
end;

function NewExpr(kind, line: Int32): Int32;
var
  id: Int32;
begin
  if ExprCount >= MAX_EXPRS then FatalLine(line, PChar('too many expressions'));
  id := ExprCount;
  ExprCount := ExprCount + 1;
  Exprs[id].Kind := kind;
  Exprs[id].Line := line;
  Exprs[id].Op := 0;
  Exprs[id].TextOff := -1;
  Exprs[id].CanonOff := -1;
  Exprs[id].IVal := 0;
  Exprs[id].IsBigU64 := 0;
  Exprs[id].A := -1;
  Exprs[id].B := -1;
  Exprs[id].Next := -1;
  Result := id;
end;

function NewStmt(kind, line: Int32): Int32;
var
  id: Int32;
begin
  if StmtCount >= MAX_STMTS then FatalLine(line, PChar('too many statements'));
  id := StmtCount;
  StmtCount := StmtCount + 1;
  Stmts[id].Kind := kind;
  Stmts[id].Line := line;
  Stmts[id].E1 := -1;
  Stmts[id].E2 := -1;
  Stmts[id].S1 := -1;
  Stmts[id].S2 := -1;
  Stmts[id].NameOff := -1;
  Stmts[id].Flag := 0;
  Stmts[id].Next := -1;
  Result := id;
end;

procedure AddBuiltinIntConst(nm: PChar; tyId: Int32; v: Int64);
var
  cId: Int32;
begin
  if ConstCount >= MAX_CONSTS then Exit;
  cId := ConstCount; ConstCount := ConstCount + 1;
  Consts[cId].NameOff := PoolAdd(nm);
  Consts[cId].TyId := tyId;
  Consts[cId].ExprId := -1;
  Consts[cId].ValKind := 0;
  Consts[cId].IVal := v;
  Consts[cId].StrOff := -1;
  Consts[cId].StrLen := 0;
  Consts[cId].GlobalIdx := -1;
  Consts[cId].Resolved := 1;
end;

procedure AddBuiltinStrConst(nm, val: PChar; valLen: Int32);
var
  cId: Int32;
begin
  if ConstCount >= MAX_CONSTS then Exit;
  cId := ConstCount; ConstCount := ConstCount + 1;
  Consts[cId].NameOff := PoolAdd(nm);
  Consts[cId].TyId := TID_STR;
  Consts[cId].ExprId := -1;
  Consts[cId].ValKind := 2;
  Consts[cId].IVal := 0;
  Consts[cId].StrOff := PoolAdd(val);
  Consts[cId].StrLen := valLen;
  Consts[cId].GlobalIdx := -1;
  Consts[cId].Resolved := 1;
end;

procedure InitBuiltinTypes;
var
  id: Int32;
  nlBuf: array[0..1] of Byte;
begin
  TypeCount := 0;
  id := NewType(TY_VOID); Types[id].Size := 0; Types[id].Align := 1; Types[id].LayoutDone := 1;
  id := NewType(TY_BOOL); Types[id].Size := 1; Types[id].Align := 1; Types[id].LayoutDone := 1;
  id := NewType(TY_I8);   Types[id].Size := 1; Types[id].Align := 1; Types[id].LayoutDone := 1;
  id := NewType(TY_U8);   Types[id].Size := 1; Types[id].Align := 1; Types[id].LayoutDone := 1;
  id := NewType(TY_I16);  Types[id].Size := 2; Types[id].Align := 2; Types[id].LayoutDone := 1;
  id := NewType(TY_U16);  Types[id].Size := 2; Types[id].Align := 2; Types[id].LayoutDone := 1;
  id := NewType(TY_I32);  Types[id].Size := 4; Types[id].Align := 4; Types[id].LayoutDone := 1;
  id := NewType(TY_U32);  Types[id].Size := 4; Types[id].Align := 4; Types[id].LayoutDone := 1;
  id := NewType(TY_I64);  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  id := NewType(TY_U64);  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  id := NewType(TY_F32);  Types[id].Size := 4; Types[id].Align := 4; Types[id].LayoutDone := 1;
  id := NewType(TY_F64);  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  id := NewType(TY_PTR);  Types[id].ElemTy := TID_VOID; Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  id := NewType(TY_PTR);  Types[id].ElemTy := TID_U8;   Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  id := NewType(TY_STR);  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  id := NewType(TY_CLASS);
  Types[id].NameOff := PoolAdd(PChar('tobject'));
  Types[id].RawNameOff := PoolAdd(PChar('TObject'));
  Types[id].ParentTy := -1;
  Types[id].InstSize := 8;
  Types[id].VTableCount := 4;
  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { IInterface root interface }
  id := NewType(TY_INTF);
  Types[id].NameOff := PoolAdd(PChar('iinterface'));
  Types[id].RawNameOff := PoolAdd(PChar('IInterface'));
  Types[id].ParentTy := -1;
  Types[id].Size := 16; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TCustomAttribute root attribute class }
  id := NewType(TY_CLASS);
  Types[id].NameOff := PoolAdd(PChar('tcustomattribute'));
  Types[id].RawNameOff := PoolAdd(PChar('TCustomAttribute'));
  Types[id].ParentTy := TID_TOBJECT;
  Types[id].InstSize := 8;
  Types[id].VTableCount := 4;
  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TID_SHORTSTR = 18: ShortString (256 bytes: len + 255 chars) }
  id := NewType(TY_SHORTSTR);
  Types[id].NameOff := PoolAdd(PChar('shortstring'));
  Types[id].ElemTy := 255;
  Types[id].Size := 256; Types[id].Align := 1; Types[id].LayoutDone := 1;
  { TID_USTR = 19: UnicodeString / WideString }
  id := NewType(TY_USTR);
  Types[id].NameOff := PoolAdd(PChar('unicodestring'));
  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TID_FILE = 20: untyped File (64B) }
  id := NewType(TY_FILE);
  Types[id].NameOff := PoolAdd(PChar('file'));
  Types[id].ElemTy := 0;
  Types[id].Size := 64; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TID_TEXT = 21: Text / TextFile (64B) }
  id := NewType(TY_FILE);
  Types[id].NameOff := PoolAdd(PChar('text'));
  Types[id].ElemTy := 1;
  Types[id].Size := 64; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TID_SET64 = 22: small set (<=64 bits) }
  id := NewType(TY_SET);
  Types[id].NameOff := PoolAdd(PChar('__set64'));
  Types[id].ElemTy := TID_U8;
  Types[id].SetBytes := 8;
  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TID_SET256 = 23: jumbo set (256 bits) }
  id := NewType(TY_SET);
  Types[id].NameOff := PoolAdd(PChar('__set256'));
  Types[id].ElemTy := TID_U8;
  Types[id].SetBytes := 32;
  Types[id].Size := 32; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TID_FUNCPTR = 24: generic function pointer (8B) }
  id := NewType(TY_FUNCPTR);
  Types[id].NameOff := PoolAdd(PChar('__funcptr'));
  Types[id].ElemTy := TID_VOID;
  Types[id].Size := 8; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TID_METHPTR = 25: generic method pointer (16B) }
  id := NewType(TY_METHPTR);
  Types[id].NameOff := PoolAdd(PChar('__methptr'));
  Types[id].ElemTy := TID_VOID;
  Types[id].Size := 16; Types[id].Align := 8; Types[id].LayoutDone := 1;
  { TID_CHAR = 26: Char / AnsiChar }
  id := NewType(TY_U8);
  Types[id].NameOff := PoolAdd(PChar('char'));
  Types[id].Size := 1; Types[id].Align := 1; Types[id].LayoutDone := 1;
  { Implicit System constants }
  if UseFpcRt = 1 then
  begin
    AddBuiltinIntConst(PChar('maxint'), TID_I32, 2147483647);
    AddBuiltinIntConst(PChar('maxlongint'), TID_I32, 2147483647);
    AddBuiltinIntConst(PChar('maxsmallint'), TID_I16, 32767);
    AddBuiltinIntConst(PChar('maxint64'), TID_I64, 9223372036854775807);
    AddBuiltinIntConst(PChar('fpc_fullversion'), TID_I32, 30204);
    AddBuiltinIntConst(PChar('fpc_version'), TID_I32, 3);
    AddBuiltinIntConst(PChar('fpc_release'), TID_I32, 2);
    AddBuiltinIntConst(PChar('fpc_patch'), TID_I32, 4);
    AddBuiltinIntConst(PChar('fmclosed'), TID_I32, 0);
    AddBuiltinIntConst(PChar('fminput'), TID_I32, 1);
    AddBuiltinIntConst(PChar('fmoutput'), TID_I32, 2);
    AddBuiltinIntConst(PChar('fminout'), TID_I32, 3);
  end
  else
    AddBuiltinIntConst(PChar('maxint'), TID_I64, 9223372036854775807);
  AddBuiltinIntConst(PChar('stdout'), TID_I32, 1);
  AddBuiltinIntConst(PChar('stderr'), TID_I32, 2);
  AddBuiltinIntConst(PChar('vtinteger'), TID_I32, 0);
  AddBuiltinIntConst(PChar('vtboolean'), TID_I32, 1);
  AddBuiltinIntConst(PChar('vtchar'), TID_I32, 2);
  AddBuiltinIntConst(PChar('vtextended'), TID_I32, 3);
  AddBuiltinIntConst(PChar('vtstring'), TID_I32, 4);
  AddBuiltinIntConst(PChar('vtpointer'), TID_I32, 5);
  AddBuiltinIntConst(PChar('vtpchar'), TID_I32, 6);
  AddBuiltinIntConst(PChar('vtobject'), TID_I32, 7);
  AddBuiltinIntConst(PChar('vtint64'), TID_I32, 16);
  AddBuiltinIntConst(PChar('vtansistring'), TID_I32, 20);
  AddBuiltinIntConst(PChar('vtenum'), TID_I32, 24);
  nlBuf[0] := 10; nlBuf[1] := 0;
  AddBuiltinStrConst(PChar('lineending'), PChar(@nlBuf[0]), 1);
  AddBuiltinStrConst(PChar('slinebreak'), PChar(@nlBuf[0]), 1);
  AddBuiltinStrConst(PChar('directoryseparator'), PChar('/'), 1);
  AddBuiltinStrConst(PChar('pathdelim'), PChar('/'), 1);
  AddBuiltinStrConst(PChar('pathseparator'), PChar(':'), 1);
  if IsDefined(PChar('linux')) then
    AddBuiltinStrConst(PChar('targetos'), PChar('linux'), 5)
  else if IsDefined(PChar('freebsd')) then
    AddBuiltinStrConst(PChar('targetos'), PChar('freebsd'), 7)
  else if IsDefined(PChar('windows')) then
    AddBuiltinStrConst(PChar('targetos'), PChar('windows'), 7)
  else
    AddBuiltinStrConst(PChar('targetos'), PChar('macos'), 5);
  if IsDefined(PChar('x86_64')) then
    AddBuiltinStrConst(PChar('targetcpu'), PChar('x86_64'), 6)
  else
    AddBuiltinStrConst(PChar('targetcpu'), PChar('arm64'), 5);
end;

function LookupBuiltinType(canon: PChar): Int32;
begin
  if StrEq(canon, PChar('boolean'))  then Exit(TID_BOOL);
  if StrEq(canon, PChar('boolean8')) then Exit(TID_BOOL);
  if StrEq(canon, PChar('bytebool')) then Exit(TID_U8);
  if StrEq(canon, PChar('boolean16')) then Exit(TID_U16);
  if StrEq(canon, PChar('wordbool')) then Exit(TID_U16);
  if StrEq(canon, PChar('boolean32')) then Exit(TID_U32);
  if StrEq(canon, PChar('longbool')) then Exit(TID_U32);
  if StrEq(canon, PChar('boolean64')) then Exit(TID_U64);
  if StrEq(canon, PChar('qwordbool')) then Exit(TID_U64);
  if StrEq(canon, PChar('char')) or StrEq(canon, PChar('ansichar')) then
  begin
    if UseFpcRt = 1 then Exit(TID_CHAR) else Exit(TID_U8);
  end;
  if StrEq(canon, PChar('widechar')) then Exit(TID_U16);
  if StrEq(canon, PChar('unicodechar')) then Exit(TID_U16);
  if StrEq(canon, PChar('ucs4char')) then Exit(TID_U32);
  if StrEq(canon, PChar('byte'))     then Exit(TID_U8);
  if StrEq(canon, PChar('uint8'))    then Exit(TID_U8);
  if StrEq(canon, PChar('int8'))     then Exit(TID_I8);
  if StrEq(canon, PChar('shortint')) then Exit(TID_I8);
  if StrEq(canon, PChar('int16'))    then Exit(TID_I16);
  if StrEq(canon, PChar('smallint')) then Exit(TID_I16);
  if StrEq(canon, PChar('uint16'))   then Exit(TID_U16);
  if StrEq(canon, PChar('word'))     then Exit(TID_U16);
  if StrEq(canon, PChar('int32'))    then Exit(TID_I32);
  if StrEq(canon, PChar('integer'))  then Exit(TID_I32);
  if StrEq(canon, PChar('longint'))  then Exit(TID_I32);
  if StrEq(canon, PChar('uint32'))   then Exit(TID_U32);
  if StrEq(canon, PChar('cardinal')) then Exit(TID_U32);
  if StrEq(canon, PChar('longword')) then Exit(TID_U32);
  if StrEq(canon, PChar('dword'))    then Exit(TID_U32);
  if StrEq(canon, PChar('ulong'))    then Exit(TID_U32);
  if StrEq(canon, PChar('int64'))    then Exit(TID_I64);
  if StrEq(canon, PChar('int'))      then Exit(TID_I64);
  if StrEq(canon, PChar('nativeint')) then Exit(TID_I64);
  if StrEq(canon, PChar('ptrint'))   then Exit(TID_I64);
  if StrEq(canon, PChar('sizeint'))  then Exit(TID_I64);
  if StrEq(canon, PChar('valsint'))  then Exit(TID_I64);
  if StrEq(canon, PChar('comp'))     then Exit(TID_I64);
  if StrEq(canon, PChar('currency')) then Exit(TID_I64);
  if StrEq(canon, PChar('s64currency')) then Exit(TID_I64);
  if StrEq(canon, PChar('uint64'))   then Exit(TID_U64);
  if StrEq(canon, PChar('uint'))     then Exit(TID_U64);
  if StrEq(canon, PChar('nativeuint')) then Exit(TID_U64);
  if StrEq(canon, PChar('qword'))    then Exit(TID_U64);
  if StrEq(canon, PChar('ptruint'))  then Exit(TID_U64);
  if StrEq(canon, PChar('sizeuint')) then Exit(TID_U64);
  if StrEq(canon, PChar('valuint'))  then Exit(TID_U64);
  if StrEq(canon, PChar('float32'))  then Exit(TID_F32);
  if StrEq(canon, PChar('single'))   then Exit(TID_F32);
  if StrEq(canon, PChar('s32real'))  then Exit(TID_F32);
  if StrEq(canon, PChar('float64'))  then Exit(TID_F64);
  if StrEq(canon, PChar('float'))    then Exit(TID_F64);
  if StrEq(canon, PChar('double'))   then Exit(TID_F64);
  if StrEq(canon, PChar('s64real'))  then Exit(TID_F64);
  if StrEq(canon, PChar('real'))     then Exit(TID_F64);
  if StrEq(canon, PChar('extended')) then Exit(TID_F64);
  if StrEq(canon, PChar('valreal'))  then Exit(TID_F64);
  if StrEq(canon, PChar('pointer'))  then Exit(TID_PTR_VOID);
  if StrEq(canon, PChar('void_pointer')) then Exit(TID_PTR_VOID);
  if StrEq(canon, PChar('tclass'))   then Exit(TID_PTR_VOID);
  if StrEq(canon, PChar('pchar'))    then Exit(TID_PCHAR);
  if StrEq(canon, PChar('pansichar')) then Exit(TID_PCHAR);
  if StrEq(canon, PChar('char_pointer')) then Exit(TID_PCHAR);
  if StrEq(canon, PChar('widechar_pointer')) then Exit(TID_PTR_VOID);
  if StrEq(canon, PChar('pbyte'))    then Exit(TID_PCHAR);
  if StrEq(canon, PChar('string'))   then Exit(TID_STR);
  if StrEq(canon, PChar('ansistring')) then Exit(TID_STR);
  if StrEq(canon, PChar('rawbytestring')) then Exit(TID_STR);
  if StrEq(canon, PChar('utf8string')) then Exit(TID_STR);
  if StrEq(canon, PChar('shortstring')) then Exit(TID_SHORTSTR);
  if StrEq(canon, PChar('unicodestring')) then Exit(TID_USTR);
  if StrEq(canon, PChar('widestring')) then Exit(TID_USTR);
  if StrEq(canon, PChar('file'))     then Exit(TID_FILE);
  if StrEq(canon, PChar('text'))     then Exit(TID_TEXT);
  if StrEq(canon, PChar('textfile')) then Exit(TID_TEXT);
  if StrEq(canon, PChar('tobject'))  then Exit(TID_TOBJECT);
  Result := -1;
end;

function LookupNamedType(canonOff: Int32): Int32;
var
  i, b: Int32;
begin
  b := LookupBuiltinType(PoolAt(canonOff));
  if b >= 0 then Exit(b);
  for i := 15 to TypeCount - 1 do
  begin
    if (Types[i].Kind <> TY_ALIAS_REF) and (Types[i].NameOff >= 0) and OffEq(Types[i].NameOff, canonOff) then
      Exit(i);
  end;
  Result := -1;
end;

function MakePtrType(elemTy: Int32): Int32;
var
  id: Int32;
begin
  id := NewType(TY_PTR);
  Types[id].ElemTy := elemTy;
  Types[id].Size := 8;
  Types[id].Align := 8;
  Types[id].LayoutDone := 1;
  Result := id;
end;

{ ========================================================================= }
{ Parser                                                                    }
{ ========================================================================= }

function CurKind: Int32;
begin
  Result := Tokens[TokPos].Kind;
end;

function CurLine: Int32;
begin
  Result := Tokens[TokPos].Line;
end;

function PeekKind(delta: Int32): Int32;
var
  p: Int32;
begin
  p := TokPos + delta;
  if p >= TokCount then
    Result := TK_EOF
  else
    Result := Tokens[p].Kind;
end;

procedure Advance;
begin
  if TokPos + 1 < TokCount then
    TokPos := TokPos + 1;
end;

function Match(k: Int32): Boolean;
begin
  if CurKind() = k then
  begin
    Advance();
    Result := True;
  end
  else
    Result := False;
end;

procedure Expect(k: Int32; msg: PChar);
begin
  if CurKind() <> k then
    FatalLine(CurLine(), msg);
  Advance();
end;

function ExpectIdent: Int32;
var
  off: Int32;
begin
  if CurKind() <> TK_IDENT then
    FatalLine(CurLine(), PChar('expected identifier'));
  off := Tokens[TokPos].CanonOff;
  Advance();
  Result := off;
end;

function ExpectIdentRaw(var rawOff: Int32): Int32;
var
  off: Int32;
begin
  if CurKind() <> TK_IDENT then
    FatalLine(CurLine(), PChar('expected identifier'));
  off := Tokens[TokPos].CanonOff;
  rawOff := Tokens[TokPos].TextOff;
  Advance();
  Result := off;
end;

function CurIdentIs(s: PChar): Boolean;
begin
  Result := (CurKind() = TK_IDENT) and OffEqStr(Tokens[TokPos].CanonOff, s);
end;

function MatchIdent(s: PChar): Boolean;
begin
  if CurIdentIs(s) then
  begin
    Advance();
    Result := True;
  end
  else
    Result := False;
end;

procedure SkipAttributes;
var
  depth: Int32;
begin
  while CurKind() = TK_LBRACK do
  begin
    Advance();
    depth := 1;
    while (CurKind() <> TK_EOF) and (depth > 0) do
    begin
      if CurKind() = TK_LBRACK then depth := depth + 1
      else if CurKind() = TK_RBRACK then depth := depth - 1;
      Advance();
    end;
  end;
end;

function ParseDottedName(var rawOut: Int32): Int32;
var
  cOff, rOff, nc, nr: Int32;
begin
  cOff := ExpectIdentRaw(rOff);
  while Match(TK_DOT) do
  begin
    nc := ExpectIdentRaw(nr);
    cOff := PoolJoin2(cOff, PChar('.'), nc);
    rOff := PoolJoin2(rOff, PChar('.'), nr);
  end;
  rawOut := rOff;
  Result := cOff;
end;

function FindGenericDef(canonOff: Int32): Int32;
var
  i: Int32;
begin
  for i := 0 to GenericCount - 1 do
  begin
    if OffEq(Generics[i].NameOff, canonOff) then Exit(i);
  end;
  Result := -1;
end;

function PushGenTok(srcIdx: Int32): Int32;
var
  ncap: Int32;
begin
  if GenTokCount >= GenTokCap then
  begin
    ncap := GenTokCap * 2;
    if ncap < 8192 then ncap := 8192;
    GenToks := PToken(c_realloc(Pointer(GenToks), Int64(ncap) * SizeOf(TToken)));
    GenTokCap := ncap;
  end;
  GenToks[GenTokCount] := Tokens[srcIdx];
  GenTokCount := GenTokCount + 1;
  Result := GenTokCount - 1;
end;

function RequestGenSpec(genIdx: Int32; argCount: Int32; a0, a1, a2, a3: Int32): Int32;
var
  mOff, i: Int32;
  args: array[0..3] of Int32;
begin
  args[0] := a0; args[1] := a1; args[2] := a2; args[3] := a3;
  mOff := Generics[genIdx].NameOff;
  for i := 0 to argCount - 1 do
    mOff := PoolJoin2(mOff, PChar('__'), args[i]);
  for i := 0 to GenSpecCount - 1 do
  begin
    if (GenSpecs[i].GenIdx = genIdx) and OffEq(GenSpecs[i].MangledOff, mOff) then
      Exit(mOff);
  end;
  if GenSpecCount >= MAX_SPEC_INST then Fatal(PChar('too many generic specializations'));
  i := GenSpecCount;
  GenSpecCount := GenSpecCount + 1;
  GenSpecs[i].GenIdx := genIdx;
  GenSpecs[i].MangledOff := mOff;
  GenSpecs[i].ArgCount := argCount;
  GenSpecs[i].ArgOffs[0] := a0;
  GenSpecs[i].ArgOffs[1] := a1;
  GenSpecs[i].ArgOffs[2] := a2;
  GenSpecs[i].ArgOffs[3] := a3;
  GenSpecs[i].ArgTys[0] := -1;
  GenSpecs[i].ArgTys[1] := -1;
  GenSpecs[i].ArgTys[2] := -1;
  GenSpecs[i].ArgTys[3] := -1;
  GenSpecs[i].TyId := -1;
  GenSpecs[i].Instantiated := 0;
  Result := mOff;
end;

{ Parse a simple type name for generic arguments or is/as (supports nested generics & unit prefix) }
function ParseSimpleTypeNameOff: Int32;
var
  nm, gIdx, ac: Int32;
  args: array[0..3] of Int32;
begin
  nm := ExpectIdent();
  while Match(TK_DOT) do
    nm := ExpectIdent();
  if CurKind() = TK_LT then
  begin
    gIdx := FindGenericDef(nm);
    if gIdx >= 0 then
    begin
      Advance(); { '<' }
      ac := 0;
      args[0] := -1; args[1] := -1; args[2] := -1; args[3] := -1;
      while (CurKind() <> TK_GT) and (CurKind() <> TK_EOF) do
      begin
        if ac < 4 then
        begin
          args[ac] := ParseSimpleTypeNameOff();
          ac := ac + 1;
        end
        else
          ParseSimpleTypeNameOff();
        if not Match(TK_COMMA) then Break;
      end;
      Expect(TK_GT, PChar('expected ''>'' in generic args'));
      nm := RequestGenSpec(gIdx, ac, args[0], args[1], args[2], args[3]);
    end;
  end;
  Result := nm;
end;

function MakeSimpleTypeRef(canonOff: Int32): Int32;
var
  b, id: Int32;
begin
  b := LookupBuiltinType(PoolAt(canonOff));
  if b >= 0 then Exit(b);
  id := NewType(TY_ALIAS_REF);
  Types[id].NameOff := canonOff;
  Result := id;
end;

function IsLambdaAhead: Boolean;
var
  d, k: Int32;
begin
  if CurKind() <> TK_LPAREN then Exit(False);
  d := 1;
  if PeekKind(d) = TK_RPAREN then
    Exit(PeekKind(d + 1) = TK_ARROW);
  while True do
  begin
    if PeekKind(d) <> TK_IDENT then Exit(False);
    d := d + 1;
    k := PeekKind(d);
    if k = TK_COMMA then
      d := d + 1
    else if k = TK_RPAREN then
      Exit(PeekKind(d + 1) = TK_ARROW)
    else
      Exit(False);
  end;
  Result := False;
end;

function AllocAnonFunc(isFunc: Boolean): Int32;
var
  fIdx: Int32;
  tmp: array[0..31] of Byte;
  n: Int32;
begin
  if FuncCount >= MAX_FUNCS then Fatal(PChar('too many functions'));
  fIdx := FuncCount;
  FuncCount := FuncCount + 1;
  n := c_snprintf(PChar(@tmp[0]), 32, PChar('__anon_%d'), fIdx);
  Funcs[fIdx].NameOff := PoolAddN(PChar(@tmp[0]), Int64(n));
  Funcs[fIdx].MethOff := -1;
  Funcs[fIdx].OwnerOff := -1;
  Funcs[fIdx].LinkOff := -1;
  Funcs[fIdx].EmitNameOff := PoolJoin2(PoolAdd(PChar('bfn_')), PChar(''), Funcs[fIdx].NameOff);
  Funcs[fIdx].FirstParam := -1;
  Funcs[fIdx].LastParam := -1;
  Funcs[fIdx].ParamCount := 0;
  if isFunc then Funcs[fIdx].RetTy := TID_I32 else Funcs[fIdx].RetTy := TID_VOID;
  Funcs[fIdx].FirstLocal := -1;
  Funcs[fIdx].LastLocal := -1;
  Funcs[fIdx].BodyStmt := -1;
  Funcs[fIdx].IsExtern := 0;
  Funcs[fIdx].IsVarargs := 0;
  Funcs[fIdx].IsForward := 0;
  Funcs[fIdx].IsCtor := 0;
  Funcs[fIdx].IsDtor := 0;
  Funcs[fIdx].IsStatic := 0;
  Funcs[fIdx].IsVirtual := 0;
  Funcs[fIdx].IsOverride := 0;
  Funcs[fIdx].IsAbstract := 0;
  Funcs[fIdx].IsOverload := 0;
  Funcs[fIdx].IsClassOp := 0;
  Funcs[fIdx].HasEnv := 1;
  Funcs[fIdx].ParentFunc := CurParseFunc;
  Funcs[fIdx].VSlot := -1;
  Result := fIdx;
end;

{ Expression parser (precedence climbing) }

function ParseExprPrec(minPrec: Int32): Int32;
var
  lhs, rhs, e, op, prec, line, firstArg, lastArg, arg, fieldOff, rExpr, gIdx, ac, fnIdx, pId, sId, tStart, blkDepth: Int32;
  gArgs: array[0..3] of Int32;
  isFnAnon: Boolean;
begin
  line := CurLine();

  { Prefix / Primary }
  if CurKind() = TK_MINUS then
  begin
    Advance();
    rhs := ParseExprPrec(10);
    lhs := NewExpr(EK_UNOP, line);
    Exprs[lhs].Op := UOP_NEG;
    Exprs[lhs].A := rhs;
  end
  else if CurKind() = TK_PLUS then
  begin
    Advance();
    rhs := ParseExprPrec(10);
    lhs := NewExpr(EK_UNOP, line);
    Exprs[lhs].Op := UOP_POS;
    Exprs[lhs].A := rhs;
  end
  else if CurKind() = TK_NOT then
  begin
    Advance();
    rhs := ParseExprPrec(10);
    lhs := NewExpr(EK_UNOP, line);
    Exprs[lhs].Op := UOP_NOT;
    Exprs[lhs].A := rhs;
  end
  else if CurKind() = TK_AT then
  begin
    Advance();
    rhs := ParseExprPrec(10);
    lhs := NewExpr(EK_ADDROF, line);
    Exprs[lhs].A := rhs;
  end
  else if CurKind() = TK_INHERITED then
  begin
    Advance();
    lhs := NewExpr(EK_INHERITED, line);
    if CurKind() = TK_IDENT then
    begin
      Exprs[lhs].CanonOff := Tokens[TokPos].CanonOff;
      Exprs[lhs].TextOff := Tokens[TokPos].TextOff;
      Advance();
      if Match(TK_LPAREN) then
      begin
        firstArg := -1; lastArg := -1;
        if CurKind() <> TK_RPAREN then
        begin
          while True do
          begin
            arg := ParseExprPrec(1);
          if Match(TK_COLON) then
          begin
            ParseExprPrec(1);
            if Match(TK_COLON) then ParseExprPrec(1);
          end;
            if firstArg < 0 then firstArg := arg else Exprs[lastArg].Next := arg;
            lastArg := arg;
            if not Match(TK_COMMA) then Break;
          end;
        end;
        Expect(TK_RPAREN, PChar('expected '')'' after inherited args'));
        Exprs[lhs].B := firstArg;
        Exprs[lhs].Op := 1; { explicit call args }
      end;
    end;
  end
  else if (CurKind() = TK_FUNCTION) or (CurKind() = TK_PROCEDURE) then
  begin
    { Anonymous function/procedure closure: record tokens and defer full body parse }
    isFnAnon := (CurKind() = TK_FUNCTION);
    fnIdx := AllocAnonFunc(isFnAnon);
    tStart := GenTokCount;
    PushGenTok(TokPos); Advance();
    blkDepth := 0;
    while CurKind() <> TK_EOF do
    begin
      if (CurKind() = TK_BEGIN) or (CurKind() = TK_CASE) or (CurKind() = TK_TRY) or (CurKind() = TK_RECORD) then
        blkDepth := blkDepth + 1
      else if CurKind() = TK_END then
      begin
        PushGenTok(TokPos); Advance();
        blkDepth := blkDepth - 1;
        if blkDepth <= 0 then Break;
        Continue;
      end;
      PushGenTok(TokPos); Advance();
    end;
    if DefAnonCount < 128 then
    begin
      DefAnonFunc[DefAnonCount] := fnIdx;
      DefAnonStart[DefAnonCount] := tStart;
      DefAnonLen[DefAnonCount] := GenTokCount - tStart;
      DefAnonCount := DefAnonCount + 1;
    end;
    lhs := NewExpr(EK_ANON_FN, line);
    Exprs[lhs].IVal := Int64(fnIdx);
  end
  else if (CurKind() = TK_LPAREN) and IsLambdaAhead() then
  begin
    { Short lambda: (x) -> expr }
    fnIdx := AllocAnonFunc(True);
    Advance(); { '(' }
    while CurKind() = TK_IDENT do
    begin
      if ParamCount2 >= MAX_PARAMS then Fatal(PChar('too many params'));
      pId := ParamCount2; ParamCount2 := ParamCount2 + 1;
      Params[pId].NameOff := ExpectIdent();
      Params[pId].TyId := TID_I32;
      Params[pId].ByRef := 0;
      Params[pId].DefExpr := -1;
      Params[pId].Next := -1;
      if Funcs[fnIdx].FirstParam < 0 then Funcs[fnIdx].FirstParam := pId
      else Params[Funcs[fnIdx].LastParam].Next := pId;
      Funcs[fnIdx].LastParam := pId;
      Funcs[fnIdx].ParamCount := Funcs[fnIdx].ParamCount + 1;
      if not Match(TK_COMMA) then Break;
    end;
    Expect(TK_RPAREN, PChar('expected '')'' in lambda'));
    Expect(TK_ARROW, PChar('expected ''->'' in lambda'));
    rhs := ParseExprPrec(1);
    sId := NewStmt(SK_EXIT, line);
    Stmts[sId].E1 := rhs;
    Funcs[fnIdx].BodyStmt := sId;
    lhs := NewExpr(EK_ANON_FN, line);
    Exprs[lhs].IVal := Int64(fnIdx);
  end
  else if CurKind() = TK_LPAREN then
  begin
    Advance();
    lhs := ParseExprPrec(1);
    Expect(TK_RPAREN, PChar('expected '')'''));
  end
  else if CurKind() = TK_LBRACK then
  begin
    { Set literal or open/dyn array literal: [e1, e2..e3, ...] }
    Advance();
    firstArg := -1; lastArg := -1;
    if CurKind() <> TK_RBRACK then
    begin
      while True do
      begin
        arg := ParseExprPrec(1);
        if Match(TK_DOTDOT) then
        begin
          rExpr := ParseExprPrec(1);
          e := NewExpr(EK_RANGE, line);
          Exprs[e].A := arg;
          Exprs[e].B := rExpr;
          arg := e;
        end;
        if firstArg < 0 then firstArg := arg else Exprs[lastArg].Next := arg;
        lastArg := arg;
        if not Match(TK_COMMA) then Break;
      end;
    end;
    Expect(TK_RBRACK, PChar('expected '']'' in bracket literal'));
    lhs := NewExpr(EK_BRACKET_LIT, line);
    Exprs[lhs].B := firstArg;
  end
  else if CurKind() = TK_INT then
  begin
    lhs := NewExpr(EK_INT, line);
    Exprs[lhs].IVal := Tokens[TokPos].IVal;
    Exprs[lhs].IsBigU64 := Tokens[TokPos].IsBigU64;
    Advance();
  end
  else if CurKind() = TK_FLOAT then
  begin
    lhs := NewExpr(EK_FLOAT, line);
    Exprs[lhs].TextOff := Tokens[TokPos].TextOff;
    Advance();
  end
  else if CurKind() = TK_STR then
  begin
    lhs := NewExpr(EK_STR, line);
    Exprs[lhs].TextOff := Tokens[TokPos].TextOff;
    Exprs[lhs].IVal := Tokens[TokPos].IVal;
    Advance();
  end
  else if CurKind() = TK_TRUE then
  begin
    lhs := NewExpr(EK_BOOL, line);
    Exprs[lhs].IVal := 1;
    Advance();
  end
  else if CurKind() = TK_FALSE then
  begin
    lhs := NewExpr(EK_BOOL, line);
    Exprs[lhs].IVal := 0;
    Advance();
  end
  else if CurKind() = TK_NIL then
  begin
    lhs := NewExpr(EK_NIL, line);
    Advance();
  end
  else if CurKind() = TK_IDENT then
  begin
    lhs := NewExpr(EK_IDENT, line);
    Exprs[lhs].TextOff := Tokens[TokPos].TextOff;
    Exprs[lhs].CanonOff := Tokens[TokPos].CanonOff;
    Advance();
    { Generic specialization in expression: TBox<Int32> or PickSecond<string> }
    if CurKind() = TK_LT then
    begin
      gIdx := FindGenericDef(Exprs[lhs].CanonOff);
      if gIdx >= 0 then
      begin
        Advance(); { '<' }
        ac := 0;
        gArgs[0] := -1; gArgs[1] := -1; gArgs[2] := -1; gArgs[3] := -1;
        while (CurKind() <> TK_GT) and (CurKind() <> TK_EOF) do
        begin
          if ac < 4 then
          begin
            gArgs[ac] := ParseSimpleTypeNameOff();
            ac := ac + 1;
          end
          else
            ParseSimpleTypeNameOff();
          if not Match(TK_COMMA) then Break;
        end;
        Expect(TK_GT, PChar('expected ''>'' after generic arguments'));
        Exprs[lhs].CanonOff := RequestGenSpec(gIdx, ac, gArgs[0], gArgs[1], gArgs[2], gArgs[3]);
      end;
    end;
  end
  else
  begin
    FatalLine(line, PChar('unexpected token in expression'));
    lhs := -1;
  end;

  { Postfix loop (precedence 11) }
  while True do
  begin
    line := CurLine();
    if CurKind() = TK_LPAREN then
    begin
      Advance();
      firstArg := -1;
      lastArg := -1;
      if CurKind() <> TK_RPAREN then
      begin
        while True do
        begin
          arg := ParseExprPrec(1);
          if Match(TK_COLON) then
          begin
            ParseExprPrec(1);
            if Match(TK_COLON) then ParseExprPrec(1);
          end;
          if firstArg < 0 then firstArg := arg
          else Exprs[lastArg].Next := arg;
          lastArg := arg;
          if not Match(TK_COMMA) then Break;
        end;
      end;
      Expect(TK_RPAREN, PChar('expected '')'' after arguments'));
      e := NewExpr(EK_CALL, line);
      Exprs[e].A := lhs;
      Exprs[e].B := firstArg;
      lhs := e;
    end
    else if CurKind() = TK_DOT then
    begin
      Advance();
      fieldOff := ExpectIdent();
      { Generic method call: list.Map<R>(...) — skip type args if known generic }
      e := NewExpr(EK_FIELD, line);
      Exprs[e].A := lhs;
      Exprs[e].CanonOff := fieldOff;
      lhs := e;
    end
    else if CurKind() = TK_LBRACK then
    begin
      Advance();
      rhs := ParseExprPrec(1);
      while Match(TK_COMMA) do
      begin
        e := NewExpr(EK_INDEX, line);
        Exprs[e].A := lhs;
        Exprs[e].B := rhs;
        lhs := e;
        rhs := ParseExprPrec(1);
      end;
      Expect(TK_RBRACK, PChar('expected '']'''));
      e := NewExpr(EK_INDEX, line);
      Exprs[e].A := lhs;
      Exprs[e].B := rhs;
      lhs := e;
    end
    else if CurKind() = TK_CARET then
    begin
      Advance();
      e := NewExpr(EK_DEREF, line);
      Exprs[e].A := lhs;
      lhs := e;
    end
    else
      Break;
  end;

  { Infix loop }
  while True do
  begin
    if (CurKind() = TK_IS) and (7 >= minPrec) then
    begin
      line := CurLine();
      Advance();
      fieldOff := ParseSimpleTypeNameOff();
      e := NewExpr(EK_IS, line);
      Exprs[e].A := lhs;
      Exprs[e].B := MakeSimpleTypeRef(fieldOff);
      lhs := e;
      Continue;
    end;
    if (CurKind() = TK_AS) and (7 >= minPrec) then
    begin
      line := CurLine();
      Advance();
      fieldOff := ParseSimpleTypeNameOff();
      e := NewExpr(EK_AS, line);
      Exprs[e].A := lhs;
      Exprs[e].B := MakeSimpleTypeRef(fieldOff);
      lhs := e;
      Continue;
    end;

    op := 0;
    prec := 0;
    case CurKind() of
      TK_STARSTAR: begin op := BOP_STARSTAR; prec := 10; end;
      TK_STAR:  begin op := BOP_MUL;  prec := 9; end;
      TK_SLASH: begin op := BOP_FDIV; prec := 9; end;
      TK_DIV:   begin op := BOP_DIV;  prec := 9; end;
      TK_MOD:   begin op := BOP_MOD;  prec := 9; end;
      TK_AND:   begin op := BOP_AND;  prec := 9; end;
      TK_SHL:   begin op := BOP_SHL;  prec := 9; end;
      TK_SHR:   begin op := BOP_SHR;  prec := 9; end;
      TK_PLUS:  begin op := BOP_ADD;  prec := 8; end;
      TK_MINUS: begin op := BOP_SUB;  prec := 8; end;
      TK_OR:    begin op := BOP_OR;   prec := 8; end;
      TK_XOR:   begin op := BOP_XOR;  prec := 8; end;
      TK_SYMDIF: begin op := BOP_SYMDIF; prec := 8; end;
      TK_EQ:    begin op := BOP_EQ;   prec := 7; end;
      TK_NE:    begin op := BOP_NE;   prec := 7; end;
      TK_LT:    begin op := BOP_LT;   prec := 7; end;
      TK_LE:    begin op := BOP_LE;   prec := 7; end;
      TK_GT:    begin op := BOP_GT;   prec := 7; end;
      TK_GE:    begin op := BOP_GE;   prec := 7; end;
      TK_IN:    begin op := BOP_IN;   prec := 7; end;
    else
      prec := 0;
    end;

    if (prec = 0) or (prec < minPrec) then Break;
    line := CurLine();
    Advance();
    rhs := ParseExprPrec(prec + 1);
    e := NewExpr(EK_BINOP, line);
    Exprs[e].Op := op;
    Exprs[e].A := lhs;
    Exprs[e].B := rhs;
    lhs := e;
  end;

  Result := lhs;
end;

function ParseExpr: Int32;
begin
  Result := ParseExprPrec(1);
end;

{ Type expression parser }

procedure ParseRecordBodyInto(tyId: Int32; curUnionId, curArmId: Int32);
var
  nNames, fNameOff, fTyId, fId, i, uId, aId, isVirt, isOvr, isAbs, isStat, isOvl: Int32;
  names: array[0..255] of Int32;
begin
  while (CurKind() <> TK_END) and (CurKind() <> TK_RPAREN) and (CurKind() <> TK_EOF) do
  begin
    SkipAttributes();
    if Match(TK_SEMI) then Continue;
    if (CurKind() = TK_END) or (CurKind() = TK_RPAREN) then Break;
    if MatchIdent(PChar('strict')) then
    begin
      MatchIdent(PChar('private')); MatchIdent(PChar('protected'));
      Continue;
    end;
    if MatchIdent(PChar('private')) or MatchIdent(PChar('public')) or
       MatchIdent(PChar('protected')) or MatchIdent(PChar('published')) then Continue;

    { Variant record part: case [tag:] TagType of val1, val2: (fields...); ... }
    if Match(TK_CASE) then
    begin
      if (CurKind() = TK_IDENT) and (PeekKind(1) = TK_COLON) then
      begin
        fNameOff := ExpectIdent();
        Advance(); { ':' }
        fTyId := ParseTypeExpr();
        if FieldCount >= MAX_FIELDS then Fatal(PChar('too many record fields'));
        fId := FieldCount; FieldCount := FieldCount + 1;
        Fields[fId].NameOff := fNameOff;
        Fields[fId].TyId := fTyId;
        Fields[fId].Offset := 0;
        Fields[fId].UnionId := curUnionId;
        Fields[fId].ArmId := curArmId;
        Fields[fId].Next := -1;
        if Types[tyId].FirstField < 0 then Types[tyId].FirstField := fId
        else Fields[Types[tyId].LastField].Next := fId;
        Types[tyId].LastField := fId;
      end
      else
        ParseTypeExpr();
      Expect(TK_OF, PChar('expected ''of'' in variant record'));
      NextUnionId := NextUnionId + 1;
      uId := NextUnionId;
      aId := 0;
      while (CurKind() <> TK_END) and (CurKind() <> TK_RPAREN) and (CurKind() <> TK_EOF) do
      begin
        if Match(TK_SEMI) then Continue;
        if (CurKind() = TK_END) or (CurKind() = TK_RPAREN) then Break;
        while True do
        begin
          ParseExpr();
          if Match(TK_DOTDOT) then ParseExpr();
          if not Match(TK_COMMA) then Break;
        end;
        Expect(TK_COLON, PChar('expected '':'' in variant arm'));
        Expect(TK_LPAREN, PChar('expected ''('' in variant arm'));
        aId := aId + 1;
        ParseRecordBodyInto(tyId, uId, aId);
        Expect(TK_RPAREN, PChar('expected '')'' in variant arm'));
        Match(TK_SEMI);
      end;
      Break;
    end;

    { class operator / class function / class procedure inside record/object }
    if Match(TK_CLASS) then
    begin
      if MatchIdent(PChar('operator')) then
      begin
        if CurKind() = TK_IDENT then Advance() else Advance();
        SkipParamList();
        Expect(TK_COLON, PChar('expected '':'' in operator header'));
        ParseTypeExpr();
        Expect(TK_SEMI, PChar('expected '';'' in operator header'));
        Continue;
      end;
    end;

    { Method header declarations inside record/object }
    if Match(TK_FUNCTION) then
    begin
      ExpectIdent();
      SkipParamList();
      Expect(TK_COLON, PChar('expected '':'' in method header'));
      ParseTypeExpr();
      Expect(TK_SEMI, PChar('expected '';'' in method header'));
      isVirt := 0; isOvr := 0; isAbs := 0; isStat := 0; isOvl := 0;
      ParseMethodHeaderDirectives(isVirt, isOvr, isAbs, isStat, isOvl);
      Continue;
    end;
    if Match(TK_PROCEDURE) or Match(TK_CONSTRUCTOR) or Match(TK_DESTRUCTOR) then
    begin
      ExpectIdent();
      SkipParamList();
      Expect(TK_SEMI, PChar('expected '';'' in method header'));
      isVirt := 0; isOvr := 0; isAbs := 0; isStat := 0; isOvl := 0;
      ParseMethodHeaderDirectives(isVirt, isOvr, isAbs, isStat, isOvl);
      Continue;
    end;

    { Property inside record/object }
    if Match(TK_PROPERTY) then
    begin
      if PropCount >= MAX_PROPS then Fatal(PChar('too many properties'));
      fId := PropCount; PropCount := PropCount + 1;
      Props[fId].NameOff := ExpectIdent();
      Props[fId].IdxTyId := -1;
      Props[fId].ReadOff := -1;
      Props[fId].WriteOff := -1;
      Props[fId].IsDefault := 0;
      Props[fId].Next := -1;
      if Match(TK_LBRACK) then
      begin
        ExpectIdent();
        while Match(TK_COMMA) do ExpectIdent();
        Expect(TK_COLON, PChar('expected '':'' in indexed property'));
        Props[fId].IdxTyId := ParseTypeExpr();
        Expect(TK_RBRACK, PChar('expected '']'' in indexed property'));
      end;
      Expect(TK_COLON, PChar('expected '':'' in property'));
      Props[fId].TyId := ParseTypeExpr();
      while (CurKind() <> TK_SEMI) and (CurKind() <> TK_EOF) do
      begin
        if MatchIdent(PChar('read')) then Props[fId].ReadOff := ExpectIdent()
        else if MatchIdent(PChar('write')) then Props[fId].WriteOff := ExpectIdent()
        else if MatchIdent(PChar('default')) then
        begin
          Props[fId].IsDefault := 1;
          if CurKind() <> TK_SEMI then ParseExpr();
        end
        else Advance();
      end;
      Expect(TK_SEMI, PChar('expected '';'' after property'));
      if MatchIdent(PChar('default')) then
      begin
        Props[fId].IsDefault := 1;
        Expect(TK_SEMI, PChar('expected '';'' after default'));
      end;
      if Types[tyId].FirstProp < 0 then Types[tyId].FirstProp := fId
      else Props[Types[tyId].LastProp].Next := fId;
      Types[tyId].LastProp := fId;
      Continue;
    end;

    nNames := 0;
    while True do
    begin
      fNameOff := ExpectIdent();
      if nNames < 256 then
      begin
        names[nNames] := fNameOff;
        nNames := nNames + 1;
      end;
      if not Match(TK_COMMA) then Break;
    end;
    Expect(TK_COLON, PChar('expected '':'' in record field'));
    fTyId := ParseTypeExpr();
    if (CurKind() <> TK_END) and (CurKind() <> TK_RPAREN) then
      Expect(TK_SEMI, PChar('expected '';'' after record field'));

    for i := 0 to nNames - 1 do
    begin
      if FieldCount >= MAX_FIELDS then Fatal(PChar('too many record fields'));
      fId := FieldCount;
      FieldCount := FieldCount + 1;
      Fields[fId].NameOff := names[i];
      Fields[fId].TyId := fTyId;
      Fields[fId].Offset := 0;
      Fields[fId].UnionId := curUnionId;
      Fields[fId].ArmId := curArmId;
      Fields[fId].Next := -1;
      if Types[tyId].FirstField < 0 then Types[tyId].FirstField := fId
      else Fields[Types[tyId].LastField].Next := fId;
      Types[tyId].LastField := fId;
    end;
  end;
end;

function ParseTypeExpr: Int32;
var
  id, loE, hiE, elemT, nameOff, b, gIdx, ac, isRef, isFunc, byRef, nNames, i, pId, pTy, isPacked, nDims, di, savedPos: Int32;
  gArgs: array[0..3] of Int32;
  pNames: array[0..31] of Int32;
  dimLo: array[0..7] of Int32;
  dimHi: array[0..7] of Int32;
  dimTy: array[0..7] of Int32;
begin
  Match(TK_TYPE);
  if Match(TK_CARET) then
  begin
    elemT := ParseTypeExpr();
    id := NewType(TY_PTR);
    Types[id].ElemTy := elemT;
    Types[id].Size := 8;
    Types[id].Align := 8;
    Result := id;
    Exit;
  end;

  isPacked := 0;
  if Match(TK_PACKED) or Match(TK_BITPACKED) then
    isPacked := 1;

  if Match(TK_FILE) then
  begin
    if Match(TK_OF) then ParseTypeExpr();
    Result := TID_FILE;
    Exit;
  end;

  if Match(TK_CLASS) then
  begin
    Expect(TK_OF, PChar('expected ''of'' after class in type expression'));
    elemT := ParseTypeExpr();
    id := NewType(TY_CLASSREF);
    Types[id].ElemTy := elemT;
    Types[id].Size := 8;
    Types[id].Align := 8;
    Result := id;
    Exit;
  end;

  if Match(TK_RECORD) then
  begin
    id := NewType(TY_RECORD);
    Types[id].IsPacked := isPacked;
    ParseRecordBodyInto(id, 0, 0);
    Expect(TK_END, PChar('expected ''end'' in inline record'));
    Result := id;
    Exit;
  end;

  if Match(TK_SET) then
  begin
    Expect(TK_OF, PChar('expected ''of'' after set'));
    elemT := ParseTypeExpr();
    id := NewType(TY_SET);
    Types[id].ElemTy := elemT;
    Types[id].Size := 8;
    Types[id].Align := 8;
    Types[id].SetBytes := 8;
    Result := id;
    Exit;
  end;

  { Procedural / method pointer / closure type }
  isRef := 0;
  if CurIdentIs(PChar('reference')) and (PeekKind(1) = TK_TO) then
  begin
    Advance(); Advance(); { 'reference' 'to' }
    isRef := 1;
  end;
  if (isRef = 1) or (CurKind() = TK_FUNCTION) or (CurKind() = TK_PROCEDURE) then
  begin
    isFunc := 0;
    if Match(TK_FUNCTION) then isFunc := 1
    else Expect(TK_PROCEDURE, PChar('expected function or procedure in procedural type'));
    if isRef = 1 then id := NewType(TY_CLOSURE)
    else id := NewType(TY_FUNCPTR);
    Types[id].ElemTy := TID_VOID;
    if Match(TK_LPAREN) then
    begin
      if CurKind() <> TK_RPAREN then
      begin
        while True do
        begin
          byRef := 0;
          if Match(TK_VAR) or Match(TK_OUT) or MatchIdent(PChar('constref')) then byRef := 1
          else Match(TK_CONST);
          nNames := 0;
          while True do
          begin
            if nNames < 32 then begin pNames[nNames] := ExpectIdent(); nNames := nNames + 1; end
            else ExpectIdent();
            if not Match(TK_COMMA) then Break;
          end;
          if Match(TK_COLON) then pTy := ParseTypeExpr() else pTy := TID_PTR_VOID;
          for i := 0 to nNames - 1 do
          begin
            if ParamCount2 >= MAX_PARAMS then Fatal(PChar('too many params'));
            pId := ParamCount2; ParamCount2 := ParamCount2 + 1;
            Params[pId].NameOff := pNames[i];
            Params[pId].TyId := pTy;
            Params[pId].ByRef := byRef;
            Params[pId].DefExpr := -1;
            Params[pId].Next := -1;
            if Types[id].FirstParam < 0 then Types[id].FirstParam := pId
            else Params[Types[id].LastParam].Next := pId;
            Types[id].LastParam := pId;
            Types[id].ParamCount := Types[id].ParamCount + 1;
          end;
          if not Match(TK_SEMI) then Break;
          if CurKind() = TK_RPAREN then Break;
        end;
      end;
      Expect(TK_RPAREN, PChar('expected '')'' in procedural type'));
    end;
    if isFunc = 1 then
    begin
      Expect(TK_COLON, PChar('expected '':'' in function type'));
      Types[id].ElemTy := ParseTypeExpr();
    end;
    if (isRef = 0) and Match(TK_OF) then
    begin
      if not Match(TK_OBJECT) then MatchIdent(PChar('object'));
      Types[id].Kind := TY_METHPTR;
    end
    else if (isRef = 0) and Match(TK_IS) then
    begin
      MatchIdent(PChar('nested'));
      Types[id].Kind := TY_CLOSURE;
    end;
    while True do
    begin
      if CurKind() = TK_SEMI then
      begin
        if (PeekKind(1) = TK_IDENT) and
           (OffEqStr(Tokens[TokPos + 1].CanonOff, PChar('cdecl')) or
            OffEqStr(Tokens[TokPos + 1].CanonOff, PChar('stdcall')) or
            OffEqStr(Tokens[TokPos + 1].CanonOff, PChar('register')) or
            OffEqStr(Tokens[TokPos + 1].CanonOff, PChar('pascal')) or
            OffEqStr(Tokens[TokPos + 1].CanonOff, PChar('noreturn'))) then
        begin
          Advance(); Advance();
          Continue;
        end;
      end
      else if MatchIdent(PChar('cdecl')) or MatchIdent(PChar('stdcall')) or
              MatchIdent(PChar('register')) or MatchIdent(PChar('pascal')) or
              MatchIdent(PChar('noreturn')) then
        Continue;
      Break;
    end;
    if (Types[id].Kind = TY_CLOSURE) or (Types[id].Kind = TY_METHPTR) then
    begin
      Types[id].Size := 16; Types[id].Align := 8;
    end
    else
    begin
      Types[id].Size := 8; Types[id].Align := 8;
    end;
    Result := id;
    Exit;
  end;

  if Match(TK_ARRAY) then
  begin
    if Match(TK_LBRACK) then
    begin
      nDims := 0;
      while True do
      begin
        loE := ParseExpr();
        hiE := -1;
        pTy := -1;
        if Match(TK_DOTDOT) then
          hiE := ParseExpr()
        else if Exprs[loE].Kind = EK_IDENT then
        begin
          b := LookupBuiltinType(PoolAt(Exprs[loE].CanonOff));
          if b >= 0 then pTy := b
          else
          begin
            pTy := NewType(TY_ALIAS_REF);
            Types[pTy].NameOff := Exprs[loE].CanonOff;
          end;
          loE := -1;
        end;
        if nDims < 8 then
        begin
          dimLo[nDims] := loE;
          dimHi[nDims] := hiE;
          dimTy[nDims] := pTy;
          nDims := nDims + 1;
        end;
        if not Match(TK_COMMA) then Break;
      end;
      Expect(TK_RBRACK, PChar('expected '']'' in array type'));
      Expect(TK_OF, PChar('expected ''of'' in array type'));
      elemT := ParseTypeExpr();
      for di := nDims - 1 downto 0 do
      begin
        id := NewType(TY_ARRAY);
        Types[id].ElemTy := elemT;
        Types[id].LoExpr := dimLo[di];
        Types[id].HiExpr := dimHi[di];
        Types[id].ParentTy := dimTy[di];
        Types[id].IsPacked := isPacked;
        elemT := id;
      end;
      Result := elemT;
      Exit;
    end
    else
    begin
      Expect(TK_OF, PChar('expected ''of'' in dynamic array type'));
      if Match(TK_CONST) then
        elemT := TID_PTR_VOID
      else
        elemT := ParseTypeExpr();
      if (UseBlaiseRt = 1) or (UseFpcRt = 1) then
      begin
        id := NewType(TY_DYNARR);
        Types[id].ElemTy := elemT;
        Types[id].Size := 8;
        Types[id].Align := 8;
      end
      else
      begin
        id := NewType(TY_SLICE);
        Types[id].ElemTy := elemT;
        Types[id].Size := 16;
        Types[id].Align := 8;
      end;
      Result := id;
      Exit;
    end;
  end;

  if Match(TK_LPAREN) then
  begin
    id := NewType(TY_ENUM);
    Types[id].Size := 4; Types[id].Align := 4; Types[id].LayoutDone := 1;
    pId := -1;
    while (CurKind() <> TK_RPAREN) and (CurKind() <> TK_EOF) do
    begin
      nameOff := ExpectIdent();
      loE := -1;
      if Match(TK_EQ) or Match(TK_ASSIGN) then loE := ParseExpr();
      if ConstCount >= MAX_CONSTS then Fatal(PChar('too many constants'));
      ac := ConstCount; ConstCount := ConstCount + 1;
      Consts[ac].NameOff := nameOff;
      Consts[ac].TyId := id;
      Consts[ac].ExprId := loE;
      Consts[ac].ValKind := 0;
      Consts[ac].IVal := Int64(pId);
      Consts[ac].StrOff := -1;
      Consts[ac].StrLen := 0;
      Consts[ac].GlobalIdx := -1;
      Consts[ac].Resolved := 0;
      Consts[ac].UnitIdx := CurUnitIdx;
      Consts[ac].IsPrivate := 1 - InUnitInterface;
      pId := ac;
      if not Match(TK_COMMA) then Break;
    end;
    Expect(TK_RPAREN, PChar('expected '')'' in inline enum'));
    Result := id;
    Exit;
  end;

  if (CurKind() = TK_INT) or (CurKind() = TK_MINUS) or (CurKind() = TK_PLUS) or (CurKind() = TK_STR) or
     ((CurKind() = TK_IDENT) and ((PeekKind(1) = TK_DOTDOT) or (PeekKind(1) = TK_LPAREN) or
      (PeekKind(1) = TK_PLUS) or (PeekKind(1) = TK_MINUS))) then
  begin
    savedPos := TokPos;
    loE := ParseExprPrec(8);
    if Match(TK_DOTDOT) then
    begin
      hiE := ParseExprPrec(8);
      id := NewType(TY_SUBRANGE);
      Types[id].LoExpr := loE;
      Types[id].HiExpr := hiE;
      Types[id].ElemTy := TID_I32;
      Result := id;
      Exit;
    end;
    TokPos := savedPos;
  end;

  nameOff := ExpectIdent();
  if (OffEqStr(nameOff, PChar('string')) or OffEqStr(nameOff, PChar('shortstring'))) and Match(TK_LBRACK) then
  begin
    hiE := ParseExpr();
    Expect(TK_RBRACK, PChar('expected '']'' in string[N]'));
    id := NewType(TY_SHORTSTR);
    Types[id].HiExpr := hiE;
    Types[id].ElemTy := 255;
    Types[id].Size := 256;
    Types[id].Align := 1;
    Result := id;
    Exit;
  end;
  while Match(TK_DOT) do
    nameOff := ExpectIdent();

  { Generic specialization in type position: TList<Int32>, TDictionary<string, Int> }
  if CurKind() = TK_LT then
  begin
    gIdx := FindGenericDef(nameOff);
    if gIdx >= 0 then
    begin
      Advance();
      ac := 0;
      gArgs[0] := -1; gArgs[1] := -1; gArgs[2] := -1; gArgs[3] := -1;
      while (CurKind() <> TK_GT) and (CurKind() <> TK_EOF) do
      begin
        if ac < 4 then
        begin
          gArgs[ac] := ParseSimpleTypeNameOff();
          ac := ac + 1;
        end
        else
          ParseSimpleTypeNameOff();
        if not Match(TK_COMMA) then Break;
      end;
      Expect(TK_GT, PChar('expected ''>'' in generic type'));
      nameOff := RequestGenSpec(gIdx, ac, gArgs[0], gArgs[1], gArgs[2], gArgs[3]);
    end;
  end;

  b := LookupBuiltinType(PoolAt(nameOff));
  if b >= 0 then
  begin
    Result := b;
    Exit;
  end;

  { Check local types declared inside current function first }
  if CurParseFunc >= 0 then
  begin
    for id := TypeCount - 1 downto 15 do
    begin
      if (Types[id].OwnerFunc = CurParseFunc) and (Types[id].NameOff >= 0) and
         OffEq(Types[id].NameOff, nameOff) and
         ((Types[id].Kind <> TY_ALIAS_REF) or (Types[id].ElemTy >= 0)) then
        Exit(id);
    end;
  end;

  id := NewType(TY_ALIAS_REF);
  Types[id].NameOff := nameOff;
  Result := id;
end;

{ Statement parser }

function ParseStmtList(stopKind1, stopKind2: Int32): Int32;
var
  blk, firstS, lastS, s: Int32;
begin
  blk := NewStmt(SK_BLOCK, CurLine());
  firstS := -1;
  lastS := -1;
  while (CurKind() <> TK_EOF) and (CurKind() <> stopKind1) and (CurKind() <> stopKind2) do
  begin
    if Match(TK_SEMI) then Continue;
    s := ParseStmt();
    if firstS < 0 then firstS := s
    else Stmts[lastS].Next := s;
    lastS := s;
    if (CurKind() = stopKind1) or (CurKind() = stopKind2) then Break;
    if not Match(TK_SEMI) then Break;
  end;
  Stmts[blk].S1 := firstS;
  Result := blk;
end;

function ParseCompound: Int32;
var
  blk: Int32;
begin
  Expect(TK_BEGIN, PChar('expected ''begin'''));
  blk := ParseStmtList(TK_END, TK_EOF);
  Expect(TK_END, PChar('expected ''end'''));
  Result := blk;
end;

function ParseStmt: Int32;
var
  s, line, cond, e1, e2, body, elseS, varOff, firstArm, lastArm, arm, firstPat, lastPat, pat, loE, hiE, tyId: Int32;
begin
  line := CurLine();

  if (CurKind() = TK_ELSE) or (CurKind() = TK_END) or (CurKind() = TK_SEMI) or
     (CurKind() = TK_UNTIL) or (CurKind() = TK_EXCEPT) or (CurKind() = TK_FINALLY) then
  begin
    Result := NewStmt(SK_NOP, line);
    Exit;
  end;

  if CurKind() = TK_BEGIN then
  begin
    Result := ParseCompound();
    Exit;
  end;

  { Inline variable declaration: var x: T := expr; or var x := expr; }
  if Match(TK_VAR) then
  begin
    varOff := ExpectIdent();
    tyId := -1;
    if Match(TK_COLON) then
      tyId := ParseTypeExpr();
    e1 := -1;
    if Match(TK_ASSIGN) then
      e1 := ParseExpr();
    s := NewStmt(SK_VAR_DECL, line);
    Stmts[s].NameOff := varOff;
    Stmts[s].Flag := tyId;
    Stmts[s].E1 := e1;
    Result := s;
    Exit;
  end;

  if Match(TK_IF) then
  begin
    cond := ParseExpr();
    Expect(TK_THEN, PChar('expected ''then'''));
    body := ParseStmt();
    elseS := -1;
    if Match(TK_ELSE) then
      elseS := ParseStmt();
    s := NewStmt(SK_IF, line);
    Stmts[s].E1 := cond;
    Stmts[s].S1 := body;
    Stmts[s].S2 := elseS;
    Result := s;
    Exit;
  end;

  if Match(TK_WHILE) then
  begin
    cond := ParseExpr();
    Expect(TK_DO, PChar('expected ''do'''));
    body := ParseStmt();
    s := NewStmt(SK_WHILE, line);
    Stmts[s].E1 := cond;
    Stmts[s].S1 := body;
    Result := s;
    Exit;
  end;

  if Match(TK_REPEAT) then
  begin
    body := ParseStmtList(TK_UNTIL, TK_EOF);
    Expect(TK_UNTIL, PChar('expected ''until'''));
    cond := ParseExpr();
    s := NewStmt(SK_REPEAT, line);
    Stmts[s].S1 := body;
    Stmts[s].E1 := cond;
    Result := s;
    Exit;
  end;

  if Match(TK_FOR) then
  begin
    if Match(TK_VAR) then begin end; { optional inline var in for }
    varOff := ExpectIdent();
    if Match(TK_IN) then
    begin
      e1 := ParseExpr();
      Expect(TK_DO, PChar('expected ''do'' in for-in loop'));
      body := ParseStmt();
      s := NewStmt(SK_FORIN, line);
      Stmts[s].NameOff := varOff;
      Stmts[s].E1 := e1;
      Stmts[s].S1 := body;
      Result := s;
      Exit;
    end;
    Expect(TK_ASSIGN, PChar('expected '':='' in for loop'));
    e1 := ParseExpr();
    s := NewStmt(SK_FOR, line);
    Stmts[s].NameOff := varOff;
    Stmts[s].E1 := e1;
    if Match(TK_TO) then
      Stmts[s].Flag := 0
    else if Match(TK_DOWNTO) then
      Stmts[s].Flag := 1
    else
      FatalLine(CurLine(), PChar('expected ''to'' or ''downto'''));
    Stmts[s].E2 := ParseExpr();
    Expect(TK_DO, PChar('expected ''do'' in for loop'));
    Stmts[s].S1 := ParseStmt();
    Result := s;
    Exit;
  end;

  if Match(TK_TRY) then
  begin
    body := ParseStmtList(TK_FINALLY, TK_EXCEPT);
    if Match(TK_FINALLY) then
    begin
      elseS := ParseStmtList(TK_END, TK_EOF);
      Expect(TK_END, PChar('expected ''end'' after finally'));
      s := NewStmt(SK_TRY_FIN, line);
      Stmts[s].S1 := body;
      Stmts[s].S2 := elseS;
      Result := s;
      Exit;
    end
    else if Match(TK_EXCEPT) then
    begin
      firstArm := -1; lastArm := -1; elseS := -1;
      if CurIdentIs(PChar('on')) then
      begin
        while CurIdentIs(PChar('on')) do
        begin
          Advance(); { 'on' }
          varOff := -1;
          if PeekKind(1) = TK_COLON then
          begin
            varOff := ExpectIdent();
            Expect(TK_COLON, PChar('expected '':'' in on clause'));
          end;
          tyId := ParseTypeExpr();
          Expect(TK_DO, PChar('expected ''do'' in on clause'));
          arm := NewStmt(SK_EXC_ARM, CurLine());
          Stmts[arm].NameOff := varOff;
          Stmts[arm].Flag := tyId;
          Stmts[arm].S1 := ParseStmt();
          Match(TK_SEMI);
          if firstArm < 0 then firstArm := arm else Stmts[lastArm].Next := arm;
          lastArm := arm;
        end;
        if Match(TK_ELSE) then
          elseS := ParseStmtList(TK_END, TK_EOF);
      end
      else
        elseS := ParseStmtList(TK_END, TK_EOF);
      Expect(TK_END, PChar('expected ''end'' after except'));
      s := NewStmt(SK_TRY_EXC, line);
      Stmts[s].S1 := body;
      Stmts[s].S2 := firstArm;
      Stmts[s].E1 := elseS;
      Result := s;
      Exit;
    end
    else
      FatalLine(CurLine(), PChar('expected ''finally'' or ''except'''));
  end;

  if Match(TK_RAISE) then
  begin
    s := NewStmt(SK_RAISE, line);
    if (CurKind() <> TK_SEMI) and (CurKind() <> TK_END) and (CurKind() <> TK_ELSE) and (CurKind() <> TK_EXCEPT) and (CurKind() <> TK_FINALLY) then
    begin
      Stmts[s].E1 := ParseExpr();
      if MatchIdent(PChar('at')) then
      begin
        ParseExpr();
        if Match(TK_COMMA) then ParseExpr();
      end;
    end;
    Result := s;
    Exit;
  end;

  if Match(TK_WITH) then
  begin
    e1 := ParseExpr();
    s := NewStmt(SK_WITH, line);
    Stmts[s].E1 := e1;
    arm := s;
    while Match(TK_COMMA) do
    begin
      e2 := ParseExpr();
      pat := NewStmt(SK_WITH, line);
      Stmts[pat].E1 := e2;
      Stmts[arm].S1 := pat;
      arm := pat;
    end;
    Expect(TK_DO, PChar('expected ''do'' in with'));
    body := ParseStmt();
    Stmts[arm].S1 := body;
    Result := s;
    Exit;
  end;

  if Match(TK_GOTO) then
  begin
    s := NewStmt(SK_GOTO, line);
    if CurKind() = TK_INT then
    begin
      Stmts[s].NameOff := PoolAdd(PChar('__lbl'));
      Stmts[s].Flag := Int32(Tokens[TokPos].IVal);
      Advance();
    end
    else
    begin
      Stmts[s].NameOff := ExpectIdent();
      Stmts[s].Flag := -1;
    end;
    Result := s;
    Exit;
  end;

  if (UseFpcRt = 1) and ((CurKind() = TK_IDENT) or (CurKind() = TK_INT)) and (PeekKind(1) = TK_COLON) then
  begin
    s := NewStmt(SK_LABEL, line);
    if CurKind() = TK_INT then
    begin
      Stmts[s].NameOff := PoolAdd(PChar('__lbl'));
      Stmts[s].Flag := Int32(Tokens[TokPos].IVal);
      Advance();
    end
    else
    begin
      Stmts[s].NameOff := ExpectIdent();
      Stmts[s].Flag := -1;
    end;
    Advance(); { ':' }
    Stmts[s].S1 := ParseStmt();
    Result := s;
    Exit;
  end;

  if Match(TK_CASE) then
  begin
    e1 := ParseExpr();
    Expect(TK_OF, PChar('expected ''of'' in case'));
    firstArm := -1;
    lastArm := -1;
    while (CurKind() <> TK_END) and (CurKind() <> TK_ELSE) and (CurKind() <> TK_OTHERWISE) and (CurKind() <> TK_EOF) do
    begin
      if Match(TK_SEMI) then Continue;
      firstPat := -1;
      lastPat := -1;
      while True do
      begin
        loE := ParseExpr();
        hiE := -1;
        if Match(TK_DOTDOT) then
          hiE := ParseExpr();
        if CasePatCount >= MAX_CASE_PATS then FatalLine(CurLine(), PChar('too many case patterns'));
        pat := CasePatCount;
        CasePatCount := CasePatCount + 1;
        CasePats[pat].LoExpr := loE;
        CasePats[pat].HiExpr := hiE;
        CasePats[pat].Next := -1;
        if firstPat < 0 then firstPat := pat
        else CasePats[lastPat].Next := pat;
        lastPat := pat;
        if not Match(TK_COMMA) then Break;
      end;
      Expect(TK_COLON, PChar('expected '':'' in case arm'));
      if (CurKind() = TK_SEMI) or (CurKind() = TK_END) or (CurKind() = TK_ELSE) or (CurKind() = TK_OTHERWISE) then
        body := NewStmt(SK_NOP, CurLine())
      else
        body := ParseStmt();
      Match(TK_SEMI);
      if CaseArmCount >= MAX_CASE_ARMS then FatalLine(CurLine(), PChar('too many case arms'));
      arm := CaseArmCount;
      CaseArmCount := CaseArmCount + 1;
      CaseArms[arm].FirstPat := firstPat;
      CaseArms[arm].BodyStmt := body;
      CaseArms[arm].Next := -1;
      if firstArm < 0 then firstArm := arm
      else CaseArms[lastArm].Next := arm;
      lastArm := arm;
    end;
    elseS := -1;
    if Match(TK_ELSE) or Match(TK_OTHERWISE) then
      elseS := ParseStmtList(TK_END, TK_EOF);
    Expect(TK_END, PChar('expected ''end'' in case'));
    s := NewStmt(SK_CASE, line);
    Stmts[s].E1 := e1;
    Stmts[s].S1 := firstArm;
    Stmts[s].S2 := elseS;
    Result := s;
    Exit;
  end;

  if Match(TK_BREAK) then
  begin
    Result := NewStmt(SK_BREAK, line);
    Exit;
  end;

  if Match(TK_CONTINUE) then
  begin
    Result := NewStmt(SK_CONTINUE, line);
    Exit;
  end;

  if Match(TK_EXIT) then
  begin
    s := NewStmt(SK_EXIT, line);
    if Match(TK_LPAREN) then
    begin
      Stmts[s].E1 := ParseExpr();
      Expect(TK_RPAREN, PChar('expected '')'' after exit value'));
    end;
    Result := s;
    Exit;
  end;

  e1 := ParseExpr();
  if Match(TK_ASSIGN) then
  begin
    e2 := ParseExpr();
    s := NewStmt(SK_ASSIGN, line);
    Stmts[s].E1 := e1;
    Stmts[s].E2 := e2;
    Result := s;
  end
  else
  begin
    s := NewStmt(SK_EXPR, line);
    Stmts[s].E1 := e1;
    Result := s;
  end;
end;

{ Declaration parsers }

procedure SkipParamList;
var
  depth: Int32;
begin
  if not Match(TK_LPAREN) then Exit;
  depth := 1;
  while (CurKind() <> TK_EOF) and (depth > 0) do
  begin
    if CurKind() = TK_LPAREN then depth := depth + 1
    else if CurKind() = TK_RPAREN then depth := depth - 1;
    Advance();
  end;
end;

function ParseMethodHeaderDirectives(var isVirt, isOvr, isAbs, isStat, isOvl: Int32): Boolean;
var
  any: Boolean;
begin
  any := False;
  while True do
  begin
    if MatchIdent(PChar('virtual')) then begin isVirt := 1; Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('override')) then begin isOvr := 1; Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('abstract')) then begin isAbs := 1; Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('reintroduce')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('overload')) then begin isOvl := 1; Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('static')) then begin isStat := 1; Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('inline')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('cdecl')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('stdcall')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('register')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('pascal')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('noreturn')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('nostackframe')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('compilerproc')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('platform')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('unimplemented')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('dynamic')) then begin isVirt := 1; Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('final')) then begin Match(TK_SEMI); any := True; end
    else if MatchIdent(PChar('deprecated')) then
    begin
      if CurKind() = TK_STR then Advance();
      Match(TK_SEMI); any := True;
    end
    else Break;
  end;
  Result := any;
end;

procedure ParseParamListInto(var firstP, lastP, pCount: Int32);
var
  byRef, nNames, tyId, defE, i, pId: Int32;
  names: array[0..255] of Int32;
begin
  if not Match(TK_LPAREN) then Exit;
  if CurKind() <> TK_RPAREN then
  begin
    while True do
    begin
      byRef := 0;
      if Match(TK_VAR) or Match(TK_OUT) or MatchIdent(PChar('constref')) then byRef := 1
      else Match(TK_CONST);
      nNames := 0;
      while True do
      begin
        if nNames < 256 then begin names[nNames] := ExpectIdent(); nNames := nNames + 1; end
        else ExpectIdent();
        if not Match(TK_COMMA) then Break;
      end;
      if Match(TK_COLON) then
        tyId := ParseTypeExpr()
      else
      begin
        tyId := TID_PTR_VOID;
        byRef := 1;
      end;
      defE := -1;
      if Match(TK_EQ) then
        defE := ParseExpr();
      for i := 0 to nNames - 1 do
      begin
        if ParamCount2 >= MAX_PARAMS then Fatal(PChar('too many params'));
        pId := ParamCount2; ParamCount2 := ParamCount2 + 1;
        Params[pId].NameOff := names[i];
        Params[pId].TyId := tyId;
        Params[pId].ByRef := byRef;
        Params[pId].DefExpr := defE;
        Params[pId].Next := -1;
        if firstP < 0 then firstP := pId else Params[lastP].Next := pId;
        lastP := pId;
        pCount := pCount + 1;
      end;
      if not Match(TK_SEMI) then Break;
    end;
  end;
  Expect(TK_RPAREN, PChar('expected '')'' in parameter list'));
end;

function FindExistingTypeSlot(nameOff: Int32): Int32;
var
  i: Int32;
begin
  for i := 16 to TypeCount - 1 do
  begin
    if (Types[i].NameOff >= 0) and OffEq(Types[i].NameOff, nameOff) and (Types[i].IsForwardDecl = 1) then
      Exit(i);
  end;
  Result := -1;
end;

procedure ParseTypeSection;
var
  nameOff, rawOff, tyId, isPacked, fNameOff, fTyId, fId, i, nNames, itemOff, valE: Int32;
  names: array[0..255] of Int32;
  cId, prevVal, gIdx, pCnt, tStart, blkDepth, mKind, isStat, isVirt, isOvr, isAbs, isOvl: Int32;
  vmId, pId, prId, pFirst, pLast, pNum, retT, baseOff, impId, fSlot, gStartTok: Int32;
  isVis, isClassMeth: Boolean;
begin
  while True do
  begin
    SkipAttributes();
    if CurKind() <> TK_IDENT then Break;
    if (UseFpcRt = 1) and (CurIdentIs(PChar('operator')) or CurIdentIs(PChar('private')) or
       CurIdentIs(PChar('public')) or CurIdentIs(PChar('protected')) or
       CurIdentIs(PChar('published')) or CurIdentIs(PChar('strict'))) then Break;
    if (PeekKind(1) <> TK_EQ) and (PeekKind(1) <> TK_LT) then Break;
    gStartTok := TokPos;
    nameOff := ExpectIdentRaw(rawOff);

    { Generic type declaration: TBox<T> = class/record/interface/reference to ... }
    if Match(TK_LT) then
    begin
      gIdx := FindGenericDef(nameOff);
      if gIdx < 0 then
      begin
        if GenericCount >= MAX_GENERICS then Fatal(PChar('too many generic defs'));
        gIdx := GenericCount;
        GenericCount := GenericCount + 1;
        Generics[gIdx].NameOff := nameOff;
        Generics[gIdx].Kind := 0;
        Generics[gIdx].ParamCount := 0;
        Generics[gIdx].MethodCount := 0;
        Generics[gIdx].TokStart := 0;
        Generics[gIdx].TokLen := 0;
      end;
      pCnt := 0;
      while (CurKind() <> TK_GT) and (CurKind() <> TK_EOF) do
      begin
        itemOff := ExpectIdent();
        if Match(TK_COLON) then
        begin
          { Skip generic constraint: e.g. T: class or T: IComparable }
          while (CurKind() <> TK_COMMA) and (CurKind() <> TK_GT) and (CurKind() <> TK_SEMI) and (CurKind() <> TK_EOF) do
            Advance();
        end;
        if pCnt < 4 then
        begin
          Generics[gIdx].ParamOffs[pCnt] := itemOff;
          pCnt := pCnt + 1;
        end;
        if not (Match(TK_COMMA) or Match(TK_SEMI)) then Break;
      end;
      Generics[gIdx].ParamCount := pCnt;
      Expect(TK_GT, PChar('expected ''>'' in generic type params'));
      Expect(TK_EQ, PChar('expected ''='' in generic type definition'));

      { Forward generic class decl: TList<T> = class; }
      if (CurKind() = TK_CLASS) and (PeekKind(1) = TK_SEMI) then
      begin
        Advance(); Advance();
        Continue;
      end;

      { Record tokens from '=' (actually right after '=') through terminating ';' }
      tStart := GenTokCount;
      blkDepth := 0;
      pCnt := 0; { paren depth }
      while CurKind() <> TK_EOF do
      begin
        if CurKind() = TK_LPAREN then pCnt := pCnt + 1
        else if (CurKind() = TK_RPAREN) and (pCnt > 0) then pCnt := pCnt - 1
        else if (CurKind() = TK_CLASS) or (CurKind() = TK_RECORD) or (CurKind() = TK_INTERFACE) then
        begin
          if blkDepth = 0 then blkDepth := 1
          else if CurKind() = TK_RECORD then blkDepth := blkDepth + 1;
        end
        else if CurKind() = TK_END then
        begin
          if blkDepth > 0 then blkDepth := blkDepth - 1;
        end;
        PushGenTok(TokPos);
        if (CurKind() = TK_SEMI) and (blkDepth = 0) and (pCnt = 0) then
        begin
          Advance();
          Break;
        end;
        Advance();
      end;
      Generics[gIdx].TokStart := tStart;
      Generics[gIdx].TokLen := GenTokCount - tStart;
      Continue;
    end;

    Expect(TK_EQ, PChar('expected ''='' in type definition'));

    { Class declaration: T = class; or T = class of Base; or T = class(Parent, Intf1, ...) ... end; }
    if Match(TK_CLASS) then
    begin
      { Metaclass: T = class of TBase; }
      if Match(TK_OF) then
      begin
        fTyId := ParseTypeExpr();
        Expect(TK_SEMI, PChar('expected '';'' after class of'));
        tyId := NewType(TY_CLASSREF);
        Types[tyId].NameOff := nameOff;
        Types[tyId].RawNameOff := rawOff;
        Types[tyId].ElemTy := fTyId;
        Types[tyId].Size := 8; Types[tyId].Align := 8;
        Types[tyId].UnitIdx := CurUnitIdx;
        Types[tyId].IsPrivate := 1 - InUnitInterface;
        Continue;
      end;

      { Forward class declaration: T = class; }
      if Match(TK_SEMI) then
      begin
        fSlot := FindExistingTypeSlot(nameOff);
        if fSlot < 0 then
        begin
          tyId := NewType(TY_CLASS);
          Types[tyId].NameOff := nameOff;
          Types[tyId].RawNameOff := rawOff;
          Types[tyId].ParentTy := TID_TOBJECT;
          Types[tyId].Size := 8; Types[tyId].Align := 8;
          Types[tyId].IsForwardDecl := 1;
        end;
        Continue;
      end;

      fSlot := FindExistingTypeSlot(nameOff);
      if fSlot >= 0 then
      begin
        tyId := fSlot;
        Types[tyId].IsForwardDecl := 0;
      end
      else
      begin
        tyId := NewType(TY_CLASS);
        Types[tyId].NameOff := nameOff;
      end;
      Types[tyId].RawNameOff := rawOff;
      Types[tyId].ParentTy := TID_TOBJECT;
      Types[tyId].Size := 8; Types[tyId].Align := 8;

      { Optional abstract/sealed modifier }
      MatchIdent(PChar('abstract'));
      MatchIdent(PChar('sealed'));

      { Optional (Parent, Intf1, Intf2) }
      if Match(TK_LPAREN) then
      begin
        i := 0;
        while (CurKind() <> TK_RPAREN) and (CurKind() <> TK_EOF) do
        begin
          fTyId := ParseTypeExpr();
          if i = 0 then
            Types[tyId].ParentTy := fTyId
          else
          begin
            if IntfImplCount >= MAX_IMPLS then Fatal(PChar('too many interface impls'));
            impId := IntfImplCount; IntfImplCount := IntfImplCount + 1;
            IntfImpls[impId].IntfTy := fTyId;
            IntfImpls[impId].Next := -1;
            if Types[tyId].FirstImpl < 0 then Types[tyId].FirstImpl := impId
            else IntfImpls[Types[tyId].LastImpl].Next := impId;
            Types[tyId].LastImpl := impId;
          end;
          i := i + 1;
          if not Match(TK_COMMA) then Break;
        end;
        Expect(TK_RPAREN, PChar('expected '')'' after class parents'));
        if Match(TK_SEMI) then Continue;
      end;

      { Class body members }
      while (CurKind() <> TK_END) and (CurKind() <> TK_EOF) do
      begin
        SkipAttributes();
        if Match(TK_SEMI) then Continue;
        if CurKind() = TK_END then Break;

        { Visibility modifiers }
        if MatchIdent(PChar('strict')) then
        begin
          MatchIdent(PChar('private'));
          MatchIdent(PChar('protected'));
          Continue;
        end;
        isVis := MatchIdent(PChar('private')) or MatchIdent(PChar('public')) or
                 MatchIdent(PChar('protected')) or MatchIdent(PChar('published'));
        if isVis then Continue;

        { Nested type / const / var blocks inside class }
        if Match(TK_TYPE) then begin ParseTypeSection(); Continue; end;
        if Match(TK_CONST) then begin ParseConstSection(); Continue; end;
        if Match(TK_VAR) then Continue;

        { static var / class var }
        isStat := 0;
        if CurIdentIs(PChar('static')) or (CurKind() = TK_CLASS) then
        begin
          if (PeekKind(1) = TK_VAR) then
          begin
            Advance(); Advance(); { 'static'/'class' 'var' }
            nNames := 0;
            while True do
            begin
              if nNames < 256 then begin names[nNames] := ExpectIdent(); nNames := nNames + 1; end
              else ExpectIdent();
              if not Match(TK_COMMA) then Break;
            end;
            Expect(TK_COLON, PChar('expected '':'' in static var'));
            fTyId := ParseTypeExpr();
            Expect(TK_SEMI, PChar('expected '';'' after static var'));
            for i := 0 to nNames - 1 do
            begin
              if GlobalCount >= MAX_GLOBALS then Fatal(PChar('too many globals'));
              Globals[GlobalCount].NameOff := PoolJoin2(nameOff, PChar('__'), names[i]);
              Globals[GlobalCount].TyId := fTyId;
              Globals[GlobalCount].InitExpr := -1;
              Globals[GlobalCount].IsConst := 0;
              Globals[GlobalCount].AliasOff := -1;
              Globals[GlobalCount].UnitIdx := CurUnitIdx;
              Globals[GlobalCount].IsPrivate := 0;
              GlobalCount := GlobalCount + 1;
            end;
            Continue;
          end;
          isStat := 1;
          Advance();
        end;

        { Method declarations }
        if (CurKind() = TK_FUNCTION) or (CurKind() = TK_PROCEDURE) or
           (CurKind() = TK_CONSTRUCTOR) or (CurKind() = TK_DESTRUCTOR) then
        begin
          mKind := CurKind();
          Advance();
          fNameOff := ExpectIdent();
          { Skip generic method type params like Map<R> }
          if Match(TK_LT) then
          begin
            while (CurKind() <> TK_GT) and (CurKind() <> TK_EOF) do Advance();
            Match(TK_GT);
          end;
          pFirst := -1; pLast := -1; pNum := 0;
          ParseParamListInto(pFirst, pLast, pNum);
          retT := TID_VOID;
          if mKind = TK_FUNCTION then
          begin
            Expect(TK_COLON, PChar('expected '':'' in method header'));
            retT := ParseTypeExpr();
          end;
          Expect(TK_SEMI, PChar('expected '';'' in method header'));
          isVirt := 0; isOvr := 0; isAbs := 0; isOvl := 0;
          ParseMethodHeaderDirectives(isVirt, isOvr, isAbs, isStat, isOvl);

          if VMethodCount >= MAX_VMETHODS then Fatal(PChar('too many methods'));
          vmId := VMethodCount; VMethodCount := VMethodCount + 1;
          VMethods[vmId].NameOff := fNameOff;
          VMethods[vmId].FuncIdx := -1;
          VMethods[vmId].SlotIdx := -1;
          VMethods[vmId].RetTy := retT;
          VMethods[vmId].FirstParam := pFirst;
          VMethods[vmId].ParamCount := pNum;
          VMethods[vmId].IsVirtual := isVirt;
          VMethods[vmId].IsOverride := isOvr;
          VMethods[vmId].IsAbstract := isAbs;
          if mKind = TK_CONSTRUCTOR then VMethods[vmId].IsCtor := 1 else VMethods[vmId].IsCtor := 0;
          if mKind = TK_DESTRUCTOR then VMethods[vmId].IsDtor := 1 else VMethods[vmId].IsDtor := 0;
          VMethods[vmId].IsStatic := isStat;
          VMethods[vmId].Next := -1;
          if Types[tyId].FirstVM < 0 then Types[tyId].FirstVM := vmId
          else VMethods[Types[tyId].LastVM].Next := vmId;
          Types[tyId].LastVM := vmId;
          Continue;
        end;

        { Property declarations: property Name[Idx: T]: PropTy read R write W; [default;] }
        if Match(TK_PROPERTY) then
        begin
          if PropCount >= MAX_PROPS then Fatal(PChar('too many properties'));
          prId := PropCount; PropCount := PropCount + 1;
          Props[prId].NameOff := ExpectIdent();
          Props[prId].IdxTyId := -1;
          Props[prId].ReadOff := -1;
          Props[prId].WriteOff := -1;
          Props[prId].IsDefault := 0;
          Props[prId].Next := -1;
          if Match(TK_LBRACK) then
          begin
            ExpectIdent();
            while Match(TK_COMMA) do ExpectIdent();
            Expect(TK_COLON, PChar('expected '':'' in indexed property'));
            Props[prId].IdxTyId := ParseTypeExpr();
            Expect(TK_RBRACK, PChar('expected '']'' in indexed property'));
          end;
          Expect(TK_COLON, PChar('expected '':'' in property'));
          Props[prId].TyId := ParseTypeExpr();
          while (CurKind() <> TK_SEMI) and (CurKind() <> TK_EOF) do
          begin
            if MatchIdent(PChar('read')) then Props[prId].ReadOff := ExpectIdent()
            else if MatchIdent(PChar('write')) then Props[prId].WriteOff := ExpectIdent()
            else if MatchIdent(PChar('default')) then
            begin
              Props[prId].IsDefault := 1;
              if (CurKind() <> TK_SEMI) then ParseExpr();
            end
            else Advance();
          end;
          Expect(TK_SEMI, PChar('expected '';'' after property'));
          if MatchIdent(PChar('default')) then
          begin
            Props[prId].IsDefault := 1;
            Expect(TK_SEMI, PChar('expected '';'' after default'));
          end;
          if Types[tyId].FirstProp < 0 then Types[tyId].FirstProp := prId
          else Props[Types[tyId].LastProp].Next := prId;
          Types[tyId].LastProp := prId;
          Continue;
        end;

        { Class field declaration }
        nNames := 0;
        while True do
        begin
          fNameOff := ExpectIdent();
          if nNames < 256 then begin names[nNames] := fNameOff; nNames := nNames + 1; end;
          if not Match(TK_COMMA) then Break;
        end;
        Expect(TK_COLON, PChar('expected '':'' in class field'));
        fTyId := ParseTypeExpr();
        Expect(TK_SEMI, PChar('expected '';'' after class field'));
        for i := 0 to nNames - 1 do
        begin
          if FieldCount >= MAX_FIELDS then Fatal(PChar('too many fields'));
          fId := FieldCount; FieldCount := FieldCount + 1;
          Fields[fId].NameOff := names[i];
          Fields[fId].TyId := fTyId;
          Fields[fId].Offset := 0;
          Fields[fId].Next := -1;
          if Types[tyId].FirstField < 0 then Types[tyId].FirstField := fId
          else Fields[Types[tyId].LastField].Next := fId;
          Types[tyId].LastField := fId;
        end;
      end;
      Expect(TK_END, PChar('expected ''end'' in class'));
      Expect(TK_SEMI, PChar('expected '';'' after class'));
      Continue;
    end;

    { Interface declaration: I = interface [(Parent)] ... end; }
    if Match(TK_INTERFACE) then
    begin
      if Match(TK_SEMI) then
      begin
        fSlot := FindExistingTypeSlot(nameOff);
        if fSlot < 0 then
        begin
          tyId := NewType(TY_INTF);
          Types[tyId].NameOff := nameOff;
          Types[tyId].RawNameOff := rawOff;
          Types[tyId].Size := 16; Types[tyId].Align := 8;
          Types[tyId].IsForwardDecl := 1;
        end;
        Continue;
      end;
      fSlot := FindExistingTypeSlot(nameOff);
      if fSlot >= 0 then
      begin
        tyId := fSlot; Types[tyId].IsForwardDecl := 0;
      end
      else
      begin
        tyId := NewType(TY_INTF);
        Types[tyId].NameOff := nameOff;
      end;
      Types[tyId].RawNameOff := rawOff;
      Types[tyId].Size := 16; Types[tyId].Align := 8;
      if Match(TK_LPAREN) then
      begin
        Types[tyId].ParentTy := ParseTypeExpr();
        Expect(TK_RPAREN, PChar('expected '')'' after interface parent'));
        if Match(TK_SEMI) then Continue;
      end;
      while (CurKind() <> TK_END) and (CurKind() <> TK_EOF) do
      begin
        SkipAttributes();
        if Match(TK_SEMI) then Continue;
        if CurKind() = TK_END then Break;
        if (CurKind() = TK_FUNCTION) or (CurKind() = TK_PROCEDURE) then
        begin
          mKind := CurKind();
          Advance();
          fNameOff := ExpectIdent();
          pFirst := -1; pLast := -1; pNum := 0;
          ParseParamListInto(pFirst, pLast, pNum);
          retT := TID_VOID;
          if mKind = TK_FUNCTION then
          begin
            Expect(TK_COLON, PChar('expected '':'' in interface method'));
            retT := ParseTypeExpr();
          end;
          Expect(TK_SEMI, PChar('expected '';'' in interface method'));
          isVirt := 0; isOvr := 0; isAbs := 0; isStat := 0; isOvl := 0;
          ParseMethodHeaderDirectives(isVirt, isOvr, isAbs, isStat, isOvl);
          if VMethodCount >= MAX_VMETHODS then Fatal(PChar('too many methods'));
          vmId := VMethodCount; VMethodCount := VMethodCount + 1;
          VMethods[vmId].NameOff := fNameOff;
          VMethods[vmId].FuncIdx := -1;
          VMethods[vmId].SlotIdx := -1;
          VMethods[vmId].RetTy := retT;
          VMethods[vmId].FirstParam := pFirst;
          VMethods[vmId].ParamCount := pNum;
          VMethods[vmId].IsVirtual := 1;
          VMethods[vmId].IsOverride := 0;
          VMethods[vmId].IsAbstract := 1;
          VMethods[vmId].IsCtor := 0;
          VMethods[vmId].IsDtor := 0;
          VMethods[vmId].IsStatic := 0;
          VMethods[vmId].Next := -1;
          if Types[tyId].FirstVM < 0 then Types[tyId].FirstVM := vmId
          else VMethods[Types[tyId].LastVM].Next := vmId;
          Types[tyId].LastVM := vmId;
          Continue;
        end;
        if Match(TK_PROPERTY) then
        begin
          if PropCount >= MAX_PROPS then Fatal(PChar('too many properties'));
          prId := PropCount; PropCount := PropCount + 1;
          Props[prId].NameOff := ExpectIdent();
          Props[prId].IdxTyId := -1; Props[prId].ReadOff := -1; Props[prId].WriteOff := -1;
          Props[prId].IsDefault := 0; Props[prId].Next := -1;
          if Match(TK_LBRACK) then
          begin
            ExpectIdent(); Expect(TK_COLON, PChar('expected '':'''));
            Props[prId].IdxTyId := ParseTypeExpr(); Expect(TK_RBRACK, PChar('expected '']'''));
          end;
          Expect(TK_COLON, PChar('expected '':''')); Props[prId].TyId := ParseTypeExpr();
          while (CurKind() <> TK_SEMI) and (CurKind() <> TK_EOF) do
          begin
            if MatchIdent(PChar('read')) then Props[prId].ReadOff := ExpectIdent()
            else if MatchIdent(PChar('write')) then Props[prId].WriteOff := ExpectIdent()
            else Advance();
          end;
          Expect(TK_SEMI, PChar('expected '';'''));
          if MatchIdent(PChar('default')) then begin Props[prId].IsDefault := 1; Expect(TK_SEMI, PChar('expected '';''')); end;
          if Types[tyId].FirstProp < 0 then Types[tyId].FirstProp := prId
          else Props[Types[tyId].LastProp].Next := prId;
          Types[tyId].LastProp := prId;
          Continue;
        end;
        Advance();
      end;
      Expect(TK_END, PChar('expected ''end'' in interface'));
      Expect(TK_SEMI, PChar('expected '';'' after interface'));
      Continue;
    end;

    { Record, packed/bitpacked record, or Turbo Pascal object }
    isPacked := 0;
    if Match(TK_PACKED) or Match(TK_BITPACKED) then isPacked := 1;
    if Match(TK_OBJECT) then
    begin
      tyId := NewType(TY_OBJECT);
      Types[tyId].NameOff := nameOff;
      Types[tyId].RawNameOff := rawOff;
      Types[tyId].IsPacked := isPacked;
      Types[tyId].UnitIdx := CurUnitIdx;
      Types[tyId].IsPrivate := 1 - InUnitInterface;
      if Match(TK_LPAREN) then
      begin
        Types[tyId].ParentTy := ParseTypeExpr();
        Expect(TK_RPAREN, PChar('expected '')'' after object parent'));
        if Match(TK_SEMI) then Continue;
      end;
      ParseRecordBodyInto(tyId, 0, 0);
      Expect(TK_END, PChar('expected ''end'' in object'));
      Expect(TK_SEMI, PChar('expected '';'' after object'));
      Continue;
    end;
    if Match(TK_RECORD) then
    begin
      tyId := NewType(TY_RECORD);
      Types[tyId].NameOff := nameOff;
      Types[tyId].RawNameOff := rawOff;
      Types[tyId].IsPacked := isPacked;
      Types[tyId].UnitIdx := CurUnitIdx;
      Types[tyId].IsPrivate := 1 - InUnitInterface;
      ParseRecordBodyInto(tyId, 0, 0);
      Expect(TK_END, PChar('expected ''end'' in record'));
      Expect(TK_SEMI, PChar('expected '';'' after record'));
      Continue;
    end;

    { Enum: T = (a, b = 10, c); }
    if Match(TK_LPAREN) then
    begin
      tyId := NewType(TY_ENUM);
      Types[tyId].NameOff := nameOff;
      Types[tyId].RawNameOff := rawOff;
      Types[tyId].Size := 4;
      Types[tyId].Align := 4;
      Types[tyId].LayoutDone := 1;
      prevVal := -1;
      while (CurKind() <> TK_RPAREN) and (CurKind() <> TK_EOF) do
      begin
        itemOff := ExpectIdent();
        valE := -1;
        if Match(TK_EQ) or Match(TK_ASSIGN) then
          valE := ParseExpr();
        if ConstCount >= MAX_CONSTS then Fatal(PChar('too many constants'));
        cId := ConstCount;
        ConstCount := ConstCount + 1;
        Consts[cId].NameOff := itemOff;
        Consts[cId].TyId := tyId;
        Consts[cId].ExprId := valE;
        Consts[cId].ValKind := 0;
        Consts[cId].IVal := Int64(prevVal); { stores prev Const index when valE < 0 }
        Consts[cId].StrOff := -1;
        Consts[cId].StrLen := 0;
        Consts[cId].GlobalIdx := -1;
        Consts[cId].Resolved := 0;
        Consts[cId].UnitIdx := CurUnitIdx;
        Consts[cId].IsPrivate := 1 - InUnitInterface;
        prevVal := cId;
        if not Match(TK_COMMA) then Break;
      end;
      Expect(TK_RPAREN, PChar('expected '')'' in enum'));
      Expect(TK_SEMI, PChar('expected '';'' after enum'));
      Continue;
    end;

    { Type alias }
    fTyId := ParseTypeExpr();
    Expect(TK_SEMI, PChar('expected '';'' after type alias'));
    tyId := NewType(TY_ALIAS_REF);
    Types[tyId].NameOff := nameOff;
    Types[tyId].RawNameOff := rawOff;
    Types[tyId].ElemTy := fTyId;
  end;
end;

procedure SkipHintDirectives;
begin
  while True do
  begin
    if MatchIdent(PChar('deprecated')) then
    begin
      if CurKind() = TK_STR then Advance();
    end
    else if MatchIdent(PChar('platform')) or MatchIdent(PChar('experimental')) or
            MatchIdent(PChar('unimplemented')) or MatchIdent(PChar('library')) then
      Continue
    else
      Break;
  end;
end;

function ParseConstInitExpr: Int32;
var
  firstItem, lastItem, item, eId, fName, valE, savedPos: Int32;
begin
  if Match(TK_LPAREN) then
  begin
    { Check if record literal: (field1: val1; field2: val2) }
    if (CurKind() = TK_IDENT) and (PeekKind(1) = TK_COLON) then
    begin
      firstItem := -1; lastItem := -1;
      while (CurKind() <> TK_RPAREN) and (CurKind() <> TK_EOF) do
      begin
        fName := ExpectIdent();
        Expect(TK_COLON, PChar('expected '':'' in record const'));
        valE := ParseConstInitExpr();
        item := NewExpr(EK_FIELD, CurLine());
        Exprs[item].CanonOff := fName;
        Exprs[item].A := valE;
        if firstItem < 0 then firstItem := item else Exprs[lastItem].Next := item;
        lastItem := item;
        if not Match(TK_SEMI) then Break;
        if CurKind() = TK_RPAREN then Break;
      end;
      Expect(TK_RPAREN, PChar('expected '')'' in record const'));
      eId := NewExpr(EK_REC_LIT, CurLine());
      Exprs[eId].B := firstItem;
      Exit(eId);
    end;
    { Check if empty () or multi-item (a, b, ...) or nested ((...)) }
    if CurKind() = TK_RPAREN then
    begin
      Advance();
      eId := NewExpr(EK_PAREN_LIT, CurLine());
      Exprs[eId].B := -1;
      Exit(eId);
    end;
    savedPos := TokPos;
    item := ParseConstInitExpr();
    if Match(TK_COMMA) then
    begin
      firstItem := item; lastItem := item;
      while (CurKind() <> TK_RPAREN) and (CurKind() <> TK_EOF) do
      begin
        item := ParseConstInitExpr();
        Exprs[lastItem].Next := item;
        lastItem := item;
        if not Match(TK_COMMA) then Break;
        if CurKind() = TK_RPAREN then Break;
      end;
      Expect(TK_RPAREN, PChar('expected '')'' in const array'));
      eId := NewExpr(EK_PAREN_LIT, CurLine());
      Exprs[eId].B := firstItem;
      Exit(eId);
    end;
    if (Exprs[item].Kind = EK_REC_LIT) or (Exprs[item].Kind = EK_PAREN_LIT) then
    begin
      Expect(TK_RPAREN, PChar('expected '')'' in const list'));
      eId := NewExpr(EK_PAREN_LIT, CurLine());
      Exprs[eId].B := item;
      Exit(eId);
    end;
    { Single parenthesized expression (e) — rewind and parse as full expression (e.g. (1 + 2) * 3) }
    TokPos := savedPos - 1;
    Exit(ParseExpr());
  end;
  Result := ParseExpr();
end;

procedure ParseConstSection;
var
  nameOff, tyId, eId, cId, gIdx: Int32;
begin
  while (CurKind() = TK_IDENT) and (not ((UseFpcRt = 1) and (CurIdentIs(PChar('operator')) or
        CurIdentIs(PChar('private')) or CurIdentIs(PChar('public')) or
        CurIdentIs(PChar('protected')) or CurIdentIs(PChar('published')) or CurIdentIs(PChar('strict'))))) do
  begin
    nameOff := ExpectIdent();
    tyId := -1;
    if Match(TK_COLON) then
      tyId := ParseTypeExpr();
    Expect(TK_EQ, PChar('expected ''='' in const declaration'));

    if tyId >= 0 then
    begin
      eId := ParseConstInitExpr();
      SkipHintDirectives();
      Expect(TK_SEMI, PChar('expected '';'' after typed const'));
      if (Exprs[eId].Kind = EK_PAREN_LIT) or (Exprs[eId].Kind = EK_REC_LIT) or (UseFpcRt = 1) then
      begin
        if GlobalCount >= MAX_GLOBALS then Fatal(PChar('too many globals'));
        gIdx := GlobalCount; GlobalCount := GlobalCount + 1;
        Globals[gIdx].NameOff := nameOff;
        Globals[gIdx].TyId := tyId;
        Globals[gIdx].InitExpr := eId;
        if UseFpcRt = 1 then Globals[gIdx].IsConst := 0 else Globals[gIdx].IsConst := 1;
        Globals[gIdx].AliasOff := -1;
        Globals[gIdx].UnitIdx := CurUnitIdx;
        Globals[gIdx].IsPrivate := 1 - InUnitInterface;

        if ConstCount >= MAX_CONSTS then Fatal(PChar('too many constants'));
        cId := ConstCount; ConstCount := ConstCount + 1;
        Consts[cId].NameOff := nameOff;
        Consts[cId].TyId := tyId;
        Consts[cId].ExprId := eId;
        Consts[cId].ValKind := 4;
        Consts[cId].IVal := 0;
        Consts[cId].StrOff := -1;
        Consts[cId].StrLen := 0;
        Consts[cId].GlobalIdx := gIdx;
        Consts[cId].Resolved := 1;
        Consts[cId].UnitIdx := CurUnitIdx;
        Consts[cId].IsPrivate := 1 - InUnitInterface;
        Continue;
      end;
    end
    else
    begin
      eId := ParseExpr();
      SkipHintDirectives();
      Expect(TK_SEMI, PChar('expected '';'' after const declaration'));
    end;

    if ConstCount >= MAX_CONSTS then Fatal(PChar('too many constants'));
    cId := ConstCount;
    ConstCount := ConstCount + 1;
    Consts[cId].NameOff := nameOff;
    Consts[cId].TyId := tyId;
    Consts[cId].ExprId := eId;
    Consts[cId].ValKind := 0;
    Consts[cId].IVal := 0;
    Consts[cId].StrOff := -1;
    Consts[cId].StrLen := 0;
    Consts[cId].GlobalIdx := -1;
    Consts[cId].Resolved := 0;
    Consts[cId].UnitIdx := CurUnitIdx;
    Consts[cId].IsPrivate := 1 - InUnitInterface;
  end;
end;

procedure ParseGlobalVarSection;
var
  names: array[0..255] of Int32;
  nNames, tyId, i, initE, aliasOff: Int32;
begin
  while (CurKind() = TK_IDENT) and (not ((UseFpcRt = 1) and CurIdentIs(PChar('operator')))) do
  begin
    nNames := 0;
    while True do
    begin
      if nNames < 256 then
      begin
        names[nNames] := ExpectIdent();
        nNames := nNames + 1;
      end
      else
        ExpectIdent();
      if not Match(TK_COMMA) then Break;
    end;
    Expect(TK_COLON, PChar('expected '':'' in var declaration'));
    tyId := ParseTypeExpr();
    initE := -1;
    aliasOff := -1;
    if MatchIdent(PChar('absolute')) then
      aliasOff := ExpectIdent()
    else if Match(TK_EQ) then
      initE := ParseConstInitExpr();
    SkipHintDirectives();
    Expect(TK_SEMI, PChar('expected '';'' after var declaration'));
    { Optional FPC external/cvar/public var directives }
    while True do
    begin
      if MatchIdent(PChar('cvar')) then Match(TK_SEMI)
      else if MatchIdent(PChar('external')) then
      begin
        if CurKind() = TK_STR then Advance();
        if MatchIdent(PChar('name')) and (CurKind() = TK_STR) then Advance();
        Match(TK_SEMI);
      end
      else if MatchIdent(PChar('public')) then
      begin
        if MatchIdent(PChar('name')) and (CurKind() = TK_STR) then Advance();
        Match(TK_SEMI);
      end
      else Break;
    end;
    for i := 0 to nNames - 1 do
    begin
      if GlobalCount >= MAX_GLOBALS then Fatal(PChar('too many globals'));
      Globals[GlobalCount].NameOff := names[i];
      Globals[GlobalCount].TyId := tyId;
      Globals[GlobalCount].InitExpr := initE;
      Globals[GlobalCount].IsConst := 0;
      Globals[GlobalCount].AliasOff := aliasOff;
      Globals[GlobalCount].UnitIdx := CurUnitIdx;
      Globals[GlobalCount].IsPrivate := 1 - InUnitInterface;
      GlobalCount := GlobalCount + 1;
    end;
  end;
end;

procedure SkipLabelSection;
begin
  while (CurKind() = TK_IDENT) or (CurKind() = TK_INT) do
  begin
    Advance();
    if not Match(TK_COMMA) then Break;
  end;
  Expect(TK_SEMI, PChar('expected '';'' after label'));
end;

{ Skip a routine body (including nested var/const/type/proc/begin..end;) into GenToks }
procedure RecordRoutineTokensIntoGen(startTok: Int32);
var
  i, blkDepth, seenBegin: Int32;
begin
  { Tokens from startTok to TokPos-1 already scanned; record them plus the rest of the routine }
  for i := startTok to TokPos - 1 do
    PushGenTok(i);
  blkDepth := 0;
  seenBegin := 0;
  while CurKind() <> TK_EOF do
  begin
    if (CurKind() = TK_BEGIN) or (CurKind() = TK_CASE) or (CurKind() = TK_TRY) then
    begin
      if CurKind() = TK_BEGIN then seenBegin := 1;
      blkDepth := blkDepth + 1;
    end
    else if CurKind() = TK_END then
    begin
      PushGenTok(TokPos); Advance();
      blkDepth := blkDepth - 1;
      if (seenBegin = 1) and (blkDepth <= 0) then
      begin
        if CurKind() = TK_SEMI then begin PushGenTok(TokPos); Advance(); end;
        Break;
      end;
      Continue;
    end;
    PushGenTok(TokPos); Advance();
  end;
end;

{ rKind: 0=proc, 1=func, 2=ctor, 3=dtor, 4=static proc, 5=static func, 6=class operator, 7=global operator }
procedure ParseRoutineDef(rKind: Int32; startTok: Int32);
var
  fIdx, ownerOff, nameOff, fullNameOff, byRef, nNames, tyId, i, pId, lId, gIdx, tStart, mSlot, pCnt, itemOff: Int32;
  names: array[0..255] of Int32;
  existing, savedParseFunc, isVirt, isOvr, isAbs, isStat, isOvl, isFwd, isExt, isVar, defE, opKind, aliasOff: Int32;
  pFirst, pLast, pNum, linkOff, nestedStart, dupCnt: Int32;
  tmp: array[0..31] of Byte;
  n: Int32;
  isFunc: Boolean;
begin
  isFunc := (rKind = 1) or (rKind = 5) or (rKind = 6) or (rKind = 7);
  isStat := 0;
  if (rKind = 4) or (rKind = 5) or (rKind = 6) or (rKind = 8) then isStat := 1;

  ownerOff := -1;
  opKind := 0;
  if rKind = 7 then
  begin
    { Global FPC operator overload: operator := / + / - / * / div / mod / / / = / <> / < / <= / > / >= / and / or / xor / shl / shr / not }
    case CurKind() of
      TK_ASSIGN: begin opKind := 1;  nameOff := PoolAdd(PChar('__op_assign')); Advance(); end;
      TK_PLUS:   begin opKind := 2;  nameOff := PoolAdd(PChar('__op_add'));    Advance(); end;
      TK_MINUS:  begin opKind := 3;  nameOff := PoolAdd(PChar('__op_sub'));    Advance(); end;
      TK_STAR:   begin opKind := 4;  nameOff := PoolAdd(PChar('__op_mul'));    Advance(); end;
      TK_DIV:    begin opKind := 5;  nameOff := PoolAdd(PChar('__op_div'));    Advance(); end;
      TK_MOD:    begin opKind := 6;  nameOff := PoolAdd(PChar('__op_mod'));    Advance(); end;
      TK_SLASH:  begin opKind := 7;  nameOff := PoolAdd(PChar('__op_fdiv'));   Advance(); end;
      TK_EQ:     begin opKind := 8;  nameOff := PoolAdd(PChar('__op_eq'));     Advance(); end;
      TK_NE:     begin opKind := 9;  nameOff := PoolAdd(PChar('__op_ne'));     Advance(); end;
      TK_LT:     begin opKind := 10; nameOff := PoolAdd(PChar('__op_lt'));     Advance(); end;
      TK_LE:     begin opKind := 11; nameOff := PoolAdd(PChar('__op_le'));     Advance(); end;
      TK_GT:     begin opKind := 12; nameOff := PoolAdd(PChar('__op_gt'));     Advance(); end;
      TK_GE:     begin opKind := 13; nameOff := PoolAdd(PChar('__op_ge'));     Advance(); end;
      TK_AND:    begin opKind := 14; nameOff := PoolAdd(PChar('__op_and'));    Advance(); end;
      TK_OR:     begin opKind := 15; nameOff := PoolAdd(PChar('__op_or'));     Advance(); end;
      TK_XOR:    begin opKind := 16; nameOff := PoolAdd(PChar('__op_xor'));    Advance(); end;
      TK_SHL:    begin opKind := 17; nameOff := PoolAdd(PChar('__op_shl'));    Advance(); end;
      TK_SHR:    begin opKind := 18; nameOff := PoolAdd(PChar('__op_shr'));    Advance(); end;
      TK_NOT:    begin opKind := 19; nameOff := PoolAdd(PChar('__op_not'));    Advance(); end;
      TK_IN:     begin opKind := 20; nameOff := PoolAdd(PChar('__op_in'));     Advance(); end;
      TK_STARSTAR: begin opKind := 21; nameOff := PoolAdd(PChar('__op_pow')); Advance(); end;
      TK_SYMDIF: begin opKind := 22; nameOff := PoolAdd(PChar('__op_symdif')); Advance(); end;
    else
      nameOff := ExpectIdent();
      opKind := 99;
    end;
    isOvl := 1;
  end
  else
    nameOff := ExpectIdent();

  { Generic method or generic free function? }
  if CurKind() = TK_LT then
  begin
    gIdx := FindGenericDef(nameOff);
    if gIdx >= 0 then
    begin
      { Out-of-line method of generic type: TBox<T>.Create(...) }
      tStart := GenTokCount;
      RecordRoutineTokensIntoGen(startTok);
      if Generics[gIdx].MethodCount < 64 then
      begin
        mSlot := Generics[gIdx].MethodCount;
        Generics[gIdx].MethStart[mSlot] := tStart;
        Generics[gIdx].MethLen[mSlot] := GenTokCount - tStart;
        Generics[gIdx].MethodCount := mSlot + 1;
      end;
      Exit;
    end;
    { Generic free function: function PickSecond<T>(...): T; }
    Advance(); { '<' }
    if GenericCount >= MAX_GENERICS then Fatal(PChar('too many generic defs'));
    gIdx := GenericCount; GenericCount := GenericCount + 1;
    Generics[gIdx].NameOff := nameOff;
    Generics[gIdx].Kind := 1;
    Generics[gIdx].MethodCount := 0;
    pCnt := 0;
    while (CurKind() <> TK_GT) and (CurKind() <> TK_EOF) do
    begin
      itemOff := ExpectIdent();
      if Match(TK_COLON) then
      begin
        while (CurKind() <> TK_COMMA) and (CurKind() <> TK_GT) and (CurKind() <> TK_EOF) do Advance();
      end;
      if pCnt < 4 then begin Generics[gIdx].ParamOffs[pCnt] := itemOff; pCnt := pCnt + 1; end;
      if not Match(TK_COMMA) then Break;
    end;
    Generics[gIdx].ParamCount := pCnt;
    Expect(TK_GT, PChar('expected ''>'' in generic function'));
    tStart := GenTokCount;
    RecordRoutineTokensIntoGen(startTok);
    Generics[gIdx].TokStart := tStart;
    Generics[gIdx].TokLen := GenTokCount - tStart;
    Exit;
  end;

  if Match(TK_DOT) then
  begin
    ownerOff := nameOff;
    nameOff := ExpectIdent();
    { Nested class method: TOuter.TInner.Meth }
    while Match(TK_DOT) do
    begin
      ownerOff := nameOff;
      nameOff := ExpectIdent();
    end;
    { Generic method on non-generic class (rare): skip <R> }
    if Match(TK_LT) then
    begin
      while (CurKind() <> TK_GT) and (CurKind() <> TK_EOF) do Advance();
      Match(TK_GT);
    end;
    if rKind = 6 then
      fullNameOff := PoolJoin2(ownerOff, PChar('__op_'), nameOff)
    else
      fullNameOff := PoolJoin2(ownerOff, PChar('__'), nameOff);
  end
  else
    fullNameOff := nameOff;

  { Parse parameter list first so we can match overloaded forward declarations by arity }
  pFirst := -1; pLast := -1; pNum := 0;
  if (ownerOff >= 0) and ((isStat = 0) or ((UseFpcRt = 1) and ((rKind = 4) or (rKind = 5) or (rKind = 8)))) then
  begin
    if isStat = 1 then
      tyId := TID_PTR_VOID
    else
    begin
      tyId := NewType(TY_ALIAS_REF);
      Types[tyId].NameOff := ownerOff;
      { Note: for records/objects Self is ^Rec; for classes Self is TClass (which is already a ptr).
        We fix up in ResolveAllDecls once we know whether ownerOff is TY_RECORD or TY_CLASS! }
      tyId := MakePtrType(tyId);
    end;
    if ParamCount2 >= MAX_PARAMS then Fatal(PChar('too many params'));
    pId := ParamCount2; ParamCount2 := ParamCount2 + 1;
    Params[pId].NameOff := PoolAdd(PChar('self'));
    Params[pId].TyId := tyId;
    Params[pId].ByRef := 0;
    Params[pId].DefExpr := -1;
    Params[pId].Next := -1;
    pFirst := pId; pLast := pId; pNum := 1;
  end;

  ParseParamListInto(pFirst, pLast, pNum);

  tyId := TID_VOID;
  if isFunc then
  begin
    Expect(TK_COLON, PChar('expected '':'' for function return type'));
    tyId := ParseTypeExpr();
  end;
  Expect(TK_SEMI, PChar('expected '';'' after routine header'));

  { Directive loop }
  isVirt := 0; isOvr := 0; isAbs := 0; isOvl := 0; isFwd := 0; isExt := 0; isVar := 0;
  linkOff := -1;
  while True do
  begin
    if MatchIdent(PChar('external')) then
    begin
      isExt := 1;
      if CurKind() = TK_STR then
      begin
        linkOff := Tokens[TokPos].TextOff;
        Advance();
      end;
      if MatchIdent(PChar('name')) then
      begin
        if CurKind() <> TK_STR then FatalLine(CurLine(), PChar('expected string after name'));
        linkOff := Tokens[TokPos].TextOff;
        Advance();
      end;
      if linkOff < 0 then linkOff := nameOff;
      Match(TK_SEMI);
    end
    else if MatchIdent(PChar('varargs')) then begin isVar := 1; Match(TK_SEMI); end
    else if MatchIdent(PChar('forward')) then begin isFwd := 1; Match(TK_SEMI); end
    else if MatchIdent(PChar('overload')) then begin isOvl := 1; Match(TK_SEMI); end
    else if MatchIdent(PChar('virtual')) then begin isVirt := 1; Match(TK_SEMI); end
    else if MatchIdent(PChar('override')) then begin isOvr := 1; Match(TK_SEMI); end
    else if MatchIdent(PChar('abstract')) then begin isAbs := 1; Match(TK_SEMI); end
    else if MatchIdent(PChar('reintroduce')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('static')) then begin isStat := 1; Match(TK_SEMI); end
    else if MatchIdent(PChar('inline')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('cdecl')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('stdcall')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('register')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('pascal')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('noreturn')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('nostackframe')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('compilerproc')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('platform')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('unimplemented')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('final')) then begin Match(TK_SEMI); end
    else if MatchIdent(PChar('public')) then
    begin
      if MatchIdent(PChar('name')) and (CurKind() = TK_STR) then Advance();
      Match(TK_SEMI);
    end
    else if MatchIdent(PChar('alias')) then
    begin
      if Match(TK_COLON) then
      begin
        if Match(TK_LBRACK) then
        begin
          while (CurKind() <> TK_RBRACK) and (CurKind() <> TK_EOF) do Advance();
          Match(TK_RBRACK);
        end
        else if CurKind() = TK_STR then Advance();
      end;
      Match(TK_SEMI);
    end
    else if MatchIdent(PChar('deprecated')) then
    begin
      if CurKind() = TK_STR then Advance();
      Match(TK_SEMI);
    end
    else Break;
  end;

  if (InUnitInterface = 1) and (isExt = 0) then isFwd := 1;

  { Check if matching forward declaration exists }
  existing := -1;
  if (isExt = 0) and (isFwd = 0) then
  begin
    for i := 0 to FuncCount - 1 do
    begin
      if (Funcs[i].IsForward = 1) and OffEq(Funcs[i].NameOff, fullNameOff) and
         (Funcs[i].ParamCount = pNum) then
      begin
        if (pFirst >= 0) and (Funcs[i].FirstParam >= 0) then
        begin
          pId := Params[Funcs[i].FirstParam].TyId;
          lId := Params[pFirst].TyId;
          if (pId >= 0) and (lId >= 0) and (Types[pId].NameOff >= 0) and (Types[lId].NameOff >= 0) and
             (not OffEq(Types[pId].NameOff, Types[lId].NameOff)) then
            Continue;
        end;
        existing := i;
        Break;
      end;
    end;
  end;

  if existing >= 0 then
  begin
    fIdx := existing;
    { Preserve default parameter expressions & modifiers from forward declaration }
    pId := Funcs[existing].FirstParam;
    lId := pFirst;
    while (pId >= 0) and (lId >= 0) do
    begin
      if (Params[lId].DefExpr < 0) and (Params[pId].DefExpr >= 0) then
        Params[lId].DefExpr := Params[pId].DefExpr;
      pId := Params[pId].Next;
      lId := Params[lId].Next;
    end;
    if Funcs[existing].IsVirtual = 1 then isVirt := 1;
    if Funcs[existing].IsOverride = 1 then isOvr := 1;
    if Funcs[existing].IsStatic = 1 then isStat := 1;
    if Funcs[existing].IsOverload = 1 then isOvl := 1;
  end
  else
  begin
    if FuncCount >= MAX_FUNCS then Fatal(PChar('too many functions'));
    fIdx := FuncCount;
    FuncCount := FuncCount + 1;
    { Compute unique PIR symbol name }
    dupCnt := 0;
    for i := 0 to fIdx - 1 do
    begin
      if OffEq(Funcs[i].NameOff, fullNameOff) then dupCnt := dupCnt + 1;
    end;
    if dupCnt = 0 then
      Funcs[fIdx].EmitNameOff := PoolJoin2(PoolAdd(PChar('bfn_')), PChar(''), fullNameOff)
    else
    begin
      n := c_snprintf(PChar(@tmp[0]), 32, PChar('__%d'), fIdx);
      Funcs[fIdx].EmitNameOff := PoolJoin2(PoolJoin2(PoolAdd(PChar('bfn_')), PChar(''), fullNameOff),
                                           PChar(''), PoolAddN(PChar(@tmp[0]), Int64(n)));
    end;
  end;

  Funcs[fIdx].NameOff := fullNameOff;
  Funcs[fIdx].MethOff := nameOff;
  Funcs[fIdx].OwnerOff := ownerOff;
  Funcs[fIdx].LinkOff := linkOff;
  Funcs[fIdx].FirstParam := pFirst;
  Funcs[fIdx].LastParam := pLast;
  Funcs[fIdx].ParamCount := pNum;
  Funcs[fIdx].RetTy := tyId;
  Funcs[fIdx].FirstLocal := -1;
  Funcs[fIdx].LastLocal := -1;
  Funcs[fIdx].BodyStmt := -1;
  Funcs[fIdx].IsExtern := isExt;
  Funcs[fIdx].IsVarargs := isVar;
  Funcs[fIdx].IsForward := isFwd;
  if (rKind = 2) or (rKind = 8) then Funcs[fIdx].IsCtor := 1 else Funcs[fIdx].IsCtor := 0;
  if rKind = 3 then Funcs[fIdx].IsDtor := 1 else Funcs[fIdx].IsDtor := 0;
  Funcs[fIdx].IsStatic := isStat;
  Funcs[fIdx].IsVirtual := isVirt;
  Funcs[fIdx].IsOverride := isOvr;
  Funcs[fIdx].IsAbstract := isAbs;
  Funcs[fIdx].IsOverload := isOvl;
  if rKind = 6 then Funcs[fIdx].IsClassOp := 1 else Funcs[fIdx].IsClassOp := 0;
  if CurParseFunc >= 0 then
  begin
    Funcs[fIdx].HasEnv := 1;
    Funcs[fIdx].ParentFunc := CurParseFunc;
  end
  else
  begin
    Funcs[fIdx].HasEnv := 0;
    Funcs[fIdx].ParentFunc := -1;
  end;
  Funcs[fIdx].VSlot := -1;
  Funcs[fIdx].OpKind := opKind;
  Funcs[fIdx].UnitIdx := CurUnitIdx;
  if existing < 0 then
  begin
    if ownerOff >= 0 then Funcs[fIdx].IsPrivate := 0
    else Funcs[fIdx].IsPrivate := 1 - InUnitInterface;
  end;

  if (isExt = 1) or (isFwd = 1) or (isAbs = 1) then Exit;

  { Optional local label / type / var / const / nested routines }
  savedParseFunc := CurParseFunc;
  CurParseFunc := fIdx;
  while (CurKind() = TK_VAR) or (CurKind() = TK_CONST) or (CurKind() = TK_TYPE) or
        (CurKind() = TK_LABEL) or (CurKind() = TK_PROCEDURE) or (CurKind() = TK_FUNCTION) do
  begin
    if Match(TK_LABEL) then
      SkipLabelSection()
    else if Match(TK_TYPE) then
      ParseTypeSection()
    else if Match(TK_CONST) then
      ParseConstSection()
    else if CurKind() = TK_PROCEDURE then
    begin
      nestedStart := TokPos; Advance();
      ParseRoutineDef(0, nestedStart);
    end
    else if CurKind() = TK_FUNCTION then
    begin
      nestedStart := TokPos; Advance();
      ParseRoutineDef(1, nestedStart);
    end
    else if Match(TK_VAR) then
    begin
      while CurKind() = TK_IDENT do
      begin
        nNames := 0;
        while True do
        begin
          if nNames < 256 then
          begin
            names[nNames] := ExpectIdent();
            nNames := nNames + 1;
          end
          else
            ExpectIdent();
          if not Match(TK_COMMA) then Break;
        end;
        Expect(TK_COLON, PChar('expected '':'' in local var'));
        tyId := ParseTypeExpr();
        aliasOff := -1;
        if MatchIdent(PChar('absolute')) then
          aliasOff := ExpectIdent()
        else if Match(TK_EQ) then
          ParseConstInitExpr();
        Expect(TK_SEMI, PChar('expected '';'' after local var'));
        for i := 0 to nNames - 1 do
        begin
          if LocalCount >= MAX_LOCALS then Fatal(PChar('too many locals'));
          lId := LocalCount;
          LocalCount := LocalCount + 1;
          Locals[lId].NameOff := names[i];
          Locals[lId].TyId := tyId;
          Locals[lId].AliasOff := aliasOff;
          Locals[lId].Next := -1;
          if Funcs[fIdx].FirstLocal < 0 then Funcs[fIdx].FirstLocal := lId
          else Locals[Funcs[fIdx].LastLocal].Next := lId;
          Funcs[fIdx].LastLocal := lId;
        end;
      end;
    end;
  end;

  Funcs[fIdx].BodyStmt := ParseCompound();
  CurParseFunc := savedParseFunc;
  Expect(TK_SEMI, PChar('expected '';'' after routine body'));
end;

{ Parse deferred anonymous function bodies recorded in GenToks }
procedure ParseDeferredAnons;
var
  idx, fnIdx, savedCount, savedPos, savedCap, savedPF, k, i, nNames, tyId, lId: Int32;
  savedToks: PToken;
  names: array[0..255] of Int32;
begin
  idx := 0;
  while idx < DefAnonCount do
  begin
    fnIdx := DefAnonFunc[idx];
    savedToks := Tokens; savedCount := TokCount; savedPos := TokPos; savedCap := TokCap;
    savedPF := CurParseFunc;

    TokCount := DefAnonLen[idx] + 1;
    TokCap := TokCount;
    Tokens := PToken(GetMem(Int64(TokCap) * SizeOf(TToken)));
    for i := 0 to DefAnonLen[idx] - 1 do
      Tokens[i] := GenToks[DefAnonStart[idx] + i];
    Tokens[DefAnonLen[idx]].Kind := TK_EOF;
    Tokens[DefAnonLen[idx]].Line := 0;
    TokPos := 0;

    k := CurKind();
    Advance(); { 'function' or 'procedure' }
    ParseParamListInto(Funcs[fnIdx].FirstParam, Funcs[fnIdx].LastParam, Funcs[fnIdx].ParamCount);
    if k = TK_FUNCTION then
    begin
      Expect(TK_COLON, PChar('expected '':'' in anonymous function'));
      Funcs[fnIdx].RetTy := ParseTypeExpr();
    end;
    Match(TK_SEMI);
    CurParseFunc := fnIdx;
    while (CurKind() = TK_VAR) or (CurKind() = TK_CONST) do
    begin
      if Match(TK_CONST) then ParseConstSection()
      else if Match(TK_VAR) then
      begin
        while CurKind() = TK_IDENT do
        begin
          nNames := 0;
          while True do
          begin
            if nNames < 256 then begin names[nNames] := ExpectIdent(); nNames := nNames + 1; end
            else ExpectIdent();
            if not Match(TK_COMMA) then Break;
          end;
          Expect(TK_COLON, PChar('expected '':'' in anon local'));
          tyId := ParseTypeExpr();
          Expect(TK_SEMI, PChar('expected '';'' in anon local'));
          for i := 0 to nNames - 1 do
          begin
            if LocalCount >= MAX_LOCALS then Fatal(PChar('too many locals'));
            lId := LocalCount; LocalCount := LocalCount + 1;
            Locals[lId].NameOff := names[i];
            Locals[lId].TyId := tyId;
            Locals[lId].Next := -1;
            if Funcs[fnIdx].FirstLocal < 0 then Funcs[fnIdx].FirstLocal := lId
            else Locals[Funcs[fnIdx].LastLocal].Next := lId;
            Funcs[fnIdx].LastLocal := lId;
          end;
        end;
      end;
    end;
    Funcs[fnIdx].BodyStmt := ParseCompound();

    FreeMem(Pointer(Tokens));
    Tokens := savedToks; TokCount := savedCount; TokPos := savedPos; TokCap := savedCap;
    CurParseFunc := savedPF;
    idx := idx + 1;
  end;
end;

{ Substitute type params in a GenToks slice into Tokens and parse }
procedure BuildSubstToks(srcStart, srcLen, gIdx, sIdx: Int32; prependNameOff, prependEq: Int32);
var
  i, p, k, j, cOff, replaced: Int32;
  t: TToken;
begin
  TokCount := 0;
  if prependNameOff >= 0 then
  begin
    PushTok(TK_IDENT, 1, prependNameOff, prependNameOff, 0, 0);
    if prependEq = 1 then
      PushTok(TK_EQ, 1, -1, -1, 0, 0);
  end;
  i := 0;
  while i < srcLen do
  begin
    t := GenToks[srcStart + i];
    { Check for SelfGeneric<P1, P2> -> MangledOff }
    if (t.Kind = TK_IDENT) and OffEq(t.CanonOff, Generics[gIdx].NameOff) and
       (i + 1 < srcLen) and (GenToks[srcStart + i + 1].Kind = TK_LT) then
    begin
      { Check if the <...> matches this generic's own type params }
      p := i + 2;
      while (p < srcLen) and (GenToks[srcStart + p].Kind <> TK_GT) do p := p + 1;
      if (p < srcLen) and (GenToks[srcStart + p].Kind = TK_GT) then
      begin
        PushTok(TK_IDENT, t.Line, GenSpecs[sIdx].MangledOff, GenSpecs[sIdx].MangledOff, 0, 0);
        i := p + 1;
        Continue;
      end;
    end;
    { Check if token is one of the generic type parameters }
    replaced := 0;
    if t.Kind = TK_IDENT then
    begin
      for j := 0 to Generics[gIdx].ParamCount - 1 do
      begin
        if (j < GenSpecs[sIdx].ArgCount) and OffEq(t.CanonOff, Generics[gIdx].ParamOffs[j]) then
        begin
          cOff := GenSpecs[sIdx].ArgOffs[j];
          PushTok(TK_IDENT, t.Line, cOff, cOff, 0, 0);
          replaced := 1;
          Break;
        end;
      end;
    end;
    if replaced = 0 then
      PushTok(t.Kind, t.Line, t.TextOff, t.CanonOff, t.IVal, t.IsBigU64);
    i := i + 1;
  end;
  PushTok(TK_EOF, 1, -1, -1, 0, 0);
  TokPos := 0;
end;

procedure InstantiateAllGenerics;
var
  sIdx, gIdx, m, rKind, savedCount, savedPos, savedCap, savedIface: Int32;
  savedToks: PToken;
begin
  savedToks := Tokens; savedCount := TokCount; savedPos := TokPos; savedCap := TokCap;
  savedIface := InUnitInterface;
  InUnitInterface := 0;
  Tokens := PToken(GetMem(4096 * SizeOf(TToken)));
  TokCap := 4096;

  sIdx := 0;
  while sIdx < GenSpecCount do
  begin
    if GenSpecs[sIdx].Instantiated = 0 then
    begin
      GenSpecs[sIdx].Instantiated := 1;
      gIdx := GenSpecs[sIdx].GenIdx;
      if Generics[gIdx].Kind = 0 then
      begin
        { Instantiate generic type definition }
        if Generics[gIdx].TokLen > 0 then
        begin
          BuildSubstToks(Generics[gIdx].TokStart, Generics[gIdx].TokLen, gIdx, sIdx,
                         GenSpecs[sIdx].MangledOff, 1);
          ParseTypeSection();
        end;
        { Instantiate all out-of-line methods }
        for m := 0 to Generics[gIdx].MethodCount - 1 do
        begin
          BuildSubstToks(Generics[gIdx].MethStart[m], Generics[gIdx].MethLen[m], gIdx, sIdx, -1, 0);
          rKind := 0;
          if Match(TK_PROCEDURE) then rKind := 0
          else if Match(TK_FUNCTION) then rKind := 1
          else if Match(TK_CONSTRUCTOR) then rKind := 2
          else if Match(TK_DESTRUCTOR) then rKind := 3
          else if MatchIdent(PChar('static')) or Match(TK_CLASS) then
          begin
            if Match(TK_FUNCTION) then rKind := 5 else begin Match(TK_PROCEDURE); rKind := 4; end;
          end;
          ParseRoutineDef(rKind, 0);
        end;
      end
      else
      begin
        { Instantiate generic free function }
        BuildSubstToks(Generics[gIdx].TokStart, Generics[gIdx].TokLen, gIdx, sIdx, -1, 0);
        rKind := 0;
        if Match(TK_FUNCTION) then rKind := 1 else Match(TK_PROCEDURE);
        { Replace the function's own ident token with MangledOff if not already }
        if (CurKind() = TK_IDENT) and OffEq(Tokens[TokPos].CanonOff, Generics[gIdx].NameOff) then
        begin
          Tokens[TokPos].CanonOff := GenSpecs[sIdx].MangledOff;
          Tokens[TokPos].TextOff := GenSpecs[sIdx].MangledOff;
        end;
        ParseRoutineDef(rKind, 0);
      end;
    end;
    sIdx := sIdx + 1;
  end;

  FreeMem(Pointer(Tokens));
  Tokens := savedToks; TokCount := savedCount; TokPos := savedPos; TokCap := savedCap;
  InUnitInterface := savedIface;
  ParseDeferredAnons();
end;

function FindUnitIndex(canonOff: Int32): Int32;
var
  i: Int32;
begin
  for i := 0 to UnitCount - 1 do
  begin
    if OffEq(UnitNames[i], canonOff) then Exit(i);
  end;
  Result := -1;
end;

procedure AddUnitUse(fromU, toU: Int32);
var
  i: Int32;
begin
  if (fromU < 0) or (toU < 0) or (UnitUsesCount >= 16384) then Exit;
  for i := 0 to UnitUsesCount - 1 do
    if (UnitUsesFrom[i] = fromU) and (UnitUsesTo[i] = toU) then Exit;
  UnitUsesFrom[UnitUsesCount] := Int16(fromU);
  UnitUsesTo[UnitUsesCount] := Int16(toU);
  UnitUsesCount := UnitUsesCount + 1;
end;

function UnitUses(fromU, toU: Int32): Boolean;
var
  i: Int32;
begin
  if (fromU = toU) or (toU = 0) then Exit(True);
  for i := 0 to UnitUsesCount - 1 do
    if (UnitUsesFrom[i] = fromU) and (UnitUsesTo[i] = toU) then Exit(True);
  Result := False;
end;

function LocateUnitFile(rawOff, canonOff: Int32): PChar;
var
  i: Int32;
  sb: TStrBuf;
  fp: Pointer;
  res: PChar;
begin
  SbInit(sb);
  for i := 0 to UnitPathCount - 1 do
  begin
    { Try exact case .pas, lowercase .pas, exact case .pp, lowercase .pp }
    SbReset(sb); SbStr(sb, UnitPaths[i]); SbChar(sb, 47); SbStr(sb, PoolAt(rawOff)); SbStr(sb, PChar('.pas'));
    fp := c_fopen(sb.Data, PChar('rb'));
    if fp <> nil then begin c_fclose(fp); res := PoolAt(PoolAddN(sb.Data, sb.Len)); FreeMem(Pointer(sb.Data)); Exit(res); end;

    SbReset(sb); SbStr(sb, UnitPaths[i]); SbChar(sb, 47); SbStr(sb, PoolAt(canonOff)); SbStr(sb, PChar('.pas'));
    fp := c_fopen(sb.Data, PChar('rb'));
    if fp <> nil then begin c_fclose(fp); res := PoolAt(PoolAddN(sb.Data, sb.Len)); FreeMem(Pointer(sb.Data)); Exit(res); end;

    SbReset(sb); SbStr(sb, UnitPaths[i]); SbChar(sb, 47); SbStr(sb, PoolAt(rawOff)); SbStr(sb, PChar('.pp'));
    fp := c_fopen(sb.Data, PChar('rb'));
    if fp <> nil then begin c_fclose(fp); res := PoolAt(PoolAddN(sb.Data, sb.Len)); FreeMem(Pointer(sb.Data)); Exit(res); end;

    SbReset(sb); SbStr(sb, UnitPaths[i]); SbChar(sb, 47); SbStr(sb, PoolAt(canonOff)); SbStr(sb, PChar('.pp'));
    fp := c_fopen(sb.Data, PChar('rb'));
    if fp <> nil then begin c_fclose(fp); res := PoolAt(PoolAddN(sb.Data, sb.Len)); FreeMem(Pointer(sb.Data)); Exit(res); end;
  end;
  FreeMem(Pointer(sb.Data));
  Result := nil;
end;

procedure LoadAndParseFile(filePath: PChar; isRoot: Boolean);
var
  fp: Pointer;
  fsize, nread: Int64;
  srcBuf: PChar;
  savedToks: PToken;
  savedCount, savedPos, savedCap, savedIface, savedPF, savedUIdx: Int32;
  savedFile: PChar;
  uRaw, uCanon, uIdx, nUses, i, rStart, rKind, initS, finiS, dummyRaw: Int32;
  useCanon: array[0..255] of Int32;
  useRaw: array[0..255] of Int32;
  uPath: PChar;
begin
  fp := c_fopen(filePath, PChar('rb'));
  if fp = nil then
    FatalLineSym(0, PChar('cannot open input file'), filePath);
  c_fseek(fp, 0, SEEK_END);
  fsize := c_ftell(fp);
  c_fseek(fp, 0, SEEK_SET);
  if fsize < 0 then fsize := 0;
  srcBuf := PChar(GetMem(fsize + 1));
  nread := 0;
  if fsize > 0 then
    nread := c_fread(Pointer(srcBuf), 1, fsize, fp);
  srcBuf[nread] := 0;
  c_fclose(fp);

  savedToks := Tokens; savedCount := TokCount; savedPos := TokPos; savedCap := TokCap;
  savedIface := InUnitInterface; savedFile := CurFileName; savedPF := CurParseFunc; savedUIdx := CurUnitIdx;

  CurFileName := filePath;
  CurParseFunc := -1;
  TokCap := 4096;
  Tokens := PToken(GetMem(Int64(TokCap) * SizeOf(TToken)));
  TokCount := 0;
  TokPos := 0;

  LexSource(srcBuf, nread);
  FreeMem(Pointer(srcBuf));

  if Match(TK_UNIT) then
  begin
    uCanon := ParseDottedName(uRaw);
    Expect(TK_SEMI, PChar('expected '';'' after unit name'));
    uIdx := FindUnitIndex(uCanon);
    if uIdx < 0 then
    begin
      if UnitCount >= MAX_UNITS then Fatal(PChar('too many units'));
      uIdx := UnitCount; UnitCount := UnitCount + 1;
      UnitNames[uIdx] := uCanon;
      UnitInitStmts[uIdx] := -1;
      UnitFiniStmts[uIdx] := -1;
    end;
    UnitState[uIdx] := 1;
    CurUnitIdx := uIdx;

    Expect(TK_INTERFACE, PChar('expected ''interface'' in unit'));
    InUnitInterface := 1;
    if Match(TK_USES) then
    begin
      nUses := 0;
      while True do
      begin
        if nUses < 256 then
        begin
          useCanon[nUses] := ParseDottedName(useRaw[nUses]);
          nUses := nUses + 1;
        end
        else
          ParseDottedName(dummyRaw);
        if Match(TK_IN) and (CurKind() = TK_STR) then Advance();
        if not Match(TK_COMMA) then Break;
      end;
      Expect(TK_SEMI, PChar('expected '';'' after interface uses'));
      for i := 0 to nUses - 1 do
      begin
        if FindUnitIndex(useCanon[i]) < 0 then
        begin
          uPath := LocateUnitFile(useRaw[i], useCanon[i]);
          if uPath <> nil then
            LoadAndParseFile(uPath, False);
        end;
        AddUnitUse(uIdx, FindUnitIndex(useCanon[i]));
      end;
    end;

    { Interface declarations }
    while (CurKind() <> TK_IMPL) and (CurKind() <> TK_EOF) do
    begin
      SkipAttributes();
      if Match(TK_TYPE) then ParseTypeSection()
      else if Match(TK_CONST) then ParseConstSection()
      else if Match(TK_VAR) or Match(TK_THREADVAR) then ParseGlobalVarSection()
      else if Match(TK_LABEL) then SkipLabelSection()
      else if CurKind() = TK_FUNCTION then begin rStart := TokPos; Advance(); ParseRoutineDef(1, rStart); end
      else if CurKind() = TK_PROCEDURE then begin rStart := TokPos; Advance(); ParseRoutineDef(0, rStart); end
      else if CurIdentIs(PChar('operator')) then begin rStart := TokPos; Advance(); ParseRoutineDef(7, rStart); end
      else FatalLine(CurLine(), PChar('unexpected declaration in unit interface'));
    end;

    Expect(TK_IMPL, PChar('expected ''implementation'' in unit'));
    InUnitInterface := 0;
    if Match(TK_USES) then
    begin
      nUses := 0;
      while True do
      begin
        if nUses < 256 then
        begin
          useCanon[nUses] := ParseDottedName(useRaw[nUses]);
          nUses := nUses + 1;
        end
        else
          ParseDottedName(dummyRaw);
        if Match(TK_IN) and (CurKind() = TK_STR) then Advance();
        if not Match(TK_COMMA) then Break;
      end;
      Expect(TK_SEMI, PChar('expected '';'' after implementation uses'));
      for i := 0 to nUses - 1 do
      begin
        if FindUnitIndex(useCanon[i]) < 0 then
        begin
          uPath := LocateUnitFile(useRaw[i], useCanon[i]);
          if uPath <> nil then
            LoadAndParseFile(uPath, False);
        end;
        AddUnitUse(uIdx, FindUnitIndex(useCanon[i]));
      end;
    end;

    { Implementation declarations }
    while (CurKind() <> TK_INIT) and (CurKind() <> TK_FINI) and (CurKind() <> TK_BEGIN) and (CurKind() <> TK_END) and (CurKind() <> TK_EOF) do
    begin
      SkipAttributes();
      if Match(TK_TYPE) then ParseTypeSection()
      else if Match(TK_CONST) then ParseConstSection()
      else if Match(TK_VAR) or Match(TK_THREADVAR) then ParseGlobalVarSection()
      else if Match(TK_LABEL) then SkipLabelSection()
      else if CurKind() = TK_FUNCTION then begin rStart := TokPos; Advance(); ParseRoutineDef(1, rStart); end
      else if CurKind() = TK_PROCEDURE then begin rStart := TokPos; Advance(); ParseRoutineDef(0, rStart); end
      else if CurKind() = TK_CONSTRUCTOR then begin rStart := TokPos; Advance(); ParseRoutineDef(2, rStart); end
      else if CurKind() = TK_DESTRUCTOR then begin rStart := TokPos; Advance(); ParseRoutineDef(3, rStart); end
      else if CurIdentIs(PChar('operator')) then begin rStart := TokPos; Advance(); ParseRoutineDef(7, rStart); end
      else if CurIdentIs(PChar('static')) or (CurKind() = TK_CLASS) then
      begin
        rStart := TokPos; Advance();
        if MatchIdent(PChar('operator')) then rKind := 6
        else if Match(TK_FUNCTION) then rKind := 5
        else if Match(TK_CONSTRUCTOR) then rKind := 8
        else if Match(TK_DESTRUCTOR) then rKind := 4
        else begin Expect(TK_PROCEDURE, PChar('expected function/procedure/operator after static/class')); rKind := 4; end;
        ParseRoutineDef(rKind, rStart);
      end
      else FatalLine(CurLine(), PChar('unexpected declaration in unit implementation'));
    end;

    initS := -1; finiS := -1;
    if Match(TK_INIT) or Match(TK_BEGIN) then
      initS := ParseStmtList(TK_FINI, TK_END);
    if Match(TK_FINI) then
      finiS := ParseStmtList(TK_END, TK_EOF);
    Expect(TK_END, PChar('expected ''end'' at end of unit'));
    Expect(TK_DOT, PChar('expected ''.'' at end of unit'));
    UnitInitStmts[uIdx] := initS;
    UnitFiniStmts[uIdx] := finiS;
    UnitState[uIdx] := 2;
  end
  else
  begin
    InUnitInterface := 0;
    CurUnitIdx := -1;
    uIdx := -1;
    if Match(TK_PROGRAM) then
    begin
      ParseDottedName(dummyRaw);
      if Match(TK_LPAREN) then
      begin
        while (CurKind() <> TK_RPAREN) and (CurKind() <> TK_EOF) do Advance();
        Expect(TK_RPAREN, PChar('expected '')'' after program params'));
      end;
      Expect(TK_SEMI, PChar('expected '';'' after program name'));
    end;

    if Match(TK_USES) then
    begin
      nUses := 0;
      while True do
      begin
        if nUses < 256 then
        begin
          useCanon[nUses] := ParseDottedName(useRaw[nUses]);
          nUses := nUses + 1;
        end
        else
          ParseDottedName(dummyRaw);
        if Match(TK_IN) and (CurKind() = TK_STR) then Advance();
        if not Match(TK_COMMA) then Break;
      end;
      Expect(TK_SEMI, PChar('expected '';'' after uses'));
      for i := 0 to nUses - 1 do
      begin
        if FindUnitIndex(useCanon[i]) < 0 then
        begin
          uPath := LocateUnitFile(useRaw[i], useCanon[i]);
          if uPath <> nil then
            LoadAndParseFile(uPath, False);
        end;
        AddUnitUse(uIdx, FindUnitIndex(useCanon[i]));
      end;
    end;

    while (CurKind() <> TK_BEGIN) and (CurKind() <> TK_EOF) do
    begin
      SkipAttributes();
      if Match(TK_TYPE) then ParseTypeSection()
      else if Match(TK_CONST) then ParseConstSection()
      else if Match(TK_VAR) or Match(TK_THREADVAR) then ParseGlobalVarSection()
      else if Match(TK_LABEL) then SkipLabelSection()
      else if CurKind() = TK_FUNCTION then begin rStart := TokPos; Advance(); ParseRoutineDef(1, rStart); end
      else if CurKind() = TK_PROCEDURE then begin rStart := TokPos; Advance(); ParseRoutineDef(0, rStart); end
      else if CurKind() = TK_CONSTRUCTOR then begin rStart := TokPos; Advance(); ParseRoutineDef(2, rStart); end
      else if CurKind() = TK_DESTRUCTOR then begin rStart := TokPos; Advance(); ParseRoutineDef(3, rStart); end
      else if CurIdentIs(PChar('operator')) then begin rStart := TokPos; Advance(); ParseRoutineDef(7, rStart); end
      else if CurIdentIs(PChar('static')) or (CurKind() = TK_CLASS) then
      begin
        rStart := TokPos; Advance();
        if MatchIdent(PChar('operator')) then rKind := 6
        else if Match(TK_FUNCTION) then rKind := 5
        else if Match(TK_CONSTRUCTOR) then rKind := 8
        else if Match(TK_DESTRUCTOR) then rKind := 4
        else begin Expect(TK_PROCEDURE, PChar('expected function/procedure/operator after static/class')); rKind := 4; end;
        ParseRoutineDef(rKind, rStart);
      end
      else FatalLine(CurLine(), PChar('unexpected top-level declaration'));
    end;

    MainBodyStmt := ParseCompound();
    Expect(TK_DOT, PChar('expected ''.'' at end of program'));
  end;

  FreeMem(Pointer(Tokens));
  Tokens := savedToks; TokCount := savedCount; TokPos := savedPos; TokCap := savedCap;
  InUnitInterface := savedIface; CurFileName := savedFile; CurParseFunc := savedPF; CurUnitIdx := savedUIdx;
end;

{ ========================================================================= }
{ Type Resolution, Layout & Constant Folding                                }
{ ========================================================================= }

function ResolveType(tyId: Int32): Int32;
var
  k, target, i: Int32;
begin
  if tyId < 0 then Exit(TID_I32);
  k := Types[tyId].Kind;
  if k = TY_ALIAS_REF then
  begin
    if Types[tyId].ElemTy >= 0 then
    begin
      target := ResolveType(Types[tyId].ElemTy);
      Types[tyId].ElemTy := target;
      Exit(target);
    end;
    { Unresolved reference by NameOff }
    target := LookupBuiltinType(PoolAt(Types[tyId].NameOff));
    if target >= 0 then
    begin
      Types[tyId].ElemTy := target;
      Exit(target);
    end;
    for i := 15 to TypeCount - 1 do
    begin
      if (i <> tyId) and (Types[i].NameOff >= 0) and OffEq(Types[i].NameOff, Types[tyId].NameOff) then
      begin
        if (Types[i].Kind <> TY_ALIAS_REF) or (Types[i].ElemTy >= 0) then
        begin
          target := ResolveType(i);
          Types[tyId].ElemTy := target;
          Exit(target);
        end;
      end;
    end;
    { Fallback for unspecialized method-level generic params like R in TList<T>.Map<R> }
    Types[tyId].ElemTy := TID_PTR_VOID;
    Exit(TID_PTR_VOID);
  end;
  Result := tyId;
end;

function LookupConst(canonOff: Int32): Int32;
var
  i, pubIdx, anyIdx: Int32;
begin
  pubIdx := -1; anyIdx := -1;
  for i := 0 to ConstCount - 1 do
  begin
    if OffEq(Consts[i].NameOff, canonOff) then
    begin
      if ForceUnitIdx >= 0 then
      begin
        if Consts[i].UnitIdx = ForceUnitIdx then Exit(i);
        Continue;
      end;
      if (CurEmitUnitIdx >= 0) and (Consts[i].UnitIdx = CurEmitUnitIdx) then Exit(i);
      if (pubIdx < 0) and (Consts[i].IsPrivate = 0) then pubIdx := i;
      if anyIdx < 0 then anyIdx := i;
    end;
  end;
  if pubIdx >= 0 then Exit(pubIdx);
  if (CurEmitUnitIdx >= 0) or (ForceUnitIdx >= 0) then Exit(-1);
  Result := anyIdx;
end;

function LookupFunc(canonOff: Int32): Int32;
var
  i, pubIdx, anyIdx: Int32;
begin
  pubIdx := -1; anyIdx := -1;
  for i := 0 to FuncCount - 1 do
  begin
    if OffEq(Funcs[i].NameOff, canonOff) then
    begin
      if ForceUnitIdx >= 0 then
      begin
        if Funcs[i].UnitIdx = ForceUnitIdx then Exit(i);
        Continue;
      end;
      if (CurEmitUnitIdx >= 0) and (Funcs[i].UnitIdx = CurEmitUnitIdx) then Exit(i);
      if (pubIdx < 0) and (Funcs[i].IsPrivate = 0) then pubIdx := i;
      if anyIdx < 0 then anyIdx := i;
    end;
  end;
  if pubIdx >= 0 then Exit(pubIdx);
  if ForceUnitIdx >= 0 then Exit(-1);
  Result := anyIdx;
end;

function LookupGlobal(canonOff: Int32): Int32;
var
  i, pubIdx, anyIdx: Int32;
begin
  pubIdx := -1; anyIdx := -1;
  for i := 0 to GlobalCount - 1 do
  begin
    if OffEq(Globals[i].NameOff, canonOff) then
    begin
      if ForceUnitIdx >= 0 then
      begin
        if Globals[i].UnitIdx = ForceUnitIdx then Exit(i);
        Continue;
      end;
      if (CurEmitUnitIdx >= 0) and (Globals[i].UnitIdx = CurEmitUnitIdx) then Exit(i);
      if (pubIdx < 0) and (Globals[i].IsPrivate = 0) then pubIdx := i;
      if anyIdx < 0 then anyIdx := i;
    end;
  end;
  if pubIdx >= 0 then Exit(pubIdx);
  if (CurEmitUnitIdx >= 0) or (ForceUnitIdx >= 0) then Exit(-1);
  Result := anyIdx;
end;

function LookupTypeByName(canonOff: Int32): Int32;
var
  b, i, pubIdx, anyIdx: Int32;
begin
  b := LookupBuiltinType(PoolAt(canonOff));
  if b >= 0 then Exit(b);
  pubIdx := -1; anyIdx := -1;
  for i := 15 to TypeCount - 1 do
  begin
    if (Types[i].NameOff >= 0) and OffEq(Types[i].NameOff, canonOff) then
    begin
      if (Types[i].Kind <> TY_ALIAS_REF) or (Types[i].ElemTy >= 0) then
      begin
        if (CurEmitUnitIdx >= 0) and (Types[i].UnitIdx = CurEmitUnitIdx) then Exit(ResolveType(i));
        if (pubIdx < 0) and (Types[i].IsPrivate = 0) then pubIdx := i;
        if anyIdx < 0 then anyIdx := i;
      end;
    end;
  end;
  if pubIdx >= 0 then Exit(ResolveType(pubIdx));
  if anyIdx >= 0 then Exit(ResolveType(anyIdx));
  Result := -1;
end;

function AlignUp(v, a: Int64): Int64;
begin
  if a <= 1 then Exit(v);
  Result := ((v + a - 1) div a) * a;
end;

function ComputeLayout(tyId: Int32): Int64;
var
  t, et, f, fTy: Int32;
  off, maxAl, lo, hi, cnt, sz, al: Int64;
begin
  t := ResolveType(tyId);
  if Types[t].LayoutDone = 1 then
    Exit(Types[t].Size);
  Types[t].LayoutDone := 1;

  case Types[t].Kind of
    TY_PTR:
    begin
      Types[t].ElemTy := ResolveType(Types[t].ElemTy);
      Types[t].Size := 8;
      Types[t].Align := 8;
    end;
    TY_SLICE:
    begin
      Types[t].ElemTy := ResolveType(Types[t].ElemTy);
      Types[t].Size := 16;
      Types[t].Align := 8;
    end;
    TY_DYNARR:
    begin
      Types[t].ElemTy := ResolveType(Types[t].ElemTy);
      Types[t].Size := 8;
      Types[t].Align := 8;
    end;
    TY_FUNCPTR:
    begin
      Types[t].ElemTy := ResolveType(Types[t].ElemTy);
      Types[t].Size := 8;
      Types[t].Align := 8;
    end;
    TY_METHPTR, TY_CLOSURE:
    begin
      Types[t].ElemTy := ResolveType(Types[t].ElemTy);
      Types[t].Size := 16;
      Types[t].Align := 8;
    end;
    TY_SET:
    begin
      et := ResolveType(Types[t].ElemTy);
      Types[t].ElemTy := et;
      ComputeLayout(et);
      cnt := 0;
      if Types[et].Kind = TY_U8 then cnt := 256
      else if Types[et].Kind = TY_SUBRANGE then cnt := Types[et].ArrLo + Types[et].ArrLen
      else if Types[et].Kind = TY_ENUM then
      begin
        { Find max enum value }
        for f := 0 to ConstCount - 1 do
          if (Consts[f].TyId = et) and (Consts[f].IVal + 1 > cnt) then cnt := Consts[f].IVal + 1;
      end;
      if cnt > 64 then
      begin
        Types[t].SetBytes := 32;
        Types[t].Size := 32;
        Types[t].Align := 8;
      end
      else
      begin
        Types[t].SetBytes := 8;
        Types[t].Size := 8;
        Types[t].Align := 8;
      end;
    end;
    TY_SHORTSTR:
    begin
      if Types[t].HiExpr >= 0 then
      begin
        hi := EvalConstInt(Types[t].HiExpr);
        if hi < 1 then hi := 1;
        if hi > 255 then hi := 255;
        Types[t].ElemTy := Int32(hi);
      end
      else if Types[t].ElemTy <= 0 then
        Types[t].ElemTy := 255;
      Types[t].Size := Int64(Types[t].ElemTy) + 1;
      Types[t].Align := 1;
    end;
    TY_SUBRANGE:
    begin
      lo := EvalConstInt(Types[t].LoExpr);
      hi := EvalConstInt(Types[t].HiExpr);
      cnt := hi - lo + 1;
      if cnt < 0 then cnt := 0;
      Types[t].ArrLo := lo;
      Types[t].ArrLen := cnt;
      if (lo >= 0) and (hi <= 255) then begin Types[t].ElemTy := TID_U8; Types[t].Size := 1; Types[t].Align := 1; end
      else if (lo >= -128) and (hi <= 127) then begin Types[t].ElemTy := TID_I8; Types[t].Size := 1; Types[t].Align := 1; end
      else if (lo >= 0) and (hi <= 65535) then begin Types[t].ElemTy := TID_U16; Types[t].Size := 2; Types[t].Align := 2; end
      else if (lo >= -32768) and (hi <= 32767) then begin Types[t].ElemTy := TID_I16; Types[t].Size := 2; Types[t].Align := 2; end
      else if (lo >= -2147483648) and (hi <= 2147483647) then begin Types[t].ElemTy := TID_I32; Types[t].Size := 4; Types[t].Align := 4; end
      else begin Types[t].ElemTy := TID_I64; Types[t].Size := 8; Types[t].Align := 8; end;
    end;
    TY_CLASSREF, TY_USTR:
    begin
      if Types[t].Kind = TY_CLASSREF then Types[t].ElemTy := ResolveType(Types[t].ElemTy);
      Types[t].Size := 8;
      Types[t].Align := 8;
    end;
    TY_FILE:
    begin
      Types[t].Size := 64;
      Types[t].Align := 8;
    end;
    TY_INTF:
    begin
      if Types[t].ParentTy >= 0 then
      begin
        Types[t].ParentTy := ResolveType(Types[t].ParentTy);
        ComputeLayout(Types[t].ParentTy);
      end;
      Types[t].Size := 16;
      Types[t].Align := 8;
    end;
    TY_CLASS:
    begin
      Types[t].Size := 8;
      Types[t].Align := 8;
      if Types[t].ParentTy >= 0 then
      begin
        et := ResolveType(Types[t].ParentTy);
        if Types[et].Kind = TY_INTF then
        begin
          { class(ISomeIntf): first item is an interface, parent is TObject }
          if IntfImplCount < MAX_IMPLS then
          begin
            IntfImpls[IntfImplCount].IntfTy := et;
            IntfImpls[IntfImplCount].Next := Types[t].FirstImpl;
            Types[t].FirstImpl := IntfImplCount;
            if Types[t].LastImpl < 0 then Types[t].LastImpl := IntfImplCount;
            IntfImplCount := IntfImplCount + 1;
          end;
          Types[t].ParentTy := TID_TOBJECT;
          off := 8;
        end
        else
        begin
          Types[t].ParentTy := et;
          if et <> t then
          begin
            ComputeLayout(et);
            off := Types[et].InstSize;
          end
          else
            off := 8;
        end;
      end
      else
        off := 8; { vtable ptr at offset 0 }
      f := Types[t].FirstField;
      while f >= 0 do
      begin
        fTy := ResolveType(Fields[f].TyId);
        Fields[f].TyId := fTy;
        ComputeLayout(fTy);
        sz := Types[fTy].Size;
        al := Types[fTy].Align;
        if al < 1 then al := 1;
        off := AlignUp(off, al);
        Fields[f].Offset := off;
        off := off + sz;
        f := Fields[f].Next;
      end;
      Types[t].InstSize := AlignUp(off, 8);
      if Types[t].InstSize < 8 then Types[t].InstSize := 8;
    end;
    TY_ARRAY:
    begin
      et := ResolveType(Types[t].ElemTy);
      Types[t].ElemTy := et;
      ComputeLayout(et);
      if (Types[t].LoExpr < 0) and (Types[t].ParentTy >= 0) then
      begin
        fTy := ResolveType(Types[t].ParentTy);
        ComputeLayout(fTy);
        if Types[fTy].Kind = TY_BOOL then begin lo := 0; hi := 1; end
        else if Types[fTy].Kind = TY_U8 then begin lo := 0; hi := 255; end
        else if Types[fTy].Kind = TY_I8 then begin lo := -128; hi := 127; end
        else if Types[fTy].Kind = TY_SUBRANGE then begin lo := Types[fTy].ArrLo; hi := Types[fTy].ArrLo + Types[fTy].ArrLen - 1; end
        else if Types[fTy].Kind = TY_ENUM then
        begin
          lo := 9223372036854775807; hi := -1;
          for f := 0 to ConstCount - 1 do
          begin
            if Consts[f].TyId = fTy then
            begin
              ResolveConst(f);
              if Consts[f].IVal < lo then lo := Consts[f].IVal;
              if Consts[f].IVal > hi then hi := Consts[f].IVal;
            end;
          end;
          if hi < lo then begin lo := 0; hi := 0; end;
        end
        else begin lo := 0; hi := 0; end;
      end
      else
      begin
        lo := EvalConstInt(Types[t].LoExpr);
        hi := EvalConstInt(Types[t].HiExpr);
      end;
      cnt := hi - lo + 1;
      if cnt < 0 then cnt := 0;
      Types[t].ArrLo := lo;
      Types[t].ArrLen := cnt;
      Types[t].Size := cnt * Types[et].Size;
      Types[t].Align := Types[et].Align;
      if Types[t].Align < 1 then Types[t].Align := 1;
    end;
    TY_RECORD, TY_OBJECT:
    begin
      off := 0;
      maxAl := 1;
      if (Types[t].Kind = TY_OBJECT) and (Types[t].ParentTy >= 0) then
      begin
        et := ResolveType(Types[t].ParentTy);
        Types[t].ParentTy := et;
        if et <> t then
        begin
          ComputeLayout(et);
          off := Types[et].Size;
          maxAl := Types[et].Align;
        end;
      end;
      { Variant record union tracking }
      lo := 0; { curUnionId }
      hi := 0; { curArmId }
      cnt := 0; { unionStartOff }
      sz := 0;  { maxUnionEnd }
      f := Types[t].FirstField;
      while f >= 0 do
      begin
        if Int64(Fields[f].UnionId) <> lo then
        begin
          if lo > 0 then
          begin
            if off > sz then sz := off;
            off := sz;
          end;
          lo := Int64(Fields[f].UnionId);
          hi := Int64(Fields[f].ArmId);
          cnt := off;
          sz := off;
        end
        else if (lo > 0) and (Int64(Fields[f].ArmId) <> hi) then
        begin
          if off > sz then sz := off;
          hi := Int64(Fields[f].ArmId);
          off := cnt;
        end;
        fTy := ResolveType(Fields[f].TyId);
        Fields[f].TyId := fTy;
        ComputeLayout(fTy);
        al := Types[fTy].Align;
        if al < 1 then al := 1;
        if Types[t].IsPacked = 1 then al := 1;
        off := AlignUp(off, al);
        Fields[f].Offset := off;
        off := off + Types[fTy].Size;
        if al > maxAl then maxAl := al;
        f := Fields[f].Next;
      end;
      if (lo > 0) and (sz > off) then off := sz;
      if Types[t].IsPacked = 1 then maxAl := 1;
      Types[t].Size := AlignUp(off, maxAl);
      Types[t].Align := maxAl;
    end;
  else
    begin end;
  end;
  Result := Types[t].Size;
end;

function IsSetConstExpr(eId: Int32): Boolean;
var
  cId, op, k: Int32;
  aRes, bRes: Boolean;
begin
  if eId < 0 then Exit(False);
  k := Exprs[eId].Kind;
  if k = EK_BRACKET_LIT then Exit(True);
  if k = EK_BINOP then
  begin
    op := Exprs[eId].Op;
    if (op = BOP_ADD) or (op = BOP_SUB) or (op = BOP_MUL) or (op = BOP_SYMDIF) then
    begin
      aRes := IsSetConstExpr(Exprs[eId].A);
      if aRes then Exit(True);
      bRes := IsSetConstExpr(Exprs[eId].B);
      Exit(bRes);
    end;
    Exit(False);
  end;
  if (k = EK_IDENT) or (k = EK_FIELD) then
  begin
    cId := LookupConst(Exprs[eId].CanonOff);
    if cId >= 0 then
    begin
      if Consts[cId].Resolved = 0 then ResolveConst(cId);
      if Consts[cId].ValKind = 5 then Exit(True);
      if (Consts[cId].ValKind = 4) and (Consts[cId].TyId >= 0) and
         (Types[ResolveType(Consts[cId].TyId)].Kind = TY_SET) then Exit(True);
    end;
    Exit(False);
  end;
  Result := False;
end;

procedure ResolveConst(cId: Int32);
var
  eId, prevId, i, gIdx: Int32;
  bits: array[0..31] of Byte;
  isJumbo: Boolean;
  v64: Int64;
  sb: TStrBuf;
begin
  if (cId < 0) or (Consts[cId].Resolved = 1) then Exit;
  Consts[cId].Resolved := 1;
  eId := Consts[cId].ExprId;
  if eId < 0 then
  begin
    { Enum implicit increment }
    prevId := Int32(Consts[cId].IVal);
    if prevId < 0 then
      Consts[cId].IVal := 0
    else
    begin
      ResolveConst(prevId);
      Consts[cId].IVal := Consts[prevId].IVal + 1;
    end;
    Consts[cId].ValKind := 0;
    Exit;
  end;

  if Exprs[eId].Kind = EK_STR then
  begin
    Consts[cId].ValKind := 2;
    Consts[cId].StrOff := Exprs[eId].TextOff;
    Consts[cId].StrLen := Int32(Exprs[eId].IVal);
    if Consts[cId].TyId < 0 then Consts[cId].TyId := TID_STR;
    Exit;
  end;
  if Exprs[eId].Kind = EK_FLOAT then
  begin
    Consts[cId].ValKind := 3;
    Consts[cId].StrOff := Exprs[eId].TextOff;
    if Consts[cId].TyId < 0 then Consts[cId].TyId := TID_F64;
    Exit;
  end;
  if Exprs[eId].Kind = EK_BOOL then
  begin
    Consts[cId].ValKind := 1;
    Consts[cId].IVal := Exprs[eId].IVal;
    if Consts[cId].TyId < 0 then Consts[cId].TyId := TID_BOOL;
    Exit;
  end;
  if IsSetConstExpr(eId) then
  begin
    for i := 0 to 31 do bits[i] := 0;
    EvalConstSetBits(eId, PChar(@bits[0]));
    isJumbo := False;
    for i := 8 to 31 do
      if bits[i] <> 0 then isJumbo := True;
    if (Consts[cId].TyId >= 0) and (Types[ResolveType(Consts[cId].TyId)].Kind = TY_SET) and
       (Types[ResolveType(Consts[cId].TyId)].SetBytes > 8) then
      isJumbo := True;
    if isJumbo then
    begin
      if GlobalCount < MAX_GLOBALS then
      begin
        SbInit(sb);
        SbStr(sb, PChar('__setconst_')); SbInt(sb, Int64(cId));
        gIdx := GlobalCount; GlobalCount := GlobalCount + 1;
        Globals[gIdx].NameOff := PoolAddN(sb.Data, sb.Len);
        FreeMem(Pointer(sb.Data));
        if Consts[cId].TyId >= 0 then Globals[gIdx].TyId := ResolveType(Consts[cId].TyId)
        else Globals[gIdx].TyId := TID_SET256;
        Globals[gIdx].InitExpr := eId;
        Globals[gIdx].IsConst := 1;
        Globals[gIdx].AliasOff := -1;
        Globals[gIdx].UnitIdx := Consts[cId].UnitIdx;
        Globals[gIdx].IsPrivate := 1;
        Consts[cId].ValKind := 4;
        Consts[cId].GlobalIdx := gIdx;
        Consts[cId].TyId := Globals[gIdx].TyId;
      end;
      Exit;
    end;
    v64 := 0;
    for i := 7 downto 0 do
      v64 := (v64 shl 8) or Int64(bits[i]);
    Consts[cId].ValKind := 5;
    Consts[cId].IVal := v64;
    if Consts[cId].TyId < 0 then Consts[cId].TyId := TID_SET64
    else Consts[cId].TyId := ResolveType(Consts[cId].TyId);
    Exit;
  end;
  if (Exprs[eId].Kind = EK_IDENT) or (Exprs[eId].Kind = EK_FIELD) or
     ((Exprs[eId].Kind = EK_BINOP) and (Exprs[eId].Op = BOP_ADD)) then
  begin
    SbInit(sb);
    if EvalConstStr(eId, sb) then
    begin
      Consts[cId].ValKind := 2;
      Consts[cId].StrOff := PoolAddN(sb.Data, sb.Len);
      Consts[cId].StrLen := Int32(sb.Len);
      FreeMem(Pointer(sb.Data));
      if Consts[cId].TyId < 0 then Consts[cId].TyId := TID_STR;
      Exit;
    end;
    FreeMem(Pointer(sb.Data));
  end;
  Consts[cId].ValKind := 0;
  Consts[cId].IVal := EvalConstInt(eId);
  if Consts[cId].TyId < 0 then
  begin
    if (Consts[cId].IVal > 2147483647) or (Consts[cId].IVal < -2147483648) then
      Consts[cId].TyId := TID_I64
    else
      Consts[cId].TyId := TID_I32;
  end
  else
    Consts[cId].TyId := ResolveType(Consts[cId].TyId);
end;

function EvalConstInt(eId: Int32): Int64;
var
  cId, tyId, lv, rv: Int64;
  a, b: Int32;
begin
  if eId < 0 then Exit(0);
  case Exprs[eId].Kind of
    EK_INT, EK_BOOL: Exit(Exprs[eId].IVal);
    EK_STR:
    begin
      if (Exprs[eId].TextOff >= 0) and (Exprs[eId].IVal > 0) then
        Exit(Int64(Byte(PoolAt(Exprs[eId].TextOff)[0])));
      Exit(0);
    end;
    EK_IDENT:
    begin
      cId := Int64(LookupConst(Exprs[eId].CanonOff));
      if cId >= 0 then
      begin
        ResolveConst(Int32(cId));
        if (Consts[Int32(cId)].ValKind = 2) and (Consts[Int32(cId)].StrOff >= 0) and (Consts[Int32(cId)].StrLen > 0) then
          Exit(Int64(Byte(PoolAt(Consts[Int32(cId)].StrOff)[0])));
        Exit(Consts[Int32(cId)].IVal);
      end;
      FatalLineSym(Exprs[eId].Line, PChar('non-constant identifier in const expr'), PoolAt(Exprs[eId].CanonOff));
    end;
    EK_FIELD:
    begin
      cId := Int64(LookupConst(Exprs[eId].CanonOff));
      if cId >= 0 then
      begin
        ResolveConst(Int32(cId));
        if (Consts[Int32(cId)].ValKind = 2) and (Consts[Int32(cId)].StrOff >= 0) and (Consts[Int32(cId)].StrLen > 0) then
          Exit(Int64(Byte(PoolAt(Consts[Int32(cId)].StrOff)[0])));
        Exit(Consts[Int32(cId)].IVal);
      end;
      Exit(0);
    end;
    EK_UNOP:
    begin
      lv := EvalConstInt(Exprs[eId].A);
      if Exprs[eId].Op = UOP_NEG then Exit(-lv);
      if Exprs[eId].Op = UOP_POS then Exit(lv);
      if Exprs[eId].Op = UOP_NOT then Exit(not lv);
      Exit(lv);
    end;
    EK_BINOP:
    begin
      lv := EvalConstInt(Exprs[eId].A);
      rv := EvalConstInt(Exprs[eId].B);
      case Exprs[eId].Op of
        BOP_ADD: Exit(lv + rv);
        BOP_SUB: Exit(lv - rv);
        BOP_MUL: Exit(lv * rv);
        BOP_DIV: Exit(lv div rv);
        BOP_MOD: Exit(lv mod rv);
        BOP_AND: Exit(lv and rv);
        BOP_OR:  Exit(lv or rv);
        BOP_XOR: Exit(lv xor rv);
        BOP_SHL: Exit(lv shl rv);
        BOP_SHR: Exit(lv shr rv);
      else
        Exit(0);
      end;
    end;
    EK_CALL:
    begin
      a := Exprs[eId].A;
      b := Exprs[eId].B;
      if (a >= 0) and (Exprs[a].Kind = EK_IDENT) and (b >= 0) then
      begin
        if OffEqStr(Exprs[a].CanonOff, PChar('ord')) then
          Exit(EvalConstInt(b));
        if OffEqStr(Exprs[a].CanonOff, PChar('succ')) then
          Exit(EvalConstInt(b) + 1);
        if OffEqStr(Exprs[a].CanonOff, PChar('pred')) then
          Exit(EvalConstInt(b) - 1);
        if OffEqStr(Exprs[a].CanonOff, PChar('length')) and (Exprs[b].Kind = EK_STR) then
          Exit(Exprs[b].IVal);
        if OffEqStr(Exprs[a].CanonOff, PChar('sizeof')) and (Exprs[b].Kind = EK_IDENT) then
        begin
          tyId := Int64(LookupTypeByName(Exprs[b].CanonOff));
          if tyId >= 0 then Exit(ComputeLayout(Int32(tyId)));
        end;
        if (OffEqStr(Exprs[a].CanonOff, PChar('low')) or OffEqStr(Exprs[a].CanonOff, PChar('high'))) and
           (Exprs[b].Kind = EK_IDENT) then
        begin
          tyId := Int64(LookupTypeByName(Exprs[b].CanonOff));
          if tyId >= 0 then
          begin
            tyId := Int64(ResolveType(Int32(tyId)));
            ComputeLayout(Int32(tyId));
            if OffEqStr(Exprs[a].CanonOff, PChar('low')) then
            begin
              case Types[Int32(tyId)].Kind of
                TY_BOOL, TY_U8, TY_U16, TY_U32, TY_U64: Exit(0);
                TY_I8:  Exit(-128);
                TY_I16: Exit(-32768);
                TY_I32: Exit(-2147483648);
                TY_I64: Exit(-9223372036854775807 - 1);
                TY_SUBRANGE, TY_ARRAY: Exit(Types[Int32(tyId)].ArrLo);
                TY_ENUM:
                begin
                  lv := 9223372036854775807;
                  for cId := 0 to Int64(ConstCount) - 1 do
                    if Consts[Int32(cId)].TyId = Int32(tyId) then
                    begin
                      ResolveConst(Int32(cId));
                      if Consts[Int32(cId)].IVal < lv then lv := Consts[Int32(cId)].IVal;
                    end;
                  if lv = 9223372036854775807 then lv := 0;
                  Exit(lv);
                end;
              else Exit(0);
              end;
            end
            else
            begin
              case Types[Int32(tyId)].Kind of
                TY_BOOL: Exit(1);
                TY_U8:   Exit(255);
                TY_I8:   Exit(127);
                TY_U16:  Exit(65535);
                TY_I16:  Exit(32767);
                TY_U32:  Exit(4294967295);
                TY_I32:  Exit(2147483647);
                TY_I64:  Exit(9223372036854775807);
                TY_U64:  Exit(-1);
                TY_SUBRANGE, TY_ARRAY: Exit(Types[Int32(tyId)].ArrLo + Types[Int32(tyId)].ArrLen - 1);
                TY_ENUM:
                begin
                  rv := -1;
                  for cId := 0 to Int64(ConstCount) - 1 do
                    if Consts[Int32(cId)].TyId = Int32(tyId) then
                    begin
                      ResolveConst(Int32(cId));
                      if Consts[Int32(cId)].IVal > rv then rv := Consts[Int32(cId)].IVal;
                    end;
                  if rv < 0 then rv := 0;
                  Exit(rv);
                end;
              else Exit(0);
              end;
            end;
          end;
        end;
        { Type cast in const expr: e.g. longint(-1), byte(5), ptrint(0) }
        tyId := Int64(LookupTypeByName(Exprs[a].CanonOff));
        if tyId >= 0 then
          Exit(EvalConstInt(b));
      end;
      Exit(0);
    end;
  else
    Exit(0);
  end;
  Result := 0;
end;

function FindParentVSlot(clsTy, nameOff, paramCnt: Int32): Int32;
var
  t, vm: Int32;
begin
  t := Types[clsTy].ParentTy;
  while t >= 0 do
  begin
    vm := Types[t].FirstVM;
    while vm >= 0 do
    begin
      if (VMethods[vm].SlotIdx >= 0) and OffEq(VMethods[vm].NameOff, nameOff) and
         ((paramCnt < 0) or (VMethods[vm].ParamCount = paramCnt)) then
        Exit(VMethods[vm].SlotIdx);
      vm := VMethods[vm].Next;
    end;
    if Types[t].ParentTy = t then Break;
    t := Types[t].ParentTy;
  end;
  Result := -1;
end;

function AssignClassVSlots(clsTy: Int32): Int32;
var
  t, pCnt, vm, pSlot, fnIdx, mName, i, vp, fp, wantParams, baseSlot: Int32;
begin
  if UseFpcRt = 1 then baseSlot := 9 else baseSlot := 4;
  t := ResolveType(clsTy);
  if (UseFpcRt = 0) and (t = TID_TOBJECT) then Exit(baseSlot);
  if Types[t].Kind <> TY_CLASS then Exit(baseSlot);
  if Types[t].VTableCount > baseSlot then Exit(Types[t].VTableCount);
  if (Types[t].ParentTy >= 0) and (Types[t].ParentTy <> t) then
    pCnt := AssignClassVSlots(Types[t].ParentTy)
  else
    pCnt := baseSlot;

  vm := Types[t].FirstVM;
  while vm >= 0 do
  begin
    { Link implementing TFunc if any (prefer exact arity match for overloads) }
    mName := PoolJoin2(Types[t].NameOff, PChar('__'), VMethods[vm].NameOff);
    if UseFpcRt = 1 then wantParams := VMethods[vm].ParamCount + 1
    else wantParams := VMethods[vm].ParamCount + (1 - VMethods[vm].IsStatic);
    fnIdx := -1;
    for i := 0 to FuncCount - 1 do
    begin
      if OffEq(Funcs[i].NameOff, mName) and (Funcs[i].IsForward = 0) and (Funcs[i].BodyStmt >= 0) then
      begin
        if Funcs[i].ParamCount = wantParams then
        begin
          fnIdx := i;
          Break;
        end;
        if fnIdx < 0 then fnIdx := i;
      end;
    end;
    VMethods[vm].FuncIdx := fnIdx;
    { Copy default parameter expressions from class declaration onto implementation TFunc }
    if fnIdx >= 0 then
    begin
      vp := VMethods[vm].FirstParam;
      fp := Funcs[fnIdx].FirstParam;
      if ((Funcs[fnIdx].IsStatic = 0) or (UseFpcRt = 1)) and (fp >= 0) then fp := Params[fp].Next;
      while (vp >= 0) and (fp >= 0) do
      begin
        if (Params[fp].DefExpr < 0) and (Params[vp].DefExpr >= 0) then
          Params[fp].DefExpr := Params[vp].DefExpr;
        vp := Params[vp].Next;
        fp := Params[fp].Next;
      end;
    end;

    if (VMethods[vm].IsStatic = 0) or (UseFpcRt = 1) then
    begin
      if OffEqStr(VMethods[vm].NameOff, PChar('destroy')) then
      begin
        if UseFpcRt = 1 then VMethods[vm].SlotIdx := 6 else VMethods[vm].SlotIdx := 1;
      end
      else if OffEqStr(VMethods[vm].NameOff, PChar('tostring')) then
      begin
        if UseFpcRt = 1 then VMethods[vm].SlotIdx := 7 else VMethods[vm].SlotIdx := 2;
      end
      else if OffEqStr(VMethods[vm].NameOff, PChar('afterconstruction')) then
      begin
        if UseFpcRt = 1 then VMethods[vm].SlotIdx := 8 else VMethods[vm].SlotIdx := 3;
      end
      else
      begin
        pSlot := FindParentVSlot(t, VMethods[vm].NameOff, VMethods[vm].ParamCount);
        if pSlot >= 0 then
          VMethods[vm].SlotIdx := pSlot
        else if (VMethods[vm].IsVirtual = 1) or (VMethods[vm].IsOverride = 1) or (VMethods[vm].IsAbstract = 1) then
        begin
          VMethods[vm].SlotIdx := pCnt;
          pCnt := pCnt + 1;
        end;
      end;
      if (fnIdx >= 0) and (VMethods[vm].SlotIdx >= 0) then
        Funcs[fnIdx].VSlot := VMethods[vm].SlotIdx;
    end;
    vm := VMethods[vm].Next;
  end;
  Types[t].VTableCount := pCnt;
  Result := pCnt;
end;

function AssignIntfSlots(intfTy: Int32): Int32;
var
  t, pCnt, vm: Int32;
begin
  t := ResolveType(intfTy);
  if Types[t].Kind <> TY_INTF then Exit(0);
  if (Types[t].ParentTy >= 0) and (Types[t].ParentTy <> t) then
    pCnt := AssignIntfSlots(Types[t].ParentTy)
  else
    pCnt := 0;
  vm := Types[t].FirstVM;
  while vm >= 0 do
  begin
    VMethods[vm].SlotIdx := pCnt;
    pCnt := pCnt + 1;
    vm := VMethods[vm].Next;
  end;
  Types[t].VTableCount := pCnt;
  Result := pCnt;
end;

procedure ResolveAllDecls;
var
  i, p, l, ot, vm, imp, pr: Int32;
begin
  { Resolve constants and enum values first }
  for i := 0 to ConstCount - 1 do
    ResolveConst(i);

  { FPC uses PACKENUM 1: size enums by their min/max ordinal value }
  if UseFpcRt = 1 then
  begin
    for i := 0 to TypeCount - 1 do
    begin
      if Types[i].Kind = TY_ENUM then
      begin
        Types[i].ArrLo := 0;
        Types[i].ArrLen := 0;
      end;
    end;
    for i := 0 to ConstCount - 1 do
    begin
      p := Consts[i].TyId;
      if (p >= 0) and (Types[p].Kind = TY_ENUM) then
      begin
        if Consts[i].IVal < Types[p].ArrLo then Types[p].ArrLo := Consts[i].IVal;
        if Consts[i].IVal > Types[p].ArrLen then Types[p].ArrLen := Consts[i].IVal;
      end;
    end;
    for i := 0 to TypeCount - 1 do
    begin
      if Types[i].Kind = TY_ENUM then
      begin
        if (Types[i].ArrLo >= 0) and (Types[i].ArrLen <= 255) then
        begin
          Types[i].Size := 1; Types[i].Align := 1;
        end
        else if (Types[i].ArrLo >= 0) and (Types[i].ArrLen <= 65535) then
        begin
          Types[i].Size := 2; Types[i].Align := 2;
        end
        else
        begin
          Types[i].Size := 4; Types[i].Align := 4;
        end;
      end;
    end;
  end;

  { Resolve all types & compute layouts }
  for i := 0 to TypeCount - 1 do
  begin
    if Types[i].Kind <> TY_ALIAS_REF then
      ComputeLayout(i);
  end;

  { Resolve class interface impls, properties, and interface/class method param types }
  for i := 0 to TypeCount - 1 do
  begin
    if Types[i].Kind = TY_CLASS then
    begin
      imp := Types[i].FirstImpl;
      while imp >= 0 do
      begin
        IntfImpls[imp].IntfTy := ResolveType(IntfImpls[imp].IntfTy);
        imp := IntfImpls[imp].Next;
      end;
      pr := Types[i].FirstProp;
      while pr >= 0 do
      begin
        Props[pr].TyId := ResolveType(Props[pr].TyId);
        if Props[pr].IdxTyId >= 0 then Props[pr].IdxTyId := ResolveType(Props[pr].IdxTyId);
        pr := Props[pr].Next;
      end;
    end
    else if (Types[i].Kind = TY_RECORD) or (Types[i].Kind = TY_OBJECT) then
    begin
      pr := Types[i].FirstProp;
      while pr >= 0 do
      begin
        Props[pr].TyId := ResolveType(Props[pr].TyId);
        if Props[pr].IdxTyId >= 0 then Props[pr].IdxTyId := ResolveType(Props[pr].IdxTyId);
        pr := Props[pr].Next;
      end;
    end;
    if (Types[i].Kind = TY_INTF) or (Types[i].Kind = TY_CLASS) then
    begin
      vm := Types[i].FirstVM;
      while vm >= 0 do
      begin
        VMethods[vm].RetTy := ResolveType(VMethods[vm].RetTy);
        p := VMethods[vm].FirstParam;
        while p >= 0 do
        begin
          Params[p].TyId := ResolveType(Params[p].TyId);
          p := Params[p].Next;
        end;
        vm := VMethods[vm].Next;
      end;
    end;
    if (Types[i].Kind = TY_FUNCPTR) or (Types[i].Kind = TY_METHPTR) or (Types[i].Kind = TY_CLOSURE) then
    begin
      p := Types[i].FirstParam;
      while p >= 0 do
      begin
        Params[p].TyId := ResolveType(Params[p].TyId);
        p := Params[p].Next;
      end;
    end;
  end;

  { Resolve global var types }
  for i := 0 to GlobalCount - 1 do
  begin
    Globals[i].TyId := ResolveType(Globals[i].TyId);
    ComputeLayout(Globals[i].TyId);
  end;

  { Resolve function param/local/return types }
  for i := 0 to FuncCount - 1 do
  begin
    Funcs[i].RetTy := ResolveType(Funcs[i].RetTy);
    ComputeLayout(Funcs[i].RetTy);
    { If method of a TY_CLASS, Self param should be TY_CLASS (not ^TY_CLASS) }
    if (Funcs[i].OwnerOff >= 0) and (Funcs[i].IsStatic = 0) and (Funcs[i].FirstParam >= 0) then
    begin
      ot := LookupTypeByName(Funcs[i].OwnerOff);
      if (ot >= 0) and (Types[ot].Kind = TY_CLASS) then
        Params[Funcs[i].FirstParam].TyId := ot;
    end;
    p := Funcs[i].FirstParam;
    while p >= 0 do
    begin
      Params[p].TyId := ResolveType(Params[p].TyId);
      ComputeLayout(Params[p].TyId);
      p := Params[p].Next;
    end;
    l := Funcs[i].FirstLocal;
    while l >= 0 do
    begin
      Locals[l].TyId := ResolveType(Locals[l].TyId);
      ComputeLayout(Locals[l].TyId);
      l := Locals[l].Next;
    end;
  end;

  { Assign vtable & interface method slots }
  for i := 15 to TypeCount - 1 do
  begin
    if Types[i].Kind = TY_CLASS then AssignClassVSlots(i)
    else if Types[i].Kind = TY_INTF then AssignIntfSlots(i);
  end;
end;

{ ========================================================================= }
{ PIR v1.0.0 HIR Emitter Helpers                                            }
{ ========================================================================= }

function IsAggType(tyId: Int32): Boolean;
var
  t, k: Int32;
begin
  t := ResolveType(tyId);
  k := Types[t].Kind;
  if k = TY_SET then Exit(Types[t].SetBytes > 8);
  Result := (k = TY_RECORD) or (k = TY_OBJECT) or (k = TY_ARRAY) or (k = TY_SLICE) or
            (k = TY_INTF) or (k = TY_METHPTR) or (k = TY_CLOSURE) or
            (k = TY_SHORTSTR) or (k = TY_FILE);
end;

function IsIntLike(tyId: Int32): Boolean;
var
  t, k: Int32;
begin
  t := ResolveType(tyId);
  k := Types[t].Kind;
  if k = TY_SUBRANGE then Exit(True);
  Result := (k = TY_BOOL) or (k = TY_I8) or (k = TY_U8) or
            (k = TY_I16) or (k = TY_U16) or (k = TY_I32) or (k = TY_U32) or
            (k = TY_I64) or (k = TY_U64) or (k = TY_ENUM) or
            ((k = TY_SET) and (Types[t].SetBytes <= 8));
end;

function IsSignedType(tyId: Int32): Boolean;
var
  t, k: Int32;
begin
  t := ResolveType(tyId);
  k := Types[t].Kind;
  if k = TY_SUBRANGE then Exit(IsSignedType(Types[t].ElemTy));
  if k = TY_ENUM then Exit(Types[t].Size >= 4);
  Result := (k = TY_I8) or (k = TY_I16) or (k = TY_I32) or (k = TY_I64);
end;

function IsFloatType(tyId: Int32): Boolean;
var
  k: Int32;
begin
  k := Types[ResolveType(tyId)].Kind;
  Result := (k = TY_F32) or (k = TY_F64);
end;

function IsPtrLike(tyId: Int32): Boolean;
var
  k: Int32;
begin
  k := Types[ResolveType(tyId)].Kind;
  Result := (k = TY_PTR) or (k = TY_STR) or (k = TY_USTR) or (k = TY_CLASS) or
            (k = TY_CLASSREF) or (k = TY_DYNARR) or (k = TY_FUNCPTR);
end;

function TypeBits(tyId: Int32): Int32;
var
  t: Int32;
begin
  t := ResolveType(tyId);
  if Types[t].Kind = TY_SUBRANGE then Exit(TypeBits(Types[t].ElemTy));
  case Types[t].Kind of
    TY_BOOL, TY_I8, TY_U8:   Exit(8);
    TY_I16, TY_U16:          Exit(16);
    TY_I32, TY_U32, TY_F32:  Exit(32);
    TY_ENUM:
    begin
      if Types[t].Size <= 1 then Exit(8)
      else if Types[t].Size <= 2 then Exit(16)
      else Exit(32);
    end;
    TY_I64, TY_U64, TY_F64, TY_PTR, TY_STR, TY_USTR, TY_CLASS, TY_CLASSREF, TY_DYNARR, TY_FUNCPTR, TY_SET: Exit(64);
  else
    Exit(64);
  end;
end;

function PirTypeName(tyId: Int32): PChar;
var
  t: Int32;
begin
  t := ResolveType(tyId);
  if Types[t].Kind = TY_SUBRANGE then Exit(PirTypeName(Types[t].ElemTy));
  case Types[t].Kind of
    TY_VOID:                 Exit(PChar('void'));
    TY_BOOL, TY_I8, TY_U8:   Exit(PChar('i8'));
    TY_I16, TY_U16:          Exit(PChar('i16'));
    TY_I32, TY_U32:          Exit(PChar('i32'));
    TY_ENUM:
    begin
      if Types[t].Size <= 1 then Exit(PChar('i8'))
      else if Types[t].Size <= 2 then Exit(PChar('i16'))
      else Exit(PChar('i32'));
    end;
    TY_I64, TY_U64:          Exit(PChar('i64'));
    TY_F32:                  Exit(PChar('f32'));
    TY_F64:                  Exit(PChar('f64'));
    TY_SET:
    begin
      if Types[t].SetBytes <= 8 then Exit(PChar('i64'))
      else Exit(PChar('ptr'));
    end;
  else
    Exit(PChar('ptr'));
  end;
end;

function FreshReg: Int32;
begin
  Result := NextReg;
  NextReg := NextReg + 1;
end;

function FreshBlk: Int32;
begin
  Result := NextBlk;
  NextBlk := NextBlk + 1;
end;

procedure EmitLabel(bid: Int32);
begin
  SbStr(CurBodyBuf, PChar('L'));
  SbInt(CurBodyBuf, Int64(bid));
  SbChar(CurBodyBuf, 58); { ':' }
  SbNl(CurBodyBuf);
  BlockTerm := 0;
end;

function HasExtern(sym: PChar): Boolean;
var
  i: Int32;
begin
  for i := 0 to ExternCount - 1 do
  begin
    if StrEq(PoolAt(ExternNames[i]), sym) then Exit(True);
  end;
  Result := False;
end;

procedure MarkExtern(sym: PChar);
begin
  if HasExtern(sym) then Exit;
  if ExternCount < MAX_EXTERNS then
  begin
    ExternNames[ExternCount] := PoolAdd(sym);
    ExternCount := ExternCount + 1;
  end;
end;

procedure EnsureLibcExtern(sym, decl: PChar);
begin
  if HasExtern(sym) then Exit;
  MarkExtern(sym);
  SbStr(ExternsBuf, decl);
  SbNl(ExternsBuf);
end;

function EnsureSig(sigName, sigBody: PChar): PChar;
var
  i: Int32;
begin
  for i := 0 to SigCount - 1 do
  begin
    if StrEq(PoolAt(SigNames[i]), sigName) then Exit(PoolAt(SigNames[i]));
  end;
  if SigCount < MAX_SIGS then
  begin
    SigNames[SigCount] := PoolAdd(sigName);
    SigCount := SigCount + 1;
  end;
  SbStr(SigsBuf, PChar('.sig @'));
  SbStr(SigsBuf, sigName);
  SbChar(SigsBuf, 32); { ' ' }
  SbStr(SigsBuf, sigBody);
  SbNl(SigsBuf);
  Result := sigName;
end;

function InternStrLitN(strOff: Int32; slen: Int64): Int32;
var
  i, symId: Int32;
  s, es: PChar;
  k: Int64;
  c: Byte;
  eq: Boolean;
  hex: array[0..7] of Byte;
begin
  s := PoolAt(strOff);
  if slen < 0 then slen := c_strlen(s);
  for i := 0 to StrLitCount - 1 do
  begin
    if Int64(StrLits[i].StrLen) = slen then
    begin
      es := PoolAt(StrLits[i].StrOff);
      eq := True;
      for k := 0 to slen - 1 do
      begin
        if s[k] <> es[k] then begin eq := False; Break; end;
      end;
      if eq then Exit(StrLits[i].SymId);
    end;
  end;
  if StrLitCount >= MAX_STRLITS then Fatal(PChar('too many string literals'));
  symId := StrLitCount;
  StrLits[StrLitCount].StrOff := strOff;
  StrLits[StrLitCount].StrLen := Int32(slen);
  StrLits[StrLitCount].SymId := symId;
  StrLitCount := StrLitCount + 1;

  if (UseBlaiseRt = 1) or (UseFpcRt = 1) then
  begin
    SbStr(DataBuf, PChar('.rodata @__str_'));
    SbInt(DataBuf, Int64(symId));
    SbStr(DataBuf, PChar(', align 8')); SbNl(DataBuf);
    if UseFpcRt = 1 then
    begin
      { FpcStrHdr: codepage=65001:i16, elemsize=1:i16, pad=0:i32, refcnt=-1:i64, len:i64 }
      SbStr(DataBuf, PChar('    .i16 65001, 1')); SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .i32 0')); SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .i64 -1, ')); SbInt(DataBuf, slen); SbNl(DataBuf);
    end
    else
    begin
      SbStr(DataBuf, PChar('    .i64 ')); SbInt(DataBuf, slen); SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .i32 0, -1')); SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .i64 ')); SbInt(DataBuf, slen); SbNl(DataBuf);
    end;
    if slen > 0 then
    begin
      SbStr(DataBuf, PChar('    .bytes "'));
      for k := 0 to slen - 1 do
      begin
        c := s[k];
        if c = 10 then SbStr(DataBuf, PChar('\n'))
        else if c = 13 then SbStr(DataBuf, PChar('\r'))
        else if c = 9 then SbStr(DataBuf, PChar('\t'))
        else if c = 92 then SbStr(DataBuf, PChar('\\'))
        else if c = 34 then SbStr(DataBuf, PChar('\"'))
        else if (c < 32) or (c >= 127) then
        begin
          c_snprintf(PChar(@hex[0]), 8, PChar('\x%02x'), Int32(c));
          SbStr(DataBuf, PChar(@hex[0]));
        end
        else
          SbChar(DataBuf, c);
      end;
      SbStr(DataBuf, PChar('", 0')); SbNl(DataBuf);
    end
    else
    begin
      SbStr(DataBuf, PChar('    .i8 0')); SbNl(DataBuf);
    end;
    SbStr(DataBuf, PChar('.enddata'));
  end
  else
  begin
    SbStr(DataBuf, PChar('.rodata @__str_'));
    SbInt(DataBuf, Int64(symId));
    SbStr(DataBuf, PChar(', align 1')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('    .bytes "'));
    for k := 0 to slen - 1 do
    begin
      c := s[k];
      if c = 10 then SbStr(DataBuf, PChar('\n'))
      else if c = 13 then SbStr(DataBuf, PChar('\r'))
      else if c = 9 then SbStr(DataBuf, PChar('\t'))
      else if c = 92 then SbStr(DataBuf, PChar('\\'))
      else if c = 34 then SbStr(DataBuf, PChar('\"'))
      else if (c < 32) or (c >= 127) then
      begin
        c_snprintf(PChar(@hex[0]), 8, PChar('\x%02x'), Int32(c));
        SbStr(DataBuf, PChar(@hex[0]));
      end
      else
        SbChar(DataBuf, c);
    end;
    SbStr(DataBuf, PChar('", 0')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('.enddata'));
  end;
  SbNl(DataBuf);
  Result := symId;
end;

function InternStrLit(strOff: Int32): Int32;
begin
  Result := InternStrLitN(strOff, -1);
end;

function EmitStrLitVal(strOff: Int32; slen: Int64): TVal;
var
  symId, r, r2: Int32;
begin
  if (UseFpcRt = 1) and (slen = 0) then
  begin
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = const.ptr null')); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;
  symId := InternStrLitN(strOff, slen);
  r := FreshReg();
  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
  SbStr(CurBodyBuf, PChar(' = addr @__str_')); SbInt(CurBodyBuf, Int64(symId)); SbNl(CurBodyBuf);
  if (UseBlaiseRt = 1) or (UseFpcRt = 1) then
  begin
    r2 := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
    SbStr(CurBodyBuf, PChar(' = ptr_add.i64 ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(', 24 [inbounds]')); SbNl(CurBodyBuf);
    r := r2;
  end;
  Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
end;

function EmitAlloca(bytes, align: Int64): Int32;
var
  r: Int32;
begin
  if align < 1 then align := 1;
  r := FreshReg();
  SbStr(CurAllocaBuf, PChar('    '));
  SbReg(CurAllocaBuf, r);
  SbStr(CurAllocaBuf, PChar(' = alloca.ptr '));
  SbInt(CurAllocaBuf, bytes);
  SbStr(CurAllocaBuf, PChar(', align '));
  SbInt(CurAllocaBuf, align);
  SbNl(CurAllocaBuf);
  Result := r;
end;

function LookupGlobalOp(opK, nParams, t1, t2, retHint: Int32): Int32;
var
  i, p1, p2, pt1, pt2, rt, best, bestScore, sc: Int32;
begin
  best := -1; bestScore := -1;
  for i := 0 to FuncCount - 1 do
  begin
    if (Funcs[i].OpKind = opK) and (Funcs[i].ParamCount = nParams) and (Funcs[i].BodyStmt >= 0) then
    begin
      rt := ResolveType(Funcs[i].RetTy);
      if (retHint >= 0) and (rt <> retHint) then
      begin
        if not (IsIntLike(rt) and IsIntLike(retHint)) then Continue;
      end;
      p1 := Funcs[i].FirstParam;
      if p1 < 0 then Continue;
      pt1 := ResolveType(Params[p1].TyId);
      sc := 0;
      if pt1 = t1 then sc := sc + 20
      else if IsIntLike(pt1) and IsIntLike(t1) then
      begin
        sc := sc + 5;
        if IsSignedType(pt1) = IsSignedType(t1) then sc := sc + 5;
      end
      else if (Types[pt1].Kind = TY_RECORD) and (Types[t1].Kind = TY_RECORD) then Continue
      else if (Types[pt1].Kind = TY_RECORD) and IsIntLike(t1) then sc := sc + 2
      else Continue;
      if nParams = 2 then
      begin
        p2 := Params[p1].Next;
        if p2 < 0 then Continue;
        pt2 := ResolveType(Params[p2].TyId);
        if pt2 = t2 then sc := sc + 20
        else if IsIntLike(pt2) and IsIntLike(t2) then sc := sc + 5
        else if (Types[pt2].Kind = TY_RECORD) and IsIntLike(t2) then sc := sc + 2
        else Continue;
      end;
      if (retHint >= 0) and (rt = retHint) then sc := sc + 15;
      if sc > bestScore then begin bestScore := sc; best := i; end;
    end;
  end;
  Result := best;
end;

function EmitOrdinalExpr(eId, dstTy: Int32): TVal;
var
  cId, r: Int32;
  v: TVal;
begin
  if (Exprs[eId].Kind = EK_STR) and (Exprs[eId].IVal = 1) then
  begin
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = const.i8 '));
    SbInt(CurBodyBuf, Int64(Byte(PoolAt(Exprs[eId].TextOff)[0]))); SbNl(CurBodyBuf);
    v.Reg := r; v.TyId := TID_U8; v.IsAddr := 0; v.AlignOvr := 0;
    Exit(EmitCoerce(v, dstTy));
  end;
  if Exprs[eId].Kind = EK_IDENT then
  begin
    cId := LookupConst(Exprs[eId].CanonOff);
    if (cId >= 0) and (Consts[cId].ValKind = 2) and (Consts[cId].StrLen = 1) and
       (LookupLocalSym(Exprs[eId].CanonOff) < 0) then
    begin
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = const.i8 '));
      SbInt(CurBodyBuf, Int64(Byte(PoolAt(Consts[cId].StrOff)[0]))); SbNl(CurBodyBuf);
      v.Reg := r; v.TyId := TID_U8; v.IsAddr := 0; v.AlignOvr := 0;
      Exit(EmitCoerce(v, dstTy));
    end;
  end;
  v := EmitExpr(eId);
  if (Types[ResolveType(v.TyId)].Kind = TY_STR) or (Types[ResolveType(v.TyId)].Kind = TY_SHORTSTR) then
    v := EmitCoerce(v, TID_U8);
  Result := EmitCoerce(v, dstTy);
end;

function EmitCoerce(v: TVal; dstTy: Int32): TVal;
var
  srcTy, dTy, r, sb, db: Int32;
  srcP, dstP: PChar;
begin
  srcTy := ResolveType(v.TyId);
  dTy := ResolveType(dstTy);
  if srcTy = dTy then
  begin
    Result := v;
    Result.TyId := dTy;
    Exit;
  end;

  { FPC ShortString <-> AnsiString / Char / PChar conversions (before IsAggType early exit!) }
  if UseFpcRt = 1 then
  begin
    if (Types[srcTy].Kind = TY_SHORTSTR) and (Types[dTy].Kind = TY_STR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_to_ansi'), PChar('.proc extern @fpc_pir_sstr_to_ansi (%s: ptr) : ptr, cc "c"'));
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_sstr_to_ansi(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    if (Types[srcTy].Kind = TY_SHORTSTR) and (Types[dTy].Kind = TY_PTR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_to_ansi'), PChar('.proc extern @fpc_pir_sstr_to_ansi (%s: ptr) : ptr, cc "c"'));
      EnsureLibcExtern(PChar('fpc_pir_ansi_pchar'), PChar('.proc extern @fpc_pir_ansi_pchar (%s: ptr) : ptr, cc "c"'));
      sb := FreshReg(); r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sb);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_sstr_to_ansi(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_pchar(')); SbReg(CurBodyBuf, sb); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    if (Types[srcTy].Kind = TY_SHORTSTR) and (Types[dTy].Kind = TY_SHORTSTR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_assign'), PChar('.proc extern @fpc_pir_sstr_assign (%d: ptr, %m: i64, %s: ptr) : void, cc "c"'));
      r := EmitAlloca(Types[dTy].Size, 1);
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_assign(')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[dTy].ElemTy));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 1; Result.AlignOvr := 1;
      Exit;
    end;
    if (Types[dTy].Kind = TY_SHORTSTR) and (Types[srcTy].Kind = TY_STR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_from_ansi'), PChar('.proc extern @fpc_pir_sstr_from_ansi (%d: ptr, %m: i64, %s: ptr) : void, cc "c"'));
      r := EmitAlloca(Types[dTy].Size, 1);
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_from_ansi(')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[dTy].ElemTy));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 1; Result.AlignOvr := 1;
      Exit;
    end;
    if (Types[dTy].Kind = TY_SHORTSTR) and (Types[srcTy].Kind = TY_PTR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_from_cstr'), PChar('.proc extern @fpc_pir_sstr_from_cstr (%d: ptr, %m: i64, %s: ptr) : void, cc "c"'));
      r := EmitAlloca(Types[dTy].Size, 1);
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_from_cstr(')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[dTy].ElemTy));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 1; Result.AlignOvr := 1;
      Exit;
    end;
    if (Types[dTy].Kind = TY_SHORTSTR) and (Types[srcTy].Kind = TY_U8) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_from_char'), PChar('.proc extern @fpc_pir_sstr_from_char (%d: ptr, %m: i64, %c: i8) : void, cc "c"'));
      r := EmitAlloca(Types[dTy].Size, 1);
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_from_char(')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[dTy].ElemTy));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 1; Result.AlignOvr := 1;
      Exit;
    end;
    if (Types[srcTy].Kind = TY_SHORTSTR) and (Types[dTy].Kind = TY_U8) then
    begin
      sb := FreshReg(); r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sb);
      SbStr(CurBodyBuf, PChar(' = ptr_add.i64 ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 1 [inbounds]')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = load.i8 ')); SbReg(CurBodyBuf, sb); SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    if (Types[dTy].Kind = TY_STR) and (Types[srcTy].Kind = TY_PTR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_ansi_from_cstr'), PChar('.proc extern @fpc_pir_ansi_from_cstr (%p: ptr) : ptr, cc "c"'));
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_from_cstr(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    if (Types[srcTy].Kind = TY_STR) and (Types[dTy].Kind = TY_PTR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_ansi_pchar'), PChar('.proc extern @fpc_pir_ansi_pchar (%s: ptr) : ptr, cc "c"'));
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_pchar(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    if (Types[dTy].Kind = TY_STR) and (Types[srcTy].Kind = TY_U8) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_ansi_from_char'), PChar('.proc extern @fpc_pir_ansi_from_char (%c: i8) : ptr, cc "c"'));
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_from_char(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    if (Types[srcTy].Kind = TY_STR) and (Types[dTy].Kind = TY_U8) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_ansi_pchar'), PChar('.proc extern @fpc_pir_ansi_pchar (%s: ptr) : ptr, cc "c"'));
      sb := FreshReg(); r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sb);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_pchar(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = load.i8 ')); SbReg(CurBodyBuf, sb); SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    if (Types[srcTy].Kind = TY_STR) and (Types[dTy].Kind = TY_USTR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_ustr_from_ansi'), PChar('.proc extern @fpc_pir_ustr_from_ansi (%s: ptr) : ptr, cc "c"'));
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ustr_from_ansi(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    if (Types[srcTy].Kind = TY_USTR) and (Types[dTy].Kind = TY_STR) then
    begin
      EnsureLibcExtern(PChar('fpc_pir_ustr_to_ansi'), PChar('.proc extern @fpc_pir_ustr_to_ansi (%s: ptr) : ptr, cc "c"'));
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ustr_to_ansi(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
  end;

  if (UseFpcRt = 1) and ((Types[srcTy].Kind = TY_RECORD) <> (Types[dTy].Kind = TY_RECORD)) then
  begin
    sb := LookupGlobalOp(1, 1, srcTy, -1, dTy);
    if sb >= 0 then
    begin
      db := ResolveType(Params[Funcs[sb].FirstParam].TyId);
      if IsAggType(dTy) then
      begin
        r := EmitAlloca(Types[dTy].Size, Types[dTy].Align);
        if not IsAggType(srcTy) then v := EmitCoerce(v, db);
        SbStr(CurBodyBuf, PChar('    call @')); SbStr(CurBodyBuf, PoolAt(Funcs[sb].EmitNameOff));
        SbChar(CurBodyBuf, 40); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 1; Result.AlignOvr := Types[dTy].Align;
        Exit;
      end
      else
      begin
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @')); SbStr(CurBodyBuf, PoolAt(Funcs[sb].EmitNameOff));
        SbChar(CurBodyBuf, 40); SbReg(CurBodyBuf, v.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := ResolveType(Funcs[sb].RetTy); Result.IsAddr := 0; Result.AlignOvr := 0;
        if Result.TyId <> dTy then Result := EmitCoerce(Result, dTy);
        Exit;
      end;
    end;
  end;

  if IsAggType(dTy) and (not IsAggType(srcTy)) then
  begin
    sb := Int32(Types[dTy].Size);
    if Int32(Types[srcTy].Size) > sb then sb := Int32(Types[srcTy].Size);
    if sb < 8 then sb := 8;
    r := EmitAlloca(Int64(sb), 8);
    SbStr(CurBodyBuf, PChar('    store.')); SbStr(CurBodyBuf, PirTypeName(srcTy));
    SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, v.Reg);
    SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 1; Result.AlignOvr := 8;
    Exit;
  end;
  if IsAggType(srcTy) and (not IsAggType(dTy)) then
  begin
    Exit(EmitLoad(v.Reg, dTy, 1));
  end;
  if IsAggType(srcTy) or IsAggType(dTy) then
  begin
    Result := v;
    Result.TyId := dTy;
    Exit;
  end;

  srcP := PirTypeName(srcTy);
  dstP := PirTypeName(dTy);

  { Bool target from int }
  if (Types[dTy].Kind = TY_BOOL) and IsIntLike(srcTy) then
  begin
    if Types[srcTy].Kind = TY_BOOL then
    begin
      Result := v;
      Result.TyId := dTy;
      Exit;
    end;
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    '));
    SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = cmp_ne.'));
    SbStr(CurBodyBuf, srcP);
    SbChar(CurBodyBuf, 32);
    SbReg(CurBodyBuf, v.Reg);
    SbStr(CurBodyBuf, PChar(', 0'));
    SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  { BlaiseRt string <-> PChar / Char conversions }
  if (UseBlaiseRt = 1) and (Types[dTy].Kind = TY_STR) and (Types[srcTy].Kind = TY_PTR) then
  begin
    EnsureLibcExtern(PChar('_StringFromPChar'), PChar('.proc extern @_StringFromPChar (%p: ptr) : ptr, cc "c"'));
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @_StringFromPChar(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;
  if (UseBlaiseRt = 1) and (Types[dTy].Kind = TY_STR) and (Types[srcTy].Kind = TY_U8) then
  begin
    EnsureLibcExtern(PChar('_Chr'), PChar('.proc extern @_Chr (%c: i32) : ptr, cc "c"'));
    sb := FreshReg(); r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sb);
    SbStr(CurBodyBuf, PChar(' = zext.i32 ')); SbReg(CurBodyBuf, v.Reg); SbNl(CurBodyBuf);
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @_Chr(')); SbReg(CurBodyBuf, sb); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;
  if (UseBlaiseRt = 1) and (Types[srcTy].Kind = TY_STR) and (Types[dTy].Kind = TY_U8) then
  begin
    EnsureLibcExtern(PChar('_OrdAt'), PChar('.proc extern @_OrdAt (%s: ptr, %i: i64) : i32, cc "c"'));
    sb := FreshReg(); r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sb);
    SbStr(CurBodyBuf, PChar(' = call @_OrdAt(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = trunc.i8 ')); SbReg(CurBodyBuf, sb); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  if StrEq(srcP, dstP) then
  begin
    Result := v;
    Result.TyId := dTy;
    Exit;
  end;

  { Int <-> Int }
  if IsIntLike(srcTy) and IsIntLike(dTy) then
  begin
    sb := TypeBits(srcTy);
    db := TypeBits(dTy);
    if db > sb then
    begin
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    '));
      SbReg(CurBodyBuf, r);
      if IsSignedType(srcTy) then
        SbStr(CurBodyBuf, PChar(' = sext.'))
      else
        SbStr(CurBodyBuf, PChar(' = zext.'));
      SbStr(CurBodyBuf, dstP);
      SbChar(CurBodyBuf, 32);
      SbReg(CurBodyBuf, v.Reg);
      SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end
    else if db < sb then
    begin
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    '));
      SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = trunc.'));
      SbStr(CurBodyBuf, dstP);
      SbChar(CurBodyBuf, 32);
      SbReg(CurBodyBuf, v.Reg);
      SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
    Result := v; Result.TyId := dTy;
    Exit;
  end;

  { Int -> Float }
  if IsIntLike(srcTy) and IsFloatType(dTy) then
  begin
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    '));
    SbReg(CurBodyBuf, r);
    if IsSignedType(srcTy) then
      SbStr(CurBodyBuf, PChar(' = sitofp.'))
    else
      SbStr(CurBodyBuf, PChar(' = uitofp.'));
    SbStr(CurBodyBuf, dstP);
    SbChar(CurBodyBuf, 32);
    SbReg(CurBodyBuf, v.Reg);
    SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  { Float -> Int }
  if IsFloatType(srcTy) and IsIntLike(dTy) then
  begin
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    '));
    SbReg(CurBodyBuf, r);
    if IsSignedType(dTy) then
      SbStr(CurBodyBuf, PChar(' = fptosi.'))
    else
      SbStr(CurBodyBuf, PChar(' = fptoui.'));
    SbStr(CurBodyBuf, dstP);
    SbChar(CurBodyBuf, 32);
    SbReg(CurBodyBuf, v.Reg);
    SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  { Float <-> Float }
  if IsFloatType(srcTy) and IsFloatType(dTy) then
  begin
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    '));
    SbReg(CurBodyBuf, r);
    if TypeBits(dTy) > TypeBits(srcTy) then
      SbStr(CurBodyBuf, PChar(' = fpext.'))
    else
      SbStr(CurBodyBuf, PChar(' = fptrunc.'));
    SbStr(CurBodyBuf, dstP);
    SbChar(CurBodyBuf, 32);
    SbReg(CurBodyBuf, v.Reg);
    SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  { Ptr <-> Int }
  if IsPtrLike(srcTy) and IsIntLike(dTy) then
  begin
    if TypeBits(dTy) < 32 then
    begin
      sb := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sb);
      SbStr(CurBodyBuf, PChar(' = ptrtoint.i64 ')); SbReg(CurBodyBuf, v.Reg); SbNl(CurBodyBuf);
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = trunc.')); SbStr(CurBodyBuf, dstP);
      SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, sb); SbNl(CurBodyBuf);
    end
    else
    begin
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    '));
      SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = ptrtoint.'));
      SbStr(CurBodyBuf, dstP);
      SbChar(CurBodyBuf, 32);
      SbReg(CurBodyBuf, v.Reg);
      SbNl(CurBodyBuf);
    end;
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  if IsIntLike(srcTy) and IsPtrLike(dTy) then
  begin
    sb := v.Reg;
    if TypeBits(srcTy) < 32 then
    begin
      sb := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sb);
      if IsSignedType(srcTy) then SbStr(CurBodyBuf, PChar(' = sext.i64 '))
      else SbStr(CurBodyBuf, PChar(' = zext.i64 '));
      SbReg(CurBodyBuf, v.Reg); SbNl(CurBodyBuf);
    end;
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    '));
    SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = inttoptr.ptr '));
    SbReg(CurBodyBuf, sb);
    SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := dTy; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  Result := v;
  Result.TyId := dTy;
end;

function EmitLoad(ptrReg, tyId: Int32; alignOvr: Int64): TVal;
var
  t, r: Int32;
  al: Int64;
begin
  t := ResolveType(tyId);
  if Types[t].Kind = TY_VOID then
  begin
    Result.Reg := ptrReg;
    Result.TyId := TID_PTR_VOID;
    Result.IsAddr := 0;
    Result.AlignOvr := 0;
    Exit;
  end;
  if IsAggType(t) then
  begin
    Result.Reg := ptrReg;
    Result.TyId := t;
    Result.IsAddr := 1;
    Result.AlignOvr := alignOvr;
    Exit;
  end;
  al := alignOvr;
  if al <= 0 then al := Types[t].Align;
  if al < 1 then al := 1;
  r := FreshReg();
  SbStr(CurBodyBuf, PChar('    '));
  SbReg(CurBodyBuf, r);
  SbStr(CurBodyBuf, PChar(' = load.'));
  SbStr(CurBodyBuf, PirTypeName(t));
  SbChar(CurBodyBuf, 32);
  SbReg(CurBodyBuf, ptrReg);
  SbStr(CurBodyBuf, PChar(', align '));
  SbInt(CurBodyBuf, al);
  SbNl(CurBodyBuf);
  Result.Reg := r;
  Result.TyId := t;
  Result.IsAddr := 0;
  Result.AlignOvr := 0;
end;

procedure EmitStore(ptrReg, dstTy: Int32; rhs: TVal; alignOvr: Int64);
var
  t, rt, tiR, itabR, p8: Int32;
  al, sz: Int64;
  c: TVal;
begin
  t := ResolveType(dstTy);
  rt := ResolveType(rhs.TyId);
  al := alignOvr;
  if al <= 0 then al := Types[t].Align;
  if al < 1 then al := 1;
  { Assigning class instance (or nil) to interface variable: build 16B fat ptr [obj, itab] }
  if (Types[t].Kind = TY_INTF) and (Types[rt].Kind <> TY_INTF) then
  begin
    if Types[rt].Kind = TY_CLASS then
    begin
      EnsureLibcExtern(PChar('_GetItab'), PChar('.proc extern @_GetItab (%o: ptr, %ti: ptr) : ptr, cc "c"'));
      tiR := FreshReg(); itabR := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, tiR);
      SbStr(CurBodyBuf, PChar(' = addr @typeinfo_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, itabR);
      SbStr(CurBodyBuf, PChar(' = call @_GetItab(')); SbReg(CurBodyBuf, rhs.Reg);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, tiR); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, rhs.Reg);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, ptrReg); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      p8 := EmitPtrOffset(ptrReg, 8);
      SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, itabR);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, p8); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
    end
    else
    begin
      SbStr(CurBodyBuf, PChar('    store.ptr null, ')); SbReg(CurBodyBuf, ptrReg); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      p8 := EmitPtrOffset(ptrReg, 8);
      SbStr(CurBodyBuf, PChar('    store.ptr null, ')); SbReg(CurBodyBuf, p8); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
    end;
    Exit;
  end;
  if ((Types[t].Kind = TY_CLOSURE) or (Types[t].Kind = TY_METHPTR)) and (rhs.IsAddr = 0) then
  begin
    SbStr(CurBodyBuf, PChar('    store.ptr null, ')); SbReg(CurBodyBuf, ptrReg); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
    p8 := EmitPtrOffset(ptrReg, 8);
    SbStr(CurBodyBuf, PChar('    store.ptr null, ')); SbReg(CurBodyBuf, p8); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
    Exit;
  end;
  if Types[t].Kind = TY_SHORTSTR then
  begin
    if Types[rt].Kind = TY_SHORTSTR then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_assign'), PChar('.proc extern @fpc_pir_sstr_assign (%d: ptr, %m: i64, %s: ptr) : void, cc "c"'));
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_assign(')); SbReg(CurBodyBuf, ptrReg);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].ElemTy));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rhs.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end
    else if Types[rt].Kind = TY_STR then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_from_ansi'), PChar('.proc extern @fpc_pir_sstr_from_ansi (%d: ptr, %m: i64, %s: ptr) : void, cc "c"'));
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_from_ansi(')); SbReg(CurBodyBuf, ptrReg);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].ElemTy));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rhs.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end
    else if Types[rt].Kind = TY_PTR then
    begin
      EnsureLibcExtern(PChar('fpc_pir_sstr_from_cstr'), PChar('.proc extern @fpc_pir_sstr_from_cstr (%d: ptr, %m: i64, %s: ptr) : void, cc "c"'));
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_from_cstr(')); SbReg(CurBodyBuf, ptrReg);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].ElemTy));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rhs.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end
    else
    begin
      c := EmitCoerce(rhs, TID_U8);
      EnsureLibcExtern(PChar('fpc_pir_sstr_from_char'), PChar('.proc extern @fpc_pir_sstr_from_char (%d: ptr, %m: i64, %c: i8) : void, cc "c"'));
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_from_char(')); SbReg(CurBodyBuf, ptrReg);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].ElemTy));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, c.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end;
    Exit;
  end;
  if IsAggType(t) then
  begin
    if rhs.IsAddr = 0 then
    begin
      if (UseFpcRt = 1) and (Types[t].Kind = TY_RECORD) then
        rhs := EmitCoerce(rhs, t);
    end;
    sz := Types[t].Size;
    if rhs.IsAddr = 0 then
    begin
      if sz > 0 then
      begin
        SbStr(CurBodyBuf, PChar('    memset ')); SbReg(CurBodyBuf, ptrReg);
        SbStr(CurBodyBuf, PChar(', 0, ')); SbInt(CurBodyBuf, sz);
        SbStr(CurBodyBuf, PChar(', align ')); SbInt(CurBodyBuf, al); SbNl(CurBodyBuf);
      end;
      if (Types[t].Kind = TY_SET) and IsIntLike(rhs.TyId) and (sz >= 8) then
      begin
        c := EmitCoerce(rhs, TID_U64);
        SbStr(CurBodyBuf, PChar('    store.i64 ')); SbReg(CurBodyBuf, c.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, ptrReg); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      end;
      Exit;
    end;
    if sz > 0 then
    begin
      SbStr(CurBodyBuf, PChar('    memcpy '));
      SbReg(CurBodyBuf, ptrReg);
      SbStr(CurBodyBuf, PChar(', '));
      SbReg(CurBodyBuf, rhs.Reg);
      SbStr(CurBodyBuf, PChar(', '));
      SbInt(CurBodyBuf, sz);
      SbStr(CurBodyBuf, PChar(', align '));
      SbInt(CurBodyBuf, al);
      SbNl(CurBodyBuf);
    end;
    Exit;
  end;
  c := EmitCoerce(rhs, t);
  SbStr(CurBodyBuf, PChar('    store.'));
  SbStr(CurBodyBuf, PirTypeName(t));
  SbChar(CurBodyBuf, 32);
  SbReg(CurBodyBuf, c.Reg);
  SbStr(CurBodyBuf, PChar(', '));
  SbReg(CurBodyBuf, ptrReg);
  SbStr(CurBodyBuf, PChar(', align '));
  SbInt(CurBodyBuf, al);
  SbNl(CurBodyBuf);
end;

function LookupLocalSym(canonOff: Int32): Int32;
var
  i: Int32;
begin
  for i := SymCount - 1 downto LocalSymBase do
  begin
    if OffEq(Syms[i].NameOff, canonOff) then Exit(i);
  end;
  Result := -1;
end;

function FindRecordField(recTy, nameOff: Int32): Int32;
var
  t, f: Int32;
begin
  t := ResolveType(recTy);
  if (Types[t].Kind = TY_CLASS) or (Types[t].Kind = TY_OBJECT) then
  begin
    while t >= 0 do
    begin
      f := Types[t].FirstField;
      while f >= 0 do
      begin
        if OffEq(Fields[f].NameOff, nameOff) then Exit(f);
        f := Fields[f].Next;
      end;
      if Types[t].ParentTy = t then Break;
      t := Types[t].ParentTy;
    end;
    Exit(-1);
  end;
  if Types[t].Kind <> TY_RECORD then Exit(-1);
  f := Types[t].FirstField;
  while f >= 0 do
  begin
    if OffEq(Fields[f].NameOff, nameOff) then Exit(f);
    f := Fields[f].Next;
  end;
  Result := -1;
end;

function FindClassProp(clsTy, nameOff: Int32): Int32;
var
  t, pr: Int32;
begin
  t := ResolveType(clsTy);
  while t >= 0 do
  begin
    pr := Types[t].FirstProp;
    while pr >= 0 do
    begin
      if OffEq(Props[pr].NameOff, nameOff) then Exit(pr);
      pr := Props[pr].Next;
    end;
    if Types[t].ParentTy = t then Break;
    t := Types[t].ParentTy;
  end;
  Result := -1;
end;

function FindClassDefaultProp(clsTy: Int32): Int32;
var
  t, pr: Int32;
begin
  t := ResolveType(clsTy);
  while t >= 0 do
  begin
    pr := Types[t].FirstProp;
    while pr >= 0 do
    begin
      if Props[pr].IsDefault = 1 then Exit(pr);
      pr := Props[pr].Next;
    end;
    if Types[t].ParentTy = t then Break;
    t := Types[t].ParentTy;
  end;
  Result := -1;
end;

function FindClassMethodInChain(clsTy, methOff: Int32; argCnt: Int32): Int32;
var
  t, mName, i, best, p, minArgs, userParams: Int32;
begin
  t := ResolveType(clsTy);
  while t >= 0 do
  begin
    mName := PoolJoin2(Types[t].NameOff, PChar('__'), methOff);
    best := -1;
    for i := 0 to FuncCount - 1 do
    begin
      if OffEq(Funcs[i].NameOff, mName) and (Funcs[i].IsForward = 0) then
      begin
        if argCnt < 0 then Exit(i);
        if (Funcs[i].IsStatic = 1) and (UseFpcRt = 0) then userParams := Funcs[i].ParamCount
        else userParams := Funcs[i].ParamCount - 1;
        minArgs := 0;
        p := Funcs[i].FirstParam;
        if ((Funcs[i].IsStatic = 0) or (UseFpcRt = 1)) and (p >= 0) then p := Params[p].Next;
        while p >= 0 do
        begin
          if Params[p].DefExpr < 0 then minArgs := minArgs + 1;
          p := Params[p].Next;
        end;
        if (argCnt >= minArgs) and (argCnt <= userParams) then Exit(i);
      end;
    end;
    if Types[t].ParentTy = t then Break;
    t := Types[t].ParentTy;
  end;
  Result := -1;
end;

function FindIntfMethodSlot(intfTy, methOff: Int32; var vmOut: Int32): Int32;
var
  t, vm: Int32;
begin
  t := ResolveType(intfTy);
  while t >= 0 do
  begin
    vm := Types[t].FirstVM;
    while vm >= 0 do
    begin
      if OffEq(VMethods[vm].NameOff, methOff) then
      begin
        vmOut := vm;
        Exit(VMethods[vm].SlotIdx);
      end;
      vm := VMethods[vm].Next;
    end;
    if Types[t].ParentTy = t then Break;
    t := Types[t].ParentTy;
  end;
  vmOut := -1;
  Result := -1;
end;

function FindParentLocalSlotD(nameOff: Int32; var outTy: Int32; var outDepth: Int32): Int32;
var
  pf, p, l, idx, i, depth: Int32;
begin
  outDepth := 0;
  if CurFuncIdx < 0 then Exit(-1);
  { 1. Check recorded closure captures first }
  for i := 0 to CapCount - 1 do
  begin
    if (CapFunc[i] = CurFuncIdx) and OffEq(CapName[i], nameOff) then
    begin
      outTy := ResolveType(CapTy[i]);
      outDepth := 0;
      Exit(CapSlot[i]);
    end;
  end;
  pf := Funcs[CurFuncIdx].ParentFunc;
  depth := 0;
  while (pf >= 0) and (depth < 16) do
  begin
    { Slot 0 of each env frame holds the parent env pointer; locals/params start at slot 1 }
    idx := 1;
    p := Funcs[pf].FirstParam;
    while p >= 0 do
    begin
      if OffEq(Params[p].NameOff, nameOff) then
      begin
        outTy := ResolveType(Params[p].TyId);
        outDepth := depth;
        Exit(idx);
      end;
      idx := idx + 1;
      p := Params[p].Next;
    end;
    l := Funcs[pf].FirstLocal;
    while l >= 0 do
    begin
      if OffEq(Locals[l].NameOff, nameOff) then
      begin
        outTy := ResolveType(Locals[l].TyId);
        outDepth := depth;
        Exit(idx);
      end;
      idx := idx + 1;
      l := Locals[l].Next;
    end;
    if Types[ResolveType(Funcs[pf].RetTy)].Kind <> TY_VOID then
    begin
      if OffEqStr(nameOff, PChar('result')) or
         ((UseFpcRt = 1) and (Funcs[pf].MethOff >= 0) and OffEq(nameOff, Funcs[pf].MethOff)) then
      begin
        outTy := ResolveType(Funcs[pf].RetTy);
        outDepth := depth;
        Exit(idx);
      end;
    end;
    pf := Funcs[pf].ParentFunc;
    depth := depth + 1;
  end;
  Result := -1;
end;

function EmitEnvAtDepth(depth: Int32): Int32;
var
  reg, d: Int32;
begin
  reg := CurEnvReg;
  for d := 0 to depth - 1 do
    reg := EmitLoad(reg, TID_PTR_VOID, 8).Reg;
  Result := reg;
end;

function FindParentLocalSlot(nameOff: Int32; var outTy: Int32): Int32;
var
  d: Int32;
begin
  Result := FindParentLocalSlotD(nameOff, outTy, d);
end;

function FuncHasChildren(fIdx: Int32): Boolean;
var
  i: Int32;
begin
  for i := 0 to FuncCount - 1 do
  begin
    if Funcs[i].ParentFunc = fIdx then Exit(True);
  end;
  Result := False;
end;

function EmitPtrOffset(baseReg: Int32; offBytes: Int64): Int32;
var
  r: Int32;
begin
  if offBytes = 0 then Exit(baseReg);
  r := FreshReg();
  SbStr(CurBodyBuf, PChar('    '));
  SbReg(CurBodyBuf, r);
  SbStr(CurBodyBuf, PChar(' = ptr_add.i64 '));
  SbReg(CurBodyBuf, baseReg);
  SbStr(CurBodyBuf, PChar(', '));
  SbInt(CurBodyBuf, offBytes);
  SbNl(CurBodyBuf);
  Result := r;
end;

function CommonArithType(aTy, bTy: Int32): Int32;
var
  a, b: Int32;
begin
  a := ResolveType(aTy);
  b := ResolveType(bTy);
  if IsFloatType(a) or IsFloatType(b) then Exit(TID_F64);
  if (Types[a].Kind = TY_U64) or (Types[b].Kind = TY_U64) then Exit(TID_U64);
  if (Types[a].Kind = TY_I64) or (Types[b].Kind = TY_I64) then Exit(TID_I64);
  if (Types[a].Kind = TY_U32) and (Types[b].Kind = TY_U32) then Exit(TID_U32);
  if (Types[a].Kind = TY_U32) or (Types[b].Kind = TY_U32) then Exit(TID_I64);
  if (Types[a].Kind = TY_I32) or (Types[b].Kind = TY_I32) or
     (Types[a].Kind = TY_ENUM) or (Types[b].Kind = TY_ENUM) then Exit(TID_I32);
  if (Types[a].Kind = TY_I16) or (Types[b].Kind = TY_I16) or
     (Types[a].Kind = TY_U16) or (Types[b].Kind = TY_U16) then Exit(TID_I32);
  if (Types[a].Kind = TY_BOOL) and (Types[b].Kind = TY_BOOL) then Exit(TID_BOOL);
  Result := TID_I32;
end;

{ ========================================================================= }
{ LValue & Expression Emission                                              }
{ ========================================================================= }

procedure SbGlobalSym(var sb: TStrBuf; gIdx: Int32);
var
  j, dup, hops, tgt, savedU: Int32;
begin
  hops := 0;
  while (gIdx >= 0) and (Globals[gIdx].AliasOff >= 0) and (hops < 8) do
  begin
    savedU := CurEmitUnitIdx;
    CurEmitUnitIdx := Globals[gIdx].UnitIdx;
    tgt := LookupGlobal(Globals[gIdx].AliasOff);
    CurEmitUnitIdx := savedU;
    if (tgt < 0) or (tgt = gIdx) then Break;
    gIdx := tgt;
    hops := hops + 1;
  end;
  dup := 0;
  for j := 0 to gIdx - 1 do
  begin
    if OffEq(Globals[j].NameOff, Globals[gIdx].NameOff) then
    begin
      dup := 1;
      Break;
    end;
  end;
  SbStr(sb, PChar('@g_'));
  SbStr(sb, PoolAt(Globals[gIdx].NameOff));
  if dup = 1 then
  begin
    SbStr(sb, PChar('__'));
    SbInt(sb, Int64(gIdx));
  end;
end;

function FindClassMethodInChainArgs(clsTy, methOff, argCnt, firstArg: Int32): Int32;
var
  t, mName, fnIdx: Int32;
begin
  if (argCnt < 0) or (firstArg < 0) then
    Exit(FindClassMethodInChain(clsTy, methOff, argCnt));
  t := ResolveType(clsTy);
  while t >= 0 do
  begin
    mName := PoolJoin2(Types[t].NameOff, PChar('__'), methOff);
    fnIdx := LookupFuncOverload(mName, argCnt + 1, firstArg);
    if (fnIdx >= 0) and (argCnt + 1 <= Funcs[fnIdx].ParamCount) then Exit(fnIdx);
    if UseFpcRt = 0 then
    begin
      fnIdx := LookupFuncOverload(mName, argCnt, firstArg);
      if (fnIdx >= 0) and (Funcs[fnIdx].IsStatic = 1) and (argCnt <= Funcs[fnIdx].ParamCount) then Exit(fnIdx);
    end;
    if Types[t].ParentTy = t then Break;
    t := Types[t].ParentTy;
  end;
  Result := FindClassMethodInChain(clsTy, methOff, argCnt);
end;

function FindClassStaticVar(clsTy, nameOff: Int32): Int32;
var
  t, gIdx: Int32;
begin
  t := ResolveType(clsTy);
  while t >= 0 do
  begin
    gIdx := LookupGlobal(PoolJoin2(Types[t].NameOff, PChar('__'), nameOff));
    if gIdx >= 0 then Exit(gIdx);
    if (Types[t].ParentTy < 0) or (Types[t].ParentTy = t) then Break;
    t := ResolveType(Types[t].ParentTy);
  end;
  Result := -1;
end;

function IsValueIdent(canonOff: Int32): Boolean;
var
  pTy, w, wt: Int32;
begin
  w := WithCount - 1;
  while w >= 0 do
  begin
    wt := WithTy[w];
    if (FindRecordField(wt, canonOff) >= 0) or (FindClassProp(wt, canonOff) >= 0) or
       (FindClassStaticVar(wt, canonOff) >= 0) then Exit(True);
    w := w - 1;
  end;
  if LookupLocalSym(canonOff) >= 0 then Exit(True);
  if CurEnvReg >= 0 then
  begin
    pTy := TID_I32;
    if FindParentLocalSlot(canonOff, pTy) >= 0 then Exit(True);
  end;
  if CurOwnerTy >= 0 then
  begin
    if FindRecordField(CurOwnerTy, canonOff) >= 0 then Exit(True);
    if FindClassProp(CurOwnerTy, canonOff) >= 0 then Exit(True);
    if FindClassStaticVar(CurOwnerTy, canonOff) >= 0 then Exit(True);
  end;
  if LookupGlobal(canonOff) >= 0 then Exit(True);
  Result := False;
end;

function EmitLValue(eId: Int32): TVal;
var
  sIdx, gIdx, fIdx, cId, pIdx, pTy, r, bt, bptr, elemTy, idxReg, adjReg, offReg, resReg, statName: Int32;
  base, idxV, loaded, rv: TVal;
  al, elSz: Int64;
begin
  case Exprs[eId].Kind of
    EK_IDENT:
    begin
      { 0. Active `with` scopes (innermost first) }
      pTy := WithCount - 1;
      while pTy >= 0 do
      begin
        bt := WithTy[pTy];
        fIdx := FindRecordField(bt, Exprs[eId].CanonOff);
        if fIdx >= 0 then
        begin
          loaded := EmitLoad(WithSlot[pTy], TID_PTR_VOID, 8);
          r := EmitPtrOffset(loaded.Reg, Fields[fIdx].Offset);
          Result.Reg := r;
          Result.TyId := Fields[fIdx].TyId;
          Result.IsAddr := 1;
          if Types[bt].IsPacked = 1 then Result.AlignOvr := 1
          else Result.AlignOvr := 0;
          Exit;
        end;
        pIdx := FindClassProp(bt, Exprs[eId].CanonOff);
        if (pIdx >= 0) and (Props[pIdx].ReadOff >= 0) then
        begin
          fIdx := FindRecordField(bt, Props[pIdx].ReadOff);
          if fIdx >= 0 then
          begin
            loaded := EmitLoad(WithSlot[pTy], TID_PTR_VOID, 8);
            r := EmitPtrOffset(loaded.Reg, Fields[fIdx].Offset);
            Result.Reg := r;
            Result.TyId := Fields[fIdx].TyId;
            Result.IsAddr := 1;
            Result.AlignOvr := 0;
            Exit;
          end;
        end;
        gIdx := FindClassStaticVar(bt, Exprs[eId].CanonOff);
        if gIdx >= 0 then
        begin
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = addr ')); SbGlobalSym(CurBodyBuf, gIdx); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := Globals[gIdx].TyId; Result.IsAddr := 1; Result.AlignOvr := 0;
          Exit;
        end;
        pTy := pTy - 1;
      end;

      { 1. Local/param scope }
      sIdx := LookupLocalSym(Exprs[eId].CanonOff);
      if sIdx >= 0 then
      begin
        Result.Reg := Syms[sIdx].SlotReg;
        Result.TyId := Syms[sIdx].TyId;
        Result.IsAddr := 1;
        Result.AlignOvr := 0;
        Exit;
      end;

      { 1b. Captured parent local/param in nested proc or closure }
      if CurEnvReg >= 0 then
      begin
        pTy := TID_I32;
        fIdx := 0;
        pIdx := FindParentLocalSlotD(Exprs[eId].CanonOff, pTy, fIdx);
        if pIdx >= 0 then
        begin
          r := EmitPtrOffset(EmitEnvAtDepth(fIdx), Int64(pIdx) * 8);
          loaded := EmitLoad(r, MakePtrType(pTy), 8);
          Result.Reg := loaded.Reg;
          Result.TyId := pTy;
          Result.IsAddr := 1;
          Result.AlignOvr := 0;
          Exit;
        end;
      end;

      { 2. Implicit Self.field inside record or class methods }
      if CurOwnerTy >= 0 then
      begin
        fIdx := FindRecordField(CurOwnerTy, Exprs[eId].CanonOff);
        if fIdx >= 0 then
        begin
          if Types[CurOwnerTy].Kind = TY_CLASS then
            loaded := EmitLoad(CurSelfReg, CurOwnerTy, 8)
          else
            loaded := EmitLoad(CurSelfReg, MakePtrType(CurOwnerTy), 8);
          r := EmitPtrOffset(loaded.Reg, Fields[fIdx].Offset);
          Result.Reg := r;
          Result.TyId := Fields[fIdx].TyId;
          Result.IsAddr := 1;
          if Types[CurOwnerTy].IsPacked = 1 then Result.AlignOvr := 1
          else Result.AlignOvr := 0;
          Exit;
        end;
        { Implicit Self property backed by a field }
        pIdx := FindClassProp(CurOwnerTy, Exprs[eId].CanonOff);
        if (pIdx >= 0) and (Props[pIdx].ReadOff >= 0) then
        begin
          fIdx := FindRecordField(CurOwnerTy, Props[pIdx].ReadOff);
          if fIdx >= 0 then
          begin
            if Types[CurOwnerTy].Kind = TY_CLASS then
              loaded := EmitLoad(CurSelfReg, CurOwnerTy, 8)
            else
              loaded := EmitLoad(CurSelfReg, MakePtrType(CurOwnerTy), 8);
            r := EmitPtrOffset(loaded.Reg, Fields[fIdx].Offset);
            Result.Reg := r;
            Result.TyId := Fields[fIdx].TyId;
            Result.IsAddr := 1;
            Result.AlignOvr := 0;
            Exit;
          end;
        end;
        { Static var of current class or ancestor class }
        gIdx := FindClassStaticVar(CurOwnerTy, Exprs[eId].CanonOff);
        if gIdx >= 0 then
        begin
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = addr ')); SbGlobalSym(CurBodyBuf, gIdx); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := Globals[gIdx].TyId; Result.IsAddr := 1; Result.AlignOvr := 0;
          Exit;
        end;
      end;

      { 3. Global-backed typed const array }
      cId := LookupConst(Exprs[eId].CanonOff);
      if (cId >= 0) and (Consts[cId].ValKind = 4) and (Consts[cId].GlobalIdx >= 0) then
      begin
        gIdx := Consts[cId].GlobalIdx;
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = addr ')); SbGlobalSym(CurBodyBuf, gIdx); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := Globals[gIdx].TyId; Result.IsAddr := 1; Result.AlignOvr := 0;
        Exit;
      end;

      { 4. Global variable }
      gIdx := LookupGlobal(Exprs[eId].CanonOff);
      if gIdx >= 0 then
      begin
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    '));
        SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = addr '));
        SbGlobalSym(CurBodyBuf, gIdx);
        SbNl(CurBodyBuf);
        Result.Reg := r;
        Result.TyId := Globals[gIdx].TyId;
        Result.IsAddr := 1;
        Result.AlignOvr := 0;
        Exit;
      end;

      FatalLineSym(Exprs[eId].Line, PChar('undefined identifier'), PoolAt(Exprs[eId].CanonOff));
    end;

    EK_DEREF:
    begin
      base := EmitExpr(Exprs[eId].A);
      bt := ResolveType(base.TyId);
      if (Types[bt].Kind = TY_PTR) and (Types[bt].ElemTy >= 0) then
        elemTy := ResolveType(Types[bt].ElemTy)
      else
        elemTy := TID_I32;
      Result.Reg := base.Reg;
      Result.TyId := elemTy;
      Result.IsAddr := 1;
      Result.AlignOvr := 0;
      Exit;
    end;

    EK_FIELD:
    begin
      { Static class var: TAnimal.AliveCount or UnitName.GlobalVar }
      if (Exprs[Exprs[eId].A].Kind = EK_IDENT) and (not IsValueIdent(Exprs[Exprs[eId].A].CanonOff)) then
      begin
        bt := LookupTypeByName(Exprs[Exprs[eId].A].CanonOff);
        if (bt >= 0) and (Types[bt].Kind = TY_CLASS) then
        begin
          gIdx := FindClassStaticVar(bt, Exprs[eId].CanonOff);
          if gIdx >= 0 then
          begin
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = addr ')); SbGlobalSym(CurBodyBuf, gIdx); SbNl(CurBodyBuf);
            Result.Reg := r; Result.TyId := Globals[gIdx].TyId; Result.IsAddr := 1; Result.AlignOvr := 0;
            Exit;
          end;
        end;
        pIdx := FindUnitIndex(Exprs[Exprs[eId].A].CanonOff);
        if pIdx >= 0 then
        begin
          ForceUnitIdx := pIdx;
          gIdx := LookupGlobal(Exprs[eId].CanonOff);
          ForceUnitIdx := -1;
          if gIdx >= 0 then
          begin
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = addr ')); SbGlobalSym(CurBodyBuf, gIdx); SbNl(CurBodyBuf);
            Result.Reg := r; Result.TyId := Globals[gIdx].TyId; Result.IsAddr := 1; Result.AlignOvr := 0;
            Exit;
          end;
        end;
      end;

      bt := InferExprType(Exprs[eId].A);
      if Types[bt].Kind = TY_CLASS then
      begin
        base := EmitExpr(Exprs[eId].A);
        fIdx := FindRecordField(bt, Exprs[eId].CanonOff);
        if fIdx >= 0 then
        begin
          Result.Reg := EmitPtrOffset(base.Reg, Fields[fIdx].Offset);
          Result.TyId := Fields[fIdx].TyId;
          Result.IsAddr := 1;
          Result.AlignOvr := 0;
          Exit;
        end;
        { Property backed by a field }
        pIdx := FindClassProp(bt, Exprs[eId].CanonOff);
        if (pIdx >= 0) and (Props[pIdx].ReadOff >= 0) then
        begin
          fIdx := FindRecordField(bt, Props[pIdx].ReadOff);
          if fIdx >= 0 then
          begin
            Result.Reg := EmitPtrOffset(base.Reg, Fields[fIdx].Offset);
            Result.TyId := Fields[fIdx].TyId;
            Result.IsAddr := 1;
            Result.AlignOvr := 0;
            Exit;
          end;
          { Property backed by a getter method (e.g. returning ShortString or record) }
          rv := EmitExpr(eId);
          if rv.IsAddr = 1 then Exit(rv);
          bt := ResolveType(rv.TyId);
          r := EmitAlloca(Types[bt].Size, Types[bt].Align);
          EmitStore(r, bt, rv, 0);
          Result.Reg := r; Result.TyId := bt; Result.IsAddr := 1; Result.AlignOvr := 0;
          Exit;
        end;
        { Zero-arg method returning ShortString/record/array (e.g. sym.realname[1]) }
        if (FindVirtualSlot(bt, Exprs[eId].CanonOff, fIdx) >= 0) or
           (FindClassMethodInChain(bt, Exprs[eId].CanonOff, 0) >= 0) then
        begin
          rv := EmitExpr(eId);
          if rv.IsAddr = 1 then Exit(rv);
          bt := ResolveType(rv.TyId);
          r := EmitAlloca(Types[bt].Size, Types[bt].Align);
          EmitStore(r, bt, rv, 0);
          Result.Reg := r; Result.TyId := bt; Result.IsAddr := 1; Result.AlignOvr := 0;
          Exit;
        end;
        FatalLineSym(Exprs[eId].Line, PChar('unknown class field'), PoolAt(Exprs[eId].CanonOff));
      end;

      base := EmitLValue(Exprs[eId].A);
      bt := ResolveType(base.TyId);
      bptr := base.Reg;
      al := base.AlignOvr;
      { Auto-deref pointer to record }
      if (Types[bt].Kind = TY_PTR) and (Types[bt].ElemTy >= 0) then
      begin
        loaded := EmitLoad(bptr, bt, 8);
        bptr := loaded.Reg;
        bt := ResolveType(Types[bt].ElemTy);
        al := 0;
      end;
      if Types[bt].Kind = TY_SLICE then
      begin
        if OffEqStr(Exprs[eId].CanonOff, PChar('len')) then
        begin
          Result.Reg := EmitPtrOffset(bptr, 8);
          Result.TyId := TID_I64;
          Result.IsAddr := 1;
          Result.AlignOvr := 8;
        end
        else
        begin
          Result.Reg := bptr;
          Result.TyId := MakePtrType(Types[bt].ElemTy);
          Result.IsAddr := 1;
          Result.AlignOvr := 8;
        end;
        Exit;
      end;
      if (Types[bt].Kind = TY_RECORD) or (Types[bt].Kind = TY_OBJECT) then
      begin
        fIdx := FindRecordField(bt, Exprs[eId].CanonOff);
        if fIdx >= 0 then
        begin
          Result.Reg := EmitPtrOffset(bptr, Fields[fIdx].Offset);
          Result.TyId := Fields[fIdx].TyId;
          Result.IsAddr := 1;
          if Types[bt].IsPacked = 1 then Result.AlignOvr := 1
          else Result.AlignOvr := al;
          Exit;
        end;
        pIdx := FindClassProp(bt, Exprs[eId].CanonOff);
        if (pIdx >= 0) and (Props[pIdx].ReadOff >= 0) then
        begin
          fIdx := FindRecordField(bt, Props[pIdx].ReadOff);
          if fIdx >= 0 then
          begin
            Result.Reg := EmitPtrOffset(bptr, Fields[fIdx].Offset);
            Result.TyId := Fields[fIdx].TyId;
            Result.IsAddr := 1;
            if Types[bt].IsPacked = 1 then Result.AlignOvr := 1
            else Result.AlignOvr := al;
            Exit;
          end;
        end;
      end;
      FatalLineSym(Exprs[eId].Line, PChar('unknown field'), PoolAt(Exprs[eId].CanonOff));
    end;

    EK_INDEX:
    begin
      { Class indexed property or default property returns an rvalue (possibly record sret) }
      bt := InferExprType(Exprs[eId].A);
      if (Types[bt].Kind = TY_CLASS) and (FindClassDefaultProp(bt) >= 0) then
      begin
        pIdx := FindClassDefaultProp(bt);
        if (Props[pIdx].ReadOff >= 0) and (FindClassMethodInChain(bt, Props[pIdx].ReadOff, 1) >= 0) then
        begin
          rv := EmitExpr(eId);
          if rv.IsAddr = 1 then Exit(rv);
          bt := ResolveType(rv.TyId);
          r := EmitAlloca(Types[bt].Size, Types[bt].Align);
          EmitStore(r, bt, rv, 0);
          Result.Reg := r; Result.TyId := bt; Result.IsAddr := 1; Result.AlignOvr := 0;
          Exit;
        end;
      end;

      { Evaluate index first, coerce to i64 }
      idxV := EmitOrdinalExpr(Exprs[eId].B, TID_I64);
      idxReg := idxV.Reg;

      { Check if base is an array/slice/dynarray/shortstr/pointer/string expression }
      if Types[bt].Kind = TY_ARRAY then
      begin
        base := EmitLValue(Exprs[eId].A);
        if Types[bt].ArrLo <> 0 then
        begin
          adjReg := FreshReg();
          SbStr(CurBodyBuf, PChar('    '));
          SbReg(CurBodyBuf, adjReg);
          SbStr(CurBodyBuf, PChar(' = sub.i64 '));
          SbReg(CurBodyBuf, idxReg);
          SbStr(CurBodyBuf, PChar(', '));
          SbInt(CurBodyBuf, Types[bt].ArrLo);
          SbNl(CurBodyBuf);
          idxReg := adjReg;
        end;
        elemTy := ResolveType(Types[bt].ElemTy);
        bptr := base.Reg;
      end
      else if Types[bt].Kind = TY_SHORTSTR then
      begin
        base := EmitLValue(Exprs[eId].A);
        if UseFpcRt = 1 then elemTy := TID_CHAR else elemTy := TID_U8;
        bptr := base.Reg;
      end
      else if Types[bt].Kind = TY_DYNARR then
      begin
        base := EmitExpr(Exprs[eId].A);
        elemTy := ResolveType(Types[bt].ElemTy);
        bptr := base.Reg;
      end
      else if Types[bt].Kind = TY_SLICE then
      begin
        base := EmitLValue(Exprs[eId].A);
        loaded := EmitLoad(base.Reg, MakePtrType(Types[bt].ElemTy), 8);
        elemTy := ResolveType(Types[bt].ElemTy);
        bptr := loaded.Reg;
      end
      else if Types[bt].Kind = TY_PTR then
      begin
        base := EmitExpr(Exprs[eId].A);
        elemTy := ResolveType(Types[bt].ElemTy);
        if Types[elemTy].Kind = TY_VOID then elemTy := TID_U8;
        bptr := base.Reg;
      end
      else
      begin
        { TY_STR / TY_USTR (1-based in FPC mode, 0-based in Blaise mode) }
        base := EmitExpr(Exprs[eId].A);
        if Types[bt].Kind = TY_USTR then elemTy := TID_U16
        else if UseFpcRt = 1 then elemTy := TID_CHAR
        else elemTy := TID_U8;
        if UseFpcRt = 1 then
        begin
          adjReg := FreshReg();
          SbStr(CurBodyBuf, PChar('    '));
          SbReg(CurBodyBuf, adjReg);
          SbStr(CurBodyBuf, PChar(' = sub.i64 '));
          SbReg(CurBodyBuf, idxReg);
          SbStr(CurBodyBuf, PChar(', 1'));
          SbNl(CurBodyBuf);
          idxReg := adjReg;
        end;
        bptr := base.Reg;
      end;

      elSz := Types[elemTy].Size;
      if elSz < 1 then elSz := 1;
      if elSz = 1 then
        offReg := idxReg
      else
      begin
        offReg := FreshReg();
        SbStr(CurBodyBuf, PChar('    '));
        SbReg(CurBodyBuf, offReg);
        SbStr(CurBodyBuf, PChar(' = mul.i64 '));
        SbReg(CurBodyBuf, idxReg);
        SbStr(CurBodyBuf, PChar(', '));
        SbInt(CurBodyBuf, elSz);
        SbNl(CurBodyBuf);
      end;
      resReg := FreshReg();
      SbStr(CurBodyBuf, PChar('    '));
      SbReg(CurBodyBuf, resReg);
      SbStr(CurBodyBuf, PChar(' = ptr_add.i64 '));
      SbReg(CurBodyBuf, bptr);
      SbStr(CurBodyBuf, PChar(', '));
      SbReg(CurBodyBuf, offReg);
      SbNl(CurBodyBuf);
      Result.Reg := resReg;
      Result.TyId := elemTy;
      Result.IsAddr := 1;
      Result.AlignOvr := 0;
      Exit;
    end;

    EK_CALL:
    begin
      { FPC unaligned(lvalue) as lvalue }
      if (Exprs[eId].A >= 0) and (Exprs[Exprs[eId].A].Kind = EK_IDENT) and
         OffEqStr(Exprs[Exprs[eId].A].CanonOff, PChar('unaligned')) and (Exprs[eId].B >= 0) then
      begin
        Result := EmitLValue(Exprs[eId].B);
        Result.AlignOvr := 1;
        Exit;
      end;
      { Pascal variable typecast as lvalue: T(lvalue) -> address of lvalue as type T }
      if (Exprs[eId].A >= 0) and (Exprs[Exprs[eId].A].Kind = EK_IDENT) and
         (not IsValueIdent(Exprs[Exprs[eId].A].CanonOff)) and
         (Exprs[eId].B >= 0) and (Exprs[Exprs[eId].B].Next < 0) then
      begin
        bt := LookupTypeByName(Exprs[Exprs[eId].A].CanonOff);
        if bt >= 0 then
        begin
          bt := ResolveType(bt);
          pIdx := Exprs[eId].B;
          if ((Exprs[pIdx].Kind = EK_IDENT) and IsValueIdent(Exprs[pIdx].CanonOff)) or
             (Exprs[pIdx].Kind = EK_FIELD) or (Exprs[pIdx].Kind = EK_INDEX) or (Exprs[pIdx].Kind = EK_DEREF) then
          begin
            elemTy := ResolveType(InferExprType(pIdx));
            if not (((Types[bt].Kind = TY_STR) and (Types[elemTy].Kind = TY_SHORTSTR)) or
                    ((Types[bt].Kind = TY_SHORTSTR) and (Types[elemTy].Kind = TY_STR)) or
                    ((Types[bt].Kind = TY_USTR) and (Types[elemTy].Kind = TY_STR)) or
                    ((Types[bt].Kind = TY_STR) and (Types[elemTy].Kind = TY_USTR))) then
            begin
              base := EmitLValue(pIdx);
              Result.Reg := base.Reg;
              Result.TyId := bt;
              Result.IsAddr := 1;
              Result.AlignOvr := base.AlignOvr;
              Exit;
            end;
          end;
        end;
      end;
      rv := EmitExpr(eId);
      if rv.IsAddr = 1 then Exit(rv);
      bt := ResolveType(rv.TyId);
      if Types[bt].Size > 0 then
      begin
        r := EmitAlloca(Types[bt].Size, Types[bt].Align);
        EmitStore(r, bt, rv, 0);
        Result.Reg := r; Result.TyId := bt; Result.IsAddr := 1; Result.AlignOvr := 0;
        Exit;
      end;
      Result := rv;
      Exit;
    end;
  else
    begin
      { Materialize rvalue into temp alloca slot }
      rv := EmitExpr(eId);
      if rv.IsAddr = 1 then Exit(rv);
      bt := ResolveType(rv.TyId);
      r := EmitAlloca(Types[bt].Size, Types[bt].Align);
      EmitStore(r, bt, rv, 0);
      Result.Reg := r;
      Result.TyId := bt;
      Result.IsAddr := 1;
      Result.AlignOvr := 0;
      Exit;
    end;
  end;
  Result.Reg := 0; Result.TyId := TID_I32; Result.IsAddr := 1; Result.AlignOvr := 0;
end;

{ Lightweight type inference }
function InferExprType(eId: Int32): Int32;
var
  sIdx, gIdx, cId, fIdx, bt, t, a, b, fnIdx, prIdx, vmOut, pTy, pIdx: Int32;
  mName: Int32;
begin
  if eId < 0 then Exit(TID_I32);
  case Exprs[eId].Kind of
    EK_INT:
    begin
      if Exprs[eId].IsBigU64 = 1 then Exit(TID_U64);
      if (Exprs[eId].IVal > 2147483647) or (Exprs[eId].IVal < -2147483648) then Exit(TID_I64);
      Exit(TID_I32);
    end;
    EK_FLOAT: Exit(TID_F64);
    EK_STR:   Exit(TID_STR);
    EK_BOOL:  Exit(TID_BOOL);
    EK_NIL:   Exit(TID_PTR_VOID);
    EK_IS:    Exit(TID_BOOL);
    EK_AS:    Exit(ResolveType(Exprs[eId].B));
    EK_INHERITED:
    begin
      if (CurOwnerTy >= 0) and (Types[CurOwnerTy].ParentTy >= 0) then
      begin
        if Exprs[eId].CanonOff >= 0 then
          fnIdx := FindClassMethodInChain(Types[CurOwnerTy].ParentTy, Exprs[eId].CanonOff, -1)
        else if CurFuncIdx >= 0 then
          fnIdx := FindClassMethodInChain(Types[CurOwnerTy].ParentTy, Funcs[CurFuncIdx].MethOff, -1)
        else
          fnIdx := -1;
        if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
      end;
      Exit(TID_VOID);
    end;
    EK_IDENT:
    begin
      pIdx := WithCount - 1;
      while pIdx >= 0 do
      begin
        t := WithTy[pIdx];
        fIdx := FindRecordField(t, Exprs[eId].CanonOff);
        if fIdx >= 0 then Exit(ResolveType(Fields[fIdx].TyId));
        prIdx := FindClassProp(t, Exprs[eId].CanonOff);
        if prIdx >= 0 then Exit(ResolveType(Props[prIdx].TyId));
        gIdx := FindClassStaticVar(t, Exprs[eId].CanonOff);
        if gIdx >= 0 then Exit(ResolveType(Globals[gIdx].TyId));
        fnIdx := FindClassMethodInChain(t, Exprs[eId].CanonOff, 0);
        if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
        if (Types[t].Kind = TY_CLASS) and (FindVirtualSlot(t, Exprs[eId].CanonOff, vmOut) >= 0) then
          Exit(ResolveType(VMethods[vmOut].RetTy));
        pIdx := pIdx - 1;
      end;
      sIdx := LookupLocalSym(Exprs[eId].CanonOff);
      if sIdx >= 0 then Exit(ResolveType(Syms[sIdx].TyId));
      if CurEnvReg >= 0 then
      begin
        pTy := TID_I32;
        if FindParentLocalSlot(Exprs[eId].CanonOff, pTy) >= 0 then Exit(pTy);
      end;
      if CurOwnerTy >= 0 then
      begin
        fIdx := FindRecordField(CurOwnerTy, Exprs[eId].CanonOff);
        if fIdx >= 0 then Exit(ResolveType(Fields[fIdx].TyId));
        prIdx := FindClassProp(CurOwnerTy, Exprs[eId].CanonOff);
        if prIdx >= 0 then Exit(ResolveType(Props[prIdx].TyId));
        gIdx := FindClassStaticVar(CurOwnerTy, Exprs[eId].CanonOff);
        if gIdx >= 0 then Exit(ResolveType(Globals[gIdx].TyId));
        fnIdx := FindClassMethodInChain(CurOwnerTy, Exprs[eId].CanonOff, 0);
        if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
        if (Types[CurOwnerTy].Kind = TY_CLASS) and (FindVirtualSlot(CurOwnerTy, Exprs[eId].CanonOff, vmOut) >= 0) then
          Exit(ResolveType(VMethods[vmOut].RetTy));
      end;
      cId := LookupConst(Exprs[eId].CanonOff);
      if cId >= 0 then Exit(ResolveType(Consts[cId].TyId));
      gIdx := LookupGlobal(Exprs[eId].CanonOff);
      if gIdx >= 0 then Exit(ResolveType(Globals[gIdx].TyId));
      fnIdx := LookupFunc(Exprs[eId].CanonOff);
      if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
      t := LookupTypeByName(Exprs[eId].CanonOff);
      if t >= 0 then Exit(t);
      Exit(TID_I32);
    end;
    EK_DEREF:
    begin
      bt := InferExprType(Exprs[eId].A);
      if (Types[bt].Kind = TY_PTR) and (Types[bt].ElemTy >= 0) then
        Exit(ResolveType(Types[bt].ElemTy));
      Exit(TID_I32);
    end;
    EK_ADDROF:
    begin
      a := Exprs[eId].A;
      if (a >= 0) and (Exprs[a].Kind = EK_IDENT) and (not IsValueIdent(Exprs[a].CanonOff)) then
      begin
        if (CurOwnerTy >= 0) and (Types[CurOwnerTy].Kind = TY_CLASS) and
           (FindClassMethodInChain(CurOwnerTy, Exprs[a].CanonOff, -1) >= 0) then
          Exit(TID_METHPTR);
        if LookupFunc(Exprs[a].CanonOff) >= 0 then
          Exit(TID_FUNCPTR);
      end;
      if (a >= 0) and (Exprs[a].Kind = EK_FIELD) then
      begin
        if (Exprs[Exprs[a].A].Kind = EK_IDENT) and (not IsValueIdent(Exprs[Exprs[a].A].CanonOff)) and
           (FindUnitIndex(Exprs[Exprs[a].A].CanonOff) >= 0) then
          Exit(TID_FUNCPTR);
        bt := InferExprType(Exprs[a].A);
        if (Types[bt].Kind = TY_CLASS) and (FindClassMethodInChain(bt, Exprs[a].CanonOff, -1) >= 0) then
          Exit(TID_METHPTR);
      end;
      Exit(MakePtrType(InferExprType(Exprs[eId].A)));
    end;
    EK_FIELD:
    begin
      if (Exprs[Exprs[eId].A].Kind = EK_IDENT) and (not IsValueIdent(Exprs[Exprs[eId].A].CanonOff)) then
      begin
        t := LookupTypeByName(Exprs[Exprs[eId].A].CanonOff);
        if (t >= 0) and (Types[t].Kind = TY_CLASS) then
        begin
          gIdx := FindClassStaticVar(t, Exprs[eId].CanonOff);
          if gIdx >= 0 then Exit(ResolveType(Globals[gIdx].TyId));
          if OffEqStr(Exprs[eId].CanonOff, PChar('create')) then Exit(t);
          fnIdx := FindClassMethodInChain(t, Exprs[eId].CanonOff, -1);
          if fnIdx >= 0 then
          begin
            if Funcs[fnIdx].IsCtor = 1 then Exit(t);
            Exit(ResolveType(Funcs[fnIdx].RetTy));
          end;
        end;
        if FindUnitIndex(Exprs[Exprs[eId].A].CanonOff) >= 0 then
        begin
          gIdx := LookupGlobal(Exprs[eId].CanonOff);
          if gIdx >= 0 then Exit(ResolveType(Globals[gIdx].TyId));
          cId := LookupConst(Exprs[eId].CanonOff);
          if cId >= 0 then Exit(ResolveType(Consts[cId].TyId));
          fnIdx := LookupFunc(Exprs[eId].CanonOff);
          if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
        end;
      end;
      bt := InferExprType(Exprs[eId].A);
      if (Types[bt].Kind = TY_PTR) and (Types[bt].ElemTy >= 0) then
        bt := ResolveType(Types[bt].ElemTy);
      if Types[bt].Kind = TY_SLICE then
      begin
        if OffEqStr(Exprs[eId].CanonOff, PChar('len')) then Exit(TID_I64);
        Exit(MakePtrType(Types[bt].ElemTy));
      end;
      if Types[bt].Kind = TY_CLASS then
      begin
        if OffEqStr(Exprs[eId].CanonOff, PChar('classname')) or
           OffEqStr(Exprs[eId].CanonOff, PChar('tostring')) then Exit(TID_STR);
        fIdx := FindRecordField(bt, Exprs[eId].CanonOff);
        if fIdx >= 0 then Exit(ResolveType(Fields[fIdx].TyId));
        prIdx := FindClassProp(bt, Exprs[eId].CanonOff);
        if prIdx >= 0 then Exit(ResolveType(Props[prIdx].TyId));
        fnIdx := FindClassMethodInChain(bt, Exprs[eId].CanonOff, -1);
        if fnIdx >= 0 then
        begin
          if Funcs[fnIdx].IsCtor = 1 then Exit(bt);
          Exit(ResolveType(Funcs[fnIdx].RetTy));
        end;
        if FindVirtualSlot(bt, Exprs[eId].CanonOff, vmOut) >= 0 then
          Exit(ResolveType(VMethods[vmOut].RetTy));
      end;
      if Types[bt].Kind = TY_CLASSREF then
      begin
        t := ResolveType(Types[bt].ElemTy);
        if t < 0 then t := TID_TOBJECT;
        if OffEqStr(Exprs[eId].CanonOff, PChar('create')) then Exit(t);
        if FindVirtualSlot(t, Exprs[eId].CanonOff, vmOut) >= 0 then
          Exit(ResolveType(VMethods[vmOut].RetTy));
        fnIdx := FindClassMethodInChain(t, Exprs[eId].CanonOff, -1);
        if fnIdx >= 0 then
        begin
          if Funcs[fnIdx].IsCtor = 1 then Exit(t);
          Exit(ResolveType(Funcs[fnIdx].RetTy));
        end;
      end;
      if Types[bt].Kind = TY_INTF then
      begin
        if FindIntfMethodSlot(bt, Exprs[eId].CanonOff, vmOut) >= 0 then
          Exit(ResolveType(VMethods[vmOut].RetTy));
        prIdx := FindClassProp(bt, Exprs[eId].CanonOff);
        if prIdx >= 0 then Exit(ResolveType(Props[prIdx].TyId));
      end;
      if (Types[bt].Kind = TY_RECORD) or (Types[bt].Kind = TY_OBJECT) then
      begin
        fIdx := FindRecordField(bt, Exprs[eId].CanonOff);
        if fIdx >= 0 then Exit(ResolveType(Fields[fIdx].TyId));
        prIdx := FindClassProp(bt, Exprs[eId].CanonOff);
        if prIdx >= 0 then Exit(ResolveType(Props[prIdx].TyId));
        t := bt;
        while t >= 0 do
        begin
          fnIdx := LookupFunc(PoolJoin2(Types[t].NameOff, PChar('__'), Exprs[eId].CanonOff));
          if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
          if (Types[t].Kind <> TY_OBJECT) or (Types[t].ParentTy = t) then Break;
          t := Types[t].ParentTy;
        end;
      end;
      Exit(TID_I32);
    end;
    EK_INDEX:
    begin
      { 2-index default indexed property: obj[i, j] }
      if Exprs[Exprs[eId].A].Kind = EK_INDEX then
      begin
        t := InferExprType(Exprs[Exprs[eId].A].A);
        if (Types[t].Kind = TY_CLASS) or (Types[t].Kind = TY_INTF) then
        begin
          prIdx := FindClassDefaultProp(t);
          if prIdx >= 0 then Exit(ResolveType(Props[prIdx].TyId));
        end;
      end;
      { Active `with` indexed property: Items[I] }
      if Exprs[Exprs[eId].A].Kind = EK_IDENT then
      begin
        pIdx := WithCount - 1;
        while pIdx >= 0 do
        begin
          t := WithTy[pIdx];
          if Types[t].Kind = TY_CLASS then
          begin
            if FindRecordField(t, Exprs[Exprs[eId].A].CanonOff) < 0 then
            begin
              prIdx := FindClassProp(t, Exprs[Exprs[eId].A].CanonOff);
              if (prIdx >= 0) and (Props[prIdx].IdxTyId >= 0) then Exit(ResolveType(Props[prIdx].TyId));
            end;
          end;
          pIdx := pIdx - 1;
        end;
      end;
      { Implicit Self indexed property: Items[I] }
      if (Exprs[Exprs[eId].A].Kind = EK_IDENT) and (CurOwnerTy >= 0) and (Types[CurOwnerTy].Kind = TY_CLASS) then
      begin
        if (LookupLocalSym(Exprs[Exprs[eId].A].CanonOff) < 0) and
           (FindRecordField(CurOwnerTy, Exprs[Exprs[eId].A].CanonOff) < 0) then
        begin
          prIdx := FindClassProp(CurOwnerTy, Exprs[Exprs[eId].A].CanonOff);
          if (prIdx >= 0) and (Props[prIdx].IdxTyId >= 0) then Exit(ResolveType(Props[prIdx].TyId));
        end;
      end;
      { Indexed property access like Lines.Strings[I] }
      if Exprs[Exprs[eId].A].Kind = EK_FIELD then
      begin
        t := InferExprType(Exprs[Exprs[eId].A].A);
        if (Types[t].Kind = TY_CLASS) or (Types[t].Kind = TY_INTF) then
        begin
          prIdx := FindClassProp(t, Exprs[Exprs[eId].A].CanonOff);
          if (prIdx >= 0) and (Props[prIdx].IdxTyId >= 0) then Exit(ResolveType(Props[prIdx].TyId));
        end;
      end;
      bt := InferExprType(Exprs[eId].A);
      if (Types[bt].Kind = TY_ARRAY) or (Types[bt].Kind = TY_SLICE) or (Types[bt].Kind = TY_DYNARR) then
        Exit(ResolveType(Types[bt].ElemTy));
      if (Types[bt].Kind = TY_SHORTSTR) or (Types[bt].Kind = TY_STR) then
      begin
        if UseFpcRt = 1 then Exit(TID_CHAR) else Exit(TID_U8);
      end;
      if Types[bt].Kind = TY_USTR then Exit(TID_U16);
      if Types[bt].Kind = TY_PTR then
      begin
        t := ResolveType(Types[bt].ElemTy);
        if Types[t].Kind = TY_VOID then Exit(TID_U8);
        Exit(t);
      end;
      if (Types[bt].Kind = TY_CLASS) or (Types[bt].Kind = TY_INTF) then
      begin
        prIdx := FindClassDefaultProp(bt);
        if prIdx >= 0 then Exit(ResolveType(Props[prIdx].TyId));
      end;
      Exit(TID_U8);
    end;
    EK_UNOP:
    begin
      bt := InferExprType(Exprs[eId].A);
      if Exprs[eId].Op = UOP_NOT then
      begin
        if Types[bt].Kind = TY_BOOL then Exit(TID_BOOL);
        Exit(bt);
      end;
      Exit(bt);
    end;
    EK_BINOP:
    begin
      case Exprs[eId].Op of
        BOP_EQ, BOP_NE, BOP_LT, BOP_LE, BOP_GT, BOP_GE, BOP_IN: Exit(TID_BOOL);
        BOP_FDIV: Exit(TID_F64);
      else
        begin
          a := InferExprType(Exprs[eId].A);
          b := InferExprType(Exprs[eId].B);
          if Types[a].Kind = TY_RECORD then Exit(a);
          if Types[a].Kind = TY_SET then Exit(a);
          if Types[a].Kind = TY_DYNARR then Exit(a);
          if (Types[a].Kind = TY_STR) and (Exprs[eId].Op = BOP_ADD) then Exit(TID_STR);
          if (UseFpcRt = 1) and (Exprs[eId].Op = BOP_ADD) and
             ((a = TID_CHAR) or (b = TID_CHAR) or (Types[a].Kind = TY_SHORTSTR) or (Types[b].Kind = TY_SHORTSTR) or (Types[b].Kind = TY_STR)) then
            Exit(TID_STR);
          if (Types[a].Kind = TY_PTR) and ((Exprs[eId].Op = BOP_ADD) or (Exprs[eId].Op = BOP_SUB)) then Exit(a);
          if ((Exprs[eId].Op = BOP_AND) or (Exprs[eId].Op = BOP_OR)) and
             ((Types[a].Kind = TY_BOOL) or (Types[b].Kind = TY_BOOL)) then Exit(TID_BOOL);
          Exit(CommonArithType(a, b));
        end;
      end;
    end;
    EK_CALL:
    begin
      a := Exprs[eId].A;
      if (a >= 0) and (Exprs[a].Kind = EK_IDENT) then
      begin
        { Check if calling a funcptr / methptr / closure variable }
        sIdx := LookupLocalSym(Exprs[a].CanonOff);
        if sIdx >= 0 then
        begin
          t := ResolveType(Syms[sIdx].TyId);
          if (Types[t].Kind = TY_FUNCPTR) or (Types[t].Kind = TY_METHPTR) or (Types[t].Kind = TY_CLOSURE) then
            Exit(ResolveType(Types[t].ElemTy));
        end;
        gIdx := LookupGlobal(Exprs[a].CanonOff);
        if gIdx >= 0 then
        begin
          t := ResolveType(Globals[gIdx].TyId);
          if (Types[t].Kind = TY_FUNCPTR) or (Types[t].Kind = TY_METHPTR) or (Types[t].Kind = TY_CLOSURE) then
            Exit(ResolveType(Types[t].ElemTy));
        end;
        t := LookupTypeByName(Exprs[a].CanonOff);
        if t >= 0 then Exit(t);
        if OffEqStr(Exprs[a].CanonOff, PChar('sizeof')) or
           OffEqStr(Exprs[a].CanonOff, PChar('ord')) or
           OffEqStr(Exprs[a].CanonOff, PChar('low')) or
           OffEqStr(Exprs[a].CanonOff, PChar('high')) or
           OffEqStr(Exprs[a].CanonOff, PChar('length')) or
           OffEqStr(Exprs[a].CanonOff, PChar('pos')) or
           OffEqStr(Exprs[a].CanonOff, PChar('posex')) or
           OffEqStr(Exprs[a].CanonOff, PChar('trunc')) or
           OffEqStr(Exprs[a].CanonOff, PChar('round')) or
           OffEqStr(Exprs[a].CanonOff, PChar('floor')) or
           OffEqStr(Exprs[a].CanonOff, PChar('ceil')) or
           OffEqStr(Exprs[a].CanonOff, PChar('strtoint64')) or
           OffEqStr(Exprs[a].CanonOff, PChar('fileage')) then Exit(TID_I64);
        if OffEqStr(Exprs[a].CanonOff, PChar('strtoint')) or
           OffEqStr(Exprs[a].CanonOff, PChar('ordat')) or
           OffEqStr(Exprs[a].CanonOff, PChar('paramcount')) or
           OffEqStr(Exprs[a].CanonOff, PChar('getprocessid')) or
           OffEqStr(Exprs[a].CanonOff, PChar('exec')) or
           OffEqStr(Exprs[a].CanonOff, PChar('processexitcode')) or
           OffEqStr(Exprs[a].CanonOff, PChar('comparetext')) or
           OffEqStr(Exprs[a].CanonOff, PChar('comparestr')) then Exit(TID_I32);
        if OffEqStr(Exprs[a].CanonOff, PChar('sametext')) or
           OffEqStr(Exprs[a].CanonOff, PChar('assigned')) or
           OffEqStr(Exprs[a].CanonOff, PChar('supports')) or
           OffEqStr(Exprs[a].CanonOff, PChar('odd')) or
           OffEqStr(Exprs[a].CanonOff, PChar('fileexists')) or
           OffEqStr(Exprs[a].CanonOff, PChar('renamefile')) or
           OffEqStr(Exprs[a].CanonOff, PChar('setcurrentdir')) or
           OffEqStr(Exprs[a].CanonOff, PChar('processrunning')) or
           OffEqStr(Exprs[a].CanonOff, PChar('directoryexists')) or
           OffEqStr(Exprs[a].CanonOff, PChar('forcedirectories')) then Exit(TID_BOOL);
        if OffEqStr(Exprs[a].CanonOff, PChar('sqrt')) or
           OffEqStr(Exprs[a].CanonOff, PChar('sin')) or
           OffEqStr(Exprs[a].CanonOff, PChar('cos')) or
           OffEqStr(Exprs[a].CanonOff, PChar('tan')) or
           OffEqStr(Exprs[a].CanonOff, PChar('ln')) or
           OffEqStr(Exprs[a].CanonOff, PChar('exp')) or
           OffEqStr(Exprs[a].CanonOff, PChar('power')) or
           OffEqStr(Exprs[a].CanonOff, PChar('strtodouble')) then Exit(TID_F64);
        if OffEqStr(Exprs[a].CanonOff, PChar('chr')) then
        begin
          if UseBlaiseRt = 1 then Exit(TID_STR)
          else if UseFpcRt = 1 then Exit(TID_CHAR)
          else Exit(TID_U8);
        end;
        if OffEqStr(Exprs[a].CanonOff, PChar('getmem')) or
           OffEqStr(Exprs[a].CanonOff, PChar('reallocmem')) or
           OffEqStr(Exprs[a].CanonOff, PChar('processcreate')) or
           OffEqStr(Exprs[a].CanonOff, PChar('methodaddress')) then Exit(TID_PTR_VOID);
        if OffEqStr(Exprs[a].CanonOff, PChar('default')) and (Exprs[eId].B >= 0) and
           (Exprs[Exprs[eId].B].Kind = EK_IDENT) then
        begin
          t := LookupTypeByName(Exprs[Exprs[eId].B].CanonOff);
          if t >= 0 then Exit(t);
        end;
        if (OffEqStr(Exprs[a].CanonOff, PChar('copy')) or
            OffEqStr(Exprs[a].CanonOff, PChar('succ')) or
            OffEqStr(Exprs[a].CanonOff, PChar('pred'))) and (Exprs[eId].B >= 0) then
          Exit(InferExprType(Exprs[eId].B));
        if OffEqStr(Exprs[a].CanonOff, PChar('paramstr')) or
           OffEqStr(Exprs[a].CanonOff, PChar('inttostr')) or
           OffEqStr(Exprs[a].CanonOff, PChar('int64tostr')) or
           OffEqStr(Exprs[a].CanonOff, PChar('uint64tostr')) or
           OffEqStr(Exprs[a].CanonOff, PChar('doubletostr')) or
           OffEqStr(Exprs[a].CanonOff, PChar('singletostr')) or
           OffEqStr(Exprs[a].CanonOff, PChar('uppercase')) or
           OffEqStr(Exprs[a].CanonOff, PChar('lowercase')) or
           OffEqStr(Exprs[a].CanonOff, PChar('trim')) or
           OffEqStr(Exprs[a].CanonOff, PChar('upcase')) or
           OffEqStr(Exprs[a].CanonOff, PChar('format')) or
           OffEqStr(Exprs[a].CanonOff, PChar('readfile')) or
           OffEqStr(Exprs[a].CanonOff, PChar('getcurrentdir')) or
           OffEqStr(Exprs[a].CanonOff, PChar('gettempdir')) or
           OffEqStr(Exprs[a].CanonOff, PChar('gettempfilename')) or
           OffEqStr(Exprs[a].CanonOff, PChar('listdir')) or
           OffEqStr(Exprs[a].CanonOff, PChar('readlink')) or
           OffEqStr(Exprs[a].CanonOff, PChar('getenvvar')) or
           OffEqStr(Exprs[a].CanonOff, PChar('getenvironmentvariable')) or
           OffEqStr(Exprs[a].CanonOff, PChar('extractfilename')) or
           OffEqStr(Exprs[a].CanonOff, PChar('extractfiledir')) or
           OffEqStr(Exprs[a].CanonOff, PChar('extractfilepath')) or
           OffEqStr(Exprs[a].CanonOff, PChar('extractfileext')) or
           OffEqStr(Exprs[a].CanonOff, PChar('changefileext')) or
           OffEqStr(Exprs[a].CanonOff, PChar('includetrailingpathdelimiter')) or
           OffEqStr(Exprs[a].CanonOff, PChar('excludetrailingpathdelimiter')) or
           OffEqStr(Exprs[a].CanonOff, PChar('currentexceptionmessage')) or
           OffEqStr(Exprs[a].CanonOff, PChar('processreadoutput')) or
           OffEqStr(Exprs[a].CanonOff, PChar('expandfilename')) then Exit(TID_STR);
        if OffEqStr(Exprs[a].CanonOff, PChar('abs')) and (Exprs[eId].B >= 0) then
          Exit(InferExprType(Exprs[eId].B));
        pIdx := WithCount - 1;
        while pIdx >= 0 do
        begin
          t := WithTy[pIdx];
          fnIdx := FindClassMethodInChain(t, Exprs[a].CanonOff, -1);
          if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
          if (Types[t].Kind = TY_CLASS) and (FindVirtualSlot(t, Exprs[a].CanonOff, vmOut) >= 0) then
            Exit(ResolveType(VMethods[vmOut].RetTy));
          pIdx := pIdx - 1;
        end;
        fnIdx := LookupFunc(Exprs[a].CanonOff);
        if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
        if CurOwnerTy >= 0 then
        begin
          fnIdx := FindClassMethodInChain(CurOwnerTy, Exprs[a].CanonOff, -1);
          if fnIdx >= 0 then Exit(ResolveType(Funcs[fnIdx].RetTy));
          if (Types[CurOwnerTy].Kind = TY_CLASS) and (FindVirtualSlot(CurOwnerTy, Exprs[a].CanonOff, vmOut) >= 0) then
            Exit(ResolveType(VMethods[vmOut].RetTy));
        end;
      end
      else if (a >= 0) and (Exprs[a].Kind = EK_FIELD) then
      begin
        Exit(InferExprType(a));
      end
      else if (a >= 0) and (Exprs[a].Kind = EK_INDEX) then
      begin
        t := InferExprType(a);
        if (Types[t].Kind = TY_FUNCPTR) or (Types[t].Kind = TY_METHPTR) or (Types[t].Kind = TY_CLOSURE) then
          Exit(ResolveType(Types[t].ElemTy));
      end;
      Exit(TID_I32);
    end;
  else
    Exit(TID_I32);
  end;
  Result := TID_I32;
end;

function EmitStrConcat(a, b: TVal): TVal;
var
  la, lb, sum, tot, buf, p2, p3, r: Int32;
begin
  if UseFpcRt = 1 then
  begin
    a := EmitCoerce(a, TID_STR);
    b := EmitCoerce(b, TID_STR);
    EnsureLibcExtern(PChar('fpc_pir_ansi_concat'), PChar('.proc extern @fpc_pir_ansi_concat (%a: ptr, %b: ptr) : ptr, cc "c"'));
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_concat(')); SbReg(CurBodyBuf, a.Reg);
    SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, b.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;
  if UseBlaiseRt = 1 then
  begin
    EnsureLibcExtern(PChar('_StringConcat'), PChar('.proc extern @_StringConcat (%a: ptr, %b: ptr) : ptr, cc "c"'));
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @_StringConcat(')); SbReg(CurBodyBuf, a.Reg);
    SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, b.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;
  EnsureLibcExtern(PChar('strlen'), PChar('.proc extern @strlen (%s: ptr) : i64, cc "c"'));
  EnsureLibcExtern(PChar('malloc'), PChar('.proc extern @malloc (%n: i64) : ptr, cc "c"'));
  EnsureLibcExtern(PChar('memcpy'), PChar('.proc extern @memcpy (%d: ptr, %s: ptr, %n: i64) : ptr, cc "c"'));
  la := FreshReg(); lb := FreshReg(); sum := FreshReg();
  tot := FreshReg(); buf := FreshReg(); p2 := FreshReg(); p3 := FreshReg();

  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, la);
  SbStr(CurBodyBuf, PChar(' = call @strlen(')); SbReg(CurBodyBuf, a.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, lb);
  SbStr(CurBodyBuf, PChar(' = call @strlen(')); SbReg(CurBodyBuf, b.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sum);
  SbStr(CurBodyBuf, PChar(' = add.i64 ')); SbReg(CurBodyBuf, la); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lb); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, tot);
  SbStr(CurBodyBuf, PChar(' = add.i64 ')); SbReg(CurBodyBuf, sum); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, buf);
  SbStr(CurBodyBuf, PChar(' = call @malloc(')); SbReg(CurBodyBuf, tot); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    call @memcpy(')); SbReg(CurBodyBuf, buf); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, a.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, la); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, p2);
  SbStr(CurBodyBuf, PChar(' = ptr_add.i64 ')); SbReg(CurBodyBuf, buf); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, la); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    call @memcpy(')); SbReg(CurBodyBuf, p2); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, b.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lb); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, p3);
  SbStr(CurBodyBuf, PChar(' = ptr_add.i64 ')); SbReg(CurBodyBuf, buf); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, sum); SbNl(CurBodyBuf);

  SbStr(CurBodyBuf, PChar('    store.i8 0, ')); SbReg(CurBodyBuf, p3); SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);

  Result.Reg := buf; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
end;

function EmitWrite(firstArg: Int32; newline: Boolean): TVal;
var
  arg, fmtSym, fp, tp, fs, sel, ts, fsp, fd, bt: Int32;
  v, cv, fv: TVal;
  tk: Int32;
  hasFile: Boolean;
begin
  if UseFpcRt = 1 then
  begin
    hasFile := False;
    arg := firstArg;
    fv.Reg := 0;
    if arg >= 0 then
    begin
      bt := InferExprType(arg);
      if (Types[bt].Kind = TY_FILE) or
         ((Types[bt].Kind = TY_RECORD) and (OffEqStr(Types[bt].NameOff, PChar('text')) or OffEqStr(Types[bt].NameOff, PChar('textfile')))) then
      begin
        fv := EmitLValue(arg);
        hasFile := True;
        arg := Exprs[arg].Next;
      end;
    end;
    if not hasFile then
    begin
      fv.Reg := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, fv.Reg);
      SbStr(CurBodyBuf, PChar(' = const.ptr null')); SbNl(CurBodyBuf);
    end;
    while arg >= 0 do
    begin
      v := EmitExpr(arg);
      tk := Types[ResolveType(v.TyId)].Kind;
      if tk = TY_BOOL then
      begin
        EnsureLibcExtern(PChar('fpc_pir_write_bool'), PChar('.proc extern @fpc_pir_write_bool (%f: ptr, %b: i32, %w: i32) : void, cc "c"'));
        cv := EmitCoerce(v, TID_I32);
        SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_bool(')); SbReg(CurBodyBuf, fv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
      end
      else if tk = TY_SHORTSTR then
      begin
        EnsureLibcExtern(PChar('fpc_pir_write_sstr'), PChar('.proc extern @fpc_pir_write_sstr (%f: ptr, %s: ptr, %w: i32) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_sstr(')); SbReg(CurBodyBuf, fv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
      end
      else if tk = TY_STR then
      begin
        EnsureLibcExtern(PChar('fpc_pir_write_ansi'), PChar('.proc extern @fpc_pir_write_ansi (%f: ptr, %s: ptr, %w: i32) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_ansi(')); SbReg(CurBodyBuf, fv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
      end
      else if (tk = TY_PTR) and (Types[ResolveType(v.TyId)].ElemTy = TID_U8) then
      begin
        EnsureLibcExtern(PChar('fpc_pir_write_cstr'), PChar('.proc extern @fpc_pir_write_cstr (%f: ptr, %s: ptr, %w: i32) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_cstr(')); SbReg(CurBodyBuf, fv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
      end
      else if IsFloatType(v.TyId) then
      begin
        EnsureLibcExtern(PChar('fpc_pir_write_float'), PChar('.proc extern @fpc_pir_write_float (%f: ptr, %v: f64, %w: i32, %p: i32) : void, cc "c"'));
        cv := EmitCoerce(v, TID_F64);
        SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_float(')); SbReg(CurBodyBuf, fv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(', 0, -1)')); SbNl(CurBodyBuf);
      end
      else if (tk = TY_U8) and (OffEqStr(Types[ResolveType(v.TyId)].NameOff, PChar('char')) or OffEqStr(Types[ResolveType(v.TyId)].NameOff, PChar('ansichar'))) then
      begin
        EnsureLibcExtern(PChar('fpc_pir_write_char'), PChar('.proc extern @fpc_pir_write_char (%f: ptr, %c: i8, %w: i32) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_char(')); SbReg(CurBodyBuf, fv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
      end
      else if IsIntLike(v.TyId) then
      begin
        if IsSignedType(v.TyId) then
        begin
          EnsureLibcExtern(PChar('fpc_pir_write_int'), PChar('.proc extern @fpc_pir_write_int (%f: ptr, %v: i64, %w: i32) : void, cc "c"'));
          cv := EmitCoerce(v, TID_I64);
          SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_int(')); SbReg(CurBodyBuf, fv.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
        end
        else
        begin
          EnsureLibcExtern(PChar('fpc_pir_write_uint'), PChar('.proc extern @fpc_pir_write_uint (%f: ptr, %v: i64, %w: i32) : void, cc "c"'));
          cv := EmitCoerce(v, TID_U64);
          SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_uint(')); SbReg(CurBodyBuf, fv.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
        end;
      end;
      arg := Exprs[arg].Next;
    end;
    if newline then
    begin
      EnsureLibcExtern(PChar('fpc_pir_write_nl'), PChar('.proc extern @fpc_pir_write_nl (%f: ptr) : void, cc "c"'));
      SbStr(CurBodyBuf, PChar('    call @fpc_pir_write_nl(')); SbReg(CurBodyBuf, fv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end;
    Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  if UseBlaiseRt = 1 then
  begin
    fd := 1;
    arg := firstArg;
    if (arg >= 0) and (Exprs[arg].Kind = EK_IDENT) then
    begin
      if OffEqStr(Exprs[arg].CanonOff, PChar('stderr')) then begin fd := 2; arg := Exprs[arg].Next; end
      else if OffEqStr(Exprs[arg].CanonOff, PChar('stdout')) then begin fd := 1; arg := Exprs[arg].Next; end;
    end;
    while arg >= 0 do
    begin
      v := EmitExpr(arg);
      tk := Types[ResolveType(v.TyId)].Kind;
      if tk = TY_BOOL then
      begin
        EnsureLibcExtern(PChar('_SysWriteBool'), PChar('.proc extern @_SysWriteBool (%fd: i32, %b: i8) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @_SysWriteBool(')); SbInt(CurBodyBuf, Int64(fd));
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      end
      else if tk = TY_STR then
      begin
        EnsureLibcExtern(PChar('_SysWriteStr'), PChar('.proc extern @_SysWriteStr (%fd: i32, %s: ptr) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @_SysWriteStr(')); SbInt(CurBodyBuf, Int64(fd));
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      end
      else if tk = TY_F32 then
      begin
        EnsureLibcExtern(PChar('_SysWriteSingle'), PChar('.proc extern @_SysWriteSingle (%fd: i32, %v: f32) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @_SysWriteSingle(')); SbInt(CurBodyBuf, Int64(fd));
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      end
      else if tk = TY_F64 then
      begin
        EnsureLibcExtern(PChar('_SysWriteDouble'), PChar('.proc extern @_SysWriteDouble (%fd: i32, %v: f64) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @_SysWriteDouble(')); SbInt(CurBodyBuf, Int64(fd));
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      end
      else if IsIntLike(v.TyId) then
      begin
        if TypeBits(v.TyId) = 64 then
        begin
          if IsSignedType(v.TyId) then
          begin
            EnsureLibcExtern(PChar('_SysWriteInt64'), PChar('.proc extern @_SysWriteInt64 (%fd: i32, %n: i64) : void, cc "c"'));
            cv := EmitCoerce(v, TID_I64);
            SbStr(CurBodyBuf, PChar('    call @_SysWriteInt64(')); SbInt(CurBodyBuf, Int64(fd));
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('_SysWriteUInt64'), PChar('.proc extern @_SysWriteUInt64 (%fd: i32, %n: i64) : void, cc "c"'));
            cv := EmitCoerce(v, TID_U64);
            SbStr(CurBodyBuf, PChar('    call @_SysWriteUInt64(')); SbInt(CurBodyBuf, Int64(fd));
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
        end
        else
        begin
          if IsSignedType(v.TyId) or (TypeBits(v.TyId) < 32) then
          begin
            EnsureLibcExtern(PChar('_SysWriteInt'), PChar('.proc extern @_SysWriteInt (%fd: i32, %n: i32) : void, cc "c"'));
            cv := EmitCoerce(v, TID_I32);
            SbStr(CurBodyBuf, PChar('    call @_SysWriteInt(')); SbInt(CurBodyBuf, Int64(fd));
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('_SysWriteUInt64'), PChar('.proc extern @_SysWriteUInt64 (%fd: i32, %n: i64) : void, cc "c"'));
            cv := EmitCoerce(v, TID_U64);
            SbStr(CurBodyBuf, PChar('    call @_SysWriteUInt64(')); SbInt(CurBodyBuf, Int64(fd));
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
        end;
      end;
      arg := Exprs[arg].Next;
    end;
    if newline then
    begin
      EnsureLibcExtern(PChar('_SysWriteNewline'), PChar('.proc extern @_SysWriteNewline (%fd: i32) : void, cc "c"'));
      SbStr(CurBodyBuf, PChar('    call @_SysWriteNewline(')); SbInt(CurBodyBuf, Int64(fd)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end;
    Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;

  EnsureLibcExtern(PChar('printf'), PChar('.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"'));
  arg := firstArg;
  while arg >= 0 do
  begin
    v := EmitExpr(arg);
    tk := Types[ResolveType(v.TyId)].Kind;
    if tk = TY_BOOL then
    begin
      ts := InternStrLit(PoolAdd(PChar('True')));
      fs := InternStrLit(PoolAdd(PChar('False')));
      tp := FreshReg(); fsp := FreshReg(); sel := FreshReg(); fp := FreshReg();
      fmtSym := InternStrLit(PoolAdd(PChar('%s')));
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, tp); SbStr(CurBodyBuf, PChar(' = addr @__str_')); SbInt(CurBodyBuf, Int64(ts)); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, fsp); SbStr(CurBodyBuf, PChar(' = addr @__str_')); SbInt(CurBodyBuf, Int64(fs)); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, sel); SbStr(CurBodyBuf, PChar(' = select.ptr ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, tp); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, fsp); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(' = addr @__str_')); SbInt(CurBodyBuf, Int64(fmtSym)); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    call @printf(')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, sel); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end
    else if tk = TY_STR then
    begin
      fmtSym := InternStrLit(PoolAdd(PChar('%s')));
      fp := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(' = addr @__str_')); SbInt(CurBodyBuf, Int64(fmtSym)); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    call @printf(')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end
    else if IsFloatType(v.TyId) then
    begin
      cv := EmitCoerce(v, TID_F64);
      fmtSym := InternStrLit(PoolAdd(PChar('%g')));
      fp := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(' = addr @__str_')); SbInt(CurBodyBuf, Int64(fmtSym)); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    call @printf(')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end
    else if tk = TY_PTR then
    begin
      fmtSym := InternStrLit(PoolAdd(PChar('%p')));
      fp := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(' = addr @__str_')); SbInt(CurBodyBuf, Int64(fmtSym)); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    call @printf(')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end
    else if IsIntLike(v.TyId) then
    begin
      if TypeBits(v.TyId) = 64 then
      begin
        if IsSignedType(v.TyId) then
        begin
          cv := EmitCoerce(v, TID_I64);
          fmtSym := InternStrLit(PoolAdd(PChar('%lld')));
        end
        else
        begin
          cv := EmitCoerce(v, TID_U64);
          fmtSym := InternStrLit(PoolAdd(PChar('%llu')));
        end;
      end
      else
      begin
        if IsSignedType(v.TyId) then
        begin
          cv := EmitCoerce(v, TID_I32);
          fmtSym := InternStrLit(PoolAdd(PChar('%d')));
        end
        else
        begin
          cv := EmitCoerce(v, TID_U32);
          fmtSym := InternStrLit(PoolAdd(PChar('%u')));
        end;
      end;
      fp := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(' = addr @__str_')); SbInt(CurBodyBuf, Int64(fmtSym)); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    call @printf(')); SbReg(CurBodyBuf, fp); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end;
    arg := Exprs[arg].Next;
  end;

  if newline then
  begin
    EnsureLibcExtern(PChar('putchar'), PChar('.proc extern @putchar (%c: i32) : i32, cc "c"'));
    SbStr(CurBodyBuf, PChar('    call @putchar(10)'));
    SbNl(CurBodyBuf);
  end;
  Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
end;

function EmitBracketLitAsJumboSet(eId, setTy: Int32): TVal;
var
  slot, it: Int32;
  v, v2: TVal;
  setBytes: Int64;
begin
  setTy := ResolveType(setTy);
  setBytes := Int64(Types[setTy].SetBytes);
  if setBytes < 8 then setBytes := 32;
  EnsureLibcExtern(PChar('_SetInclude'), PChar('.proc extern @_SetInclude (%s: ptr, %o: i32, %n: i32) : void, cc "c"'));
  slot := EmitAlloca(setBytes, 8);
  SbStr(CurBodyBuf, PChar('    memset ')); SbReg(CurBodyBuf, slot);
  SbStr(CurBodyBuf, PChar(', 0, ')); SbInt(CurBodyBuf, setBytes);
  SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
  it := Exprs[eId].B;
  while it >= 0 do
  begin
    if Exprs[it].Kind = EK_RANGE then
    begin
      EnsureLibcExtern(PChar('_SetIncludeRange'), PChar('.proc extern @_SetIncludeRange (%s: ptr, %lo: i32, %hi: i32, %n: i32) : void, cc "c"'));
      v := EmitOrdinalExpr(Exprs[it].A, TID_I32);
      v2 := EmitOrdinalExpr(Exprs[it].B, TID_I32);
      SbStr(CurBodyBuf, PChar('    call @_SetIncludeRange(')); SbReg(CurBodyBuf, slot);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, setBytes); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end
    else
    begin
      v := EmitOrdinalExpr(it, TID_I32);
      SbStr(CurBodyBuf, PChar('    call @_SetInclude(')); SbReg(CurBodyBuf, slot);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg);
      SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, setBytes); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    end;
    it := Exprs[it].Next;
  end;
  Result.Reg := slot; Result.TyId := setTy; Result.IsAddr := 1; Result.AlignOvr := 8;
end;

function EmitBracketLitAsDynArr(eId, elemTy: Int32): TVal;
var
  it, cnt, daReg, elReg, idx: Int32;
  elSz, vHi: Int64;
  ev: TVal;
begin
  EnsureLibcExtern(PChar('_DynArraySetLength'), PChar('.proc extern @_DynArraySetLength (%p: ptr, %n: i64, %sz: i32) : ptr, cc "c"'));
  elemTy := ResolveType(elemTy);
  elSz := Types[elemTy].Size;
  if elSz < 1 then elSz := 1;
  cnt := 0;
  it := Exprs[eId].B;
  while it >= 0 do begin cnt := cnt + 1; it := Exprs[it].Next; end;
  daReg := FreshReg();
  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, daReg);
  SbStr(CurBodyBuf, PChar(' = call @_DynArraySetLength(null, ')); SbInt(CurBodyBuf, Int64(cnt));
  SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
  idx := 0;
  it := Exprs[eId].B;
  while it >= 0 do
  begin
    ev := EmitExpr(it);
    elReg := EmitPtrOffset(daReg, Int64(idx) * elSz);
    EmitStore(elReg, elemTy, ev, 0);
    idx := idx + 1;
    it := Exprs[it].Next;
  end;
  Result.Reg := daReg; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
end;

function EmitStaticArrAsDynArr(arrEId, arrTy: Int32): TVal;
var
  elemTy, daReg: Int32;
  elSz, cnt, tot: Int64;
  lv: TVal;
begin
  EnsureLibcExtern(PChar('_DynArraySetLength'), PChar('.proc extern @_DynArraySetLength (%p: ptr, %n: i64, %sz: i32) : ptr, cc "c"'));
  arrTy := ResolveType(arrTy);
  elemTy := ResolveType(Types[arrTy].ElemTy);
  elSz := Types[elemTy].Size;
  if elSz < 1 then elSz := 1;
  cnt := Types[arrTy].ArrLen;
  tot := cnt * elSz;
  daReg := FreshReg();
  SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, daReg);
  SbStr(CurBodyBuf, PChar(' = call @_DynArraySetLength(null, ')); SbInt(CurBodyBuf, cnt);
  SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
  lv := EmitLValue(arrEId);
  if tot > 0 then
  begin
    SbStr(CurBodyBuf, PChar('    memcpy ')); SbReg(CurBodyBuf, daReg);
    SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv.Reg);
    SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, tot);
    SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
  end;
  Result.Reg := daReg; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
end;

function LookupFuncOverload(canonOff: Int32; argCnt: Int32; firstArg: Int32): Int32;
var
  i, p, minArgs, best, bestScore, score, arg, aTy, pTy, anc: Int32;
begin
  best := -1;
  bestScore := -10000;
  for i := 0 to FuncCount - 1 do
  begin
    if OffEq(Funcs[i].NameOff, canonOff) and ((Funcs[i].IsForward = 0) or (Funcs[i].IsExtern = 1)) then
    begin
      if (ForceUnitIdx >= 0) and (Funcs[i].UnitIdx <> ForceUnitIdx) then Continue;
      if argCnt < 0 then Exit(i);
      minArgs := 0;
      p := Funcs[i].FirstParam;
      while p >= 0 do
      begin
        if Params[p].DefExpr < 0 then minArgs := minArgs + 1;
        p := Params[p].Next;
      end;
      if (argCnt >= minArgs) and ((argCnt <= Funcs[i].ParamCount) or (Funcs[i].IsVarargs = 1)) then
      begin
        score := 10;
        if argCnt = Funcs[i].ParamCount then score := score + 5;
        if Funcs[i].ParentFunc >= 0 then
        begin
          if i = CurFuncIdx then score := score + 60
          else if Funcs[i].ParentFunc = CurFuncIdx then score := score + 55
          else if (CurFuncIdx >= 0) and (Funcs[CurFuncIdx].ParentFunc >= 0) and
                  (Funcs[i].ParentFunc = Funcs[CurFuncIdx].ParentFunc) then score := score + 50
          else score := score - 100;
        end;
        if (ForceUnitIdx >= 0) and (Funcs[i].UnitIdx = ForceUnitIdx) then score := score + 100
        else if (CurEmitUnitIdx >= 0) and (Funcs[i].UnitIdx = CurEmitUnitIdx) then score := score + 40
        else if (CurEmitUnitIdx >= 0) and (Funcs[i].IsPrivate = 1) then score := score - 50
        else if (CurEmitUnitIdx >= 0) and (Funcs[i].UnitIdx >= 0) and UnitUses(CurEmitUnitIdx, Funcs[i].UnitIdx) then score := score + 25
        else if (CurEmitUnitIdx >= 0) and (Funcs[i].UnitIdx >= 0) then score := score - 35;
        if firstArg >= 0 then
        begin
          p := Funcs[i].FirstParam;
          if (Funcs[i].OwnerOff >= 0) and ((Funcs[i].IsStatic = 0) or (UseFpcRt = 1)) and (p >= 0) then
            p := Params[p].Next;
          arg := firstArg;
          while (arg >= 0) and (p >= 0) do
          begin
            aTy := ResolveType(InferExprType(arg));
            pTy := ResolveType(Params[p].TyId);
            if aTy = pTy then
              score := score + 10
            else if (Types[aTy].Kind = TY_CLASS) and (Types[pTy].Kind = TY_CLASS) then
            begin
              anc := Types[aTy].ParentTy;
              while (anc >= 0) and (anc <> pTy) and (Types[anc].ParentTy <> anc) do
                anc := Types[anc].ParentTy;
              if anc = pTy then score := score + 5;
            end
            else if (Types[aTy].Kind = Types[pTy].Kind) and (Types[aTy].Kind <> TY_CLASS) then
              score := score + 2
            else if IsIntLike(aTy) and IsIntLike(pTy) then
              score := score + 1;
            arg := Exprs[arg].Next;
            p := Params[p].Next;
          end;
        end;
        if score > bestScore then
        begin
          bestScore := score;
          best := i;
        end;
      end
      else if best < 0 then
        best := i;
    end;
  end;
  Result := best;
end;

function EmitDirectFuncCall(fnIdx: Int32; firstArg: Int32; hasSelf: Boolean; selfReg: Int32): TVal;
var
  retTy, aggRet, retSlot, p, arg, outCount, i, resReg, tmpSlot, pty, aty: Int32;
  argRegs: array[0..63] of Int32;
  av, lv, cv: TVal;
begin
  retTy := ResolveType(Funcs[fnIdx].RetTy);
  aggRet := 0;
  retSlot := 0;
  if IsAggType(retTy) then
  begin
    aggRet := 1;
    retSlot := EmitAlloca(Types[retTy].Size, Types[retTy].Align);
  end;

  outCount := 0;
  if aggRet = 1 then
  begin
    argRegs[outCount] := retSlot;
    outCount := outCount + 1;
  end;

  { Hidden env pointer for nested procedure calls }
  if (Funcs[fnIdx].HasEnv = 1) and (Funcs[fnIdx].ParentFunc >= 0) then
  begin
    if Funcs[fnIdx].ParentFunc = CurFuncIdx then
      argRegs[outCount] := CurEnvPtrReg
    else
    begin
      { Walk static link chain from CurFuncIdx.ParentFunc to Funcs[fnIdx].ParentFunc }
      i := 0;
      p := -1;
      if CurFuncIdx >= 0 then p := Funcs[CurFuncIdx].ParentFunc;
      while (p >= 0) and (p <> Funcs[fnIdx].ParentFunc) and (i < 16) do
      begin
        p := Funcs[p].ParentFunc;
        i := i + 1;
      end;
      if (p = Funcs[fnIdx].ParentFunc) and (CurEnvReg >= 0) then
        argRegs[outCount] := EmitEnvAtDepth(i)
      else
        argRegs[outCount] := CurEnvReg;
    end;
    outCount := outCount + 1;
  end;

  p := Funcs[fnIdx].FirstParam;
  if hasSelf then
  begin
    argRegs[outCount] := selfReg;
    outCount := outCount + 1;
    if p >= 0 then p := Params[p].Next;
  end;

  arg := firstArg;
  while (arg >= 0) and (outCount < 64) do
  begin
    if p >= 0 then
    begin
      pty := ResolveType(Params[p].TyId);
      if Params[p].ByRef = 1 then
      begin
        lv := EmitLValue(arg);
        argRegs[outCount] := lv.Reg;
      end
      else if (Types[pty].Kind = TY_SET) and (Types[pty].SetBytes > 8) and (Exprs[arg].Kind = EK_BRACKET_LIT) then
      begin
        av := EmitBracketLitAsJumboSet(arg, pty);
        argRegs[outCount] := av.Reg;
      end
      else if (Types[pty].Kind = TY_DYNARR) and (Exprs[arg].Kind = EK_BRACKET_LIT) then
      begin
        av := EmitBracketLitAsDynArr(arg, Types[pty].ElemTy);
        argRegs[outCount] := av.Reg;
      end
      else if (Types[pty].Kind = TY_DYNARR) and (Types[InferExprType(arg)].Kind = TY_ARRAY) then
      begin
        av := EmitStaticArrAsDynArr(arg, InferExprType(arg));
        argRegs[outCount] := av.Reg;
      end
      else if IsAggType(pty) then
      begin
        av := EmitExpr(arg);
        tmpSlot := EmitAlloca(Types[pty].Size, Types[pty].Align);
        EmitStore(tmpSlot, pty, av, 0);
        argRegs[outCount] := tmpSlot;
      end
      else
      begin
        av := EmitCoerce(EmitExpr(arg), pty);
        argRegs[outCount] := av.Reg;
      end;
      p := Params[p].Next;
    end
    else
    begin
      { Varargs argument: default C promotions }
      av := EmitExpr(arg);
      if Types[ResolveType(av.TyId)].Kind = TY_F32 then
        av := EmitCoerce(av, TID_F64)
      else if IsIntLike(av.TyId) and (TypeBits(av.TyId) < 32) then
      begin
        if IsSignedType(av.TyId) then av := EmitCoerce(av, TID_I32)
        else av := EmitCoerce(av, TID_U32);
      end;
      argRegs[outCount] := av.Reg;
    end;
    outCount := outCount + 1;
    arg := Exprs[arg].Next;
  end;

  { Fill trailing default parameter values }
  while (p >= 0) and (Params[p].DefExpr >= 0) and (outCount < 64) do
  begin
    pty := ResolveType(Params[p].TyId);
    if IsAggType(pty) then
    begin
      av := EmitExpr(Params[p].DefExpr);
      tmpSlot := EmitAlloca(Types[pty].Size, Types[pty].Align);
      EmitStore(tmpSlot, pty, av, 0);
      argRegs[outCount] := tmpSlot;
    end
    else
    begin
      av := EmitCoerce(EmitExpr(Params[p].DefExpr), pty);
      argRegs[outCount] := av.Reg;
    end;
    outCount := outCount + 1;
    p := Params[p].Next;
  end;

  resReg := 0;
  if (aggRet = 0) and (Types[retTy].Kind <> TY_VOID) then
  begin
    resReg := FreshReg();
    SbStr(CurBodyBuf, PChar('    '));
    SbReg(CurBodyBuf, resReg);
    SbStr(CurBodyBuf, PChar(' = call @'));
  end
  else
    SbStr(CurBodyBuf, PChar('    call @'));

  if Funcs[fnIdx].IsExtern = 1 then
    SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].LinkOff))
  else
    SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].EmitNameOff));

  SbChar(CurBodyBuf, 40); { '(' }
  for i := 0 to outCount - 1 do
  begin
    if i > 0 then SbStr(CurBodyBuf, PChar(', '));
    SbReg(CurBodyBuf, argRegs[i]);
  end;
  SbChar(CurBodyBuf, 41); { ')' }
  SbNl(CurBodyBuf);

  if aggRet = 1 then
  begin
    Result.Reg := retSlot; Result.TyId := retTy; Result.IsAddr := 1; Result.AlignOvr := 0;
  end
  else if Types[retTy].Kind <> TY_VOID then
  begin
    Result.Reg := resReg; Result.TyId := retTy; Result.IsAddr := 0; Result.AlignOvr := 0;
  end
  else
  begin
    Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
  end;
end;

function FindVirtualSlotArgs(clsTy, methOff, argCnt: Int32; var vmOut: Int32): Int32;
var
  t, vm, p, minArgs: Int32;
begin
  t := ResolveType(clsTy);
  while t >= 0 do
  begin
    vm := Types[t].FirstVM;
    while vm >= 0 do
    begin
      if (VMethods[vm].SlotIdx >= 0) and OffEq(VMethods[vm].NameOff, methOff) then
      begin
        if argCnt < 0 then
        begin
          vmOut := vm;
          Exit(VMethods[vm].SlotIdx);
        end;
        minArgs := 0;
        p := VMethods[vm].FirstParam;
        while p >= 0 do
        begin
          if Params[p].DefExpr < 0 then minArgs := minArgs + 1;
          p := Params[p].Next;
        end;
        if (argCnt >= minArgs) and (argCnt <= VMethods[vm].ParamCount) then
        begin
          vmOut := vm;
          Exit(VMethods[vm].SlotIdx);
        end;
      end;
      vm := VMethods[vm].Next;
    end;
    if Types[t].ParentTy = t then Break;
    t := Types[t].ParentTy;
  end;
  vmOut := -1;
  Result := -1;
end;

function FindVirtualSlot(clsTy, methOff: Int32; var vmOut: Int32): Int32;
var
  t, vm: Int32;
begin
  t := ResolveType(clsTy);
  while t >= 0 do
  begin
    vm := Types[t].FirstVM;
    while vm >= 0 do
    begin
      if (VMethods[vm].SlotIdx >= 0) and OffEq(VMethods[vm].NameOff, methOff) then
      begin
        vmOut := vm;
        Exit(VMethods[vm].SlotIdx);
      end;
      vm := VMethods[vm].Next;
    end;
    if Types[t].ParentTy = t then Break;
    t := Types[t].ParentTy;
  end;
  vmOut := -1;
  Result := -1;
end;

function EmitIndirectCall(fnPtrReg, selfReg: Int32; hasSelf: Boolean; retTy, firstParam, firstArg: Int32): TVal;
var
  aggRet, retSlot, outCount, p, arg, pty, tmpSlot, resReg, i: Int32;
  argRegs: array[0..63] of Int32;
  argTypes: array[0..63] of PChar;
  av, lv: TVal;
  sigN, sigB: TStrBuf;
  sigNm: PChar;
begin
  retTy := ResolveType(retTy);
  aggRet := 0; retSlot := 0;
  if IsAggType(retTy) then
  begin
    aggRet := 1;
    retSlot := EmitAlloca(Types[retTy].Size, Types[retTy].Align);
  end;
  outCount := 0;
  if aggRet = 1 then
  begin
    argRegs[outCount] := retSlot;
    argTypes[outCount] := PChar('ptr');
    outCount := outCount + 1;
  end;
  if hasSelf then
  begin
    argRegs[outCount] := selfReg;
    argTypes[outCount] := PChar('ptr');
    outCount := outCount + 1;
  end;
  p := firstParam;
  arg := firstArg;
  while (arg >= 0) and (outCount < 64) do
  begin
    if p >= 0 then
    begin
      pty := ResolveType(Params[p].TyId);
      if Params[p].ByRef = 1 then
      begin
        lv := EmitLValue(arg);
        argRegs[outCount] := lv.Reg;
        argTypes[outCount] := PChar('ptr');
      end
      else if IsAggType(pty) then
      begin
        av := EmitExpr(arg);
        tmpSlot := EmitAlloca(Types[pty].Size, Types[pty].Align);
        EmitStore(tmpSlot, pty, av, 0);
        argRegs[outCount] := tmpSlot;
        argTypes[outCount] := PChar('ptr');
      end
      else
      begin
        av := EmitCoerce(EmitExpr(arg), pty);
        argRegs[outCount] := av.Reg;
        argTypes[outCount] := PirTypeName(pty);
      end;
      p := Params[p].Next;
    end
    else
    begin
      av := EmitExpr(arg);
      argRegs[outCount] := av.Reg;
      argTypes[outCount] := PirTypeName(av.TyId);
    end;
    outCount := outCount + 1;
    arg := Exprs[arg].Next;
  end;
  while (p >= 0) and (Params[p].DefExpr >= 0) and (outCount < 64) do
  begin
    pty := ResolveType(Params[p].TyId);
    if IsAggType(pty) then
    begin
      av := EmitExpr(Params[p].DefExpr);
      tmpSlot := EmitAlloca(Types[pty].Size, Types[pty].Align);
      EmitStore(tmpSlot, pty, av, 0);
      argRegs[outCount] := tmpSlot;
      argTypes[outCount] := PChar('ptr');
    end
    else
    begin
      av := EmitCoerce(EmitExpr(Params[p].DefExpr), pty);
      argRegs[outCount] := av.Reg;
      argTypes[outCount] := PirTypeName(pty);
    end;
    outCount := outCount + 1;
    p := Params[p].Next;
  end;

  SbInit(sigN); SbInit(sigB);
  SbStr(sigN, PChar('__sig'));
  SbChar(sigB, 40); { '(' }
  for i := 0 to outCount - 1 do
  begin
    if i > 0 then SbStr(sigB, PChar(', '));
    SbStr(sigB, argTypes[i]);
    SbChar(sigN, 95); { '_' }
    SbStr(sigN, argTypes[i]);
  end;
  SbStr(sigB, PChar(') : '));
  SbStr(sigN, PChar('_r_'));
  if aggRet = 1 then
  begin
    SbStr(sigB, PChar('void'));
    SbStr(sigN, PChar('void'));
  end
  else
  begin
    SbStr(sigB, PirTypeName(retTy));
    SbStr(sigN, PirTypeName(retTy));
  end;
  SbStr(sigB, PChar(', cc "c"'));
  sigNm := EnsureSig(sigN.Data, sigB.Data);
  sigNm := PoolAt(PoolAdd(sigNm));
  FreeMem(Pointer(sigN.Data));
  FreeMem(Pointer(sigB.Data));

  resReg := 0;
  if (aggRet = 0) and (Types[retTy].Kind <> TY_VOID) then
  begin
    resReg := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, resReg);
    SbStr(CurBodyBuf, PChar(' = call_indirect @'));
  end
  else
    SbStr(CurBodyBuf, PChar('    call_indirect @'));
  SbStr(CurBodyBuf, sigNm);
  SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, fnPtrReg);
  SbChar(CurBodyBuf, 40);
  for i := 0 to outCount - 1 do
  begin
    if i > 0 then SbStr(CurBodyBuf, PChar(', '));
    SbReg(CurBodyBuf, argRegs[i]);
  end;
  SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);

  if aggRet = 1 then
  begin
    Result.Reg := retSlot; Result.TyId := retTy; Result.IsAddr := 1; Result.AlignOvr := 0;
  end
  else if Types[retTy].Kind <> TY_VOID then
  begin
    Result.Reg := resReg; Result.TyId := retTy; Result.IsAddr := 0; Result.AlignOvr := 0;
  end
  else
  begin
    Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
  end;
end;

function EmitRtCall0(fnNm, decl: PChar; retTy: Int32): TVal;
var r: Int32;
begin
  EnsureLibcExtern(fnNm, decl);
  if retTy = TID_VOID then
  begin
    SbStr(CurBodyBuf, PChar('    call @')); SbStr(CurBodyBuf, fnNm); SbStr(CurBodyBuf, PChar('()')); SbNl(CurBodyBuf);
    Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
  end
  else
  begin
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @')); SbStr(CurBodyBuf, fnNm); SbStr(CurBodyBuf, PChar('()')); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := retTy; Result.IsAddr := 0; Result.AlignOvr := 0;
  end;
end;

function EmitRtCall1(fnNm, decl: PChar; a1Expr, a1Ty, retTy: Int32): TVal;
var r, r2: Int32; v: TVal;
begin
  EnsureLibcExtern(fnNm, decl);
  v := EmitCoerce(EmitExpr(a1Expr), a1Ty);
  if retTy = TID_VOID then
  begin
    SbStr(CurBodyBuf, PChar('    call @')); SbStr(CurBodyBuf, fnNm); SbChar(CurBodyBuf, 40);
    SbReg(CurBodyBuf, v.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
    Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
  end
  else if retTy = TID_BOOL then
  begin
    r := FreshReg(); r2 := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @')); SbStr(CurBodyBuf, fnNm); SbChar(CurBodyBuf, 40);
    SbReg(CurBodyBuf, v.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
    SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
    Result.Reg := r2; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
  end
  else
  begin
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @')); SbStr(CurBodyBuf, fnNm); SbChar(CurBodyBuf, 40);
    SbReg(CurBodyBuf, v.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := retTy; Result.IsAddr := 0; Result.AlignOvr := 0;
  end;
end;

function EmitRtCall2(fnNm, decl: PChar; a1Expr, a1Ty, a2Expr, a2Ty, retTy: Int32): TVal;
var r, r2: Int32; v1, v2: TVal;
begin
  EnsureLibcExtern(fnNm, decl);
  v1 := EmitCoerce(EmitExpr(a1Expr), a1Ty);
  v2 := EmitCoerce(EmitExpr(a2Expr), a2Ty);
  if retTy = TID_VOID then
  begin
    SbStr(CurBodyBuf, PChar('    call @')); SbStr(CurBodyBuf, fnNm); SbChar(CurBodyBuf, 40);
    SbReg(CurBodyBuf, v1.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
    Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
  end
  else if retTy = TID_BOOL then
  begin
    r := FreshReg(); r2 := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @')); SbStr(CurBodyBuf, fnNm); SbChar(CurBodyBuf, 40);
    SbReg(CurBodyBuf, v1.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
    SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
    Result.Reg := r2; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
  end
  else
  begin
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    SbStr(CurBodyBuf, PChar(' = call @')); SbStr(CurBodyBuf, fnNm); SbChar(CurBodyBuf, 40);
    SbReg(CurBodyBuf, v1.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := retTy; Result.IsAddr := 0; Result.AlignOvr := 0;
  end;
end;

function EmitFormatCall(fmtExpr, argsExpr: Int32): TVal;
var
  cnt, it, bufSlot, idx, t, r, r2: Int32;
  v, v2: TVal;
begin
  if UseFpcRt = 1 then
  begin
    EnsureLibcExtern(PChar('fpc_pir_format'), PChar('.proc extern @fpc_pir_format (%f: ptr, %a: ptr, %n: i32) : ptr, cc "c"'));
    v := EmitCoerce(EmitExpr(fmtExpr), TID_STR);
  end
  else
  begin
    EnsureLibcExtern(PChar('_StringFormatN'), PChar('.proc extern @_StringFormatN (%f: ptr, %a: ptr, %n: i32) : ptr, cc "c"'));
    v := EmitExpr(fmtExpr);
  end;
  if (argsExpr >= 0) and (Exprs[argsExpr].Kind = EK_BRACKET_LIT) then
  begin
    cnt := 0;
    it := Exprs[argsExpr].B;
    while it >= 0 do begin cnt := cnt + 1; it := Exprs[it].Next; end;
    if cnt > 0 then bufSlot := EmitAlloca(Int64(cnt) * 16, 8)
    else bufSlot := EmitAlloca(16, 8);
    idx := 0;
    it := Exprs[argsExpr].B;
    while it >= 0 do
    begin
      v2 := EmitExpr(it);
      t := ResolveType(v2.TyId);
      r := EmitPtrOffset(bufSlot, Int64(idx) * 16);
      r2 := EmitPtrOffset(bufSlot, Int64(idx) * 16 + 8);
      if (Types[t].Kind = TY_STR) or (Types[t].Kind = TY_SHORTSTR) then
      begin
        v2 := EmitCoerce(v2, TID_STR);
        SbStr(CurBodyBuf, PChar('    store.i64 1, ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      end
      else if IsFloatType(t) then
      begin
        v2 := EmitCoerce(v2, TID_F64);
        SbStr(CurBodyBuf, PChar('    store.i64 2, ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    store.f64 ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      end
      else
      begin
        v2 := EmitCoerce(v2, TID_I64);
        SbStr(CurBodyBuf, PChar('    store.i64 0, ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    store.i64 ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      end;
      idx := idx + 1;
      it := Exprs[it].Next;
    end;
    r := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
    if UseFpcRt = 1 then
      SbStr(CurBodyBuf, PChar(' = call @fpc_pir_format('))
    else
      SbStr(CurBodyBuf, PChar(' = call @_StringFormatN('));
    SbReg(CurBodyBuf, v.Reg);
    SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, bufSlot);
    SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(cnt)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
    Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
    Exit;
  end;
  Result := v;
end;

function EmitCall(eId: Int32): TVal;
var
  callee, firstArg, arg2, arg3, t, et, fnIdx, r, r2, r3, ap, ac, vp, av, ep, mName, bt, cnt, it, idx, bufSlot, elemTy, vSlot, vmOut, tiR, objR, vtR, fnPtrR, itabR, p8: Int32;
  nm: PChar;
  v, v2, v3, lv, lv2, cur, step, base: TVal;
  val64, elSz: Int64;
  isLo, isInc: Boolean;
begin
  callee := Exprs[eId].A;
  firstArg := Exprs[eId].B;

  { Count call arguments }
  cnt := 0;
  it := firstArg;
  while it >= 0 do begin cnt := cnt + 1; it := Exprs[it].Next; end;

  { Class constructor / static method / Unit-qualified call }
  if (callee >= 0) and (Exprs[callee].Kind = EK_FIELD) and (Exprs[Exprs[callee].A].Kind = EK_IDENT) and
     (not IsValueIdent(Exprs[Exprs[callee].A].CanonOff)) then
  begin
    t := LookupTypeByName(Exprs[Exprs[callee].A].CanonOff);
    if (t >= 0) and (Types[t].Kind = TY_CLASS) then
    begin
      fnIdx := FindClassMethodInChainArgs(t, Exprs[callee].CanonOff, cnt, firstArg);
      if OffEqStr(Exprs[callee].CanonOff, PChar('create')) or ((fnIdx >= 0) and (Funcs[fnIdx].IsCtor = 1)) then
      begin
        tiR := FreshReg(); objR := FreshReg();
        if UseFpcRt = 1 then
        begin
          EnsureLibcExtern(PChar('fpc_pir_obj_alloc'), PChar('.proc extern @fpc_pir_obj_alloc (%vmt: ptr) : ptr, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, tiR);
          SbStr(CurBodyBuf, PChar(' = addr @vtable_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, objR);
          SbStr(CurBodyBuf, PChar(' = call @fpc_pir_obj_alloc(')); SbReg(CurBodyBuf, tiR); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else
        begin
          EnsureLibcExtern(PChar('_ClassCreate'), PChar('.proc extern @_ClassCreate (%ti: ptr) : ptr, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, tiR);
          SbStr(CurBodyBuf, PChar(' = addr @typeinfo_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, objR);
          SbStr(CurBodyBuf, PChar(' = call @_ClassCreate(')); SbReg(CurBodyBuf, tiR); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end;
        if fnIdx >= 0 then
          EmitDirectFuncCall(fnIdx, firstArg, True, objR);
        Result.Reg := objR; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;
      if OffEqStr(Exprs[callee].CanonOff, PChar('createfmt')) and (fnIdx < 0) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_ClassCreate'), PChar('.proc extern @_ClassCreate (%ti: ptr) : ptr, cc "c"'));
        tiR := FreshReg(); objR := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, tiR);
        SbStr(CurBodyBuf, PChar(' = addr @typeinfo_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, objR);
        SbStr(CurBodyBuf, PChar(' = call @_ClassCreate(')); SbReg(CurBodyBuf, tiR); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        v := EmitFormatCall(firstArg, Exprs[firstArg].Next);
        fnIdx := FindClassMethodInChain(t, PoolAdd(PChar('create')), 1);
        if fnIdx >= 0 then
        begin
          SbStr(CurBodyBuf, PChar('    call @')); SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].EmitNameOff));
          SbChar(CurBodyBuf, 40); SbReg(CurBodyBuf, objR); SbStr(CurBodyBuf, PChar(', '));
          SbReg(CurBodyBuf, v.Reg); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
        end;
        Result.Reg := objR; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;
      if fnIdx >= 0 then
      begin
        if (UseFpcRt = 1) and (Funcs[fnIdx].IsStatic = 1) then
        begin
          vtR := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, vtR);
          SbStr(CurBodyBuf, PChar(' = addr @vtable_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
          Exit(EmitDirectFuncCall(fnIdx, firstArg, True, vtR));
        end;
        Exit(EmitDirectFuncCall(fnIdx, firstArg, False, 0));
      end;
    end;
    t := FindUnitIndex(Exprs[Exprs[callee].A].CanonOff);
    if t >= 0 then
    begin
      ForceUnitIdx := t;
      fnIdx := LookupFuncOverload(Exprs[callee].CanonOff, cnt, firstArg);
      ForceUnitIdx := -1;
      if fnIdx >= 0 then
        Exit(EmitDirectFuncCall(fnIdx, firstArg, False, 0));
      { Unit-qualified intrinsic (e.g. System.Str, System.Inc, System.WriteLn) or typecast (System.LongInt(x)) }
      ForceUnitIdx := t;
      et := LookupGlobal(Exprs[callee].CanonOff);
      ForceUnitIdx := -1;
      if et < 0 then
      begin
        ap := NewExpr(EK_IDENT, Exprs[callee].Line);
        Exprs[ap].CanonOff := Exprs[callee].CanonOff;
        callee := ap;
      end;
    end;
  end;

  { Method call: recv.Meth(args) }
  if (callee >= 0) and (Exprs[callee].Kind = EK_FIELD) then
  begin
    bt := InferExprType(Exprs[callee].A);
    if Types[bt].Kind = TY_CLASS then
    begin
      base := EmitExpr(Exprs[callee].A);
      if (UseFpcRt = 0) and OffEqStr(Exprs[callee].CanonOff, PChar('free')) then
      begin
        EnsureLibcExtern(PChar('_ClassFree'), PChar('.proc extern @_ClassFree (%o: ptr) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @_ClassFree(')); SbReg(CurBodyBuf, base.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;
      if (UseFpcRt = 0) and OffEqStr(Exprs[callee].CanonOff, PChar('classname')) then
      begin
        vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
        tiR := EmitLoad(vtR, TID_PTR_VOID, 8).Reg;
        Exit(EmitLoad(EmitPtrOffset(tiR, 16), TID_STR, 8));
      end;
      if (UseFpcRt = 0) and OffEqStr(Exprs[callee].CanonOff, PChar('tostring')) then
      begin
        vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
        fnPtrR := EmitLoad(EmitPtrOffset(vtR, 16), TID_PTR_VOID, 8).Reg;
        Exit(EmitIndirectCall(fnPtrR, base.Reg, True, TID_STR, -1, -1));
      end;
      { Check virtual dispatch first }
      vmOut := -1;
      vSlot := FindVirtualSlotArgs(bt, Exprs[callee].CanonOff, cnt, vmOut);
      if vSlot >= 0 then
      begin
        vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
        fnPtrR := EmitLoad(EmitPtrOffset(vtR, Int64(vSlot) * 8), TID_PTR_VOID, 8).Reg;
        Exit(EmitIndirectCall(fnPtrR, base.Reg, True, VMethods[vmOut].RetTy, VMethods[vmOut].FirstParam, firstArg));
      end;
      fnIdx := FindClassMethodInChainArgs(bt, Exprs[callee].CanonOff, cnt, firstArg);
      if fnIdx >= 0 then
      begin
        if Funcs[fnIdx].IsStatic = 1 then
        begin
          if UseFpcRt = 1 then
          begin
            vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
            Exit(EmitDirectFuncCall(fnIdx, firstArg, True, vtR));
          end;
          Exit(EmitDirectFuncCall(fnIdx, firstArg, False, 0));
        end;
        Exit(EmitDirectFuncCall(fnIdx, firstArg, True, base.Reg));
      end;
      if (FindRecordField(bt, Exprs[callee].CanonOff) < 0) and
         (FindClassProp(bt, Exprs[callee].CanonOff) < 0) then
        FatalLineSym(Exprs[eId].Line, PChar('undefined class method'), PoolAt(Exprs[callee].CanonOff));
    end
    else if Types[bt].Kind = TY_INTF then
    begin
      vmOut := -1;
      vSlot := FindIntfMethodSlot(bt, Exprs[callee].CanonOff, vmOut);
      if vSlot >= 0 then
      begin
        lv := EmitExpr(Exprs[callee].A);
        objR := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
        itabR := EmitLoad(EmitPtrOffset(lv.Reg, 8), TID_PTR_VOID, 8).Reg;
        fnPtrR := EmitLoad(EmitPtrOffset(itabR, Int64(vSlot) * 8), TID_PTR_VOID, 8).Reg;
        Exit(EmitIndirectCall(fnPtrR, objR, True, VMethods[vmOut].RetTy, VMethods[vmOut].FirstParam, firstArg));
      end;
      FatalLineSym(Exprs[eId].Line, PChar('undefined interface method'), PoolAt(Exprs[callee].CanonOff));
    end
    else if (Types[bt].Kind = TY_CLASSREF) then
    begin
      base := EmitExpr(Exprs[callee].A); { VMT pointer }
      t := ResolveType(Types[bt].ElemTy);
      if t < 0 then t := TID_TOBJECT;
      fnIdx := FindClassMethodInChainArgs(t, Exprs[callee].CanonOff, cnt, firstArg);
      if OffEqStr(Exprs[callee].CanonOff, PChar('create')) or ((fnIdx >= 0) and (Funcs[fnIdx].IsCtor = 1)) then
      begin
        EnsureLibcExtern(PChar('fpc_pir_obj_alloc'), PChar('.proc extern @fpc_pir_obj_alloc (%vmt: ptr) : ptr, cc "c"'));
        objR := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, objR);
        SbStr(CurBodyBuf, PChar(' = call @fpc_pir_obj_alloc(')); SbReg(CurBodyBuf, base.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        vmOut := -1;
        vSlot := FindVirtualSlotArgs(t, Exprs[callee].CanonOff, cnt, vmOut);
        if vSlot >= 0 then
        begin
          fnPtrR := EmitLoad(EmitPtrOffset(base.Reg, Int64(vSlot) * 8), TID_PTR_VOID, 8).Reg;
          EmitIndirectCall(fnPtrR, objR, True, TID_VOID, VMethods[vmOut].FirstParam, firstArg);
        end
        else if fnIdx >= 0 then
          EmitDirectFuncCall(fnIdx, firstArg, True, objR);
        Result.Reg := objR; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;
      vmOut := -1;
      vSlot := FindVirtualSlot(t, Exprs[callee].CanonOff, vmOut);
      if vSlot >= 0 then
      begin
        fnPtrR := EmitLoad(EmitPtrOffset(base.Reg, Int64(vSlot) * 8), TID_PTR_VOID, 8).Reg;
        Exit(EmitIndirectCall(fnPtrR, base.Reg, True, VMethods[vmOut].RetTy, VMethods[vmOut].FirstParam, firstArg));
      end;
      if fnIdx >= 0 then
        Exit(EmitDirectFuncCall(fnIdx, firstArg, True, base.Reg));
    end
    else if (Types[bt].Kind = TY_RECORD) or (Types[bt].Kind = TY_OBJECT) then
    begin
      t := bt;
      fnIdx := -1;
      while t >= 0 do
      begin
        mName := PoolJoin2(Types[t].NameOff, PChar('__'), Exprs[callee].CanonOff);
        fnIdx := LookupFuncOverload(mName, cnt + 1, firstArg);
        if fnIdx >= 0 then Break;
        if (Types[t].Kind <> TY_OBJECT) or (Types[t].ParentTy = t) then Break;
        t := Types[t].ParentTy;
      end;
      if fnIdx >= 0 then
      begin
        lv := EmitLValue(Exprs[callee].A);
        Exit(EmitDirectFuncCall(fnIdx, firstArg, True, lv.Reg));
      end;
    end
    else if (Types[bt].Kind = TY_PTR) and (Types[bt].ElemTy >= 0) and
            ((Types[ResolveType(Types[bt].ElemTy)].Kind = TY_RECORD) or
             (Types[ResolveType(Types[bt].ElemTy)].Kind = TY_OBJECT)) then
    begin
      t := ResolveType(Types[bt].ElemTy);
      fnIdx := -1;
      while t >= 0 do
      begin
        mName := PoolJoin2(Types[t].NameOff, PChar('__'), Exprs[callee].CanonOff);
        fnIdx := LookupFuncOverload(mName, cnt + 1, firstArg);
        if fnIdx >= 0 then Break;
        if (Types[t].Kind <> TY_OBJECT) or (Types[t].ParentTy = t) then Break;
        t := Types[t].ParentTy;
      end;
      if fnIdx >= 0 then
      begin
        base := EmitExpr(Exprs[callee].A);
        Exit(EmitDirectFuncCall(fnIdx, firstArg, True, base.Reg));
      end;
    end;
    bt := InferExprType(callee);
    if (Types[bt].Kind <> TY_FUNCPTR) and (Types[bt].Kind <> TY_METHPTR) and (Types[bt].Kind <> TY_CLOSURE) then
      FatalLineSym(Exprs[eId].Line, PChar('undefined method'), PoolAt(Exprs[callee].CanonOff));
  end;

  { Indirect call through function pointer / method pointer / closure expression }
  isLo := False;
  if callee >= 0 then
  begin
    if Exprs[callee].Kind <> EK_IDENT then
      isLo := True
    else if IsValueIdent(Exprs[callee].CanonOff) then
      isLo := True;
  end;
  if isLo then
  begin
    bt := InferExprType(callee);
    if Types[bt].Kind = TY_FUNCPTR then
    begin
      base := EmitExpr(callee);
      Exit(EmitIndirectCall(base.Reg, 0, False, Types[bt].ElemTy, Types[bt].FirstParam, firstArg));
    end;
    if (Types[bt].Kind = TY_METHPTR) or (Types[bt].Kind = TY_CLOSURE) then
    begin
      lv := EmitExpr(callee);
      fnPtrR := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
      objR := EmitLoad(EmitPtrOffset(lv.Reg, 8), TID_PTR_VOID, 8).Reg;
      Exit(EmitIndirectCall(fnPtrR, objR, True, Types[bt].ElemTy, Types[bt].FirstParam, firstArg));
    end;
  end;

  if (callee >= 0) and (Exprs[callee].Kind = EK_IDENT) then
  begin
    nm := PoolAt(Exprs[callee].CanonOff);

    { Supports(obj, IIntf) or Supports(obj, IIntf, outVar) }
    if StrEq(nm, PChar('supports')) and (firstArg >= 0) then
    begin
      v := EmitExpr(firstArg);
      arg2 := Exprs[firstArg].Next;
      t := -1;
      if (arg2 >= 0) and (Exprs[arg2].Kind = EK_IDENT) then
        t := LookupTypeByName(Exprs[arg2].CanonOff);
      if t < 0 then t := TID_TOBJECT;
      arg3 := -1;
      if arg2 >= 0 then arg3 := Exprs[arg2].Next;
      tiR := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, tiR);
      SbStr(CurBodyBuf, PChar(' = addr @typeinfo_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
      if arg3 >= 0 then
      begin
        EnsureLibcExtern(PChar('_GetItab'), PChar('.proc extern @_GetItab (%o: ptr, %ti: ptr) : ptr, cc "c"'));
        itabR := FreshReg(); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, itabR);
        SbStr(CurBodyBuf, PChar(' = call @_GetItab(')); SbReg(CurBodyBuf, v.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, tiR); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        lv := EmitLValue(arg3);
        SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        p8 := EmitPtrOffset(lv.Reg, 8);
        SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, itabR); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, p8); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = cmp_ne.ptr ')); SbReg(CurBodyBuf, itabR); SbStr(CurBodyBuf, PChar(', null')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;
      EnsureLibcExtern(PChar('_ImplementsInterface'), PChar('.proc extern @_ImplementsInterface (%o: ptr, %ti: ptr) : i32, cc "c"'));
      r := FreshReg(); r2 := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @_ImplementsInterface(')); SbReg(CurBodyBuf, v.Reg);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, tiR); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
      SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
      Result.Reg := r2; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    { Type cast: TypeName(expr) }
    t := LookupTypeByName(Exprs[callee].CanonOff);
    if (t >= 0) and (firstArg >= 0) and (Exprs[firstArg].Next < 0) then
    begin
      if IsIntLike(t) and (Exprs[firstArg].Kind = EK_STR) and (Exprs[firstArg].IVal = 1) then
        Exit(EmitOrdinalExpr(firstArg, t));
      v := EmitExpr(firstArg);
      Exit(EmitCoerce(v, t));
    end;

    { Builtin OrdAt takes priority over FPC-compat helpers when targeting Blaise runtime }
    if (UseBlaiseRt = 1) and StrEq(nm, PChar('ordat')) and (firstArg >= 0) then
    begin
      EnsureLibcExtern(PChar('_OrdAt'), PChar('.proc extern @_OrdAt (%s: ptr, %i: i64) : i32, cc "c"'));
      v := EmitExpr(firstArg); v2 := EmitCoerce(EmitExpr(Exprs[firstArg].Next), TID_I64); r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @_OrdAt(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
    end;

    { Active `with` scope method call (innermost first) }
    idx := WithCount - 1;
    while idx >= 0 do
    begin
      bt := WithTy[idx];
      if Types[bt].Kind = TY_CLASS then
      begin
        vmOut := -1;
        vSlot := FindVirtualSlotArgs(bt, Exprs[callee].CanonOff, cnt, vmOut);
        if vSlot >= 0 then
        begin
          base := EmitLoad(WithSlot[idx], TID_PTR_VOID, 8);
          vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
          fnPtrR := EmitLoad(EmitPtrOffset(vtR, Int64(vSlot) * 8), TID_PTR_VOID, 8).Reg;
          Exit(EmitIndirectCall(fnPtrR, base.Reg, True, VMethods[vmOut].RetTy, VMethods[vmOut].FirstParam, firstArg));
        end;
        fnIdx := FindClassMethodInChainArgs(bt, Exprs[callee].CanonOff, cnt, firstArg);
        if fnIdx >= 0 then
        begin
          base := EmitLoad(WithSlot[idx], TID_PTR_VOID, 8);
          if Funcs[fnIdx].IsStatic = 1 then
          begin
            if UseFpcRt = 1 then
            begin
              vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
              Exit(EmitDirectFuncCall(fnIdx, firstArg, True, vtR));
            end;
            Exit(EmitDirectFuncCall(fnIdx, firstArg, False, 0));
          end;
          Exit(EmitDirectFuncCall(fnIdx, firstArg, True, base.Reg));
        end;
      end
      else if (Types[bt].Kind = TY_RECORD) or (Types[bt].Kind = TY_OBJECT) then
      begin
        t := bt;
        fnIdx := -1;
        while t >= 0 do
        begin
          mName := PoolJoin2(Types[t].NameOff, PChar('__'), Exprs[callee].CanonOff);
          fnIdx := LookupFuncOverload(mName, cnt + 1, firstArg);
          if fnIdx >= 0 then Break;
          if (Types[t].Kind <> TY_OBJECT) or (Types[t].ParentTy = t) then Break;
          t := Types[t].ParentTy;
        end;
        if fnIdx >= 0 then
        begin
          base := EmitLoad(WithSlot[idx], TID_PTR_VOID, 8);
          Exit(EmitDirectFuncCall(fnIdx, firstArg, True, base.Reg));
        end;
      end;
      idx := idx - 1;
    end;

    { Implicit Self.Meth(...) inside class/record/object method (including virtual & abstract!) }
    if (CurOwnerTy >= 0) and (CurSelfReg >= 0) then
    begin
      if Types[CurOwnerTy].Kind = TY_CLASS then
      begin
        vmOut := -1;
        vSlot := FindVirtualSlotArgs(CurOwnerTy, Exprs[callee].CanonOff, cnt, vmOut);
        if vSlot >= 0 then
        begin
          base := EmitLoad(CurSelfReg, CurOwnerTy, 8);
          if (CurFuncIdx >= 0) and (Funcs[CurFuncIdx].IsStatic = 1) then
            vtR := base.Reg
          else
            vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
          fnPtrR := EmitLoad(EmitPtrOffset(vtR, Int64(vSlot) * 8), TID_PTR_VOID, 8).Reg;
          if VMethods[vmOut].IsStatic = 1 then
            Exit(EmitIndirectCall(fnPtrR, vtR, True, VMethods[vmOut].RetTy, VMethods[vmOut].FirstParam, firstArg));
          Exit(EmitIndirectCall(fnPtrR, base.Reg, True, VMethods[vmOut].RetTy, VMethods[vmOut].FirstParam, firstArg));
        end;
        fnIdx := FindClassMethodInChainArgs(CurOwnerTy, Exprs[callee].CanonOff, cnt, firstArg);
        if fnIdx >= 0 then
        begin
          base := EmitLoad(CurSelfReg, CurOwnerTy, 8);
          if Funcs[fnIdx].IsStatic = 1 then
          begin
            if UseFpcRt = 1 then
            begin
              if (CurFuncIdx >= 0) and (Funcs[CurFuncIdx].IsStatic = 1) then
                vtR := base.Reg
              else
                vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
              Exit(EmitDirectFuncCall(fnIdx, firstArg, True, vtR));
            end;
            Exit(EmitDirectFuncCall(fnIdx, firstArg, False, 0));
          end;
          Exit(EmitDirectFuncCall(fnIdx, firstArg, True, base.Reg));
        end;
      end
      else if (Types[CurOwnerTy].Kind = TY_RECORD) or (Types[CurOwnerTy].Kind = TY_OBJECT) then
      begin
        t := CurOwnerTy;
        fnIdx := -1;
        while t >= 0 do
        begin
          mName := PoolJoin2(Types[t].NameOff, PChar('__'), Exprs[callee].CanonOff);
          fnIdx := LookupFuncOverload(mName, cnt + 1, firstArg);
          if fnIdx >= 0 then Break;
          if (Types[t].Kind <> TY_OBJECT) or (Types[t].ParentTy = t) then Break;
          t := Types[t].ParentTy;
        end;
        if fnIdx >= 0 then
        begin
          base := EmitLoad(CurSelfReg, MakePtrType(CurOwnerTy), 8);
          Exit(EmitDirectFuncCall(fnIdx, firstArg, True, base.Reg));
        end;
      end;
    end;

    { FPC Format(fmt, [...]) intrinsic: handles open array of const }
    if (UseFpcRt = 1) and StrEq(nm, PChar('format')) and (firstArg >= 0) and
       (Exprs[firstArg].Next >= 0) and (Exprs[Exprs[firstArg].Next].Kind = EK_BRACKET_LIT) then
      Exit(EmitFormatCall(firstArg, Exprs[firstArg].Next));

    { Builtins (checked if no user function with same name) }
    fnIdx := LookupFuncOverload(Exprs[callee].CanonOff, cnt, firstArg);
    if fnIdx < 0 then
    begin
      if StrEq(nm, PChar('str')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
      begin
        v := EmitExpr(firstArg);
        arg2 := Exprs[firstArg].Next;
        lv := EmitLValue(arg2);
        if Types[ResolveType(lv.TyId)].Kind = TY_SHORTSTR then
        begin
          if IsFloatType(v.TyId) then
          begin
            v2 := EmitCoerce(v, TID_F64);
            EnsureLibcExtern(PChar('fpc_pir_str_float_sstr'), PChar('.proc extern @fpc_pir_str_float_sstr (%v: f64, %w: i32, %p: i32, %d: ptr, %m: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_str_float_sstr(')); SbReg(CurBodyBuf, v2.Reg);
            SbStr(CurBodyBuf, PChar(', 0, -1, ')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[ResolveType(lv.TyId)].ElemTy));
            SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else if IsSignedType(v.TyId) then
          begin
            v2 := EmitCoerce(v, TID_I64);
            EnsureLibcExtern(PChar('fpc_pir_str_int_sstr'), PChar('.proc extern @fpc_pir_str_int_sstr (%v: i64, %w: i32, %d: ptr, %m: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_str_int_sstr(')); SbReg(CurBodyBuf, v2.Reg);
            SbStr(CurBodyBuf, PChar(', 0, ')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[ResolveType(lv.TyId)].ElemTy));
            SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            v2 := EmitCoerce(v, TID_U64);
            EnsureLibcExtern(PChar('fpc_pir_str_uint_sstr'), PChar('.proc extern @fpc_pir_str_uint_sstr (%v: i64, %w: i32, %d: ptr, %m: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_str_uint_sstr(')); SbReg(CurBodyBuf, v2.Reg);
            SbStr(CurBodyBuf, PChar(', 0, ')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[ResolveType(lv.TyId)].ElemTy));
            SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
        end
        else
        begin
          if IsFloatType(v.TyId) then
          begin
            v2 := EmitCoerce(v, TID_F64);
            EnsureLibcExtern(PChar('fpc_pir_float_to_str'), PChar('.proc extern @fpc_pir_float_to_str (%v: f64) : ptr, cc "c"'));
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @fpc_pir_float_to_str(')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else if IsSignedType(v.TyId) then
          begin
            v2 := EmitCoerce(v, TID_I64);
            EnsureLibcExtern(PChar('fpc_pir_int_to_str'), PChar('.proc extern @fpc_pir_int_to_str (%v: i64) : ptr, cc "c"'));
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @fpc_pir_int_to_str(')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            v2 := EmitCoerce(v, TID_U64);
            EnsureLibcExtern(PChar('fpc_pir_uint_to_str'), PChar('.proc extern @fpc_pir_uint_to_str (%v: i64) : ptr, cc "c"'));
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @fpc_pir_uint_to_str(')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
          v3.Reg := r; v3.TyId := TID_STR; v3.IsAddr := 0; v3.AlignOvr := 0;
          EmitStore(lv.Reg, lv.TyId, v3, lv.AlignOvr);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('val')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
      begin
        v := EmitCoerce(EmitExpr(firstArg), TID_PCHAR);
        arg2 := Exprs[firstArg].Next;
        lv := EmitLValue(arg2);
        arg3 := Exprs[arg2].Next;
        if arg3 >= 0 then lv2 := EmitLValue(arg3)
        else begin lv2.Reg := EmitAlloca(4, 4); lv2.TyId := TID_I32; lv2.IsAddr := 1; lv2.AlignOvr := 4; end;
        if IsFloatType(lv.TyId) then
        begin
          EnsureLibcExtern(PChar('fpc_pir_val_float'), PChar('.proc extern @fpc_pir_val_float (%s: ptr, %c: ptr) : f64, cc "c"'));
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @fpc_pir_val_float(')); SbReg(CurBodyBuf, v.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          v2.Reg := r; v2.TyId := TID_F64; v2.IsAddr := 0; v2.AlignOvr := 0;
        end
        else
        begin
          EnsureLibcExtern(PChar('fpc_pir_val_int'), PChar('.proc extern @fpc_pir_val_int (%s: ptr, %c: ptr) : i64, cc "c"'));
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @fpc_pir_val_int(')); SbReg(CurBodyBuf, v.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          v2.Reg := r; v2.TyId := TID_I64; v2.IsAddr := 0; v2.AlignOvr := 0;
        end;
        EmitStore(lv.Reg, lv.TyId, v2, lv.AlignOvr);
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('unaligned')) and (firstArg >= 0) then
        Exit(EmitExpr(firstArg));

      if StrEq(nm, PChar('format')) and (firstArg >= 0) then
        Exit(EmitFormatCall(firstArg, Exprs[firstArg].Next));

      if StrEq(nm, PChar('initialize')) or StrEq(nm, PChar('finalize')) then
      begin
        if StrEq(nm, PChar('initialize')) and (firstArg >= 0) then
        begin
          lv := EmitLValue(firstArg);
          ZeroInitSlot(lv.Reg, lv.TyId);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('get_frame')) or StrEq(nm, PChar('get_caller_addr')) or StrEq(nm, PChar('get_caller_frame')) then
      begin
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = const.ptr null')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('concat')) and (firstArg >= 0) then
      begin
        v := EmitCoerce(EmitExpr(firstArg), TID_STR);
        arg2 := Exprs[firstArg].Next;
        while arg2 >= 0 do
        begin
          v2 := EmitCoerce(EmitExpr(arg2), TID_STR);
          v := EmitStrConcat(v, v2);
          arg2 := Exprs[arg2].Next;
        end;
        Exit(v);
      end;

      if StrEq(nm, PChar('new')) and (firstArg >= 0) then
      begin
        arg2 := Exprs[firstArg].Next;
        { Turbo Pascal function form: p := New(PType, Ctor(args)) or New(PType) }
        if (Exprs[firstArg].Kind = EK_IDENT) and (LookupLocalSym(Exprs[firstArg].CanonOff) < 0) and
           (LookupGlobal(Exprs[firstArg].CanonOff) < 0) and (LookupTypeByName(Exprs[firstArg].CanonOff) >= 0) then
        begin
          t := LookupTypeByName(Exprs[firstArg].CanonOff);
          if (Types[t].Kind = TY_PTR) and (Types[t].ElemTy >= 0) then
          begin
            et := ResolveType(Types[t].ElemTy);
            ComputeLayout(et);
            elSz := Types[et].Size;
            if elSz < 8 then elSz := 8;
          end
          else begin et := t; elSz := 8; end;
          EnsureLibcExtern(PChar('fpc_pir_allocmem'), PChar('.proc extern @fpc_pir_allocmem (%sz: i64) : ptr, cc "c"'));
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @fpc_pir_allocmem(')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          if arg2 >= 0 then
          begin
            if Exprs[arg2].Kind = EK_CALL then
            begin
              ac := 0; it := Exprs[arg2].B;
              while it >= 0 do begin ac := ac + 1; it := Exprs[it].Next; end;
              fnIdx := -1; bt := et;
              while bt >= 0 do
              begin
                mName := PoolJoin2(Types[bt].NameOff, PChar('__'), Exprs[Exprs[arg2].A].CanonOff);
                fnIdx := LookupFuncOverload(mName, ac + 1, Exprs[arg2].B);
                if fnIdx >= 0 then Break;
                if (Types[bt].Kind <> TY_OBJECT) or (Types[bt].ParentTy = bt) then Break;
                bt := Types[bt].ParentTy;
              end;
              if fnIdx >= 0 then EmitDirectFuncCall(fnIdx, Exprs[arg2].B, True, r);
            end
            else if Exprs[arg2].Kind = EK_IDENT then
            begin
              fnIdx := -1; bt := et;
              while bt >= 0 do
              begin
                mName := PoolJoin2(Types[bt].NameOff, PChar('__'), Exprs[arg2].CanonOff);
                fnIdx := LookupFuncOverload(mName, 1, -1);
                if fnIdx >= 0 then Break;
                if (Types[bt].Kind <> TY_OBJECT) or (Types[bt].ParentTy = bt) then Break;
                bt := Types[bt].ParentTy;
              end;
              if fnIdx >= 0 then EmitDirectFuncCall(fnIdx, -1, True, r);
            end;
          end;
          Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        { Procedure form: New(p) or New(p, Init(...)) }
        lv := EmitLValue(firstArg);
        t := ResolveType(lv.TyId);
        if (Types[t].Kind = TY_PTR) and (Types[t].ElemTy >= 0) then
        begin
          et := ResolveType(Types[t].ElemTy);
          ComputeLayout(et);
          elSz := Types[et].Size;
          if elSz < 8 then elSz := 8;
        end
        else begin et := TID_I32; elSz := 8; end;
        EnsureLibcExtern(PChar('fpc_pir_allocmem'), PChar('.proc extern @fpc_pir_allocmem (%sz: i64) : ptr, cc "c"'));
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @fpc_pir_allocmem(')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        v.Reg := r; v.TyId := lv.TyId; v.IsAddr := 0; v.AlignOvr := 0;
        EmitStore(lv.Reg, lv.TyId, v, lv.AlignOvr);
        if arg2 >= 0 then
        begin
          if Exprs[arg2].Kind = EK_CALL then
          begin
            ac := 0; it := Exprs[arg2].B;
            while it >= 0 do begin ac := ac + 1; it := Exprs[it].Next; end;
            fnIdx := -1; bt := et;
            while bt >= 0 do
            begin
              mName := PoolJoin2(Types[bt].NameOff, PChar('__'), Exprs[Exprs[arg2].A].CanonOff);
              fnIdx := LookupFuncOverload(mName, ac + 1, Exprs[arg2].B);
              if fnIdx >= 0 then Break;
              if (Types[bt].Kind <> TY_OBJECT) or (Types[bt].ParentTy = bt) then Break;
              bt := Types[bt].ParentTy;
            end;
            if fnIdx >= 0 then EmitDirectFuncCall(fnIdx, Exprs[arg2].B, True, r);
          end
          else if Exprs[arg2].Kind = EK_IDENT then
          begin
            fnIdx := -1; bt := et;
            while bt >= 0 do
            begin
              mName := PoolJoin2(Types[bt].NameOff, PChar('__'), Exprs[arg2].CanonOff);
              fnIdx := LookupFuncOverload(mName, 1, -1);
              if fnIdx >= 0 then Break;
              if (Types[bt].Kind <> TY_OBJECT) or (Types[bt].ParentTy = bt) then Break;
              bt := Types[bt].ParentTy;
            end;
            if fnIdx >= 0 then EmitDirectFuncCall(fnIdx, -1, True, r);
          end;
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('dispose')) and (firstArg >= 0) then
      begin
        v := EmitExpr(firstArg);
        arg2 := Exprs[firstArg].Next;
        if (arg2 >= 0) and (Types[ResolveType(v.TyId)].Kind = TY_PTR) and (Types[ResolveType(v.TyId)].ElemTy >= 0) then
        begin
          et := ResolveType(Types[ResolveType(v.TyId)].ElemTy);
          if Exprs[arg2].Kind = EK_IDENT then
          begin
            fnIdx := -1; bt := et;
            while bt >= 0 do
            begin
              mName := PoolJoin2(Types[bt].NameOff, PChar('__'), Exprs[arg2].CanonOff);
              fnIdx := LookupFuncOverload(mName, 1, -1);
              if fnIdx >= 0 then Break;
              if (Types[bt].Kind <> TY_OBJECT) or (Types[bt].ParentTy = bt) then Break;
              bt := Types[bt].ParentTy;
            end;
            if fnIdx >= 0 then EmitDirectFuncCall(fnIdx, -1, True, v.Reg);
          end;
        end;
        EnsureLibcExtern(PChar('fpc_pir_freemem'), PChar('.proc extern @fpc_pir_freemem (%p: ptr) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    call @fpc_pir_freemem(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('assert')) or StrEq(nm, PChar('prefetch')) then
      begin
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('bitsizeof')) and (firstArg >= 0) then
      begin
        if Exprs[firstArg].Kind = EK_IDENT then
        begin
          t := LookupTypeByName(Exprs[firstArg].CanonOff);
          if t < 0 then t := InferExprType(firstArg);
        end
        else t := InferExprType(firstArg);
        ComputeLayout(t);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = const.i64 ')); SbInt(CurBodyBuf, Types[t].Size * 8); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('addr')) and (firstArg >= 0) then
      begin
        lv := EmitLValue(firstArg);
        Result.Reg := lv.Reg; Result.TyId := MakePtrType(lv.TyId); Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('default')) and (firstArg >= 0) then
      begin
        t := -1;
        if Exprs[firstArg].Kind = EK_IDENT then t := LookupTypeByName(Exprs[firstArg].CanonOff);
        if t < 0 then t := TID_I32;
        ComputeLayout(t);
        if IsAggType(t) then
        begin
          bufSlot := EmitAlloca(Types[t].Size, Types[t].Align);
          ZeroInitSlot(bufSlot, t);
          Result.Reg := bufSlot; Result.TyId := t; Result.IsAddr := 1; Result.AlignOvr := Types[t].Align; Exit;
        end;
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        if IsPtrLike(t) then SbStr(CurBodyBuf, PChar(' = const.ptr null'))
        else if IsFloatType(t) then begin SbStr(CurBodyBuf, PChar(' = const.')); SbStr(CurBodyBuf, PirTypeName(t)); SbStr(CurBodyBuf, PChar(' 0.0')); end
        else begin SbStr(CurBodyBuf, PChar(' = const.')); SbStr(CurBodyBuf, PirTypeName(t)); SbStr(CurBodyBuf, PChar(' 0')); end;
        SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('lo')) and (firstArg >= 0) then
      begin
        v := EmitCoerce(EmitExpr(firstArg), TID_U64);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 255')); SbNl(CurBodyBuf);
        v2.Reg := r; v2.TyId := TID_U64; v2.IsAddr := 0; v2.AlignOvr := 0;
        Exit(EmitCoerce(v2, TID_U8));
      end;

      if StrEq(nm, PChar('hi')) and (firstArg >= 0) then
      begin
        v := EmitCoerce(EmitExpr(firstArg), TID_U64);
        r := FreshReg(); r2 := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = shr.i64 ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 8')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 255')); SbNl(CurBodyBuf);
        v2.Reg := r2; v2.TyId := TID_U64; v2.IsAddr := 0; v2.AlignOvr := 0;
        Exit(EmitCoerce(v2, TID_U8));
      end;

      if StrEq(nm, PChar('sqr')) and (firstArg >= 0) then
      begin
        v := EmitExpr(firstArg);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        if IsFloatType(v.TyId) then begin v := EmitCoerce(v, TID_F64); SbStr(CurBodyBuf, PChar(' = fmul.f64 ')); end
        else begin v := EmitCoerce(v, TID_I64); SbStr(CurBodyBuf, PChar(' = mul.i64 ')); end;
        SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := v.TyId; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('writeln')) then Exit(EmitWrite(firstArg, True));
      if StrEq(nm, PChar('write'))   then Exit(EmitWrite(firstArg, False));

      if StrEq(nm, PChar('readln')) or StrEq(nm, PChar('read')) then
      begin
        EnsureLibcExtern(PChar('fpc_pir_readln_ansi'), PChar('.proc extern @fpc_pir_readln_ansi (%f: ptr) : ptr, cc "c"'));
        it := firstArg;
        if it >= 0 then
        begin
          bt := InferExprType(it);
          if (Types[bt].Kind = TY_FILE) or
             ((Types[bt].Kind = TY_RECORD) and (OffEqStr(Types[bt].NameOff, PChar('text')) or OffEqStr(Types[bt].NameOff, PChar('textfile')))) then
          begin
            lv2 := EmitLValue(it);
            it := Exprs[it].Next;
          end
          else
          begin
            lv2.Reg := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, lv2.Reg);
            SbStr(CurBodyBuf, PChar(' = const.ptr null')); SbNl(CurBodyBuf);
          end;
        end
        else
        begin
          lv2.Reg := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, lv2.Reg);
          SbStr(CurBodyBuf, PChar(' = const.ptr null')); SbNl(CurBodyBuf);
        end;
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @fpc_pir_readln_ansi(')); SbReg(CurBodyBuf, lv2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        if it >= 0 then
        begin
          lv := EmitLValue(it);
          v.Reg := r; v.TyId := TID_STR; v.IsAddr := 0; v.AlignOvr := 0;
          EmitStore(lv.Reg, lv.TyId, v, lv.AlignOvr);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if (StrEq(nm, PChar('inc')) or StrEq(nm, PChar('dec'))) and (firstArg >= 0) then
      begin
        isInc := StrEq(nm, PChar('inc'));
        lv := EmitLValue(firstArg);
        cur := EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr);
        arg2 := Exprs[firstArg].Next;
        t := ResolveType(lv.TyId);
        if IsPtrLike(t) then
        begin
          if arg2 >= 0 then
            step := EmitCoerce(EmitExpr(arg2), TID_I64)
          else
          begin
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = const.i64 1')); SbNl(CurBodyBuf);
            step.Reg := r; step.TyId := TID_I64; step.IsAddr := 0; step.AlignOvr := 0;
          end;
          elSz := 1;
          if (Types[t].Kind = TY_PTR) and (Types[t].ElemTy >= 0) then
          begin
            et := ResolveType(Types[t].ElemTy);
            if Types[et].Size > 1 then elSz := Types[et].Size;
          end;
          r := step.Reg;
          if elSz > 1 then
          begin
            r2 := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(' = mul.i64 ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbNl(CurBodyBuf);
            r := r2;
          end;
          if not isInc then
          begin
            r2 := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(' = neg.i64 ')); SbReg(CurBodyBuf, r); SbNl(CurBodyBuf);
            r := r2;
          end;
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = ptr_add.i64 ')); SbReg(CurBodyBuf, cur.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r); SbNl(CurBodyBuf);
          v.Reg := r2; v.TyId := lv.TyId; v.IsAddr := 0; v.AlignOvr := 0;
          EmitStore(lv.Reg, lv.TyId, v, lv.AlignOvr);
          Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        if arg2 >= 0 then
          step := EmitCoerce(EmitExpr(arg2), lv.TyId)
        else
        begin
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = const.')); SbStr(CurBodyBuf, PirTypeName(lv.TyId));
          SbStr(CurBodyBuf, PChar(' 1')); SbNl(CurBodyBuf);
          step.Reg := r; step.TyId := lv.TyId; step.IsAddr := 0; step.AlignOvr := 0;
        end;
        r2 := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        if isInc then SbStr(CurBodyBuf, PChar(' = add.'))
        else SbStr(CurBodyBuf, PChar(' = sub.'));
        SbStr(CurBodyBuf, PirTypeName(lv.TyId));
        SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, cur.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, step.Reg);
        SbNl(CurBodyBuf);
        v.Reg := r2; v.TyId := lv.TyId; v.IsAddr := 0; v.AlignOvr := 0;
        EmitStore(lv.Reg, lv.TyId, v, lv.AlignOvr);
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if (StrEq(nm, PChar('include')) or StrEq(nm, PChar('exclude'))) and (firstArg >= 0) then
      begin
        isInc := StrEq(nm, PChar('include'));
        lv := EmitLValue(firstArg);
        arg2 := Exprs[firstArg].Next;
        t := ResolveType(lv.TyId);
        if (Types[t].Kind = TY_SET) and (Types[t].SetBytes > 8) then
        begin
          v2 := EmitCoerce(EmitExpr(arg2), TID_I32);
          if isInc then
          begin
            EnsureLibcExtern(PChar('_SetInclude'), PChar('.proc extern @_SetInclude (%s: ptr, %o: i32, %n: i32) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @_SetInclude('));
          end
          else
          begin
            EnsureLibcExtern(PChar('_SetExclude'), PChar('.proc extern @_SetExclude (%s: ptr, %o: i32, %n: i32) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @_SetExclude('));
          end;
          SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else
        begin
          cur := EmitLoad(lv.Reg, TID_U64, 8);
          v2 := EmitCoerce(EmitExpr(arg2), TID_U64);
          r := FreshReg(); r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = shl.i64 1, ')); SbReg(CurBodyBuf, v2.Reg); SbNl(CurBodyBuf);
          if isInc then
          begin
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(' = or.i64 ')); SbReg(CurBodyBuf, cur.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r); SbNl(CurBodyBuf);
          end
          else
          begin
            r3 := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3);
            SbStr(CurBodyBuf, PChar(' = not.i64 ')); SbReg(CurBodyBuf, r); SbNl(CurBodyBuf);
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, cur.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r3); SbNl(CurBodyBuf);
          end;
          v.Reg := r2; v.TyId := TID_U64; v.IsAddr := 0; v.AlignOvr := 0;
          EmitStore(lv.Reg, TID_U64, v, 8);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('abs')) and (firstArg >= 0) then
      begin
        v := EmitExpr(firstArg);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        if IsFloatType(v.TyId) then SbStr(CurBodyBuf, PChar(' = fabs.'))
        else SbStr(CurBodyBuf, PChar(' = abs.'));
        SbStr(CurBodyBuf, PirTypeName(v.TyId));
        SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, v.Reg); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := v.TyId; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('ord')) and (firstArg >= 0) then
      begin
        if (UseFpcRt = 1) or ((Exprs[firstArg].Kind = EK_STR) and (Exprs[firstArg].IVal = 1)) then
          Exit(EmitOrdinalExpr(firstArg, TID_I64));
        v := EmitExpr(firstArg);
        if Types[ResolveType(v.TyId)].Kind = TY_STR then
        begin
          if UseBlaiseRt = 1 then
          begin
            EnsureLibcExtern(PChar('_OrdAt'), PChar('.proc extern @_OrdAt (%s: ptr, %i: i64) : i32, cc "c"'));
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @_OrdAt(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
            v.Reg := r; v.TyId := TID_I32; v.IsAddr := 0; v.AlignOvr := 0;
            Exit(EmitCoerce(v, TID_I64));
          end;
          Exit(EmitCoerce(EmitLoad(v.Reg, TID_U8, 1), TID_I64));
        end;
        Exit(EmitCoerce(v, TID_I64));
      end;

      if StrEq(nm, PChar('chr')) and (firstArg >= 0) then
      begin
        if UseBlaiseRt = 1 then
        begin
          EnsureLibcExtern(PChar('_Chr'), PChar('.proc extern @_Chr (%n: i32) : ptr, cc "c"'));
          v := EmitCoerce(EmitExpr(firstArg), TID_I32);
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_Chr(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        Exit(EmitCoerce(EmitExpr(firstArg), TID_U8));
      end;

      if StrEq(nm, PChar('assigned')) and (firstArg >= 0) then
      begin
        t := ResolveType(InferExprType(firstArg));
        if (Types[t].Kind = TY_INTF) or (Types[t].Kind = TY_CLOSURE) or (Types[t].Kind = TY_METHPTR) then
        begin
          lv := EmitLValue(firstArg);
          v := EmitLoad(lv.Reg, TID_PTR_VOID, 8);
        end
        else
          v := EmitCoerce(EmitExpr(firstArg), TID_PTR_VOID);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = cmp_ne.ptr ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', null')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('sizeof')) and (firstArg >= 0) then
      begin
        t := -1;
        if Exprs[firstArg].Kind = EK_IDENT then
          t := LookupTypeByName(Exprs[firstArg].CanonOff);
        if t < 0 then t := InferExprType(firstArg);
        t := ResolveType(t);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = const.i64 ')); SbInt(CurBodyBuf, Types[t].Size); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if (StrEq(nm, PChar('low')) or StrEq(nm, PChar('high'))) and (firstArg >= 0) then
      begin
        isLo := StrEq(nm, PChar('low'));
        t := -1;
        if Exprs[firstArg].Kind = EK_IDENT then
          t := LookupTypeByName(Exprs[firstArg].CanonOff);
        if t < 0 then t := InferExprType(firstArg);
        t := ResolveType(t);
        if Types[t].Kind = TY_SLICE then
        begin
          if isLo then
          begin
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = const.i64 0')); SbNl(CurBodyBuf);
            Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
            Exit;
          end;
          lv := EmitLValue(firstArg);
          r := EmitLoad(EmitPtrOffset(lv.Reg, 8), TID_I64, 8).Reg;
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = sub.i64 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
          Result.Reg := r2; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        if Types[t].Kind = TY_DYNARR then
        begin
          if isLo then
          begin
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = const.i64 0')); SbNl(CurBodyBuf);
            Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
            Exit;
          end;
          v := EmitExpr(firstArg);
          if UseFpcRt = 1 then
          begin
            EnsureLibcExtern(PChar('fpc_pir_dynarr_high'), PChar('.proc extern @fpc_pir_dynarr_high (%p: ptr) : i64, cc "c"'));
            r2 := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(' = call @fpc_pir_dynarr_high(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            Result.Reg := r2; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
            Exit;
          end;
          EnsureLibcExtern(PChar('_DynArrayLength'), PChar('.proc extern @_DynArrayLength (%p: ptr) : i64, cc "c"'));
          r := FreshReg(); r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_DynArrayLength(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = sub.i64 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
          Result.Reg := r2; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        val64 := 0;
        if Types[t].Kind = TY_ARRAY then
        begin
          if isLo then val64 := Types[t].ArrLo
          else val64 := Types[t].ArrLo + Types[t].ArrLen - 1;
        end
        else if Types[t].Kind = TY_SHORTSTR then
        begin
          if isLo then val64 := 0 else val64 := Int64(Types[t].ElemTy);
        end
        else if Types[t].Kind = TY_SUBRANGE then
        begin
          if isLo then val64 := Types[t].ArrLo else val64 := Types[t].ArrLo + Types[t].ArrLen - 1;
        end
        else if Types[t].Kind = TY_BOOL then
        begin
          if isLo then val64 := 0 else val64 := 1;
        end
        else if Types[t].Kind = TY_ENUM then
        begin
          if isLo then val64 := 9223372036854775807 else val64 := -9223372036854775807;
          for idx := 0 to ConstCount - 1 do
          begin
            if Consts[idx].TyId = t then
            begin
              if isLo and (Consts[idx].IVal < val64) then val64 := Consts[idx].IVal;
              if (not isLo) and (Consts[idx].IVal > val64) then val64 := Consts[idx].IVal;
            end;
          end;
          if (val64 = 9223372036854775807) or (val64 = -9223372036854775807) then val64 := 0;
        end
        else if Types[t].Kind = TY_I8 then
        begin
          if isLo then val64 := -128 else val64 := 127;
        end
        else if Types[t].Kind = TY_U8 then
        begin
          if isLo then val64 := 0 else val64 := 255;
        end
        else if Types[t].Kind = TY_I16 then
        begin
          if isLo then val64 := -32768 else val64 := 32767;
        end
        else if Types[t].Kind = TY_U16 then
        begin
          if isLo then val64 := 0 else val64 := 65535;
        end
        else if Types[t].Kind = TY_I32 then
        begin
          if isLo then val64 := -2147483648 else val64 := 2147483647;
        end
        else if Types[t].Kind = TY_U32 then
        begin
          if isLo then val64 := 0 else val64 := 4294967295;
        end
        else if Types[t].Kind = TY_I64 then
        begin
          if isLo then val64 := (-9223372036854775807) - 1 else val64 := 9223372036854775807;
        end
        else if Types[t].Kind = TY_U64 then
        begin
          if isLo then val64 := 0 else val64 := -1;
        end;
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = const.i64 ')); SbInt(CurBodyBuf, val64); SbNl(CurBodyBuf);
        Result.Reg := r;
        if Types[t].Kind = TY_U64 then Result.TyId := TID_U64 else Result.TyId := TID_I64;
        Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('length')) and (firstArg >= 0) then
      begin
        t := ResolveType(InferExprType(firstArg));
        if Types[t].Kind = TY_ARRAY then
        begin
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = const.i64 ')); SbInt(CurBodyBuf, Types[t].ArrLen); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end
        else if Types[t].Kind = TY_SHORTSTR then
        begin
          v := EmitExpr(firstArg);
          cur := EmitLoad(v.Reg, TID_U8, 1);
          Exit(EmitCoerce(cur, TID_I64));
        end
        else if Types[t].Kind = TY_DYNARR then
        begin
          v := EmitExpr(firstArg);
          r := FreshReg();
          if UseFpcRt = 1 then
          begin
            EnsureLibcExtern(PChar('fpc_pir_dynarr_len'), PChar('.proc extern @fpc_pir_dynarr_len (%p: ptr) : i64, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @fpc_pir_dynarr_len(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('_DynArrayLength'), PChar('.proc extern @_DynArrayLength (%p: ptr) : i64, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @_DynArrayLength(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
          Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end
        else if Types[t].Kind = TY_SLICE then
        begin
          lv := EmitLValue(firstArg);
          r := EmitPtrOffset(lv.Reg, 8);
          Exit(EmitLoad(r, TID_I64, 8));
        end
        else if Types[t].Kind = TY_USTR then
        begin
          EnsureLibcExtern(PChar('fpc_pir_ustr_len'), PChar('.proc extern @fpc_pir_ustr_len (%s: ptr) : i64, cc "c"'));
          v := EmitExpr(firstArg);
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ustr_len(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end
        else if UseFpcRt = 1 then
        begin
          EnsureLibcExtern(PChar('fpc_pir_ansi_len'), PChar('.proc extern @fpc_pir_ansi_len (%s: ptr) : i64, cc "c"'));
          v := EmitExpr(firstArg);
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_len(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end
        else if UseBlaiseRt = 1 then
        begin
          EnsureLibcExtern(PChar('_StringLength'), PChar('.proc extern @_StringLength (%s: ptr) : i64, cc "c"'));
          v := EmitExpr(firstArg);
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_StringLength(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end
        else
        begin
          EnsureLibcExtern(PChar('strlen'), PChar('.proc extern @strlen (%s: ptr) : i64, cc "c"'));
          v := EmitExpr(firstArg);
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @strlen(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
      end;

      if StrEq(nm, PChar('setlength')) and (firstArg >= 0) then
      begin
        lv := EmitLValue(firstArg);
        arg2 := Exprs[firstArg].Next;
        v2 := EmitCoerce(EmitExpr(arg2), TID_I64);
        t := ResolveType(lv.TyId);
        if UseFpcRt = 1 then
        begin
          if Types[t].Kind = TY_SHORTSTR then
          begin
            cur := EmitCoerce(v2, TID_U8);
            EmitStore(lv.Reg, TID_U8, cur, 1);
          end
          else if Types[t].Kind = TY_DYNARR then
          begin
            EnsureLibcExtern(PChar('fpc_pir_dynarr_setlength'), PChar('.proc extern @fpc_pir_dynarr_setlength (%p: ptr, %n: i64, %sz: i64) : void, cc "c"'));
            elemTy := ResolveType(Types[t].ElemTy);
            elSz := Types[elemTy].Size; if elSz < 1 then elSz := 1;
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_dynarr_setlength(')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else if Types[t].Kind = TY_USTR then
          begin
            EnsureLibcExtern(PChar('fpc_pir_ustr_setlength'), PChar('.proc extern @fpc_pir_ustr_setlength (%p: ptr, %n: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_ustr_setlength(')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('fpc_pir_ansi_setlength'), PChar('.proc extern @fpc_pir_ansi_setlength (%p: ptr, %n: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_ansi_setlength(')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
          Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        cur := EmitLoad(lv.Reg, t, 8);
        if Types[t].Kind = TY_DYNARR then
        begin
          EnsureLibcExtern(PChar('_DynArraySetLength'), PChar('.proc extern @_DynArraySetLength (%p: ptr, %n: i64, %sz: i32) : ptr, cc "c"'));
          elemTy := ResolveType(Types[t].ElemTy);
          elSz := Types[elemTy].Size; if elSz < 1 then elSz := 1;
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_DynArraySetLength(')); SbReg(CurBodyBuf, cur.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          v.Reg := r; v.TyId := t; v.IsAddr := 0; v.AlignOvr := 0;
          EmitStore(lv.Reg, t, v, 8);
        end
        else
        begin
          EnsureLibcExtern(PChar('_StringSetLength'), PChar('.proc extern @_StringSetLength (%s: ptr, %n: i64) : ptr, cc "c"'));
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_StringSetLength(')); SbReg(CurBodyBuf, cur.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          v.Reg := r; v.TyId := TID_STR; v.IsAddr := 0; v.AlignOvr := 0;
          EmitStore(lv.Reg, TID_STR, v, 8);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('copy')) and (firstArg >= 0) then
      begin
        v := EmitExpr(firstArg);
        arg2 := Exprs[firstArg].Next;
        if arg2 >= 0 then
        begin
          v2 := EmitCoerce(EmitExpr(arg2), TID_I64);
          arg3 := Exprs[arg2].Next;
        end
        else
        begin
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = const.i64 0')); SbNl(CurBodyBuf);
          v2.Reg := r2; v2.TyId := TID_I64; v2.IsAddr := 0; v2.AlignOvr := 0;
          arg3 := -1;
        end;
        if arg3 >= 0 then
          v3 := EmitCoerce(EmitExpr(arg3), TID_I64)
        else
        begin
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = const.i64 2147483647')); SbNl(CurBodyBuf);
          v3.Reg := r2; v3.TyId := TID_I64; v3.IsAddr := 0; v3.AlignOvr := 0;
        end;
        t := ResolveType(v.TyId);
        r := FreshReg();
        if Types[t].Kind = TY_DYNARR then
        begin
          elemTy := ResolveType(Types[t].ElemTy);
          elSz := Types[elemTy].Size; if elSz < 1 then elSz := 1;
          if UseFpcRt = 1 then
          begin
            EnsureLibcExtern(PChar('fpc_pir_dynarr_copy'), PChar('.proc extern @fpc_pir_dynarr_copy (%s: ptr, %i: i64, %c: i64, %sz: i64) : ptr, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @fpc_pir_dynarr_copy(')); SbReg(CurBodyBuf, v.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('_DynArrayCopy'), PChar('.proc extern @_DynArrayCopy (%s: ptr, %i: i64, %c: i64, %sz: i32, %h: ptr) : ptr, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @_DynArrayCopy(')); SbReg(CurBodyBuf, v.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(', null)')); SbNl(CurBodyBuf);
          end;
          Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        if UseFpcRt = 1 then
        begin
          v := EmitCoerce(v, TID_STR);
          EnsureLibcExtern(PChar('fpc_pir_ansi_copy'), PChar('.proc extern @fpc_pir_ansi_copy (%s: ptr, %f: i64, %c: i64) : ptr, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_copy(')); SbReg(CurBodyBuf, v.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        EnsureLibcExtern(PChar('_StringCopy'), PChar('.proc extern @_StringCopy (%s: ptr, %f: i64, %c: i64) : ptr, cc "c"'));
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @_StringCopy(')); SbReg(CurBodyBuf, v.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('delete')) and (firstArg >= 0) then
      begin
        lv := EmitLValue(firstArg);
        arg2 := Exprs[firstArg].Next;
        v2 := EmitCoerce(EmitExpr(arg2), TID_I64);
        arg3 := Exprs[arg2].Next;
        v3 := EmitCoerce(EmitExpr(arg3), TID_I64);
        t := ResolveType(lv.TyId);
        if UseFpcRt = 1 then
        begin
          if Types[t].Kind = TY_SHORTSTR then
          begin
            EnsureLibcExtern(PChar('fpc_pir_sstr_delete'), PChar('.proc extern @fpc_pir_sstr_delete (%s: ptr, %i: i64, %c: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_delete(')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('fpc_pir_ansi_delete'), PChar('.proc extern @fpc_pir_ansi_delete (%p: ptr, %i: i64, %c: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_ansi_delete(')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
          Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        cur := EmitLoad(lv.Reg, t, 8);
        r := FreshReg();
        if Types[t].Kind = TY_DYNARR then
        begin
          EnsureLibcExtern(PChar('_DynArrayDelete'), PChar('.proc extern @_DynArrayDelete (%p: ptr, %i: i64, %c: i64, %sz: i32, %h: ptr) : ptr, cc "c"'));
          elemTy := ResolveType(Types[t].ElemTy);
          elSz := Types[elemTy].Size; if elSz < 1 then elSz := 1;
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_DynArrayDelete(')); SbReg(CurBodyBuf, cur.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(', null)')); SbNl(CurBodyBuf);
          v.Reg := r; v.TyId := t; v.IsAddr := 0; v.AlignOvr := 0;
          EmitStore(lv.Reg, t, v, 8);
        end
        else
        begin
          EnsureLibcExtern(PChar('_StringDelete'), PChar('.proc extern @_StringDelete (%s: ptr, %i: i64, %c: i64) : ptr, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_StringDelete(')); SbReg(CurBodyBuf, cur.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          v.Reg := r; v.TyId := TID_STR; v.IsAddr := 0; v.AlignOvr := 0;
          EmitStore(lv.Reg, TID_STR, v, 8);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('insert')) and (firstArg >= 0) then
      begin
        { Insert(src, var dst, idx) }
        arg2 := Exprs[firstArg].Next;
        arg3 := Exprs[arg2].Next;
        lv := EmitLValue(arg2);
        t := ResolveType(lv.TyId);
        v3 := EmitCoerce(EmitExpr(arg3), TID_I64);
        if UseFpcRt = 1 then
        begin
          if Types[t].Kind = TY_SHORTSTR then
          begin
            v := EmitCoerce(EmitExpr(firstArg), t);
            EnsureLibcExtern(PChar('fpc_pir_sstr_insert'), PChar('.proc extern @fpc_pir_sstr_insert (%ins: ptr, %dst: ptr, %m: i64, %idx: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_sstr_insert(')); SbReg(CurBodyBuf, v.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].ElemTy));
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            v := EmitCoerce(EmitExpr(firstArg), TID_STR);
            EnsureLibcExtern(PChar('fpc_pir_ansi_insert'), PChar('.proc extern @fpc_pir_ansi_insert (%ins: ptr, %pdst: ptr, %idx: i64) : void, cc "c"'));
            SbStr(CurBodyBuf, PChar('    call @fpc_pir_ansi_insert(')); SbReg(CurBodyBuf, v.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
          Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        cur := EmitLoad(lv.Reg, t, 8);
        if Types[t].Kind = TY_DYNARR then
        begin
          EnsureLibcExtern(PChar('_DynArrayInsert'), PChar('.proc extern @_DynArrayInsert (%p: ptr, %s: ptr, %i: i64, %sz: i32, %h: ptr) : ptr, cc "c"'));
          elemTy := ResolveType(Types[t].ElemTy);
          elSz := Types[elemTy].Size; if elSz < 1 then elSz := 1;
          if Exprs[firstArg].Kind = EK_BRACKET_LIT then
            v := EmitBracketLitAsDynArr(firstArg, elemTy)
          else
            v := EmitExpr(firstArg);
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_DynArrayInsert(')); SbReg(CurBodyBuf, cur.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(', null)')); SbNl(CurBodyBuf);
          v2.Reg := r; v2.TyId := t; v2.IsAddr := 0; v2.AlignOvr := 0;
          EmitStore(lv.Reg, t, v2, 8);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('format')) and (firstArg >= 0) then
        Exit(EmitFormatCall(firstArg, Exprs[firstArg].Next));

      { String & conversion builtins via blaise_pir_rt.c }
      if StrEq(nm, PChar('pos')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StringPos'), PChar('.proc extern @_StringPos (%sub: ptr, %s: ptr) : i64, cc "c"'));
        v := EmitExpr(firstArg); v2 := EmitExpr(Exprs[firstArg].Next);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @_StringPos(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('posex')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StringPosEx'), PChar('.proc extern @_StringPosEx (%sub: ptr, %s: ptr, %st: i64) : i64, cc "c"'));
        v := EmitExpr(firstArg); arg2 := Exprs[firstArg].Next; v2 := EmitExpr(arg2);
        v3 := EmitCoerce(EmitExpr(Exprs[arg2].Next), TID_I64);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @_StringPosEx(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('uppercase')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StringUpperCase'), PChar('.proc extern @_StringUpperCase (%s: ptr) : ptr, cc "c"'));
        v := EmitExpr(firstArg); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StringUpperCase(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('lowercase')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StringLowerCase'), PChar('.proc extern @_StringLowerCase (%s: ptr) : ptr, cc "c"'));
        v := EmitExpr(firstArg); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StringLowerCase(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('trim')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StringTrim'), PChar('.proc extern @_StringTrim (%s: ptr) : ptr, cc "c"'));
        v := EmitExpr(firstArg); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StringTrim(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('sametext')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StringSameText'), PChar('.proc extern @_StringSameText (%a: ptr, %b: ptr) : i32, cc "c"'));
        v := EmitExpr(firstArg); v2 := EmitExpr(Exprs[firstArg].Next);
        r := FreshReg(); r2 := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StringSameText(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
        Result.Reg := r2; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('comparetext')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StringCompareText'), PChar('.proc extern @_StringCompareText (%a: ptr, %b: ptr) : i32, cc "c"'));
        v := EmitExpr(firstArg); v2 := EmitExpr(Exprs[firstArg].Next); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StringCompareText(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('comparestr')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StringCompare'), PChar('.proc extern @_StringCompare (%a: ptr, %b: ptr) : i32, cc "c"'));
        v := EmitExpr(firstArg); v2 := EmitExpr(Exprs[firstArg].Next); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StringCompare(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('inttostr')) and (firstArg >= 0) then
      begin
        v := EmitExpr(firstArg);
        r := FreshReg();
        if (TypeBits(v.TyId) = 64) and (not IsSignedType(v.TyId)) then
        begin
          EnsureLibcExtern(PChar('_UInt64ToStr'), PChar('.proc extern @_UInt64ToStr (%n: i64) : ptr, cc "c"'));
          v := EmitCoerce(v, TID_U64);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_UInt64ToStr(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else
        begin
          EnsureLibcExtern(PChar('_Int64ToStr'), PChar('.proc extern @_Int64ToStr (%n: i64) : ptr, cc "c"'));
          v := EmitCoerce(v, TID_I64);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_Int64ToStr(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end;
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('strtoint')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StrToInt'), PChar('.proc extern @_StrToInt (%s: ptr) : i32, cc "c"'));
        v := EmitExpr(firstArg); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StrToInt(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('strtoint64')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StrToInt64'), PChar('.proc extern @_StrToInt64 (%s: ptr) : i64, cc "c"'));
        v := EmitExpr(firstArg); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StrToInt64(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('doubletostr')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_DoubleToStr'), PChar('.proc extern @_DoubleToStr (%v: f64) : ptr, cc "c"'));
        v := EmitCoerce(EmitExpr(firstArg), TID_F64); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_DoubleToStr(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('singletostr')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_SingleToStr'), PChar('.proc extern @_SingleToStr (%v: f32) : ptr, cc "c"'));
        v := EmitCoerce(EmitExpr(firstArg), TID_F32); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_SingleToStr(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('strtodouble')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_StrToDouble'), PChar('.proc extern @_StrToDouble (%s: ptr) : f64, cc "c"'));
        v := EmitExpr(firstArg); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_StrToDouble(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_F64; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('ordat')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_OrdAt'), PChar('.proc extern @_OrdAt (%s: ptr, %i: i64) : i32, cc "c"'));
        v := EmitExpr(firstArg); v2 := EmitCoerce(EmitExpr(Exprs[firstArg].Next), TID_I64); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_OrdAt(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('upcase')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('_UpCase'), PChar('.proc extern @_UpCase (%c: i32) : ptr, cc "c"'));
        v := EmitExpr(firstArg);
        if Types[ResolveType(v.TyId)].Kind = TY_STR then
        begin
          EnsureLibcExtern(PChar('_OrdAt'), PChar('.proc extern @_OrdAt (%s: ptr, %i: i64) : i32, cc "c"'));
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = call @_OrdAt(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0)')); SbNl(CurBodyBuf);
          v.Reg := r2; v.TyId := TID_I32;
        end
        else
          v := EmitCoerce(v, TID_I32);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_UpCase(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      { Math builtins }
      if StrEq(nm, PChar('sqrt')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('sqrt'), PChar('.proc extern @sqrt (%x: f64) : f64, cc "c"'));
        v := EmitCoerce(EmitExpr(firstArg), TID_F64); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @sqrt(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_F64; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;
      if StrEq(nm, PChar('trunc')) and (firstArg >= 0) then
      begin
        v := EmitCoerce(EmitExpr(firstArg), TID_F64);
        Exit(EmitCoerce(v, TID_I64));
      end;
      if (StrEq(nm, PChar('floor')) or StrEq(nm, PChar('ceil')) or StrEq(nm, PChar('round'))) and (firstArg >= 0) then
      begin
        v := EmitCoerce(EmitExpr(firstArg), TID_F64); r := FreshReg();
        if StrEq(nm, PChar('floor')) then
        begin
          EnsureLibcExtern(PChar('floor'), PChar('.proc extern @floor (%x: f64) : f64, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @floor('));
        end
        else if StrEq(nm, PChar('ceil')) then
        begin
          EnsureLibcExtern(PChar('ceil'), PChar('.proc extern @ceil (%x: f64) : f64, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @ceil('));
        end
        else
        begin
          EnsureLibcExtern(PChar('round'), PChar('.proc extern @round (%x: f64) : f64, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @round('));
        end;
        SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        v2.Reg := r; v2.TyId := TID_F64; v2.IsAddr := 0; v2.AlignOvr := 0;
        Exit(EmitCoerce(v2, TID_I64));
      end;

      { Halt / OS / File / Memory builtins }
      if StrEq(nm, PChar('halt')) then
      begin
        EnsureLibcExtern(PChar('exit'), PChar('.proc extern @exit (%c: i32) : void, cc "c"'));
        if firstArg >= 0 then
          v := EmitCoerce(EmitExpr(firstArg), TID_I32)
        else
        begin
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = const.i32 0')); SbNl(CurBodyBuf);
          v.Reg := r; v.TyId := TID_I32; v.IsAddr := 0; v.AlignOvr := 0;
        end;
        SbStr(CurBodyBuf, PChar('    call @exit(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('getmem')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('malloc'), PChar('.proc extern @malloc (%n: i64) : ptr, cc "c"'));
        v := EmitCoerce(EmitExpr(firstArg), TID_I64);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @malloc(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('reallocmem')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('realloc'), PChar('.proc extern @realloc (%p: ptr, %n: i64) : ptr, cc "c"'));
        v := EmitExpr(firstArg);
        v2 := EmitCoerce(EmitExpr(Exprs[firstArg].Next), TID_I64);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @realloc(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('freemem')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('free'), PChar('.proc extern @free (%p: ptr) : void, cc "c"'));
        v := EmitExpr(firstArg);
        SbStr(CurBodyBuf, PChar('    call @free(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('zeromem')) and (firstArg >= 0) then
      begin
        EnsureLibcExtern(PChar('memset'), PChar('.proc extern @memset (%p: ptr, %v: i32, %n: i64) : ptr, cc "c"'));
        v := EmitExpr(firstArg);
        arg2 := Exprs[firstArg].Next;
        cur := EmitCoerce(EmitExpr(arg2), TID_I64);
        SbStr(CurBodyBuf, PChar('    call @memset(')); SbReg(CurBodyBuf, v.Reg);
        SbStr(CurBodyBuf, PChar(', 0, ')); SbReg(CurBodyBuf, cur.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('move')) and (firstArg >= 0) then
      begin
        v := EmitLValue(firstArg);
        arg2 := Exprs[firstArg].Next; v2 := EmitLValue(arg2);
        v3 := EmitCoerce(EmitExpr(Exprs[arg2].Next), TID_I64);
        if UseBlaiseRt = 1 then
        begin
          EnsureLibcExtern(PChar('_BlaiseMove'), PChar('.proc extern @_BlaiseMove (%s: ptr, %d: ptr, %n: i64) : void, cc "c"'));
          SbStr(CurBodyBuf, PChar('    call @_BlaiseMove(')); SbReg(CurBodyBuf, v.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else
        begin
          EnsureLibcExtern(PChar('memmove'), PChar('.proc extern @memmove (%d: ptr, %s: ptr, %n: i64) : ptr, cc "c"'));
          SbStr(CurBodyBuf, PChar('    call @memmove(')); SbReg(CurBodyBuf, v2.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if (StrEq(nm, PChar('fillbyte')) or StrEq(nm, PChar('fillchar'))) and (firstArg >= 0) then
      begin
        v := EmitLValue(firstArg);
        arg2 := Exprs[firstArg].Next; v2 := EmitCoerce(EmitExpr(arg2), TID_I64);
        v3 := EmitCoerce(EmitExpr(Exprs[arg2].Next), TID_I32);
        if UseBlaiseRt = 1 then
        begin
          EnsureLibcExtern(PChar('_BlaiseFillByte'), PChar('.proc extern @_BlaiseFillByte (%d: ptr, %n: i64, %v: i32) : void, cc "c"'));
          SbStr(CurBodyBuf, PChar('    call @_BlaiseFillByte(')); SbReg(CurBodyBuf, v.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else
        begin
          EnsureLibcExtern(PChar('memset'), PChar('.proc extern @memset (%p: ptr, %v: i32, %n: i64) : ptr, cc "c"'));
          SbStr(CurBodyBuf, PChar('    call @memset(')); SbReg(CurBodyBuf, v.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v3.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, v2.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end;
        Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
      end;

      if StrEq(nm, PChar('paramcount')) then
      begin
        if UseBlaiseRt = 1 then
        begin
          EnsureLibcExtern(PChar('_ParamCount'), PChar('.proc extern @_ParamCount () : i32, cc "c"'));
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_ParamCount()')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        UsesCliArgs := 1;
        ap := FreshReg(); ac := FreshReg(); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, ap); SbStr(CurBodyBuf, PChar(' = addr @__boot_argc')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, ac); SbStr(CurBodyBuf, PChar(' = load.i32 ')); SbReg(CurBodyBuf, ap); SbStr(CurBodyBuf, PChar(', align 4')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = sub.i32 ')); SbReg(CurBodyBuf, ac); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('paramstr')) and (firstArg >= 0) then
      begin
        if UseBlaiseRt = 1 then
        begin
          EnsureLibcExtern(PChar('_ParamStr'), PChar('.proc extern @_ParamStr (%i: i32) : ptr, cc "c"'));
          v := EmitCoerce(EmitExpr(firstArg), TID_I32); r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_ParamStr(')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        UsesCliArgs := 1;
        v := EmitCoerce(EmitExpr(firstArg), TID_I64);
        vp := FreshReg(); av := FreshReg(); r2 := FreshReg(); ep := FreshReg(); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, vp); SbStr(CurBodyBuf, PChar(' = addr @__boot_argv')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, av); SbStr(CurBodyBuf, PChar(' = load.ptr ')); SbReg(CurBodyBuf, vp); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = mul.i64 ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 8')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, ep); SbStr(CurBodyBuf, PChar(' = ptr_add.i64 ')); SbReg(CurBodyBuf, av); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = load.ptr ')); SbReg(CurBodyBuf, ep); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_STR; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('int64tostr')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_Int64ToStr'), PChar('.proc extern @_Int64ToStr (%n: i64) : ptr, cc "c"'), firstArg, TID_I64, TID_STR));
      if StrEq(nm, PChar('uint64tostr')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_UInt64ToStr'), PChar('.proc extern @_UInt64ToStr (%n: i64) : ptr, cc "c"'), firstArg, TID_U64, TID_STR));
      if StrEq(nm, PChar('readfile')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ReadFile'), PChar('.proc extern @_ReadFile (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('writefile')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
        Exit(EmitRtCall2(PChar('_WriteFile'), PChar('.proc extern @_WriteFile (%p: ptr, %c: ptr) : void, cc "c"'), firstArg, TID_STR, Exprs[firstArg].Next, TID_STR, TID_VOID));
      if StrEq(nm, PChar('appendfile')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
        Exit(EmitRtCall2(PChar('_AppendFile'), PChar('.proc extern @_AppendFile (%p: ptr, %c: ptr) : void, cc "c"'), firstArg, TID_STR, Exprs[firstArg].Next, TID_STR, TID_VOID));
      if StrEq(nm, PChar('fileexists')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_FileExists'), PChar('.proc extern @_FileExists (%p: ptr) : i32, cc "c"'), firstArg, TID_STR, TID_BOOL));
      if StrEq(nm, PChar('fileage')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_FileAge'), PChar('.proc extern @_FileAge (%p: ptr) : i64, cc "c"'), firstArg, TID_STR, TID_I64));
      if StrEq(nm, PChar('deletefile')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_DeleteFile'), PChar('.proc extern @_DeleteFile (%p: ptr) : void, cc "c"'), firstArg, TID_STR, TID_VOID));
      if StrEq(nm, PChar('renamefile')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
        Exit(EmitRtCall2(PChar('_RenameFile'), PChar('.proc extern @_RenameFile (%a: ptr, %b: ptr) : i32, cc "c"'), firstArg, TID_STR, Exprs[firstArg].Next, TID_STR, TID_BOOL));
      if StrEq(nm, PChar('directoryexists')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_DirectoryExists'), PChar('.proc extern @_DirectoryExists (%p: ptr) : i32, cc "c"'), firstArg, TID_STR, TID_BOOL));
      if StrEq(nm, PChar('forcedirectories')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ForceDirectories'), PChar('.proc extern @_ForceDirectories (%p: ptr) : i32, cc "c"'), firstArg, TID_STR, TID_BOOL));
      if StrEq(nm, PChar('removedir')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_RemoveDir'), PChar('.proc extern @_RemoveDir (%p: ptr) : void, cc "c"'), firstArg, TID_STR, TID_VOID));
      if StrEq(nm, PChar('getcurrentdir')) then
        Exit(EmitRtCall0(PChar('_GetCurrentDir'), PChar('.proc extern @_GetCurrentDir () : ptr, cc "c"'), TID_STR));
      if StrEq(nm, PChar('setcurrentdir')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_SetCurrentDir'), PChar('.proc extern @_SetCurrentDir (%p: ptr) : i32, cc "c"'), firstArg, TID_STR, TID_BOOL));
      if StrEq(nm, PChar('gettempdir')) then
        Exit(EmitRtCall0(PChar('_GetTempDir'), PChar('.proc extern @_GetTempDir () : ptr, cc "c"'), TID_STR));
      if StrEq(nm, PChar('gettempfilename')) then
        Exit(EmitRtCall0(PChar('_GetTempFileName'), PChar('.proc extern @_GetTempFileName () : ptr, cc "c"'), TID_STR));
      if StrEq(nm, PChar('listdir')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ListDir'), PChar('.proc extern @_ListDir (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('readlink')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ReadLink'), PChar('.proc extern @_ReadLink (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if (StrEq(nm, PChar('getenvvar')) or StrEq(nm, PChar('getenvironmentvariable'))) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_GetEnvVar'), PChar('.proc extern @_GetEnvVar (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('getprocessid')) then
        Exit(EmitRtCall0(PChar('_GetProcessID'), PChar('.proc extern @_GetProcessID () : i32, cc "c"'), TID_I32));
      if StrEq(nm, PChar('exec')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_Exec'), PChar('.proc extern @_Exec (%p: ptr) : i32, cc "c"'), firstArg, TID_STR, TID_I32));
      if StrEq(nm, PChar('sleep')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_Sleep'), PChar('.proc extern @_Sleep (%ms: i32) : void, cc "c"'), firstArg, TID_I32, TID_VOID));
      if StrEq(nm, PChar('extractfilename')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ExtractFileName'), PChar('.proc extern @_ExtractFileName (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('extractfilepath')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ExtractFilePath'), PChar('.proc extern @_ExtractFilePath (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('extractfiledir')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ExtractFileDir'), PChar('.proc extern @_ExtractFileDir (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('extractfileext')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ExtractFileExt'), PChar('.proc extern @_ExtractFileExt (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('changefileext')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
        Exit(EmitRtCall2(PChar('_ChangeFileExt'), PChar('.proc extern @_ChangeFileExt (%p: ptr, %e: ptr) : ptr, cc "c"'), firstArg, TID_STR, Exprs[firstArg].Next, TID_STR, TID_STR));
      if StrEq(nm, PChar('includetrailingpathdelimiter')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_IncludeTrailingPathDelimiter'), PChar('.proc extern @_IncludeTrailingPathDelimiter (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('excludetrailingpathdelimiter')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ExcludeTrailingPathDelimiter'), PChar('.proc extern @_ExcludeTrailingPathDelimiter (%p: ptr) : ptr, cc "c"'), firstArg, TID_STR, TID_STR));
      if StrEq(nm, PChar('currentexceptionmessage')) then
        Exit(EmitRtCall0(PChar('_CurrentExceptionMessage'), PChar('.proc extern @_CurrentExceptionMessage () : ptr, cc "c"'), TID_STR));
      if StrEq(nm, PChar('processcreate')) then
        Exit(EmitRtCall0(PChar('_ProcessCreate'), PChar('.proc extern @_ProcessCreate () : ptr, cc "c"'), TID_PTR_VOID));
      if StrEq(nm, PChar('processsetexe')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
        Exit(EmitRtCall2(PChar('_ProcessSetExe'), PChar('.proc extern @_ProcessSetExe (%h: ptr, %e: ptr) : void, cc "c"'), firstArg, TID_PTR_VOID, Exprs[firstArg].Next, TID_STR, TID_VOID));
      if StrEq(nm, PChar('processaddarg')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
        Exit(EmitRtCall2(PChar('_ProcessAddArg'), PChar('.proc extern @_ProcessAddArg (%h: ptr, %a: ptr) : void, cc "c"'), firstArg, TID_PTR_VOID, Exprs[firstArg].Next, TID_STR, TID_VOID));
      if StrEq(nm, PChar('processexecute')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ProcessExecute'), PChar('.proc extern @_ProcessExecute (%h: ptr) : void, cc "c"'), firstArg, TID_PTR_VOID, TID_VOID));
      if StrEq(nm, PChar('processrunning')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ProcessRunning'), PChar('.proc extern @_ProcessRunning (%h: ptr) : i32, cc "c"'), firstArg, TID_PTR_VOID, TID_BOOL));
      if StrEq(nm, PChar('processreadoutput')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ProcessReadOutput'), PChar('.proc extern @_ProcessReadOutput (%h: ptr) : ptr, cc "c"'), firstArg, TID_PTR_VOID, TID_STR));
      if StrEq(nm, PChar('processwaitonexit')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ProcessWaitOnExit'), PChar('.proc extern @_ProcessWaitOnExit (%h: ptr) : void, cc "c"'), firstArg, TID_PTR_VOID, TID_VOID));
      if StrEq(nm, PChar('processexitcode')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ProcessExitCode'), PChar('.proc extern @_ProcessExitCode (%h: ptr) : i32, cc "c"'), firstArg, TID_PTR_VOID, TID_I32));
      if StrEq(nm, PChar('processfree')) and (firstArg >= 0) then
        Exit(EmitRtCall1(PChar('_ProcessFree'), PChar('.proc extern @_ProcessFree (%h: ptr) : void, cc "c"'), firstArg, TID_PTR_VOID, TID_VOID));
      if StrEq(nm, PChar('methodaddress')) and (firstArg >= 0) and (Exprs[firstArg].Next >= 0) then
        Exit(EmitRtCall2(PChar('_MethodAddress'), PChar('.proc extern @_MethodAddress (%o: ptr, %n: ptr) : ptr, cc "c"'), firstArg, TID_PTR_VOID, Exprs[firstArg].Next, TID_STR, TID_PTR_VOID));

      if (StrEq(nm, PChar('succ')) or StrEq(nm, PChar('pred'))) and (firstArg >= 0) then
      begin
        if (Exprs[firstArg].Kind = EK_STR) and (Exprs[firstArg].IVal = 1) then
          v := EmitOrdinalExpr(firstArg, TID_U8)
        else
          v := EmitExpr(firstArg);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        if StrEq(nm, PChar('succ')) then SbStr(CurBodyBuf, PChar(' = add.')) else SbStr(CurBodyBuf, PChar(' = sub.'));
        SbStr(CurBodyBuf, PirTypeName(v.TyId)); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, v.Reg);
        SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := v.TyId; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('odd')) and (firstArg >= 0) then
      begin
        v := EmitCoerce(EmitExpr(firstArg), TID_I64);
        r := FreshReg(); r2 := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(' = cmp_ne.i64 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
        Result.Reg := r2; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      if StrEq(nm, PChar('default')) and (firstArg >= 0) then
      begin
        t := TID_I64;
        if Exprs[firstArg].Kind = EK_IDENT then
        begin
          t := LookupTypeByName(Exprs[firstArg].CanonOff);
          if t < 0 then t := TID_I64;
        end;
        t := ResolveType(t);
        if IsAggType(t) then
        begin
          elSz := Types[t].Size; if elSz < 1 then elSz := 1;
          bufSlot := EmitAlloca(elSz, Types[t].Align);
          SbStr(CurBodyBuf, PChar('    memset ')); SbReg(CurBodyBuf, bufSlot);
          SbStr(CurBodyBuf, PChar(', 0, ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
          Result.Reg := bufSlot; Result.TyId := t; Result.IsAddr := 1; Result.AlignOvr := Types[t].Align;
          Exit;
        end;
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        if StrEq(PirTypeName(t), PChar('ptr')) then SbStr(CurBodyBuf, PChar(' = const.ptr null'))
        else if IsFloatType(t) then begin SbStr(CurBodyBuf, PChar(' = const.')); SbStr(CurBodyBuf, PirTypeName(t)); SbStr(CurBodyBuf, PChar(' 0.0')); end
        else begin SbStr(CurBodyBuf, PChar(' = const.')); SbStr(CurBodyBuf, PirTypeName(t)); SbStr(CurBodyBuf, PChar(' 0')); end;
        SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Implicit Self method call inside a record/class method }
      if CurOwnerTy >= 0 then
      begin
        fnIdx := FindClassMethodInChainArgs(CurOwnerTy, Exprs[callee].CanonOff, cnt, firstArg);
        if fnIdx >= 0 then
        begin
          if Funcs[fnIdx].IsStatic = 1 then
            Exit(EmitDirectFuncCall(fnIdx, firstArg, False, 0));
          if Types[CurOwnerTy].Kind = TY_CLASS then
          begin
            base := EmitLoad(CurSelfReg, CurOwnerTy, 8);
            vSlot := FindVirtualSlotArgs(CurOwnerTy, Exprs[callee].CanonOff, cnt, vmOut);
            if (vSlot >= 0) and (Funcs[fnIdx].IsCtor = 0) then
            begin
              if (CurFuncIdx >= 0) and (Funcs[CurFuncIdx].IsStatic = 1) then
                vtR := base.Reg
              else
                vtR := EmitLoad(base.Reg, TID_PTR_VOID, 8).Reg;
              fnPtrR := EmitLoad(EmitPtrOffset(vtR, Int64(vSlot) * 8), TID_PTR_VOID, 8).Reg;
              if VMethods[vmOut].IsStatic = 1 then
                Exit(EmitIndirectCall(fnPtrR, vtR, True, VMethods[vmOut].RetTy, VMethods[vmOut].FirstParam, firstArg));
              Exit(EmitIndirectCall(fnPtrR, base.Reg, True, VMethods[vmOut].RetTy, VMethods[vmOut].FirstParam, firstArg));
            end;
          end
          else
            base := EmitLoad(CurSelfReg, MakePtrType(CurOwnerTy), 8);
          Exit(EmitDirectFuncCall(fnIdx, firstArg, True, base.Reg));
        end;
      end;

      FatalLineSym(Exprs[eId].Line, PChar('undefined function'), nm);
    end;

    Exit(EmitDirectFuncCall(fnIdx, firstArg, False, 0));
  end;

  FatalLine(Exprs[eId].Line, PChar('unsupported callee expression'));
  Result.Reg := 0; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0;
end;

function EmitExpr(eId: Int32): TVal;
var
  r, r2, r3, t, symId, cId, fnIdx, sIdx, gIdx, fIdx, op, ct, rhsBlk, endBlk, resSlot, elTy, it, pTy, setSlot: Int32;
  v, lv, rv, lc, rc: TVal;
  pt, cop, fop, opName: PChar;
  ltPeek, rtPeek, mName: Int32;
  elSz, vHi: Int64;
begin
  case Exprs[eId].Kind of
    EK_INT:
    begin
      if Exprs[eId].IsBigU64 = 1 then t := TID_U64
      else if (Exprs[eId].IVal > 2147483647) or (Exprs[eId].IVal < -2147483648) then t := TID_I64
      else t := TID_I32;
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = const.')); SbStr(CurBodyBuf, PirTypeName(t));
      SbChar(CurBodyBuf, 32); SbInt(CurBodyBuf, Exprs[eId].IVal); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    EK_FLOAT:
    begin
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = const.f64 '));
      SbStr(CurBodyBuf, PoolAt(Exprs[eId].TextOff));
      SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := TID_F64; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    EK_BOOL:
    begin
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = const.i8 ')); SbInt(CurBodyBuf, Exprs[eId].IVal); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    EK_NIL:
    begin
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = const.ptr null')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    EK_STR:
      Exit(EmitStrLitVal(Exprs[eId].TextOff, Exprs[eId].IVal));

    EK_ANON_FN:
    begin
      { Heap-captured closure: [fnPtr, heapEnvPtr] where heapEnvPtr[k] points to heap-boxed copy of live local k }
      EnsureLibcExtern(PChar('malloc'), PChar('.proc extern @malloc (%n: i64) : ptr, cc "c"'));
      fnIdx := Int32(Exprs[eId].IVal);
      sIdx := SymCount - LocalSymBase;
      if sIdx < 1 then sIdx := 1;
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @malloc(')); SbInt(CurBodyBuf, Int64(sIdx) * 8); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      gIdx := 0;
      for fIdx := LocalSymBase to SymCount - 1 do
      begin
        t := ResolveType(Syms[fIdx].TyId);
        elSz := Types[t].Size; if elSz < 8 then elSz := 8;
        r2 := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(' = call @malloc(')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        lv := EmitLoad(Syms[fIdx].SlotReg, t, 0);
        EmitStore(r2, t, lv, 0);
        r3 := EmitPtrOffset(r, Int64(gIdx) * 8);
        SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        if CapCount < 1024 then
        begin
          CapFunc[CapCount] := fnIdx;
          CapName[CapCount] := Syms[fIdx].NameOff;
          CapTy[CapCount] := t;
          CapSlot[CapCount] := gIdx;
          CapCount := CapCount + 1;
        end;
        gIdx := gIdx + 1;
      end;
      r2 := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
      SbStr(CurBodyBuf, PChar(' = addr @')); SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].EmitNameOff)); SbNl(CurBodyBuf);
      resSlot := EmitAlloca(16, 8);
      SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, resSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      r3 := EmitPtrOffset(resSlot, 8);
      SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      Result.Reg := resSlot; Result.TyId := TID_PTR_VOID; Result.IsAddr := 1; Result.AlignOvr := 8;
      Exit;
    end;

    EK_BRACKET_LIT:
    begin
      { Small set literal -> i64 bitmask }
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = const.i64 0')); SbNl(CurBodyBuf);
      it := Exprs[eId].B;
      while it >= 0 do
      begin
        if Exprs[it].Kind = EK_RANGE then
        begin
          lv := EmitOrdinalExpr(Exprs[it].A, TID_I64);
          rv := EmitOrdinalExpr(Exprs[it].B, TID_I64);
          { Bitmask for [lo..hi]: ((2 << (hi - lo)) - 1) << lo }
          r2 := FreshReg(); r3 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = sub.i64 ')); SbReg(CurBodyBuf, rv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv.Reg); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3);
          SbStr(CurBodyBuf, PChar(' = shl.i64 2, ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = sub.i64 ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
          r3 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3);
          SbStr(CurBodyBuf, PChar(' = shl.i64 ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv.Reg); SbNl(CurBodyBuf);
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = or.i64 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r3); SbNl(CurBodyBuf);
          r := r2;
        end
        else
        begin
          lv := EmitOrdinalExpr(it, TID_I64);
          r2 := FreshReg(); r3 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = shl.i64 1, ')); SbReg(CurBodyBuf, lv.Reg); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3);
          SbStr(CurBodyBuf, PChar(' = or.i64 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
          r := r3;
        end;
        it := Exprs[it].Next;
      end;
      Result.Reg := r; Result.TyId := TID_U64; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    EK_IDENT:
    begin
      { 0. Active `with` scopes (innermost first) }
      pTy := WithCount - 1;
      while pTy >= 0 do
      begin
        t := WithTy[pTy];
        fIdx := FindRecordField(t, Exprs[eId].CanonOff);
        if fIdx >= 0 then
        begin
          lv := EmitLValue(eId);
          Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
        end;
        sIdx := FindClassProp(t, Exprs[eId].CanonOff);
        if (sIdx >= 0) and (Props[sIdx].ReadOff >= 0) then
        begin
          lv := EmitLoad(WithSlot[pTy], TID_PTR_VOID, 8);
          fIdx := FindRecordField(t, Props[sIdx].ReadOff);
          if fIdx >= 0 then
            Exit(EmitLoad(EmitPtrOffset(lv.Reg, Fields[fIdx].Offset), Fields[fIdx].TyId, 0));
          if Types[t].Kind = TY_CLASS then
          begin
            r2 := -1;
            gIdx := FindVirtualSlot(t, Props[sIdx].ReadOff, r2);
            if gIdx >= 0 then
            begin
              r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
              r3 := EmitLoad(EmitPtrOffset(r, Int64(gIdx) * 8), TID_PTR_VOID, 8).Reg;
              Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, -1));
            end;
          end;
          fnIdx := FindClassMethodInChain(t, Props[sIdx].ReadOff, 0);
          if fnIdx >= 0 then Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
        end;
        gIdx := FindClassStaticVar(t, Exprs[eId].CanonOff);
        if gIdx >= 0 then
        begin
          lv := EmitLValue(eId);
          Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
        end;
        if Types[t].Kind = TY_CLASS then
        begin
          r2 := -1;
          sIdx := FindVirtualSlot(t, Exprs[eId].CanonOff, r2);
          if sIdx >= 0 then
          begin
            lv := EmitLoad(WithSlot[pTy], TID_PTR_VOID, 8);
            r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
            r3 := EmitLoad(EmitPtrOffset(r, Int64(sIdx) * 8), TID_PTR_VOID, 8).Reg;
            Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, -1));
          end;
        end;
        fnIdx := FindClassMethodInChain(t, Exprs[eId].CanonOff, 0);
        if fnIdx >= 0 then
        begin
          lv := EmitLoad(WithSlot[pTy], TID_PTR_VOID, 8);
          if Funcs[fnIdx].IsStatic = 1 then
          begin
            if UseFpcRt = 1 then
            begin
              r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
              Exit(EmitDirectFuncCall(fnIdx, -1, True, r));
            end;
            Exit(EmitDirectFuncCall(fnIdx, -1, False, 0));
          end;
          Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
        end;
        pTy := pTy - 1;
      end;

      { 1. Local/param first }
      sIdx := LookupLocalSym(Exprs[eId].CanonOff);
      if sIdx >= 0 then
      begin
        lv := EmitLValue(eId);
        Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
      end;

      { 1b. Captured parent local/param }
      if CurEnvReg >= 0 then
      begin
        pTy := TID_I32;
        if FindParentLocalSlot(Exprs[eId].CanonOff, pTy) >= 0 then
        begin
          lv := EmitLValue(eId);
          Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
        end;
      end;

      { 2. Implicit Self field, property, or static var }
      if CurOwnerTy >= 0 then
      begin
        fIdx := FindRecordField(CurOwnerTy, Exprs[eId].CanonOff);
        if fIdx >= 0 then
        begin
          lv := EmitLValue(eId);
          Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
        end;
        if Types[CurOwnerTy].Kind = TY_CLASS then
        begin
          sIdx := FindClassProp(CurOwnerTy, Exprs[eId].CanonOff);
          if (sIdx >= 0) and (Props[sIdx].ReadOff >= 0) then
          begin
            lv := EmitLoad(CurSelfReg, CurOwnerTy, 8);
            fIdx := FindRecordField(CurOwnerTy, Props[sIdx].ReadOff);
            if fIdx >= 0 then
              Exit(EmitLoad(EmitPtrOffset(lv.Reg, Fields[fIdx].Offset), Fields[fIdx].TyId, 0));
            fnIdx := FindClassMethodInChain(CurOwnerTy, Props[sIdx].ReadOff, 0);
            if fnIdx >= 0 then Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
          end;
          if OffEqStr(Exprs[eId].CanonOff, PChar('classname')) then
          begin
            lv := EmitLoad(CurSelfReg, CurOwnerTy, 8);
            r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
            r2 := EmitLoad(r, TID_PTR_VOID, 8).Reg;
            Exit(EmitLoad(EmitPtrOffset(r2, 16), TID_STR, 8));
          end;
        end;
        gIdx := FindClassStaticVar(CurOwnerTy, Exprs[eId].CanonOff);
        if gIdx >= 0 then
        begin
          lv := EmitLValue(eId);
          Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
        end;
      end;

      { 3. Constant or enum value }
      cId := LookupConst(Exprs[eId].CanonOff);
      if cId >= 0 then
      begin
        if Consts[cId].ValKind = 4 then
        begin
          lv := EmitLValue(eId);
          Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
        end;
        if Consts[cId].ValKind = 2 then
          Exit(EmitStrLitVal(Consts[cId].StrOff, Int64(Consts[cId].StrLen)));
        r := FreshReg();
        if Consts[cId].ValKind = 3 then
        begin
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = const.f64 ')); SbStr(CurBodyBuf, PoolAt(Consts[cId].StrOff)); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_F64; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end
        else
        begin
          t := ResolveType(Consts[cId].TyId);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = const.')); SbStr(CurBodyBuf, PirTypeName(t));
          SbChar(CurBodyBuf, 32); SbInt(CurBodyBuf, Consts[cId].IVal); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
      end;

      { 4. Global variable }
      gIdx := LookupGlobal(Exprs[eId].CanonOff);
      if gIdx >= 0 then
      begin
        lv := EmitLValue(eId);
        Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
      end;

      { 5. Zero-arg implicit Self method without () (shadows global functions!) }
      if CurOwnerTy >= 0 then
      begin
        if Types[CurOwnerTy].Kind = TY_CLASS then
        begin
          r2 := -1;
          sIdx := FindVirtualSlot(CurOwnerTy, Exprs[eId].CanonOff, r2);
          if sIdx >= 0 then
          begin
            lv := EmitLoad(CurSelfReg, CurOwnerTy, 8);
            if (CurFuncIdx >= 0) and (Funcs[CurFuncIdx].IsStatic = 1) then
              r := lv.Reg
            else
              r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
            r3 := EmitLoad(EmitPtrOffset(r, Int64(sIdx) * 8), TID_PTR_VOID, 8).Reg;
            if VMethods[r2].IsStatic = 1 then
              Exit(EmitIndirectCall(r3, r, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, -1));
            Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, -1));
          end;
        end;
        fnIdx := FindClassMethodInChain(CurOwnerTy, Exprs[eId].CanonOff, 0);
        if fnIdx >= 0 then
        begin
          if Funcs[fnIdx].IsStatic = 1 then
          begin
            if UseFpcRt = 1 then
            begin
              lv := EmitLoad(CurSelfReg, TID_PTR_VOID, 8);
              if (CurFuncIdx >= 0) and (Funcs[CurFuncIdx].IsStatic = 0) then
                r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg
              else
                r := lv.Reg;
              Exit(EmitDirectFuncCall(fnIdx, -1, True, r));
            end;
            Exit(EmitDirectFuncCall(fnIdx, -1, False, 0));
          end;
          if Types[CurOwnerTy].Kind = TY_CLASS then
            lv := EmitLoad(CurSelfReg, CurOwnerTy, 8)
          else
            lv := EmitLoad(CurSelfReg, MakePtrType(CurOwnerTy), 8);
          Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
        end;
      end;

      { 6. Zero-arg function call without () }
      fnIdx := LookupFuncOverload(Exprs[eId].CanonOff, 0, -1);
      if fnIdx >= 0 then
        Exit(EmitDirectFuncCall(fnIdx, -1, False, 0));

      { 7. Class identifier as metaclass value (TClass / VMT pointer) or zero-arg builtin }
      if UseFpcRt = 1 then
      begin
        if OffEqStr(Exprs[eId].CanonOff, PChar('writeln')) then
          Exit(EmitWrite(-1, True));
        if OffEqStr(Exprs[eId].CanonOff, PChar('readln')) then
        begin
          EnsureLibcExtern(PChar('fpc_pir_readln_ansi'), PChar('.proc extern @fpc_pir_readln_ansi (%f: ptr) : ptr, cc "c"'));
          SbStr(CurBodyBuf, PChar('    call @fpc_pir_readln_ansi(null)')); SbNl(CurBodyBuf);
          Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        if OffEqStr(Exprs[eId].CanonOff, PChar('halt')) then
        begin
          EnsureLibcExtern(PChar('fpc_pir_halt'), PChar('.proc extern @fpc_pir_halt (%c: i32) : void, cc "c"'));
          SbStr(CurBodyBuf, PChar('    call @fpc_pir_halt(0)')); SbNl(CurBodyBuf);
          Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        t := LookupTypeByName(Exprs[eId].CanonOff);
        if (t >= 0) and (Types[t].Kind = TY_CLASS) then
        begin
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = addr @vtable_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
      end;

      FatalLineSym(Exprs[eId].Line, PChar('undefined identifier'), PoolAt(Exprs[eId].CanonOff));
    end;

    EK_IS:
    begin
      lv := EmitExpr(Exprs[eId].A);
      t := ResolveType(Exprs[eId].B);
      r := FreshReg(); r2 := FreshReg(); r3 := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      if UseFpcRt = 1 then
      begin
        SbStr(CurBodyBuf, PChar(' = addr @vtable_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
      end
      else
      begin
        SbStr(CurBodyBuf, PChar(' = addr @typeinfo_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
      end;
      if Types[t].Kind = TY_INTF then
      begin
        EnsureLibcExtern(PChar('_ImplementsInterface'), PChar('.proc extern @_ImplementsInterface (%o: ptr, %ti: ptr) : i32, cc "c"'));
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(' = call @_ImplementsInterface(')); SbReg(CurBodyBuf, lv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      end
      else
      begin
        EnsureLibcExtern(PChar('_IsInstance'), PChar('.proc extern @_IsInstance (%o: ptr, %ti: ptr) : i32, cc "c"'));
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(' = call @_IsInstance(')); SbReg(CurBodyBuf, lv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      end;
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3);
      SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
      Result.Reg := r3; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    EK_AS:
    begin
      lv := EmitExpr(Exprs[eId].A);
      t := ResolveType(Exprs[eId].B);
      if Types[t].Kind = TY_INTF then
      begin
        resSlot := EmitAlloca(16, 8);
        EmitStore(resSlot, t, lv, 8);
        Result.Reg := resSlot; Result.TyId := t; Result.IsAddr := 1; Result.AlignOvr := 8;
        Exit;
      end;
      Result := lv;
      Result.TyId := t;
      Exit;
    end;

    EK_INHERITED:
    begin
      if (CurOwnerTy >= 0) and (Types[CurOwnerTy].ParentTy >= 0) then
      begin
        if Exprs[eId].CanonOff >= 0 then
        begin
          sIdx := 0; it := Exprs[eId].B;
          while it >= 0 do begin sIdx := sIdx + 1; it := Exprs[it].Next; end;
          fnIdx := FindClassMethodInChain(Types[CurOwnerTy].ParentTy, Exprs[eId].CanonOff, sIdx);
          if fnIdx >= 0 then
          begin
            lv := EmitLoad(CurSelfReg, CurOwnerTy, 8);
            Exit(EmitDirectFuncCall(fnIdx, Exprs[eId].B, True, lv.Reg));
          end;
        end
        else if CurFuncIdx >= 0 then
        begin
          fnIdx := FindClassMethodInChain(Types[CurOwnerTy].ParentTy, Funcs[CurFuncIdx].MethOff, Funcs[CurFuncIdx].ParamCount - 1);
          if fnIdx >= 0 then
          begin
            lv := EmitLoad(CurSelfReg, CurOwnerTy, 8);
            { Forward all parameters after Self from current method }
            r2 := -1; r3 := -1;
            sIdx := Funcs[CurFuncIdx].FirstParam;
            if (sIdx >= 0) and (Funcs[CurFuncIdx].IsStatic = 0) then sIdx := Params[sIdx].Next;
            while sIdx >= 0 do
            begin
              it := NewExpr(EK_IDENT, Exprs[eId].Line);
              Exprs[it].CanonOff := Params[sIdx].NameOff;
              if r2 < 0 then r2 := it else Exprs[r3].Next := it;
              r3 := it;
              sIdx := Params[sIdx].Next;
            end;
            Exit(EmitDirectFuncCall(fnIdx, r2, True, lv.Reg));
          end;
        end;
      end;
      Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    EK_FIELD:
    begin
      { Class constructor / static method / Unit-qualified const/func/var }
      if (Exprs[Exprs[eId].A].Kind = EK_IDENT) and (not IsValueIdent(Exprs[Exprs[eId].A].CanonOff)) then
      begin
        t := LookupTypeByName(Exprs[Exprs[eId].A].CanonOff);
        if (t >= 0) and (Types[t].Kind = TY_CLASS) then
        begin
          gIdx := FindClassStaticVar(t, Exprs[eId].CanonOff);
          if gIdx >= 0 then
          begin
            lv := EmitLValue(eId);
            Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
          end;
          fnIdx := FindClassMethodInChain(t, Exprs[eId].CanonOff, 0);
          if OffEqStr(Exprs[eId].CanonOff, PChar('create')) or ((fnIdx >= 0) and (Funcs[fnIdx].IsCtor = 1)) then
          begin
            r := FreshReg(); r2 := FreshReg();
            if UseFpcRt = 1 then
            begin
              EnsureLibcExtern(PChar('fpc_pir_obj_alloc'), PChar('.proc extern @fpc_pir_obj_alloc (%vmt: ptr) : ptr, cc "c"'));
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = addr @vtable_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
              SbStr(CurBodyBuf, PChar(' = call @fpc_pir_obj_alloc(')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            end
            else
            begin
              EnsureLibcExtern(PChar('_ClassCreate'), PChar('.proc extern @_ClassCreate (%ti: ptr) : ptr, cc "c"'));
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = addr @typeinfo_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
              SbStr(CurBodyBuf, PChar(' = call @_ClassCreate(')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            end;
            if fnIdx >= 0 then
              EmitDirectFuncCall(fnIdx, -1, True, r2);
            Result.Reg := r2; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
            Exit;
          end;
          if fnIdx >= 0 then
          begin
            if (UseFpcRt = 1) and (Funcs[fnIdx].IsStatic = 1) then
            begin
              r := FreshReg();
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = addr @vtable_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
              Exit(EmitDirectFuncCall(fnIdx, -1, True, r));
            end;
            Exit(EmitDirectFuncCall(fnIdx, -1, False, 0));
          end;
        end;
        sIdx := FindUnitIndex(Exprs[Exprs[eId].A].CanonOff);
        if sIdx >= 0 then
        begin
          ForceUnitIdx := sIdx;
          cId := LookupConst(Exprs[eId].CanonOff);
          ForceUnitIdx := -1;
          if cId >= 0 then
          begin
            if Consts[cId].ValKind = 4 then
            begin
              lv := EmitLValue(eId);
              Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
            end;
            if Consts[cId].ValKind = 2 then
              Exit(EmitStrLitVal(Consts[cId].StrOff, Int64(Consts[cId].StrLen)));
            r := FreshReg(); t := ResolveType(Consts[cId].TyId);
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = const.')); SbStr(CurBodyBuf, PirTypeName(t));
            SbChar(CurBodyBuf, 32); SbInt(CurBodyBuf, Consts[cId].IVal); SbNl(CurBodyBuf);
            Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
            Exit;
          end;
          ForceUnitIdx := sIdx;
          gIdx := LookupGlobal(Exprs[eId].CanonOff);
          ForceUnitIdx := -1;
          if gIdx >= 0 then
          begin
            lv := EmitLValue(eId);
            Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
          end;
          ForceUnitIdx := sIdx;
          fnIdx := LookupFuncOverload(Exprs[eId].CanonOff, 0, -1);
          ForceUnitIdx := -1;
          if fnIdx >= 0 then
            Exit(EmitDirectFuncCall(fnIdx, -1, False, 0));
        end;
      end;
      t := InferExprType(Exprs[eId].A);
      if Types[t].Kind = TY_CLASSREF then
      begin
        lv := EmitExpr(Exprs[eId].A);
        pTy := ResolveType(Types[t].ElemTy);
        if pTy < 0 then pTy := TID_TOBJECT;
        fnIdx := FindClassMethodInChain(pTy, Exprs[eId].CanonOff, 0);
        if OffEqStr(Exprs[eId].CanonOff, PChar('create')) or ((fnIdx >= 0) and (Funcs[fnIdx].IsCtor = 1)) then
        begin
          EnsureLibcExtern(PChar('fpc_pir_obj_alloc'), PChar('.proc extern @fpc_pir_obj_alloc (%vmt: ptr) : ptr, cc "c"'));
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @fpc_pir_obj_alloc(')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          r2 := -1;
          sIdx := FindVirtualSlot(pTy, Exprs[eId].CanonOff, r2);
          if sIdx >= 0 then
          begin
            r3 := EmitLoad(EmitPtrOffset(lv.Reg, Int64(sIdx) * 8), TID_PTR_VOID, 8).Reg;
            EmitIndirectCall(r3, r, True, TID_VOID, VMethods[r2].FirstParam, -1);
          end
          else if fnIdx >= 0 then
            EmitDirectFuncCall(fnIdx, -1, True, r);
          Result.Reg := r; Result.TyId := pTy; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        r2 := -1;
        sIdx := FindVirtualSlot(pTy, Exprs[eId].CanonOff, r2);
        if sIdx >= 0 then
        begin
          r3 := EmitLoad(EmitPtrOffset(lv.Reg, Int64(sIdx) * 8), TID_PTR_VOID, 8).Reg;
          Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, -1));
        end;
        if fnIdx >= 0 then
          Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
      end;
      if Types[t].Kind = TY_CLASS then
      begin
        if (UseFpcRt = 0) and OffEqStr(Exprs[eId].CanonOff, PChar('classname')) then
        begin
          lv := EmitExpr(Exprs[eId].A);
          r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
          r2 := EmitLoad(r, TID_PTR_VOID, 8).Reg;
          Exit(EmitLoad(EmitPtrOffset(r2, 16), TID_STR, 8));
        end;
        if (UseFpcRt = 0) and OffEqStr(Exprs[eId].CanonOff, PChar('tostring')) then
        begin
          lv := EmitExpr(Exprs[eId].A);
          r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
          r2 := EmitLoad(EmitPtrOffset(r, 16), TID_PTR_VOID, 8).Reg;
          Exit(EmitIndirectCall(r2, lv.Reg, True, TID_STR, -1, -1));
        end;
        if (UseFpcRt = 0) and OffEqStr(Exprs[eId].CanonOff, PChar('free')) then
        begin
          EnsureLibcExtern(PChar('_ClassFree'), PChar('.proc extern @_ClassFree (%o: ptr) : void, cc "c"'));
          lv := EmitExpr(Exprs[eId].A);
          SbStr(CurBodyBuf, PChar('    call @_ClassFree(')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          Result.Reg := 0; Result.TyId := TID_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        sIdx := FindClassProp(t, Exprs[eId].CanonOff);
        if (sIdx >= 0) and (Props[sIdx].ReadOff >= 0) then
        begin
          lv := EmitExpr(Exprs[eId].A);
          fIdx := FindRecordField(t, Props[sIdx].ReadOff);
          if fIdx >= 0 then
            Exit(EmitLoad(EmitPtrOffset(lv.Reg, Fields[fIdx].Offset), Fields[fIdx].TyId, 0));
          r2 := -1;
          gIdx := FindVirtualSlot(t, Props[sIdx].ReadOff, r2);
          if gIdx >= 0 then
          begin
            r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
            r3 := EmitLoad(EmitPtrOffset(r, Int64(gIdx) * 8), TID_PTR_VOID, 8).Reg;
            Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, -1));
          end;
          fnIdx := FindClassMethodInChain(t, Props[sIdx].ReadOff, 0);
          if fnIdx >= 0 then Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
        end;
        { Check field before zero-arg method }
        fIdx := FindRecordField(t, Exprs[eId].CanonOff);
        if fIdx >= 0 then
        begin
          lv := EmitExpr(Exprs[eId].A);
          Exit(EmitLoad(EmitPtrOffset(lv.Reg, Fields[fIdx].Offset), Fields[fIdx].TyId, 0));
        end;
        r2 := -1;
        sIdx := FindVirtualSlot(t, Exprs[eId].CanonOff, r2);
        if sIdx >= 0 then
        begin
          lv := EmitExpr(Exprs[eId].A);
          r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
          r3 := EmitLoad(EmitPtrOffset(r, Int64(sIdx) * 8), TID_PTR_VOID, 8).Reg;
          Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, -1));
        end;
        fnIdx := FindClassMethodInChain(t, Exprs[eId].CanonOff, 0);
        if fnIdx >= 0 then
        begin
          lv := EmitExpr(Exprs[eId].A);
          if (UseFpcRt = 1) and (Funcs[fnIdx].IsStatic = 1) then
          begin
            r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
            Exit(EmitDirectFuncCall(fnIdx, -1, True, r));
          end;
          Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
        end;
      end;
      if Types[t].Kind = TY_INTF then
      begin
        sIdx := FindIntfMethodSlot(t, Exprs[eId].CanonOff, fIdx);
        if sIdx >= 0 then
        begin
          lv := EmitExpr(Exprs[eId].A);
          r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
          r2 := EmitLoad(EmitPtrOffset(lv.Reg, 8), TID_PTR_VOID, 8).Reg;
          r3 := EmitLoad(EmitPtrOffset(r2, Int64(sIdx) * 8), TID_PTR_VOID, 8).Reg;
          Exit(EmitIndirectCall(r3, r, True, VMethods[fIdx].RetTy, VMethods[fIdx].FirstParam, -1));
        end;
      end;
      if (Types[t].Kind = TY_RECORD) or (Types[t].Kind = TY_OBJECT) then
      begin
        sIdx := FindClassProp(t, Exprs[eId].CanonOff);
        if (sIdx >= 0) and (Props[sIdx].ReadOff >= 0) then
        begin
          lv := EmitLValue(Exprs[eId].A);
          fIdx := FindRecordField(t, Props[sIdx].ReadOff);
          if fIdx >= 0 then
            Exit(EmitLoad(EmitPtrOffset(lv.Reg, Fields[fIdx].Offset), Fields[fIdx].TyId, 0));
          pTy := t; fnIdx := -1;
          while pTy >= 0 do
          begin
            fnIdx := LookupFuncOverload(PoolJoin2(Types[pTy].NameOff, PChar('__'), Props[sIdx].ReadOff), 1, -1);
            if fnIdx >= 0 then Break;
            if (Types[pTy].Kind <> TY_OBJECT) or (Types[pTy].ParentTy = pTy) then Break;
            pTy := Types[pTy].ParentTy;
          end;
          if fnIdx >= 0 then Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
        end;
        if FindRecordField(t, Exprs[eId].CanonOff) < 0 then
        begin
          pTy := t; fnIdx := -1;
          while pTy >= 0 do
          begin
            fnIdx := LookupFuncOverload(PoolJoin2(Types[pTy].NameOff, PChar('__'), Exprs[eId].CanonOff), 1, -1);
            if fnIdx >= 0 then Break;
            if (Types[pTy].Kind <> TY_OBJECT) or (Types[pTy].ParentTy = pTy) then Break;
            pTy := Types[pTy].ParentTy;
          end;
          if fnIdx >= 0 then
          begin
            lv := EmitLValue(Exprs[eId].A);
            Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
          end;
        end;
      end;
      if (Types[t].Kind = TY_PTR) and (Types[t].ElemTy >= 0) then
      begin
        pTy := ResolveType(Types[t].ElemTy);
        if ((Types[pTy].Kind = TY_RECORD) or (Types[pTy].Kind = TY_OBJECT)) and
           (FindRecordField(pTy, Exprs[eId].CanonOff) < 0) then
        begin
          fnIdx := -1;
          while pTy >= 0 do
          begin
            fnIdx := LookupFuncOverload(PoolJoin2(Types[pTy].NameOff, PChar('__'), Exprs[eId].CanonOff), 1, -1);
            if fnIdx >= 0 then Break;
            if (Types[pTy].Kind <> TY_OBJECT) or (Types[pTy].ParentTy = pTy) then Break;
            pTy := Types[pTy].ParentTy;
          end;
          if fnIdx >= 0 then
          begin
            lv := EmitExpr(Exprs[eId].A);
            Exit(EmitDirectFuncCall(fnIdx, -1, True, lv.Reg));
          end;
        end;
      end;
      lv := EmitLValue(eId);
      Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
    end;

    EK_INDEX:
    begin
      { 2-index default indexed property read: bitmap[i, j] }
      if Exprs[Exprs[eId].A].Kind = EK_INDEX then
      begin
        t := InferExprType(Exprs[Exprs[eId].A].A);
        if Types[t].Kind = TY_CLASS then
        begin
          sIdx := FindClassDefaultProp(t);
          if (sIdx >= 0) and (Props[sIdx].ReadOff >= 0) then
          begin
            fnIdx := FindClassMethodInChain(t, Props[sIdx].ReadOff, 2);
            if fnIdx >= 0 then
            begin
              lv := EmitExpr(Exprs[Exprs[eId].A].A);
              Exprs[Exprs[Exprs[eId].A].B].Next := Exprs[eId].B;
              Exprs[Exprs[eId].B].Next := -1;
              v := EmitDirectFuncCall(fnIdx, Exprs[Exprs[eId].A].B, True, lv.Reg);
              Exprs[Exprs[Exprs[eId].A].B].Next := -1;
              Exit(v);
            end;
          end;
        end;
      end;
      { Active `with` indexed property read: Items[I] }
      if Exprs[Exprs[eId].A].Kind = EK_IDENT then
      begin
        pTy := WithCount - 1;
        while pTy >= 0 do
        begin
          t := WithTy[pTy];
          if (Types[t].Kind = TY_CLASS) and (FindRecordField(t, Exprs[Exprs[eId].A].CanonOff) < 0) then
          begin
            sIdx := FindClassProp(t, Exprs[Exprs[eId].A].CanonOff);
            if (sIdx >= 0) and (Props[sIdx].IdxTyId >= 0) and (Props[sIdx].ReadOff >= 0) then
            begin
              lv := EmitLoad(WithSlot[pTy], TID_PTR_VOID, 8);
              r2 := -1;
              gIdx := FindVirtualSlot(t, Props[sIdx].ReadOff, r2);
              if gIdx >= 0 then
              begin
                r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
                r3 := EmitLoad(EmitPtrOffset(r, Int64(gIdx) * 8), TID_PTR_VOID, 8).Reg;
                Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, Exprs[eId].B));
              end;
              fnIdx := FindClassMethodInChain(t, Props[sIdx].ReadOff, 1);
              if fnIdx >= 0 then
                Exit(EmitDirectFuncCall(fnIdx, Exprs[eId].B, True, lv.Reg));
            end;
          end;
          pTy := pTy - 1;
        end;
      end;
      { Implicit Self indexed property read: Items[I] }
      if (Exprs[Exprs[eId].A].Kind = EK_IDENT) and (CurOwnerTy >= 0) and (Types[CurOwnerTy].Kind = TY_CLASS) then
      begin
        if (LookupLocalSym(Exprs[Exprs[eId].A].CanonOff) < 0) and
           (FindRecordField(CurOwnerTy, Exprs[Exprs[eId].A].CanonOff) < 0) then
        begin
          sIdx := FindClassProp(CurOwnerTy, Exprs[Exprs[eId].A].CanonOff);
          if (sIdx >= 0) and (Props[sIdx].IdxTyId >= 0) and (Props[sIdx].ReadOff >= 0) then
          begin
            lv := EmitLoad(CurSelfReg, CurOwnerTy, 8);
            r2 := -1;
            gIdx := FindVirtualSlot(CurOwnerTy, Props[sIdx].ReadOff, r2);
            if gIdx >= 0 then
            begin
              r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
              r3 := EmitLoad(EmitPtrOffset(r, Int64(gIdx) * 8), TID_PTR_VOID, 8).Reg;
              Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, Exprs[eId].B));
            end;
            fnIdx := FindClassMethodInChain(CurOwnerTy, Props[sIdx].ReadOff, 1);
            if fnIdx >= 0 then
              Exit(EmitDirectFuncCall(fnIdx, Exprs[eId].B, True, lv.Reg));
          end;
        end;
      end;
      { Indexed property read: Lines.Strings[I] }
      if Exprs[Exprs[eId].A].Kind = EK_FIELD then
      begin
        t := InferExprType(Exprs[Exprs[eId].A].A);
        if Types[t].Kind = TY_CLASS then
        begin
          sIdx := FindClassProp(t, Exprs[Exprs[eId].A].CanonOff);
          if (sIdx >= 0) and (Props[sIdx].IdxTyId >= 0) and (Props[sIdx].ReadOff >= 0) then
          begin
            lv := EmitExpr(Exprs[Exprs[eId].A].A);
            r2 := -1;
            gIdx := FindVirtualSlot(t, Props[sIdx].ReadOff, r2);
            if gIdx >= 0 then
            begin
              r := EmitLoad(lv.Reg, TID_PTR_VOID, 8).Reg;
              r3 := EmitLoad(EmitPtrOffset(r, Int64(gIdx) * 8), TID_PTR_VOID, 8).Reg;
              Exit(EmitIndirectCall(r3, lv.Reg, True, VMethods[r2].RetTy, VMethods[r2].FirstParam, Exprs[eId].B));
            end;
            fnIdx := FindClassMethodInChain(t, Props[sIdx].ReadOff, 1);
            if fnIdx >= 0 then
              Exit(EmitDirectFuncCall(fnIdx, Exprs[eId].B, True, lv.Reg));
          end;
        end;
      end;
      { Default indexed property read: Lines[I] }
      t := InferExprType(Exprs[eId].A);
      if Types[t].Kind = TY_CLASS then
      begin
        sIdx := FindClassDefaultProp(t);
        if (sIdx >= 0) and (Props[sIdx].ReadOff >= 0) then
        begin
          lv := EmitExpr(Exprs[eId].A);
          fnIdx := FindClassMethodInChain(t, Props[sIdx].ReadOff, 1);
          if fnIdx >= 0 then
            Exit(EmitDirectFuncCall(fnIdx, Exprs[eId].B, True, lv.Reg));
        end;
      end;
      lv := EmitLValue(eId);
      Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
    end;

    EK_DEREF:
    begin
      lv := EmitLValue(eId);
      Exit(EmitLoad(lv.Reg, lv.TyId, lv.AlignOvr));
    end;

    EK_ADDROF:
    begin
      { @ImplicitSelfMethod or @FreeFunc -> method/function pointer }
      if Exprs[Exprs[eId].A].Kind = EK_IDENT then
      begin
        if (LookupLocalSym(Exprs[Exprs[eId].A].CanonOff) < 0) and
           ((CurOwnerTy < 0) or (FindRecordField(CurOwnerTy, Exprs[Exprs[eId].A].CanonOff) < 0)) then
        begin
          if (CurOwnerTy >= 0) and (Types[CurOwnerTy].Kind = TY_CLASS) then
          begin
            fnIdx := FindClassMethodInChain(CurOwnerTy, Exprs[Exprs[eId].A].CanonOff, -1);
            if fnIdx >= 0 then
            begin
              lv := EmitLoad(CurSelfReg, CurOwnerTy, 8);
              r := FreshReg();
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = addr @')); SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].EmitNameOff)); SbNl(CurBodyBuf);
              resSlot := EmitAlloca(16, 8);
              SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, resSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
              r2 := EmitPtrOffset(resSlot, 8);
              SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
              Result.Reg := resSlot; Result.TyId := TID_PTR_VOID; Result.IsAddr := 1; Result.AlignOvr := 8;
              Exit;
            end;
          end;
          if LookupGlobal(Exprs[Exprs[eId].A].CanonOff) < 0 then
          begin
            fnIdx := LookupFunc(Exprs[Exprs[eId].A].CanonOff);
            if fnIdx >= 0 then
            begin
              r := FreshReg();
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = addr @'));
              if Funcs[fnIdx].IsExtern = 1 then SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].LinkOff))
              else SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].EmitNameOff));
              SbNl(CurBodyBuf);
              Result.Reg := r; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
              Exit;
            end;
          end;
        end;
      end;
      { @Unit.FreeFunc or @obj.Method }
      if Exprs[Exprs[eId].A].Kind = EK_FIELD then
      begin
        if (Exprs[Exprs[Exprs[eId].A].A].Kind = EK_IDENT) and
           (not IsValueIdent(Exprs[Exprs[Exprs[eId].A].A].CanonOff)) then
        begin
          sIdx := FindUnitIndex(Exprs[Exprs[Exprs[eId].A].A].CanonOff);
          if sIdx >= 0 then
          begin
            ForceUnitIdx := sIdx;
            fnIdx := LookupFunc(Exprs[Exprs[eId].A].CanonOff);
            ForceUnitIdx := -1;
            if fnIdx >= 0 then
            begin
              r := FreshReg();
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = addr @'));
              if Funcs[fnIdx].IsExtern = 1 then SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].LinkOff))
              else SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].EmitNameOff));
              SbNl(CurBodyBuf);
              Result.Reg := r; Result.TyId := TID_PTR_VOID; Result.IsAddr := 0; Result.AlignOvr := 0;
              Exit;
            end;
          end;
        end;
        t := InferExprType(Exprs[Exprs[eId].A].A);
        if Types[t].Kind = TY_CLASS then
        begin
          fnIdx := FindClassMethodInChain(t, Exprs[Exprs[eId].A].CanonOff, -1);
          if fnIdx >= 0 then
          begin
            lv := EmitExpr(Exprs[Exprs[eId].A].A);
            r := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = addr @')); SbStr(CurBodyBuf, PoolAt(Funcs[fnIdx].EmitNameOff)); SbNl(CurBodyBuf);
            resSlot := EmitAlloca(16, 8);
            SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, resSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
            r2 := EmitPtrOffset(resSlot, 8);
            SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
            Result.Reg := resSlot; Result.TyId := TID_PTR_VOID; Result.IsAddr := 1; Result.AlignOvr := 8;
            Exit;
          end;
        end;
      end;
      lv := EmitLValue(Exprs[eId].A);
      Result.Reg := lv.Reg;
      Result.TyId := MakePtrType(lv.TyId);
      Result.IsAddr := 0;
      Result.AlignOvr := 0;
      Exit;
    end;

    EK_UNOP:
    begin
      v := EmitExpr(Exprs[eId].A);
      if Exprs[eId].Op = UOP_POS then Exit(v);
      r := FreshReg();
      if Exprs[eId].Op = UOP_NEG then
      begin
        { Record operator Negative (class operator or global FPC operator -) }
        t := ResolveType(v.TyId);
        if Types[t].Kind = TY_RECORD then
        begin
          mName := PoolJoin2(Types[t].NameOff, PChar('__op_negative'), PoolAdd(PChar('')));
          fnIdx := LookupFunc(mName);
          if (fnIdx < 0) and (UseFpcRt = 1) then
            fnIdx := LookupGlobalOp(3, 1, t, -1, -1);
          if fnIdx >= 0 then
            Exit(EmitDirectFuncCall(fnIdx, Exprs[eId].A, False, 0));
        end;
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        if IsFloatType(v.TyId) then SbStr(CurBodyBuf, PChar(' = fneg.'))
        else SbStr(CurBodyBuf, PChar(' = neg.'));
        SbStr(CurBodyBuf, PirTypeName(v.TyId));
        SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, v.Reg); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := v.TyId; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;
      if Exprs[eId].Op = UOP_NOT then
      begin
        if Types[ResolveType(v.TyId)].Kind = TY_BOOL then
        begin
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = cmp_eq.i8 ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = not.')); SbStr(CurBodyBuf, PirTypeName(v.TyId));
        SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, v.Reg); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := v.TyId; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;
      Exit(v);
    end;

    EK_BINOP:
    begin
      op := Exprs[eId].Op;

      { Short-circuit boolean AND / OR }
      if (op = BOP_AND) or (op = BOP_OR) then
      begin
        ltPeek := ResolveType(InferExprType(Exprs[eId].A));
        rtPeek := ResolveType(InferExprType(Exprs[eId].B));
        if (Types[ltPeek].Kind = TY_BOOL) or (Types[rtPeek].Kind = TY_BOOL) then
        begin
          resSlot := EmitAlloca(1, 1);
          lv := EmitCoerce(EmitExpr(Exprs[eId].A), TID_BOOL);
          SbStr(CurBodyBuf, PChar('    store.i8 ')); SbReg(CurBodyBuf, lv.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, resSlot); SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
          rhsBlk := FreshBlk();
          endBlk := FreshBlk();
          if op = BOP_AND then
          begin
            SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(rhsBlk));
            SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(endBlk)); SbNl(CurBodyBuf);
          end
          else
          begin
            SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(endBlk));
            SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(rhsBlk)); SbNl(CurBodyBuf);
          end;
          EmitLabel(rhsBlk);
          rv := EmitCoerce(EmitExpr(Exprs[eId].B), TID_BOOL);
          SbStr(CurBodyBuf, PChar('    store.i8 ')); SbReg(CurBodyBuf, rv.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, resSlot); SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endBlk)); SbNl(CurBodyBuf);
          EmitLabel(endBlk);
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = load.i8 ')); SbReg(CurBodyBuf, resSlot); SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
      end;

      { Inline `x in [a, b, c..d]` membership test }
      if (op = BOP_IN) and (Exprs[Exprs[eId].B].Kind = EK_BRACKET_LIT) then
      begin
        lv := EmitOrdinalExpr(Exprs[eId].A, TID_I64);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = const.i8 0')); SbNl(CurBodyBuf);
        it := Exprs[Exprs[eId].B].B;
        while it >= 0 do
        begin
          if Exprs[it].Kind = EK_RANGE then
          begin
            lc := EmitOrdinalExpr(Exprs[it].A, TID_I64);
            rc := EmitOrdinalExpr(Exprs[it].B, TID_I64);
            r2 := FreshReg(); r3 := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = cmp_ge_s.i64 ')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lc.Reg); SbNl(CurBodyBuf);
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(' = cmp_le_s.i64 ')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
            t := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, t); SbStr(CurBodyBuf, PChar(' = and.i8 ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r3); SbNl(CurBodyBuf);
            r2 := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = or.i8 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, t); SbNl(CurBodyBuf);
            r := r2;
          end
          else
          begin
            rc := EmitOrdinalExpr(it, TID_I64);
            r2 := FreshReg(); r3 := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = cmp_eq.i64 ')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(' = or.i8 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
            r := r3;
          end;
          it := Exprs[it].Next;
        end;
        Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Record overloaded binary operators: class operator or global FPC operator }
      ltPeek := ResolveType(InferExprType(Exprs[eId].A));
      rtPeek := ResolveType(InferExprType(Exprs[eId].B));
      if (Types[ltPeek].Kind = TY_RECORD) or ((UseFpcRt = 1) and (Types[rtPeek].Kind = TY_RECORD)) then
      begin
        if Types[ltPeek].Kind = TY_RECORD then
        begin
          case op of
            BOP_ADD: opName := PChar('__op_add');
            BOP_SUB: opName := PChar('__op_subtract');
            BOP_MUL: opName := PChar('__op_multiply');
            BOP_DIV: opName := PChar('__op_intdivide');
            BOP_FDIV: opName := PChar('__op_divide');
            BOP_EQ:  opName := PChar('__op_equal');
            BOP_NE:  opName := PChar('__op_notequal');
            BOP_LT:  opName := PChar('__op_lessthan');
            BOP_LE:  opName := PChar('__op_lessthanorequal');
            BOP_GT:  opName := PChar('__op_greaterthan');
            BOP_GE:  opName := PChar('__op_greaterthanorequal');
          else
            opName := PChar('__op_add');
          end;
          mName := PoolJoin2(Types[ltPeek].NameOff, opName, PoolAdd(PChar('')));
          fnIdx := LookupFunc(mName);
        end
        else fnIdx := -1;
        if (fnIdx < 0) and (UseFpcRt = 1) then
        begin
          case op of
            BOP_ADD:  sIdx := 2;
            BOP_SUB:  sIdx := 3;
            BOP_MUL:  sIdx := 4;
            BOP_DIV:  sIdx := 5;
            BOP_MOD:  sIdx := 6;
            BOP_FDIV: sIdx := 7;
            BOP_EQ:   sIdx := 8;
            BOP_NE:   sIdx := 9;
            BOP_LT:   sIdx := 10;
            BOP_LE:   sIdx := 11;
            BOP_GT:   sIdx := 12;
            BOP_GE:   sIdx := 13;
            BOP_AND:  sIdx := 14;
            BOP_OR:   sIdx := 15;
            BOP_XOR:  sIdx := 16;
            BOP_SHL:  sIdx := 17;
            BOP_SHR:  sIdx := 18;
          else sIdx := 0;
          end;
          if sIdx > 0 then
          begin
            fnIdx := LookupGlobalOp(sIdx, 2, ltPeek, rtPeek, -1);
            if (fnIdx < 0) and (op = BOP_NE) then
            begin
              fnIdx := LookupGlobalOp(8, 2, ltPeek, rtPeek, -1);
              if fnIdx >= 0 then
              begin
                Exprs[Exprs[eId].A].Next := Exprs[eId].B;
                Exprs[Exprs[eId].B].Next := -1;
                v := EmitDirectFuncCall(fnIdx, Exprs[eId].A, False, 0);
                Exprs[Exprs[eId].A].Next := -1;
                r := FreshReg();
                SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
                SbStr(CurBodyBuf, PChar(' = cmp_eq.i8 ')); SbReg(CurBodyBuf, v.Reg); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
                Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
                Exit;
              end;
            end;
          end;
        end;
        if fnIdx >= 0 then
        begin
          Exprs[Exprs[eId].A].Next := Exprs[eId].B;
          Exprs[Exprs[eId].B].Next := -1;
          v := EmitDirectFuncCall(fnIdx, Exprs[eId].A, False, 0);
          Exprs[Exprs[eId].A].Next := -1;
          Exit(v);
        end;
      end;

      if (Types[rtPeek].Kind = TY_SET) and (Types[rtPeek].SetBytes > 8) and
         (Exprs[Exprs[eId].A].Kind = EK_BRACKET_LIT) then
        lv := EmitBracketLitAsJumboSet(Exprs[eId].A, rtPeek)
      else
        lv := EmitExpr(Exprs[eId].A);
      if (Types[ltPeek].Kind = TY_SET) and (Types[ltPeek].SetBytes > 8) and
         (Exprs[Exprs[eId].B].Kind = EK_BRACKET_LIT) then
        rv := EmitBracketLitAsJumboSet(Exprs[eId].B, ltPeek)
      else
        rv := EmitExpr(Exprs[eId].B);

      { Set membership: x in s }
      if op = BOP_IN then
      begin
        t := ResolveType(rv.TyId);
        if (Types[t].Kind = TY_SET) and (Types[t].SetBytes > 8) then
        begin
          EnsureLibcExtern(PChar('_SetIn'), PChar('.proc extern @_SetIn (%s: ptr, %o: i32, %n: i32) : i32, cc "c"'));
          lc := EmitCoerce(lv, TID_I32);
          r := FreshReg(); r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = call @_SetIn(')); SbReg(CurBodyBuf, rv.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lc.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
          Result.Reg := r2; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        lc := EmitCoerce(lv, TID_U64);
        rc := EmitCoerce(rv, TID_U64);
        r := FreshReg(); r2 := FreshReg(); r3 := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = shr.i64 ')); SbReg(CurBodyBuf, rc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lc.Reg); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(' = cmp_ne.i64 ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
        Result.Reg := r3; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Set binary operations: +, *, -, ><, =, <>, <=, >= }
      if ((Types[ResolveType(lv.TyId)].Kind = TY_SET) or (Types[ResolveType(rv.TyId)].Kind = TY_SET) or
          ((Exprs[Exprs[eId].A].Kind = EK_BRACKET_LIT) and (Types[ResolveType(rv.TyId)].Kind <> TY_DYNARR)) or
          ((Exprs[Exprs[eId].B].Kind = EK_BRACKET_LIT) and (Types[ResolveType(lv.TyId)].Kind <> TY_DYNARR))) and
         ((op = BOP_ADD) or (op = BOP_MUL) or (op = BOP_SUB) or (op = BOP_SYMDIF) or
          (op = BOP_EQ) or (op = BOP_NE) or (op = BOP_LE) or (op = BOP_GE)) then
      begin
        if (Types[ResolveType(lv.TyId)].Kind = TY_SET) and (Types[ResolveType(lv.TyId)].SetBytes > 8) then
          t := ResolveType(lv.TyId)
        else if (Types[ResolveType(rv.TyId)].Kind = TY_SET) and (Types[ResolveType(rv.TyId)].SetBytes > 8) then
          t := ResolveType(rv.TyId)
        else if Types[ResolveType(lv.TyId)].Kind = TY_SET then
          t := ResolveType(lv.TyId)
        else if Types[ResolveType(rv.TyId)].Kind = TY_SET then
          t := ResolveType(rv.TyId)
        else
          t := TID_U64;
        if (Types[t].Kind = TY_SET) and (Types[t].SetBytes > 8) then
        begin
          if lv.IsAddr = 0 then
          begin
            resSlot := EmitAlloca(Int64(Types[t].SetBytes), 8);
            SbStr(CurBodyBuf, PChar('    memset ')); SbReg(CurBodyBuf, resSlot);
            SbStr(CurBodyBuf, PChar(', 0, ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes));
            SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
            if IsIntLike(lv.TyId) then
            begin
              lc := EmitCoerce(lv, TID_U64);
              SbStr(CurBodyBuf, PChar('    store.i64 ')); SbReg(CurBodyBuf, lc.Reg);
              SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, resSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
            end;
            lv.Reg := resSlot; lv.TyId := t; lv.IsAddr := 1; lv.AlignOvr := 8;
          end;
          if rv.IsAddr = 0 then
          begin
            resSlot := EmitAlloca(Int64(Types[t].SetBytes), 8);
            SbStr(CurBodyBuf, PChar('    memset ')); SbReg(CurBodyBuf, resSlot);
            SbStr(CurBodyBuf, PChar(', 0, ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes));
            SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
            if IsIntLike(rv.TyId) then
            begin
              rc := EmitCoerce(rv, TID_U64);
              SbStr(CurBodyBuf, PChar('    store.i64 ')); SbReg(CurBodyBuf, rc.Reg);
              SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, resSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
            end;
            rv.Reg := resSlot; rv.TyId := t; rv.IsAddr := 1; rv.AlignOvr := 8;
          end;
          if (op = BOP_ADD) or (op = BOP_MUL) or (op = BOP_SUB) or (op = BOP_SYMDIF) then
          begin
            setSlot := EmitAlloca(Int64(Types[t].SetBytes), 8);
            if op = BOP_ADD then
            begin
              EnsureLibcExtern(PChar('_SetUnion'), PChar('.proc extern @_SetUnion (%d: ptr, %a: ptr, %b: ptr, %n: i32) : void, cc "c"'));
              SbStr(CurBodyBuf, PChar('    call @_SetUnion('));
            end
            else if op = BOP_MUL then
            begin
              EnsureLibcExtern(PChar('_SetInter'), PChar('.proc extern @_SetInter (%d: ptr, %a: ptr, %b: ptr, %n: i32) : void, cc "c"'));
              SbStr(CurBodyBuf, PChar('    call @_SetInter('));
            end
            else if op = BOP_SYMDIF then
            begin
              EnsureLibcExtern(PChar('_SetSymDiff'), PChar('.proc extern @_SetSymDiff (%d: ptr, %a: ptr, %b: ptr, %n: i32) : void, cc "c"'));
              SbStr(CurBodyBuf, PChar('    call @_SetSymDiff('));
            end
            else
            begin
              EnsureLibcExtern(PChar('_SetDiff'), PChar('.proc extern @_SetDiff (%d: ptr, %a: ptr, %b: ptr, %n: i32) : void, cc "c"'));
              SbStr(CurBodyBuf, PChar('    call @_SetDiff('));
            end;
            SbReg(CurBodyBuf, setSlot); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            Result.Reg := setSlot; Result.TyId := t; Result.IsAddr := 1; Result.AlignOvr := 8;
            Exit;
          end;
          r := FreshReg(); r2 := FreshReg();
          if (op = BOP_EQ) or (op = BOP_NE) then
          begin
            EnsureLibcExtern(PChar('_SetEqual'), PChar('.proc extern @_SetEqual (%a: ptr, %b: ptr, %n: i32) : i32, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @_SetEqual(')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            if op = BOP_EQ then SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')) else SbStr(CurBodyBuf, PChar(' = cmp_eq.i32 '));
            SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('_SetSubset'), PChar('.proc extern @_SetSubset (%a: ptr, %b: ptr, %n: i32) : i32, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = call @_SetSubset('));
            if op = BOP_GE then begin SbReg(CurBodyBuf, rv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, lv.Reg); end
            else begin SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rv.Reg); end;
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
          end;
          Result.Reg := r2; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        { Small set (<=64 bits, i64 bitmask) }
        lc := EmitCoerce(lv, TID_U64); rc := EmitCoerce(rv, TID_U64);
        r := FreshReg();
        if op = BOP_ADD then
        begin
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = or.i64 ')); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        if op = BOP_MUL then
        begin
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        if op = BOP_SYMDIF then
        begin
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = xor.i64 ')); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        if op = BOP_SUB then
        begin
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = not.i64 ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        if op = BOP_LE then
        begin
          r2 := FreshReg(); r3 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = not.i64 ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = cmp_eq.i64 ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        if op = BOP_GE then
        begin
          r2 := FreshReg(); r3 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = not.i64 ')); SbReg(CurBodyBuf, lc.Reg); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, rc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = cmp_eq.i64 ')); SbReg(CurBodyBuf, r3); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
        if (op = BOP_EQ) or (op = BOP_NE) then
        begin
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          if op = BOP_EQ then SbStr(CurBodyBuf, PChar(' = cmp_eq.i64 ')) else SbStr(CurBodyBuf, PChar(' = cmp_ne.i64 '));
          SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
          Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0; Exit;
        end;
      end;

      { Dynamic array concat: da + db }
      if (op = BOP_ADD) and (Types[ResolveType(lv.TyId)].Kind = TY_DYNARR) then
      begin
        t := ResolveType(lv.TyId);
        elTy := ResolveType(Types[t].ElemTy);
        elSz := Types[elTy].Size; if elSz < 1 then elSz := 1;
        EnsureLibcExtern(PChar('_DynArrayConcat'), PChar('.proc extern @_DynArrayConcat (%a: ptr, %b: ptr, %sz: i32, %h: ptr) : ptr, cc "c"'));
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = call @_DynArrayConcat(')); SbReg(CurBodyBuf, lv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbStr(CurBodyBuf, PChar(', null)')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := t; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Char / ShortString <-> AnsiString coercions in + and comparisons }
      if UseFpcRt = 1 then
      begin
        if ((Types[ResolveType(lv.TyId)].Kind = TY_STR) or (Types[ResolveType(lv.TyId)].Kind = TY_SHORTSTR) or
            (Types[ResolveType(rv.TyId)].Kind = TY_STR) or (Types[ResolveType(rv.TyId)].Kind = TY_SHORTSTR) or
            ((op = BOP_ADD) and (ResolveType(lv.TyId) = TID_CHAR) and (ResolveType(rv.TyId) = TID_CHAR))) then
        begin
          if op = BOP_ADD then
          begin
            lv := EmitCoerce(lv, TID_STR);
            rv := EmitCoerce(rv, TID_STR);
            Exit(EmitStrConcat(lv, rv));
          end;
          if (op = BOP_EQ) or (op = BOP_NE) or (op = BOP_LT) or
             (op = BOP_LE) or (op = BOP_GT) or (op = BOP_GE) then
          begin
            if (Types[ResolveType(lv.TyId)].Kind = TY_U8) and (Exprs[Exprs[eId].B].Kind = EK_STR) and (Exprs[Exprs[eId].B].IVal = 1) then
              rv := EmitCoerce(rv, TID_U8)
            else if (Types[ResolveType(rv.TyId)].Kind = TY_U8) and (Exprs[Exprs[eId].A].Kind = EK_STR) and (Exprs[Exprs[eId].A].IVal = 1) then
              lv := EmitCoerce(lv, TID_U8)
            else
            begin
              lv := EmitCoerce(lv, TID_STR);
              rv := EmitCoerce(rv, TID_STR);
              EnsureLibcExtern(PChar('fpc_pir_ansi_cmp'), PChar('.proc extern @fpc_pir_ansi_cmp (%a: ptr, %b: ptr) : i32, cc "c"'));
              r2 := FreshReg(); r := FreshReg();
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
              SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_cmp(')); SbReg(CurBodyBuf, lv.Reg);
              SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              case op of
                BOP_EQ: SbStr(CurBodyBuf, PChar(' = cmp_eq.i32 '));
                BOP_NE: SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 '));
                BOP_LT: SbStr(CurBodyBuf, PChar(' = cmp_lt_s.i32 '));
                BOP_LE: SbStr(CurBodyBuf, PChar(' = cmp_le_s.i32 '));
                BOP_GT: SbStr(CurBodyBuf, PChar(' = cmp_gt_s.i32 '));
                BOP_GE: SbStr(CurBodyBuf, PChar(' = cmp_ge_s.i32 '));
              end;
              SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
              Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
              Exit;
            end;
          end;
        end;
      end;

      { Char <-> String coercions in + and comparisons }
      if (UseBlaiseRt = 1) and (op = BOP_ADD) then
      begin
        if (Types[ResolveType(lv.TyId)].Kind = TY_STR) and (Types[ResolveType(rv.TyId)].Kind = TY_U8) then
          rv := EmitCoerce(rv, TID_STR)
        else if (Types[ResolveType(lv.TyId)].Kind = TY_U8) and (Types[ResolveType(rv.TyId)].Kind = TY_STR) then
          lv := EmitCoerce(lv, TID_STR);
      end;
      if (UseBlaiseRt = 1) and ((op = BOP_EQ) or (op = BOP_NE) or (op = BOP_LT) or
                                (op = BOP_LE) or (op = BOP_GT) or (op = BOP_GE)) then
      begin
        if (Types[ResolveType(lv.TyId)].Kind = TY_U8) and (Types[ResolveType(rv.TyId)].Kind = TY_STR) then
          rv := EmitCoerce(rv, TID_U8)
        else if (Types[ResolveType(lv.TyId)].Kind = TY_STR) and (Types[ResolveType(rv.TyId)].Kind = TY_U8) then
          lv := EmitCoerce(lv, TID_U8);
      end;

      { String concat & comparisons }
      if (Types[ResolveType(lv.TyId)].Kind = TY_STR) and (Types[ResolveType(rv.TyId)].Kind = TY_STR) then
      begin
        if op = BOP_ADD then Exit(EmitStrConcat(lv, rv));
        if UseBlaiseRt = 1 then
        begin
          r2 := FreshReg(); r := FreshReg();
          if (op = BOP_EQ) or (op = BOP_NE) then
          begin
            EnsureLibcExtern(PChar('_StringEquals'), PChar('.proc extern @_StringEquals (%a: ptr, %b: ptr) : i32, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(' = call @_StringEquals(')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            if op = BOP_EQ then SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')) else SbStr(CurBodyBuf, PChar(' = cmp_eq.i32 '));
            SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('_StringCompare'), PChar('.proc extern @_StringCompare (%a: ptr, %b: ptr) : i32, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(' = call @_StringCompare(')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            case op of
              BOP_LT: cop := PChar('cmp_lt_s');
              BOP_LE: cop := PChar('cmp_le_s');
              BOP_GT: cop := PChar('cmp_gt_s');
            else
              cop := PChar('cmp_ge_s');
            end;
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
            SbStr(CurBodyBuf, PChar(' = ')); SbStr(CurBodyBuf, cop);
            SbStr(CurBodyBuf, PChar('.i32 ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
          end;
          Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
          Exit;
        end;
        EnsureLibcExtern(PChar('strcmp'), PChar('.proc extern @strcmp (%a: ptr, %b: ptr) : i32, cc "c"'));
        r2 := FreshReg(); r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(' = call @strcmp(')); SbReg(CurBodyBuf, lv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        case op of
          BOP_NE: cop := PChar('cmp_ne');
          BOP_LT: cop := PChar('cmp_lt_s');
          BOP_LE: cop := PChar('cmp_le_s');
          BOP_GT: cop := PChar('cmp_gt_s');
          BOP_GE: cop := PChar('cmp_ge_s');
        else
          cop := PChar('cmp_eq');
        end;
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = ')); SbStr(CurBodyBuf, cop);
        SbStr(CurBodyBuf, PChar('.i32 ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Pointer arithmetic p + k / p - k }
      if (Types[ResolveType(lv.TyId)].Kind = TY_PTR) and IsIntLike(rv.TyId) and
         ((op = BOP_ADD) or (op = BOP_SUB)) then
      begin
        rc := EmitCoerce(rv, TID_I64);
        r2 := rc.Reg;
        if op = BOP_SUB then
        begin
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = neg.i64 ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
          r2 := r;
        end;
        elTy := ResolveType(Types[ResolveType(lv.TyId)].ElemTy);
        elSz := Types[elTy].Size;
        if elSz < 1 then elSz := 1;
        if elSz > 1 then
        begin
          r := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(' = mul.i64 ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbNl(CurBodyBuf);
          r2 := r;
        end;
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = ptr_add.i64 ')); SbReg(CurBodyBuf, lv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r2); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := lv.TyId; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Pointer difference p1 - p2 }
      if IsPtrLike(lv.TyId) and IsPtrLike(rv.TyId) and (op = BOP_SUB) then
      begin
        lc := EmitCoerce(lv, TID_I64);
        rc := EmitCoerce(rv, TID_I64);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = sub.i64 ')); SbReg(CurBodyBuf, lc.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
        elSz := 1;
        if (Types[ResolveType(lv.TyId)].Kind = TY_PTR) and (Types[ResolveType(lv.TyId)].ElemTy >= 0) then
        begin
          elTy := ResolveType(Types[ResolveType(lv.TyId)].ElemTy);
          if Types[elTy].Size > 1 then elSz := Types[elTy].Size;
        end;
        if elSz > 1 then
        begin
          r2 := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
          SbStr(CurBodyBuf, PChar(' = sdiv.i64 ')); SbReg(CurBodyBuf, r);
          SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbNl(CurBodyBuf);
          r := r2;
        end;
        Result.Reg := r; Result.TyId := TID_I64; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Pointer / Class / DynArr comparisons }
      if (IsPtrLike(lv.TyId) or IsPtrLike(rv.TyId)) and
         ((op = BOP_EQ) or (op = BOP_NE) or (op = BOP_LT) or (op = BOP_LE) or (op = BOP_GT) or (op = BOP_GE)) then
      begin
        lc := EmitCoerce(lv, TID_PTR_VOID);
        rc := EmitCoerce(rv, TID_PTR_VOID);
        case op of
          BOP_NE: cop := PChar('cmp_ne');
          BOP_LT: cop := PChar('cmp_lt_u');
          BOP_LE: cop := PChar('cmp_le_u');
          BOP_GT: cop := PChar('cmp_gt_u');
          BOP_GE: cop := PChar('cmp_ge_u');
        else
          cop := PChar('cmp_eq');
        end;
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = ')); SbStr(CurBodyBuf, cop);
        SbStr(CurBodyBuf, PChar('.ptr ')); SbReg(CurBodyBuf, lc.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Float division / }
      if op = BOP_FDIV then
      begin
        lc := EmitCoerce(lv, TID_F64);
        rc := EmitCoerce(rv, TID_F64);
        r := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = fdiv.f64 ')); SbReg(CurBodyBuf, lc.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_F64; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      ct := CommonArithType(lv.TyId, rv.TyId);
      lc := EmitCoerce(lv, ct);
      rc := EmitCoerce(rv, ct);
      pt := PirTypeName(ct);
      r := FreshReg();

      { Comparisons }
      if (op = BOP_EQ) or (op = BOP_NE) or (op = BOP_LT) or (op = BOP_LE) or (op = BOP_GT) or (op = BOP_GE) then
      begin
        if IsFloatType(ct) then
        begin
          case op of
            BOP_EQ: cop := PChar('fcmp_oeq');
            BOP_NE: cop := PChar('fcmp_une');
            BOP_LT: cop := PChar('fcmp_olt');
            BOP_LE: cop := PChar('fcmp_ole');
            BOP_GT: cop := PChar('fcmp_ogt');
          else
            cop := PChar('fcmp_oge');
          end;
        end
        else if IsSignedType(ct) then
        begin
          case op of
            BOP_EQ: cop := PChar('cmp_eq');
            BOP_NE: cop := PChar('cmp_ne');
            BOP_LT: cop := PChar('cmp_lt_s');
            BOP_LE: cop := PChar('cmp_le_s');
            BOP_GT: cop := PChar('cmp_gt_s');
          else
            cop := PChar('cmp_ge_s');
          end;
        end
        else
        begin
          case op of
            BOP_EQ: cop := PChar('cmp_eq');
            BOP_NE: cop := PChar('cmp_ne');
            BOP_LT: cop := PChar('cmp_lt_u');
            BOP_LE: cop := PChar('cmp_le_u');
            BOP_GT: cop := PChar('cmp_gt_u');
          else
            cop := PChar('cmp_ge_u');
          end;
        end;
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = ')); SbStr(CurBodyBuf, cop);
        SbChar(CurBodyBuf, 46); SbStr(CurBodyBuf, pt);
        SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := TID_BOOL; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Floating-point arithmetic }
      if IsFloatType(ct) then
      begin
        case op of
          BOP_SUB: fop := PChar('fsub');
          BOP_MUL: fop := PChar('fmul');
          BOP_DIV: fop := PChar('fdiv');
        else
          fop := PChar('fadd');
        end;
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        SbStr(CurBodyBuf, PChar(' = ')); SbStr(CurBodyBuf, fop);
        SbChar(CurBodyBuf, 46); SbStr(CurBodyBuf, pt);
        SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); SbNl(CurBodyBuf);
        Result.Reg := r; Result.TyId := ct; Result.IsAddr := 0; Result.AlignOvr := 0;
        Exit;
      end;

      { Integer arithmetic / bitwise / shifts }
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = '));
      case op of
        BOP_ADD: begin SbStr(CurBodyBuf, PChar('add.')); SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); end;
        BOP_SUB: begin SbStr(CurBodyBuf, PChar('sub.')); SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); end;
        BOP_MUL: begin SbStr(CurBodyBuf, PChar('mul.')); SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); end;
        BOP_DIV:
        begin
          if IsSignedType(ct) then SbStr(CurBodyBuf, PChar('div_s.')) else SbStr(CurBodyBuf, PChar('div_u.'));
          SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg);
        end;
        BOP_MOD:
        begin
          if IsSignedType(ct) then SbStr(CurBodyBuf, PChar('rem_s.')) else SbStr(CurBodyBuf, PChar('rem_u.'));
          SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg);
        end;
        BOP_AND: begin SbStr(CurBodyBuf, PChar('and.')); SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); end;
        BOP_OR:  begin SbStr(CurBodyBuf, PChar('or.'));  SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); end;
        BOP_XOR: begin SbStr(CurBodyBuf, PChar('xor.')); SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); end;
        BOP_SHL: begin SbStr(CurBodyBuf, PChar('shl.')); SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); end;
        BOP_SHR:
        begin
          if IsSignedType(ct) then SbStr(CurBodyBuf, PChar('sar.')) else SbStr(CurBodyBuf, PChar('shr.'));
          SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg);
        end;
      else
        begin SbStr(CurBodyBuf, PChar('add.')); SbStr(CurBodyBuf, pt); SbChar(CurBodyBuf, 32); SbReg(CurBodyBuf, lc.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, rc.Reg); end;
      end;
      SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := ct; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;

    EK_CALL:
      Exit(EmitCall(eId));
  else
    begin
      r := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = const.i32 0')); SbNl(CurBodyBuf);
      Result.Reg := r; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0;
      Exit;
    end;
  end;
  Result.Reg := 0; Result.TyId := TID_I32; Result.IsAddr := 0; Result.AlignOvr := 0;
end;

{ ========================================================================= }
{ Statement & Control-Flow Emission                                         }
{ ========================================================================= }

procedure EmitReturnVal(hasVal: Boolean; rv: TVal);
var
  resIdx: Int32;
  c: TVal;
  sz, al: Int64;
begin
  if (not hasVal) and (Types[CurRetTy].Kind <> TY_VOID) then
  begin
    resIdx := LookupLocalSym(PoolAdd(PChar('result')));
    if resIdx >= 0 then
    begin
      rv := EmitLoad(Syms[resIdx].SlotReg, Syms[resIdx].TyId, 0);
      hasVal := True;
    end;
  end;

  if CurRetIsAgg = 1 then
  begin
    if hasVal then
    begin
      rv := EmitCoerce(rv, CurRetTy);
      sz := Types[CurRetTy].Size;
      al := Types[CurRetTy].Align;
      if al < 1 then al := 1;
      if sz > 0 then
      begin
        SbStr(CurBodyBuf, PChar('    memcpy %__ret, '));
        SbReg(CurBodyBuf, rv.Reg);
        SbStr(CurBodyBuf, PChar(', '));
        SbInt(CurBodyBuf, sz);
        SbStr(CurBodyBuf, PChar(', align '));
        SbInt(CurBodyBuf, al);
        SbNl(CurBodyBuf);
      end;
    end;
    SbStr(CurBodyBuf, PChar('    ret')); SbNl(CurBodyBuf);
  end
  else if Types[CurRetTy].Kind <> TY_VOID then
  begin
    if hasVal then
    begin
      c := EmitCoerce(rv, CurRetTy);
      SbStr(CurBodyBuf, PChar('    ret ')); SbReg(CurBodyBuf, c.Reg); SbNl(CurBodyBuf);
    end
    else if IsPtrLike(CurRetTy) then
    begin
      SbStr(CurBodyBuf, PChar('    ret null')); SbNl(CurBodyBuf);
    end
    else if IsFloatType(CurRetTy) then
    begin
      SbStr(CurBodyBuf, PChar('    ret 0.0')); SbNl(CurBodyBuf);
    end
    else
    begin
      SbStr(CurBodyBuf, PChar('    ret 0')); SbNl(CurBodyBuf);
    end;
  end
  else
  begin
    SbStr(CurBodyBuf, PChar('    ret')); SbNl(CurBodyBuf);
  end;
  BlockTerm := 1;
end;

procedure EmitStmt(sId: Int32);
var
  cur, thenB, elseB, endB, condB, bodyB, exitB, defB, nextB, chkNext, skipB: Int32;
  thenTerm, elseTerm, isDown, hasElse, it, t, elTy, slot, cntReg, bitReg, offReg, elPtr: Int32;
  curSlot, hiSlot, cmpReg, stepReg, vIdx, arm, pat, nArms, i, r, r2: Int32;
  lv, rv, cond, scrut, loV, hiV, pv, curV, hiLoadV, baseV: TVal;
  armBlks: array[0..127] of Int32;
  firstEntry: Boolean;
  cv, loC, hiC, elSz, vHi: Int64;
  varExpr: Int32;
begin
  if sId < 0 then Exit;
  if (BlockTerm = 1) and (Stmts[sId].Kind <> SK_LABEL) and (Stmts[sId].Kind <> SK_BLOCK) then Exit;

  case Stmts[sId].Kind of
    SK_NOP: Exit;

    SK_BLOCK:
    begin
      cur := Stmts[sId].S1;
      while cur >= 0 do
      begin
        EmitStmt(cur);
        cur := Stmts[cur].Next;
      end;
    end;

    SK_VAR_DECL:
    begin
      if Stmts[sId].Flag >= 0 then
        t := ResolveType(Stmts[sId].Flag)
      else if Stmts[sId].E1 >= 0 then
        t := ResolveType(InferExprType(Stmts[sId].E1))
      else
        t := TID_I32;
      ComputeLayout(t);
      slot := EmitAlloca(Types[t].Size, Types[t].Align);
      if Stmts[sId].E1 >= 0 then
      begin
        rv := EmitExpr(Stmts[sId].E1);
        EmitStore(slot, t, rv, 0);
      end
      else
      begin
        if IsAggType(t) then
        begin
          if Types[t].Size > 0 then
          begin
            SbStr(CurBodyBuf, PChar('    memset ')); SbReg(CurBodyBuf, slot);
            SbStr(CurBodyBuf, PChar(', 0, ')); SbInt(CurBodyBuf, Types[t].Size);
            SbStr(CurBodyBuf, PChar(', align 1')); SbNl(CurBodyBuf);
          end;
        end
        else if IsPtrLike(t) then
        begin
          SbStr(CurBodyBuf, PChar('    store.ptr null, ')); SbReg(CurBodyBuf, slot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        end
        else if IsFloatType(t) then
        begin
          SbStr(CurBodyBuf, PChar('    store.')); SbStr(CurBodyBuf, PirTypeName(t));
          SbStr(CurBodyBuf, PChar(' 0.0, ')); SbReg(CurBodyBuf, slot); SbStr(CurBodyBuf, PChar(', align ')); SbInt(CurBodyBuf, Types[t].Align); SbNl(CurBodyBuf);
        end
        else
        begin
          SbStr(CurBodyBuf, PChar('    store.')); SbStr(CurBodyBuf, PirTypeName(t));
          SbStr(CurBodyBuf, PChar(' 0, ')); SbReg(CurBodyBuf, slot); SbStr(CurBodyBuf, PChar(', align ')); SbInt(CurBodyBuf, Types[t].Align); SbNl(CurBodyBuf);
        end;
      end;
      if SymCount < MAX_SYMS then
      begin
        Syms[SymCount].NameOff := Stmts[sId].NameOff;
        Syms[SymCount].Kind := SYMK_LOCAL;
        Syms[SymCount].TyId := t;
        Syms[SymCount].SlotReg := slot;
        Syms[SymCount].ByRef := 0;
        Syms[SymCount].GlobalIdx := -1;
        SymCount := SymCount + 1;
      end;
    end;

    SK_ASSIGN:
    begin
      { Class/record/object property setter: obj.Prop := rhs }
      if Exprs[Stmts[sId].E1].Kind = EK_FIELD then
      begin
        t := InferExprType(Exprs[Stmts[sId].E1].A);
        if (Types[t].Kind = TY_RECORD) or (Types[t].Kind = TY_OBJECT) then
        begin
          vIdx := FindClassProp(t, Exprs[Stmts[sId].E1].CanonOff);
          if (vIdx >= 0) and (Props[vIdx].WriteOff >= 0) then
          begin
            baseV := EmitLValue(Exprs[Stmts[sId].E1].A);
            r := FindRecordField(t, Props[vIdx].WriteOff);
            if r >= 0 then
            begin
              rv := EmitExpr(Stmts[sId].E2);
              EmitStore(EmitPtrOffset(baseV.Reg, Fields[r].Offset), Fields[r].TyId, rv, 0);
              Exit;
            end;
            r2 := LookupFuncOverload(PoolJoin2(Types[t].NameOff, PChar('__'), Props[vIdx].WriteOff), 2, Stmts[sId].E2);
            if r2 >= 0 then
            begin
              EmitDirectFuncCall(r2, Stmts[sId].E2, True, baseV.Reg);
              Exit;
            end;
          end;
        end;
        if Types[t].Kind = TY_CLASS then
        begin
          vIdx := FindClassProp(t, Exprs[Stmts[sId].E1].CanonOff);
          if (vIdx >= 0) and (Props[vIdx].WriteOff >= 0) then
          begin
            baseV := EmitExpr(Exprs[Stmts[sId].E1].A);
            r := FindRecordField(t, Props[vIdx].WriteOff);
            if r >= 0 then
            begin
              rv := EmitExpr(Stmts[sId].E2);
              EmitStore(EmitPtrOffset(baseV.Reg, Fields[r].Offset), Fields[r].TyId, rv, 0);
              Exit;
            end;
            r2 := FindClassMethodInChain(t, Props[vIdx].WriteOff, 1);
            if r2 >= 0 then
            begin
              EmitDirectFuncCall(r2, Stmts[sId].E2, True, baseV.Reg);
              Exit;
            end;
          end;
        end;
      end;
      { Active `with` property setter: Prop := val }
      firstEntry := False;
      if Exprs[Stmts[sId].E1].Kind = EK_IDENT then
      begin
        i := WithCount - 1;
        while i >= 0 do
        begin
          t := WithTy[i];
          if FindRecordField(t, Exprs[Stmts[sId].E1].CanonOff) >= 0 then begin firstEntry := True; Break; end;
          vIdx := FindClassProp(t, Exprs[Stmts[sId].E1].CanonOff);
          if (vIdx >= 0) and (Props[vIdx].IdxTyId < 0) and (Props[vIdx].WriteOff >= 0) then
          begin
            baseV := EmitLoad(WithSlot[i], TID_PTR_VOID, 8);
            r := FindRecordField(t, Props[vIdx].WriteOff);
            if r >= 0 then
            begin
              rv := EmitExpr(Stmts[sId].E2);
              EmitStore(EmitPtrOffset(baseV.Reg, Fields[r].Offset), Fields[r].TyId, rv, 0);
              Exit;
            end;
            r2 := FindClassMethodInChain(t, Props[vIdx].WriteOff, 1);
            if r2 >= 0 then
            begin
              EmitDirectFuncCall(r2, Stmts[sId].E2, True, baseV.Reg);
              Exit;
            end;
          end;
          i := i - 1;
        end;
      end;
      { Implicit Self property setter inside class method }
      if (not firstEntry) and (Exprs[Stmts[sId].E1].Kind = EK_IDENT) and (CurOwnerTy >= 0) and (Types[CurOwnerTy].Kind = TY_CLASS) and
         (LookupLocalSym(Exprs[Stmts[sId].E1].CanonOff) < 0) and (FindRecordField(CurOwnerTy, Exprs[Stmts[sId].E1].CanonOff) < 0) then
      begin
        vIdx := FindClassProp(CurOwnerTy, Exprs[Stmts[sId].E1].CanonOff);
        if (vIdx >= 0) and (Props[vIdx].IdxTyId < 0) and (Props[vIdx].WriteOff >= 0) then
        begin
          baseV := EmitLoad(CurSelfReg, CurOwnerTy, 8);
          r := FindRecordField(CurOwnerTy, Props[vIdx].WriteOff);
          if r >= 0 then
          begin
            rv := EmitExpr(Stmts[sId].E2);
            EmitStore(EmitPtrOffset(baseV.Reg, Fields[r].Offset), Fields[r].TyId, rv, 0);
            Exit;
          end;
          r2 := FindClassMethodInChain(CurOwnerTy, Props[vIdx].WriteOff, 1);
          if r2 >= 0 then
          begin
            EmitDirectFuncCall(r2, Stmts[sId].E2, True, baseV.Reg);
            Exit;
          end;
        end;
      end;
      { Indexed property setter: obj[i, j] := val or Items[I] := val or obj.Strings[I] := val or obj[I] := val }
      if Exprs[Stmts[sId].E1].Kind = EK_INDEX then
      begin
        if Exprs[Exprs[Stmts[sId].E1].A].Kind = EK_INDEX then
        begin
          t := InferExprType(Exprs[Exprs[Stmts[sId].E1].A].A);
          if Types[t].Kind = TY_CLASS then
          begin
            vIdx := FindClassDefaultProp(t);
            if (vIdx >= 0) and (Props[vIdx].WriteOff >= 0) then
            begin
              r2 := FindClassMethodInChain(t, Props[vIdx].WriteOff, 3);
              if r2 >= 0 then
              begin
                baseV := EmitExpr(Exprs[Exprs[Stmts[sId].E1].A].A);
                Exprs[Exprs[Exprs[Stmts[sId].E1].A].B].Next := Exprs[Stmts[sId].E1].B;
                Exprs[Exprs[Stmts[sId].E1].B].Next := Stmts[sId].E2;
                Exprs[Stmts[sId].E2].Next := -1;
                EmitDirectFuncCall(r2, Exprs[Exprs[Stmts[sId].E1].A].B, True, baseV.Reg);
                Exprs[Exprs[Exprs[Stmts[sId].E1].A].B].Next := -1;
                Exprs[Exprs[Stmts[sId].E1].B].Next := -1;
                Exit;
              end;
            end;
          end;
        end;
        if Exprs[Exprs[Stmts[sId].E1].A].Kind = EK_IDENT then
        begin
          i := WithCount - 1;
          while i >= 0 do
          begin
            t := WithTy[i];
            if (Types[t].Kind = TY_CLASS) and (FindRecordField(t, Exprs[Exprs[Stmts[sId].E1].A].CanonOff) < 0) then
            begin
              vIdx := FindClassProp(t, Exprs[Exprs[Stmts[sId].E1].A].CanonOff);
              if (vIdx >= 0) and (Props[vIdx].WriteOff >= 0) then
              begin
                r2 := FindClassMethodInChain(t, Props[vIdx].WriteOff, 2);
                if r2 >= 0 then
                begin
                  baseV := EmitLoad(WithSlot[i], TID_PTR_VOID, 8);
                  Exprs[Exprs[Stmts[sId].E1].B].Next := Stmts[sId].E2;
                  Exprs[Stmts[sId].E2].Next := -1;
                  EmitDirectFuncCall(r2, Exprs[Stmts[sId].E1].B, True, baseV.Reg);
                  Exprs[Exprs[Stmts[sId].E1].B].Next := -1;
                  Exit;
                end;
              end;
            end;
            i := i - 1;
          end;
        end;
        if (Exprs[Exprs[Stmts[sId].E1].A].Kind = EK_IDENT) and (CurOwnerTy >= 0) and (Types[CurOwnerTy].Kind = TY_CLASS) then
        begin
          if (LookupLocalSym(Exprs[Exprs[Stmts[sId].E1].A].CanonOff) < 0) and
             (FindRecordField(CurOwnerTy, Exprs[Exprs[Stmts[sId].E1].A].CanonOff) < 0) then
          begin
            vIdx := FindClassProp(CurOwnerTy, Exprs[Exprs[Stmts[sId].E1].A].CanonOff);
            if (vIdx >= 0) and (Props[vIdx].WriteOff >= 0) then
            begin
              r2 := FindClassMethodInChain(CurOwnerTy, Props[vIdx].WriteOff, 2);
              if r2 >= 0 then
              begin
                baseV := EmitLoad(CurSelfReg, CurOwnerTy, 8);
                Exprs[Exprs[Stmts[sId].E1].B].Next := Stmts[sId].E2;
                Exprs[Stmts[sId].E2].Next := -1;
                EmitDirectFuncCall(r2, Exprs[Stmts[sId].E1].B, True, baseV.Reg);
                Exprs[Exprs[Stmts[sId].E1].B].Next := -1;
                Exit;
              end;
            end;
          end;
        end;
        if Exprs[Exprs[Stmts[sId].E1].A].Kind = EK_FIELD then
        begin
          t := InferExprType(Exprs[Exprs[Stmts[sId].E1].A].A);
          if Types[t].Kind = TY_CLASS then
          begin
            vIdx := FindClassProp(t, Exprs[Exprs[Stmts[sId].E1].A].CanonOff);
            if (vIdx >= 0) and (Props[vIdx].WriteOff >= 0) then
            begin
              r2 := FindClassMethodInChain(t, Props[vIdx].WriteOff, 2);
              if r2 >= 0 then
              begin
                baseV := EmitExpr(Exprs[Exprs[Stmts[sId].E1].A].A);
                Exprs[Exprs[Stmts[sId].E1].B].Next := Stmts[sId].E2;
                Exprs[Stmts[sId].E2].Next := -1;
                EmitDirectFuncCall(r2, Exprs[Stmts[sId].E1].B, True, baseV.Reg);
                Exprs[Exprs[Stmts[sId].E1].B].Next := -1;
                Exit;
              end;
            end;
          end;
        end;
        t := InferExprType(Exprs[Stmts[sId].E1].A);
        if Types[t].Kind = TY_CLASS then
        begin
          vIdx := FindClassDefaultProp(t);
          if (vIdx >= 0) and (Props[vIdx].WriteOff >= 0) then
          begin
            r2 := FindClassMethodInChain(t, Props[vIdx].WriteOff, 2);
            if r2 >= 0 then
            begin
              baseV := EmitExpr(Exprs[Stmts[sId].E1].A);
              Exprs[Exprs[Stmts[sId].E1].B].Next := Stmts[sId].E2;
              Exprs[Stmts[sId].E2].Next := -1;
              EmitDirectFuncCall(r2, Exprs[Stmts[sId].E1].B, True, baseV.Reg);
              Exprs[Exprs[Stmts[sId].E1].B].Next := -1;
              Exit;
            end;
          end;
        end;
      end;

      lv := EmitLValue(Stmts[sId].E1);
      t := ResolveType(lv.TyId);
      { Jumbo set literal assignment: bs1 := [1, 70, 200] }
      if (Types[t].Kind = TY_SET) and (Types[t].SetBytes > 8) and (Exprs[Stmts[sId].E2].Kind = EK_BRACKET_LIT) then
      begin
        EnsureLibcExtern(PChar('_SetInclude'), PChar('.proc extern @_SetInclude (%s: ptr, %o: i32, %n: i32) : void, cc "c"'));
        SbStr(CurBodyBuf, PChar('    memset ')); SbReg(CurBodyBuf, lv.Reg);
        SbStr(CurBodyBuf, PChar(', 0, ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes));
        SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        it := Exprs[Stmts[sId].E2].B;
        while it >= 0 do
        begin
          if Exprs[it].Kind = EK_RANGE then
          begin
            loV := EmitCoerce(EmitExpr(Exprs[it].A), TID_I32);
            hiV := EmitCoerce(EmitExpr(Exprs[it].B), TID_I32);
            curSlot := EmitAlloca(4, 4);
            EmitStore(curSlot, TID_I32, loV, 4);
            condB := FreshBlk(); bodyB := FreshBlk(); exitB := FreshBlk();
            SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
            EmitLabel(condB);
            curV := EmitLoad(curSlot, TID_I32, 4);
            cmpReg := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cmpReg); SbStr(CurBodyBuf, PChar(' = cmp_le_s.i32 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, hiV.Reg); SbNl(CurBodyBuf);
            SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cmpReg); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB)); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB)); SbNl(CurBodyBuf);
            EmitLabel(bodyB);
            SbStr(CurBodyBuf, PChar('    call @_SetInclude(')); SbReg(CurBodyBuf, lv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
            stepReg := FreshReg();
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, stepReg); SbStr(CurBodyBuf, PChar(' = add.i32 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
            rv.Reg := stepReg; rv.TyId := TID_I32; rv.IsAddr := 0; rv.AlignOvr := 0;
            EmitStore(curSlot, TID_I32, rv, 4);
            SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
            EmitLabel(exitB);
          end
          else
          begin
            pv := EmitCoerce(EmitExpr(it), TID_I32);
            SbStr(CurBodyBuf, PChar('    call @_SetInclude(')); SbReg(CurBodyBuf, lv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, pv.Reg);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
          it := Exprs[it].Next;
        end;
        Exit;
      end;
      { DynArray literal assignment: da := [1, 2, 3] }
      if (Types[t].Kind = TY_DYNARR) and (Exprs[Stmts[sId].E2].Kind = EK_BRACKET_LIT) then
      begin
        rv := EmitBracketLitAsDynArr(Stmts[sId].E2, Types[t].ElemTy);
        EmitStore(lv.Reg, lv.TyId, rv, lv.AlignOvr);
        Exit;
      end;
      rv := EmitExpr(Stmts[sId].E2);
      EmitStore(lv.Reg, lv.TyId, rv, lv.AlignOvr);
    end;

    SK_EXPR:
    begin
      if (Stmts[sId].E1 >= 0) and (Exprs[Stmts[sId].E1].Kind = EK_IDENT) and
         OffEqStr(Exprs[Stmts[sId].E1].CanonOff, PChar('fail')) then
      begin
        rv.Reg := 0; rv.TyId := TID_VOID; rv.IsAddr := 0; rv.AlignOvr := 0;
        EmitReturnVal(False, rv);
      end
      else
        EmitExpr(Stmts[sId].E1);
    end;

    SK_IF:
    begin
      cond := EmitCoerce(EmitExpr(Stmts[sId].E1), TID_BOOL);
      thenB := FreshBlk();
      elseB := FreshBlk();
      endB := FreshBlk();
      hasElse := 0;
      if Stmts[sId].S2 >= 0 then hasElse := 1;

      SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cond.Reg);
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(thenB));
      if hasElse = 1 then
      begin
        SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(elseB));
      end
      else
      begin
        SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(endB));
      end;
      SbNl(CurBodyBuf);

      EmitLabel(thenB);
      EmitStmt(Stmts[sId].S1);
      thenTerm := BlockTerm;
      if thenTerm = 0 then
      begin
        SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
      end;

      elseTerm := 0;
      if hasElse = 1 then
      begin
        EmitLabel(elseB);
        EmitStmt(Stmts[sId].S2);
        elseTerm := BlockTerm;
        if elseTerm = 0 then
        begin
          SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
        end;
      end;

      if (thenTerm = 1) and (hasElse = 1) and (elseTerm = 1) then
        BlockTerm := 1
      else
        EmitLabel(endB);
    end;

    SK_WHILE:
    begin
      condB := FreshBlk();
      bodyB := FreshBlk();
      exitB := FreshBlk();
      SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);

      EmitLabel(condB);
      cond := EmitCoerce(EmitExpr(Stmts[sId].E1), TID_BOOL);
      SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cond.Reg);
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB));
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB)); SbNl(CurBodyBuf);

      if LoopDepth < MAX_LOOPS then
      begin
        Loops[LoopDepth].BreakBlk := exitB;
        Loops[LoopDepth].ContBlk := condB;
        LoopDepth := LoopDepth + 1;
      end;
      EmitLabel(bodyB);
      EmitStmt(Stmts[sId].S1);
      if BlockTerm = 0 then
      begin
        SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
      end;
      if LoopDepth > 0 then LoopDepth := LoopDepth - 1;

      EmitLabel(exitB);
    end;

    SK_REPEAT:
    begin
      bodyB := FreshBlk();
      condB := FreshBlk();
      exitB := FreshBlk();
      SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(bodyB)); SbNl(CurBodyBuf);

      if LoopDepth < MAX_LOOPS then
      begin
        Loops[LoopDepth].BreakBlk := exitB;
        Loops[LoopDepth].ContBlk := condB;
        LoopDepth := LoopDepth + 1;
      end;
      EmitLabel(bodyB);
      EmitStmt(Stmts[sId].S1);
      if BlockTerm = 0 then
      begin
        SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
      end;
      if LoopDepth > 0 then LoopDepth := LoopDepth - 1;

      EmitLabel(condB);
      cond := EmitCoerce(EmitExpr(Stmts[sId].E1), TID_BOOL);
      SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cond.Reg);
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB));
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB)); SbNl(CurBodyBuf);

      EmitLabel(exitB);
    end;

    SK_FOR:
    begin
      isDown := Stmts[sId].Flag;
      loV := EmitOrdinalExpr(Stmts[sId].E1, TID_I64);
      hiV := EmitOrdinalExpr(Stmts[sId].E2, TID_I64);

      { Hygienic temp slots for current counter and bound }
      curSlot := EmitAlloca(8, 8);
      hiSlot := EmitAlloca(8, 8);
      EmitStore(curSlot, TID_I64, loV, 8);
      EmitStore(hiSlot, TID_I64, hiV, 8);

      condB := FreshBlk();
      bodyB := FreshBlk();
      exitB := FreshBlk();
      SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);

      EmitLabel(condB);
      curV := EmitLoad(curSlot, TID_I64, 8);
      hiLoadV := EmitLoad(hiSlot, TID_I64, 8);
      cmpReg := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cmpReg);
      if isDown = 1 then SbStr(CurBodyBuf, PChar(' = cmp_ge_s.i64 '))
      else SbStr(CurBodyBuf, PChar(' = cmp_le_s.i64 '));
      SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, hiLoadV.Reg); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cmpReg);
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB));
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB)); SbNl(CurBodyBuf);

      if LoopDepth < MAX_LOOPS then
      begin
        Loops[LoopDepth].BreakBlk := exitB;
        Loops[LoopDepth].ContBlk := condB;
        LoopDepth := LoopDepth + 1;
      end;

      EmitLabel(bodyB);
      { Assign loop variable := cur, then step cur immediately so Continue works! }
      varExpr := NewExpr(EK_IDENT, Stmts[sId].Line);
      Exprs[varExpr].CanonOff := Stmts[sId].NameOff;
      lv := EmitLValue(varExpr);
      EmitStore(lv.Reg, lv.TyId, curV, lv.AlignOvr);

      stepReg := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, stepReg);
      if isDown = 1 then SbStr(CurBodyBuf, PChar(' = sub.i64 '))
      else SbStr(CurBodyBuf, PChar(' = add.i64 '));
      SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
      rv.Reg := stepReg; rv.TyId := TID_I64; rv.IsAddr := 0; rv.AlignOvr := 0;
      EmitStore(curSlot, TID_I64, rv, 8);

      EmitStmt(Stmts[sId].S1);
      if BlockTerm = 0 then
      begin
        SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
      end;
      if LoopDepth > 0 then LoopDepth := LoopDepth - 1;

      EmitLabel(exitB);
    end;

    SK_FORIN:
    begin
      varExpr := NewExpr(EK_IDENT, Stmts[sId].Line);
      Exprs[varExpr].CanonOff := Stmts[sId].NameOff;
      { for x in EnumOrSubrangeType do }
      if (Exprs[Stmts[sId].E1].Kind = EK_IDENT) and (not IsValueIdent(Exprs[Stmts[sId].E1].CanonOff)) then
      begin
        t := LookupTypeByName(Exprs[Stmts[sId].E1].CanonOff);
        if (t >= 0) and ((Types[t].Kind = TY_SUBRANGE) or (Types[t].Kind = TY_ENUM) or (Types[t].Kind = TY_BOOL) or (Types[t].Kind = TY_U8)) then
        begin
          if Types[t].Kind = TY_SUBRANGE then
          begin
            vHi := Types[t].ArrLo;
            elSz := Types[t].ArrLo + Types[t].ArrLen - 1;
          end
          else if Types[t].Kind = TY_BOOL then
          begin
            vHi := 0; elSz := 1;
          end
          else if Types[t].Kind = TY_U8 then
          begin
            vHi := 0; elSz := 255;
          end
          else
          begin
            vHi := 9223372036854775807; elSz := -9223372036854775807;
            for r := 0 to ConstCount - 1 do
            begin
              if Consts[r].TyId = t then
              begin
                if Consts[r].IVal < vHi then vHi := Consts[r].IVal;
                if Consts[r].IVal > elSz then elSz := Consts[r].IVal;
              end;
            end;
            if elSz < vHi then begin vHi := 0; elSz := -1; end;
          end;
          curSlot := EmitAlloca(8, 8);
          SbStr(CurBodyBuf, PChar('    store.i64 ')); SbInt(CurBodyBuf, vHi); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, curSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
          condB := FreshBlk(); bodyB := FreshBlk(); exitB := FreshBlk();
          SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
          EmitLabel(condB);
          curV := EmitLoad(curSlot, TID_I64, 8);
          cmpReg := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cmpReg); SbStr(CurBodyBuf, PChar(' = cmp_le_s.i64 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cmpReg); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB)); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB)); SbNl(CurBodyBuf);
          if LoopDepth < MAX_LOOPS then begin Loops[LoopDepth].BreakBlk := exitB; Loops[LoopDepth].ContBlk := condB; LoopDepth := LoopDepth + 1; end;
          EmitLabel(bodyB);
          lv := EmitLValue(varExpr);
          EmitStore(lv.Reg, lv.TyId, curV, lv.AlignOvr);
          stepReg := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, stepReg); SbStr(CurBodyBuf, PChar(' = add.i64 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
          rv.Reg := stepReg; rv.TyId := TID_I64; rv.IsAddr := 0; rv.AlignOvr := 0;
          EmitStore(curSlot, TID_I64, rv, 8);
          EmitStmt(Stmts[sId].S1);
          if BlockTerm = 0 then begin SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf); end;
          if LoopDepth > 0 then LoopDepth := LoopDepth - 1;
          EmitLabel(exitB);
          Exit;
        end;
      end;
      t := ResolveType(InferExprType(Stmts[sId].E1));
      { Class enumerator: GetEnumerator / MoveNext / Current }
      if Types[t].Kind = TY_CLASS then
      begin
        r := FindClassMethodInChain(t, PoolAdd(PChar('getenumerator')), 0);
        if r >= 0 then
        begin
          baseV := EmitExpr(Stmts[sId].E1);
          curV := EmitDirectFuncCall(r, -1, True, baseV.Reg);
          elTy := ResolveType(curV.TyId);
          r2 := FindClassMethodInChain(elTy, PoolAdd(PChar('movenext')), 0);
          condB := FreshBlk(); bodyB := FreshBlk(); exitB := FreshBlk();
          SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
          EmitLabel(condB);
          if r2 >= 0 then
          begin
            pv := EmitCoerce(EmitDirectFuncCall(r2, -1, True, curV.Reg), TID_BOOL);
            SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, pv.Reg); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB)); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB)); SbNl(CurBodyBuf);
          end
          else
          begin
            SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(exitB)); SbNl(CurBodyBuf);
          end;
          if LoopDepth < MAX_LOOPS then begin Loops[LoopDepth].BreakBlk := exitB; Loops[LoopDepth].ContBlk := condB; LoopDepth := LoopDepth + 1; end;
          EmitLabel(bodyB);
          vIdx := FindClassProp(elTy, PoolAdd(PChar('current')));
          if (vIdx >= 0) and (Props[vIdx].ReadOff >= 0) then
          begin
            r := FindRecordField(elTy, Props[vIdx].ReadOff);
            if r >= 0 then
              pv := EmitLoad(EmitPtrOffset(curV.Reg, Fields[r].Offset), Fields[r].TyId, 0)
            else
            begin
              r := FindClassMethodInChain(elTy, Props[vIdx].ReadOff, 0);
              if r >= 0 then pv := EmitDirectFuncCall(r, -1, True, curV.Reg);
            end;
            lv := EmitLValue(varExpr);
            EmitStore(lv.Reg, lv.TyId, pv, lv.AlignOvr);
          end;
          EmitStmt(Stmts[sId].S1);
          if BlockTerm = 0 then begin SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf); end;
          if LoopDepth > 0 then LoopDepth := LoopDepth - 1;
          EmitLabel(exitB);
          Exit;
        end;
      end;
      if Types[t].Kind = TY_SET then
      begin
        baseV := EmitExpr(Stmts[sId].E1);
        curSlot := EmitAlloca(8, 8);
        SbStr(CurBodyBuf, PChar('    store.i64 0, ')); SbReg(CurBodyBuf, curSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
        condB := FreshBlk(); bodyB := FreshBlk(); skipB := FreshBlk(); exitB := FreshBlk();
        SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
        EmitLabel(condB);
        curV := EmitLoad(curSlot, TID_I64, 8);
        cmpReg := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cmpReg); SbStr(CurBodyBuf, PChar(' = cmp_lt_s.i64 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', '));
        if Types[t].SetBytes > 8 then SbInt(CurBodyBuf, Int64(Types[t].SetBytes) * 8) else SbInt(CurBodyBuf, 64);
        SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cmpReg); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(skipB)); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB)); SbNl(CurBodyBuf);
        EmitLabel(skipB);
        stepReg := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, stepReg); SbStr(CurBodyBuf, PChar(' = add.i64 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
        rv.Reg := stepReg; rv.TyId := TID_I64; rv.IsAddr := 0; rv.AlignOvr := 0;
        EmitStore(curSlot, TID_I64, rv, 8);
        if Types[t].SetBytes > 8 then
        begin
          r := FreshReg(); bitReg := FreshReg();
          if UseFpcRt = 1 then
          begin
            EnsureLibcExtern(PChar('fpc_pir_set_in'), PChar('.proc extern @fpc_pir_set_in (%s: ptr, %e: i64) : i32, cc "c"'));
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @fpc_pir_set_in(')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end
          else
          begin
            EnsureLibcExtern(PChar('_SetIn'), PChar('.proc extern @_SetIn (%s: ptr, %o: i32, %n: i32) : i32, cc "c"'));
            pv := EmitCoerce(curV, TID_I32);
            SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = call @_SetIn(')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, pv.Reg); SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, Int64(Types[t].SetBytes)); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
          end;
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, bitReg); SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
        end
        else
        begin
          r := FreshReg(); r2 := FreshReg(); bitReg := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(' = shr.i64 ')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, curV.Reg); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(' = and.i64 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, bitReg); SbStr(CurBodyBuf, PChar(' = cmp_ne.i64 ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
        end;
        SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, bitReg); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB)); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
        if LoopDepth < MAX_LOOPS then begin Loops[LoopDepth].BreakBlk := exitB; Loops[LoopDepth].ContBlk := condB; LoopDepth := LoopDepth + 1; end;
        EmitLabel(bodyB);
        lv := EmitLValue(varExpr);
        EmitStore(lv.Reg, lv.TyId, curV, lv.AlignOvr);
        EmitStmt(Stmts[sId].S1);
        if BlockTerm = 0 then begin SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf); end;
        if LoopDepth > 0 then LoopDepth := LoopDepth - 1;
        EmitLabel(exitB);
        Exit;
      end;

      { Static array, DynArray, or String iteration }
      if Types[t].Kind = TY_ARRAY then
      begin
        baseV := EmitLValue(Stmts[sId].E1);
        elTy := ResolveType(Types[t].ElemTy);
        cntReg := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cntReg); SbStr(CurBodyBuf, PChar(' = const.i64 ')); SbInt(CurBodyBuf, Types[t].ArrLen); SbNl(CurBodyBuf);
      end
      else if Types[t].Kind = TY_DYNARR then
      begin
        baseV := EmitExpr(Stmts[sId].E1);
        elTy := ResolveType(Types[t].ElemTy);
        cntReg := FreshReg();
        if UseFpcRt = 1 then
        begin
          EnsureLibcExtern(PChar('fpc_pir_dynarr_len'), PChar('.proc extern @fpc_pir_dynarr_len (%p: ptr) : i64, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cntReg); SbStr(CurBodyBuf, PChar(' = call @fpc_pir_dynarr_len(')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else
        begin
          EnsureLibcExtern(PChar('_DynArrayLength'), PChar('.proc extern @_DynArrayLength (%p: ptr) : i64, cc "c"'));
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cntReg); SbStr(CurBodyBuf, PChar(' = call @_DynArrayLength(')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end;
      end
      else
      begin
        baseV := EmitExpr(Stmts[sId].E1);
        elTy := TID_U8;
        if UseFpcRt = 1 then
        begin
          baseV := EmitCoerce(baseV, TID_STR);
          EnsureLibcExtern(PChar('fpc_pir_ansi_len'), PChar('.proc extern @fpc_pir_ansi_len (%s: ptr) : i64, cc "c"'));
          cntReg := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cntReg); SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_len(')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else if UseBlaiseRt = 1 then
        begin
          EnsureLibcExtern(PChar('_StringLength'), PChar('.proc extern @_StringLength (%s: ptr) : i64, cc "c"'));
          cntReg := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cntReg); SbStr(CurBodyBuf, PChar(' = call @_StringLength(')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else
        begin
          EnsureLibcExtern(PChar('strlen'), PChar('.proc extern @strlen (%s: ptr) : i64, cc "c"'));
          cntReg := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cntReg); SbStr(CurBodyBuf, PChar(' = call @strlen(')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end;
      end;
      elSz := Types[elTy].Size; if elSz < 1 then elSz := 1;
      curSlot := EmitAlloca(8, 8);
      SbStr(CurBodyBuf, PChar('    store.i64 0, ')); SbReg(CurBodyBuf, curSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      condB := FreshBlk(); bodyB := FreshBlk(); exitB := FreshBlk();
      SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
      EmitLabel(condB);
      curV := EmitLoad(curSlot, TID_I64, 8);
      cmpReg := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cmpReg); SbStr(CurBodyBuf, PChar(' = cmp_lt_s.i64 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, cntReg); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cmpReg); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB)); SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB)); SbNl(CurBodyBuf);
      if LoopDepth < MAX_LOOPS then begin Loops[LoopDepth].BreakBlk := exitB; Loops[LoopDepth].ContBlk := condB; LoopDepth := LoopDepth + 1; end;
      EmitLabel(bodyB);
      if elSz = 1 then offReg := curV.Reg
      else
      begin
        offReg := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, offReg); SbStr(CurBodyBuf, PChar(' = mul.i64 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, elSz); SbNl(CurBodyBuf);
      end;
      elPtr := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, elPtr); SbStr(CurBodyBuf, PChar(' = ptr_add.i64 ')); SbReg(CurBodyBuf, baseV.Reg); SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, offReg); SbNl(CurBodyBuf);
      pv := EmitLoad(elPtr, elTy, 0);
      lv := EmitLValue(varExpr);
      EmitStore(lv.Reg, lv.TyId, pv, lv.AlignOvr);
      stepReg := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, stepReg); SbStr(CurBodyBuf, PChar(' = add.i64 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', 1')); SbNl(CurBodyBuf);
      rv.Reg := stepReg; rv.TyId := TID_I64; rv.IsAddr := 0; rv.AlignOvr := 0;
      EmitStore(curSlot, TID_I64, rv, 8);
      EmitStmt(Stmts[sId].S1);
      if BlockTerm = 0 then begin SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf); end;
      if LoopDepth > 0 then LoopDepth := LoopDepth - 1;
      EmitLabel(exitB);
    end;

    SK_CASE:
    begin
      scrut := EmitExpr(Stmts[sId].E1);
      if (Types[ResolveType(scrut.TyId)].Kind = TY_STR) or (Types[ResolveType(scrut.TyId)].Kind = TY_SHORTSTR) then
      begin
        if UseFpcRt = 1 then
        begin
          scrut := EmitCoerce(scrut, TID_STR);
          EnsureLibcExtern(PChar('fpc_pir_ansi_cmp'), PChar('.proc extern @fpc_pir_ansi_cmp (%a: ptr, %b: ptr) : i32, cc "c"'));
        end
        else if UseBlaiseRt = 1 then
          EnsureLibcExtern(PChar('_StringEquals'), PChar('.proc extern @_StringEquals (%a: ptr, %b: ptr) : i32, cc "c"'))
        else
          EnsureLibcExtern(PChar('strcmp'), PChar('.proc extern @strcmp (%a: ptr, %b: ptr) : i32, cc "c"'));
        endB := FreshBlk();
        arm := Stmts[sId].S1;
        while arm >= 0 do
        begin
          bodyB := FreshBlk();
          nextB := FreshBlk();
          pat := CaseArms[arm].FirstPat;
          while pat >= 0 do
          begin
            pv := EmitExpr(CasePats[pat].LoExpr);
            r := FreshReg(); r2 := FreshReg();
            if CasePats[pat].Next >= 0 then chkNext := FreshBlk() else chkNext := nextB;
            if UseFpcRt = 1 then
            begin
              pv := EmitCoerce(pv, TID_STR);
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = call @fpc_pir_ansi_cmp(')); SbReg(CurBodyBuf, scrut.Reg);
              SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, pv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
              SbStr(CurBodyBuf, PChar(' = cmp_eq.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
            end
            else if UseBlaiseRt = 1 then
            begin
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = call @_StringEquals(')); SbReg(CurBodyBuf, scrut.Reg);
              SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, pv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
              SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
            end
            else
            begin
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
              SbStr(CurBodyBuf, PChar(' = call @strcmp(')); SbReg(CurBodyBuf, scrut.Reg);
              SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, pv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
              SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
              SbStr(CurBodyBuf, PChar(' = cmp_eq.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
            end;
            SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, r2);
            SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB));
            SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(chkNext)); SbNl(CurBodyBuf);
            if CasePats[pat].Next >= 0 then EmitLabel(chkNext);
            pat := CasePats[pat].Next;
          end;
          EmitLabel(bodyB);
          EmitStmt(CaseArms[arm].BodyStmt);
          if BlockTerm = 0 then
          begin
            SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
          end;
          EmitLabel(nextB);
          arm := CaseArms[arm].Next;
        end;
        if Stmts[sId].S2 >= 0 then EmitStmt(Stmts[sId].S2);
        if BlockTerm = 0 then
        begin
          SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
        end;
        EmitLabel(endB);
        Exit;
      end;

      { Integer / Enum switch.i64 }
      rv := EmitCoerce(scrut, TID_I64);
      defB := FreshBlk();
      endB := FreshBlk();
      nArms := 0;
      arm := Stmts[sId].S1;
      while (arm >= 0) and (nArms < 128) do
      begin
        armBlks[nArms] := FreshBlk();
        nArms := nArms + 1;
        arm := CaseArms[arm].Next;
      end;

      SbStr(CurBodyBuf, PChar('    switch.i64 ')); SbReg(CurBodyBuf, rv.Reg);
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(defB));
      SbNl(CurBodyBuf);
      i := 0;
      arm := Stmts[sId].S1;
      while (arm >= 0) and (i < nArms) do
      begin
        pat := CaseArms[arm].FirstPat;
        while pat >= 0 do
        begin
          if CasePats[pat].HiExpr < 0 then
          begin
            cv := EvalConstInt(CasePats[pat].LoExpr);
            SbStr(CurBodyBuf, PChar('        .case ')); SbInt(CurBodyBuf, cv);
            SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(armBlks[i]));
            SbNl(CurBodyBuf);
          end
          else
          begin
            loC := EvalConstInt(CasePats[pat].LoExpr);
            hiC := EvalConstInt(CasePats[pat].HiExpr);
            SbStr(CurBodyBuf, PChar('        .range_s ')); SbInt(CurBodyBuf, loC);
            SbStr(CurBodyBuf, PChar(', ')); SbInt(CurBodyBuf, hiC);
            SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(armBlks[i]));
            SbNl(CurBodyBuf);
          end;
          pat := CasePats[pat].Next;
        end;
        i := i + 1;
        arm := CaseArms[arm].Next;
      end;
      SbStr(CurBodyBuf, PChar('    .endswitch')); SbNl(CurBodyBuf);

      i := 0;
      arm := Stmts[sId].S1;
      while (arm >= 0) and (i < nArms) do
      begin
        EmitLabel(armBlks[i]);
        EmitStmt(CaseArms[arm].BodyStmt);
        if BlockTerm = 0 then
        begin
          SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
        end;
        i := i + 1;
        arm := CaseArms[arm].Next;
      end;

      EmitLabel(defB);
      if Stmts[sId].S2 >= 0 then EmitStmt(Stmts[sId].S2);
      if BlockTerm = 0 then
      begin
        SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
      end;
      EmitLabel(endB);
    end;

    SK_BREAK:
    begin
      if LoopDepth = 0 then FatalLine(Stmts[sId].Line, PChar('break outside loop'));
      SbStr(CurBodyBuf, PChar('    jmp L'));
      SbInt(CurBodyBuf, Int64(Loops[LoopDepth - 1].BreakBlk));
      SbNl(CurBodyBuf);
      BlockTerm := 1;
    end;

    SK_CONTINUE:
    begin
      if LoopDepth = 0 then FatalLine(Stmts[sId].Line, PChar('continue outside loop'));
      SbStr(CurBodyBuf, PChar('    jmp L'));
      SbInt(CurBodyBuf, Int64(Loops[LoopDepth - 1].ContBlk));
      SbNl(CurBodyBuf);
      BlockTerm := 1;
    end;

    SK_TRY_FIN:
    begin
      EnsureLibcExtern(PChar('_PushExcFrame'), PChar('.proc extern @_PushExcFrame (%f: ptr) : void, cc "c"'));
      EnsureLibcExtern(PChar('_PopExcFrame'), PChar('.proc extern @_PopExcFrame () : void, cc "c"'));
      EnsureLibcExtern(PChar('__pir_setjmp'), PChar('.proc extern @__pir_setjmp (%buf: ptr) : i32, cc "c", returns_twice'));
      EnsureLibcExtern(PChar('_Reraise'), PChar('.proc extern @_Reraise (%o: ptr) : void, cc "c", noreturn'));
      curSlot := EmitAlloca(512, 16);
      hiSlot := EmitAlloca(4, 4);
      SbStr(CurBodyBuf, PChar('    store.i32 0, ')); SbReg(CurBodyBuf, hiSlot); SbStr(CurBodyBuf, PChar(', align 4')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    call @_PushExcFrame(')); SbReg(CurBodyBuf, curSlot); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      r := FreshReg(); cmpReg := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @__pir_setjmp(')); SbReg(CurBodyBuf, curSlot); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cmpReg);
      SbStr(CurBodyBuf, PChar(' = cmp_eq.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
      bodyB := FreshBlk(); elseB := FreshBlk(); condB := FreshBlk(); exitB := FreshBlk(); endB := FreshBlk();
      SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cmpReg);
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB));
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(elseB)); SbNl(CurBodyBuf);

      if TryDepth < 32 then begin TryFinStmts[TryDepth] := Stmts[sId].S2; TryDepth := TryDepth + 1; end;
      EmitLabel(bodyB);
      EmitStmt(Stmts[sId].S1);
      if TryDepth > 0 then TryDepth := TryDepth - 1;
      if BlockTerm = 0 then
      begin
        SbStr(CurBodyBuf, PChar('    call @_PopExcFrame()')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);
      end;

      EmitLabel(elseB);
      SbStr(CurBodyBuf, PChar('    store.i32 1, ')); SbReg(CurBodyBuf, hiSlot); SbStr(CurBodyBuf, PChar(', align 4')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(condB)); SbNl(CurBodyBuf);

      EmitLabel(condB);
      EmitStmt(Stmts[sId].S2);
      if BlockTerm = 0 then
      begin
        curV := EmitLoad(hiSlot, TID_I32, 4);
        r2 := FreshReg();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, curV.Reg); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(exitB));
        SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);

        EmitLabel(exitB);
        pv := EmitLoad(EmitPtrOffset(curSlot, 384), TID_PTR_VOID, 8);
        SbStr(CurBodyBuf, PChar('    call @_Reraise(')); SbReg(CurBodyBuf, pv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    unreachable')); SbNl(CurBodyBuf);
        BlockTerm := 1;

        EmitLabel(endB);
      end;
    end;

    SK_TRY_EXC:
    begin
      EnsureLibcExtern(PChar('_PushExcFrame'), PChar('.proc extern @_PushExcFrame (%f: ptr) : void, cc "c"'));
      EnsureLibcExtern(PChar('_PopExcFrame'), PChar('.proc extern @_PopExcFrame () : void, cc "c"'));
      EnsureLibcExtern(PChar('__pir_setjmp'), PChar('.proc extern @__pir_setjmp (%buf: ptr) : i32, cc "c", returns_twice'));
      EnsureLibcExtern(PChar('_Reraise'), PChar('.proc extern @_Reraise (%o: ptr) : void, cc "c", noreturn'));
      EnsureLibcExtern(PChar('_IsInstance'), PChar('.proc extern @_IsInstance (%o: ptr, %ti: ptr) : i32, cc "c"'));
      curSlot := EmitAlloca(512, 16);
      SbStr(CurBodyBuf, PChar('    call @_PushExcFrame(')); SbReg(CurBodyBuf, curSlot); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      r := FreshReg(); cmpReg := FreshReg();
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
      SbStr(CurBodyBuf, PChar(' = call @__pir_setjmp(')); SbReg(CurBodyBuf, curSlot); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
      SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cmpReg);
      SbStr(CurBodyBuf, PChar(' = cmp_eq.i32 ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
      bodyB := FreshBlk(); elseB := FreshBlk(); endB := FreshBlk();
      SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cmpReg);
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(bodyB));
      SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(elseB)); SbNl(CurBodyBuf);

      if TryDepth < 32 then begin TryFinStmts[TryDepth] := -1; TryDepth := TryDepth + 1; end;
      EmitLabel(bodyB);
      EmitStmt(Stmts[sId].S1);
      if TryDepth > 0 then TryDepth := TryDepth - 1;
      if BlockTerm = 0 then
      begin
        SbStr(CurBodyBuf, PChar('    call @_PopExcFrame()')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
      end;

      EmitLabel(elseB);
      pv := EmitLoad(EmitPtrOffset(curSlot, 384), TID_PTR_VOID, 8);
      vIdx := CurExcReg;
      CurExcReg := pv.Reg;

      arm := Stmts[sId].S2;
      while arm >= 0 do
      begin
        t := ResolveType(Stmts[arm].Flag);
        r := FreshReg(); r2 := FreshReg(); cmpReg := FreshReg();
        condB := FreshBlk(); nextB := FreshBlk();
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r);
        if UseFpcRt = 1 then
        begin
          SbStr(CurBodyBuf, PChar(' = addr @vtable_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
        end
        else
        begin
          SbStr(CurBodyBuf, PChar(' = addr @typeinfo_')); SbInt(CurBodyBuf, Int64(t)); SbNl(CurBodyBuf);
        end;
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, r2);
        SbStr(CurBodyBuf, PChar(' = call @_IsInstance(')); SbReg(CurBodyBuf, pv.Reg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, r); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, cmpReg);
        SbStr(CurBodyBuf, PChar(' = cmp_ne.i32 ')); SbReg(CurBodyBuf, r2); SbStr(CurBodyBuf, PChar(', 0')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    br ')); SbReg(CurBodyBuf, cmpReg);
        SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(condB));
        SbStr(CurBodyBuf, PChar(', L')); SbInt(CurBodyBuf, Int64(nextB)); SbNl(CurBodyBuf);

        EmitLabel(condB);
        i := SymCount;
        if Stmts[arm].NameOff >= 0 then
        begin
          slot := EmitAlloca(8, 8);
          SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, pv.Reg);
          SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, slot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
          if SymCount < MAX_SYMS then
          begin
            Syms[SymCount].NameOff := Stmts[arm].NameOff;
            Syms[SymCount].Kind := SYMK_LOCAL;
            Syms[SymCount].TyId := t;
            Syms[SymCount].SlotReg := slot;
            Syms[SymCount].ByRef := 0;
            Syms[SymCount].GlobalIdx := -1;
            SymCount := SymCount + 1;
          end;
        end;
        EmitStmt(Stmts[arm].S1);
        SymCount := i;
        if BlockTerm = 0 then
        begin
          SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
        end;
        EmitLabel(nextB);
        arm := Stmts[arm].Next;
      end;

      if Stmts[sId].E1 >= 0 then
      begin
        EmitStmt(Stmts[sId].E1);
        if BlockTerm = 0 then
        begin
          SbStr(CurBodyBuf, PChar('    jmp L')); SbInt(CurBodyBuf, Int64(endB)); SbNl(CurBodyBuf);
        end;
      end
      else
      begin
        SbStr(CurBodyBuf, PChar('    call @_Reraise(')); SbReg(CurBodyBuf, pv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    unreachable')); SbNl(CurBodyBuf);
        BlockTerm := 1;
      end;

      CurExcReg := vIdx;
      EmitLabel(endB);
    end;

    SK_RAISE:
    begin
      if Stmts[sId].E1 >= 0 then
      begin
        EnsureLibcExtern(PChar('_Raise'), PChar('.proc extern @_Raise (%o: ptr) : void, cc "c", noreturn'));
        rv := EmitExpr(Stmts[sId].E1);
        SbStr(CurBodyBuf, PChar('    call @_Raise(')); SbReg(CurBodyBuf, rv.Reg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        SbStr(CurBodyBuf, PChar('    unreachable')); SbNl(CurBodyBuf);
        BlockTerm := 1;
      end
      else
      begin
        EnsureLibcExtern(PChar('_Reraise'), PChar('.proc extern @_Reraise (%o: ptr) : void, cc "c", noreturn'));
        if CurExcReg >= 0 then
        begin
          SbStr(CurBodyBuf, PChar('    call @_Reraise(')); SbReg(CurBodyBuf, CurExcReg); SbStr(CurBodyBuf, PChar(')')); SbNl(CurBodyBuf);
        end
        else
        begin
          SbStr(CurBodyBuf, PChar('    call @_Reraise(null)')); SbNl(CurBodyBuf);
        end;
        SbStr(CurBodyBuf, PChar('    unreachable')); SbNl(CurBodyBuf);
        BlockTerm := 1;
      end;
    end;

    SK_WITH:
    begin
      t := ResolveType(InferExprType(Stmts[sId].E1));
      if Types[t].Kind = TY_CLASS then
        rv := EmitExpr(Stmts[sId].E1)
      else if (Exprs[Stmts[sId].E1].Kind = EK_IDENT) or (Exprs[Stmts[sId].E1].Kind = EK_FIELD) or
              (Exprs[Stmts[sId].E1].Kind = EK_INDEX) or (Exprs[Stmts[sId].E1].Kind = EK_DEREF) then
        rv := EmitLValue(Stmts[sId].E1)
      else
        rv := EmitExpr(Stmts[sId].E1);
      t := ResolveType(rv.TyId);
      if (Types[t].Kind = TY_PTR) and (Types[t].ElemTy >= 0) then
        t := ResolveType(Types[t].ElemTy);
      slot := EmitAlloca(8, 8);
      SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, rv.Reg);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, slot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      if WithCount < 16 then
      begin
        WithSlot[WithCount] := slot;
        WithTy[WithCount] := t;
        WithCount := WithCount + 1;
        EmitStmt(Stmts[sId].S1);
        WithCount := WithCount - 1;
      end
      else
        EmitStmt(Stmts[sId].S1);
    end;

    SK_LABEL:
    begin
      if BlockTerm = 0 then
      begin
        SbStr(CurBodyBuf, PChar('    jmp L_u_'));
        SbInt(CurBodyBuf, Int64(CurFuncIdx)); SbChar(CurBodyBuf, 95);
        if Stmts[sId].Flag >= 0 then SbInt(CurBodyBuf, Int64(Stmts[sId].Flag))
        else SbStr(CurBodyBuf, PoolAt(Stmts[sId].NameOff));
        SbNl(CurBodyBuf);
      end;
      SbStr(CurBodyBuf, PChar('L_u_'));
      SbInt(CurBodyBuf, Int64(CurFuncIdx)); SbChar(CurBodyBuf, 95);
      if Stmts[sId].Flag >= 0 then SbInt(CurBodyBuf, Int64(Stmts[sId].Flag))
      else SbStr(CurBodyBuf, PoolAt(Stmts[sId].NameOff));
      SbChar(CurBodyBuf, 58); SbNl(CurBodyBuf);
      BlockTerm := 0;
      EmitStmt(Stmts[sId].S1);
    end;

    SK_GOTO:
    begin
      SbStr(CurBodyBuf, PChar('    jmp L_u_'));
      SbInt(CurBodyBuf, Int64(CurFuncIdx)); SbChar(CurBodyBuf, 95);
      if Stmts[sId].Flag >= 0 then SbInt(CurBodyBuf, Int64(Stmts[sId].Flag))
      else SbStr(CurBodyBuf, PoolAt(Stmts[sId].NameOff));
      SbNl(CurBodyBuf);
      BlockTerm := 1;
    end;

    SK_EXIT:
    begin
      if Stmts[sId].E1 >= 0 then
        rv := EmitExpr(Stmts[sId].E1)
      else
      begin
        rv.Reg := 0; rv.TyId := TID_VOID; rv.IsAddr := 0; rv.AlignOvr := 0;
      end;
      if TryDepth > 0 then
      begin
        EnsureLibcExtern(PChar('_PopExcFrame'), PChar('.proc extern @_PopExcFrame () : void, cc "c"'));
        i := TryDepth;
        TryDepth := 0;
        for vIdx := i - 1 downto 0 do
        begin
          SbStr(CurBodyBuf, PChar('    call @_PopExcFrame()')); SbNl(CurBodyBuf);
          if TryFinStmts[vIdx] >= 0 then EmitStmt(TryFinStmts[vIdx]);
        end;
        TryDepth := i;
      end;
      if Stmts[sId].E1 >= 0 then
        EmitReturnVal(True, rv)
      else
        EmitReturnVal(False, rv);
    end;
  else
    begin end;
  end;
end;

{ ========================================================================= }
{ Top-Level Module & Function Emission                                      }
{ ========================================================================= }

procedure ZeroInitSlot(slotReg, tyId: Int32);
var
  t: Int32;
  al, sz: Int64;
begin
  t := ResolveType(tyId);
  al := Types[t].Align;
  if al < 1 then al := 1;
  if IsAggType(t) then
  begin
    sz := Types[t].Size;
    if sz > 0 then
    begin
      SbStr(CurBodyBuf, PChar('    memset ')); SbReg(CurBodyBuf, slotReg);
      SbStr(CurBodyBuf, PChar(', 0, ')); SbInt(CurBodyBuf, sz);
      SbStr(CurBodyBuf, PChar(', align ')); SbInt(CurBodyBuf, al); SbNl(CurBodyBuf);
    end;
  end
  else if IsPtrLike(t) then
  begin
    SbStr(CurBodyBuf, PChar('    store.ptr null, ')); SbReg(CurBodyBuf, slotReg);
    SbStr(CurBodyBuf, PChar(', align ')); SbInt(CurBodyBuf, al); SbNl(CurBodyBuf);
  end
  else if IsFloatType(t) then
  begin
    SbStr(CurBodyBuf, PChar('    store.')); SbStr(CurBodyBuf, PirTypeName(t));
    SbStr(CurBodyBuf, PChar(' 0.0, ')); SbReg(CurBodyBuf, slotReg);
    SbStr(CurBodyBuf, PChar(', align ')); SbInt(CurBodyBuf, al); SbNl(CurBodyBuf);
  end
  else
  begin
    SbStr(CurBodyBuf, PChar('    store.')); SbStr(CurBodyBuf, PirTypeName(t));
    SbStr(CurBodyBuf, PChar(' 0, ')); SbReg(CurBodyBuf, slotReg);
    SbStr(CurBodyBuf, PChar(', align ')); SbInt(CurBodyBuf, al); SbNl(CurBodyBuf);
  end;
end;

procedure PushLocalSym(nameOff, kind, tyId, slotReg, byRef: Int32);
begin
  if SymCount >= MAX_SYMS then Fatal(PChar('too many local symbols'));
  Syms[SymCount].NameOff := nameOff;
  Syms[SymCount].Kind := kind;
  Syms[SymCount].TyId := tyId;
  Syms[SymCount].SlotReg := slotReg;
  Syms[SymCount].ByRef := byRef;
  Syms[SymCount].GlobalIdx := -1;
  SymCount := SymCount + 1;
end;

procedure EmitExternDecls;
var
  i, j, p, pidx, pty, retTy: Int32;
  lname: PChar;
begin
  for i := 0 to FuncCount - 1 do
  begin
    if Funcs[i].IsExtern = 0 then Continue;
    lname := PoolAt(Funcs[i].LinkOff);
    if HasExtern(lname) then Continue;
    MarkExtern(lname);

    SbStr(ExternsBuf, PChar('.proc extern @'));
    SbStr(ExternsBuf, lname);
    SbStr(ExternsBuf, PChar(' ('));
    pidx := 0;
    p := Funcs[i].FirstParam;
    while p >= 0 do
    begin
      if pidx > 0 then SbStr(ExternsBuf, PChar(', '));
      SbStr(ExternsBuf, PChar('%p'));
      SbInt(ExternsBuf, Int64(pidx));
      SbStr(ExternsBuf, PChar(': '));
      pty := ResolveType(Params[p].TyId);
      if (Params[p].ByRef = 1) or IsAggType(pty) then
        SbStr(ExternsBuf, PChar('ptr'))
      else
        SbStr(ExternsBuf, PirTypeName(pty));
      pidx := pidx + 1;
      p := Params[p].Next;
    end;
    if Funcs[i].IsVarargs = 1 then
    begin
      if pidx > 0 then SbStr(ExternsBuf, PChar(', '));
      SbStr(ExternsBuf, PChar('...'));
    end;
    retTy := ResolveType(Funcs[i].RetTy);
    if Types[retTy].Kind = TY_VOID then
    begin
      for j := i + 1 to FuncCount - 1 do
      begin
        if (Funcs[j].IsExtern = 1) and StrEq(PoolAt(Funcs[j].LinkOff), lname) then
        begin
          if Types[ResolveType(Funcs[j].RetTy)].Kind <> TY_VOID then
          begin
            retTy := ResolveType(Funcs[j].RetTy);
            Break;
          end;
        end;
      end;
    end;
    if StrEq(lname, PChar('memset')) or StrEq(lname, PChar('memcpy')) or StrEq(lname, PChar('memmove')) then
      retTy := TID_PTR_VOID;
    SbStr(ExternsBuf, PChar(') : '));
    SbStr(ExternsBuf, PirTypeName(retTy));
    SbStr(ExternsBuf, PChar(', cc "c"'));
    SbNl(ExternsBuf);
  end;
end;

function EvalConstStr(eId: Int32; var sb: TStrBuf): Boolean;
var
  cId, a: Int32;
  v64: Int64;
begin
  if eId < 0 then Exit(False);
  case Exprs[eId].Kind of
    EK_STR:
    begin
      if (Exprs[eId].TextOff >= 0) and (Exprs[eId].IVal > 0) then
        SbStrN(sb, PoolAt(Exprs[eId].TextOff), Exprs[eId].IVal);
      Exit(True);
    end;
    EK_IDENT:
    begin
      cId := LookupConst(Exprs[eId].CanonOff);
      if cId >= 0 then
      begin
        ResolveConst(cId);
        if Consts[cId].ValKind = 2 then
        begin
          if (Consts[cId].StrOff >= 0) and (Consts[cId].StrLen > 0) then
            SbStrN(sb, PoolAt(Consts[cId].StrOff), Int64(Consts[cId].StrLen));
          Exit(True);
        end;
      end;
      Exit(False);
    end;
    EK_FIELD:
    begin
      cId := LookupConst(Exprs[eId].CanonOff);
      if cId >= 0 then
      begin
        ResolveConst(cId);
        if Consts[cId].ValKind = 2 then
        begin
          if (Consts[cId].StrOff >= 0) and (Consts[cId].StrLen > 0) then
            SbStrN(sb, PoolAt(Consts[cId].StrOff), Int64(Consts[cId].StrLen));
          Exit(True);
        end;
      end;
      Exit(False);
    end;
    EK_BINOP:
    begin
      if Exprs[eId].Op = BOP_ADD then
      begin
        if EvalConstStr(Exprs[eId].A, sb) then
        begin
          EvalConstStr(Exprs[eId].B, sb);
          Exit(True);
        end;
      end;
      Exit(False);
    end;
    EK_CALL:
    begin
      a := Exprs[eId].A;
      if (a >= 0) and (Exprs[a].Kind = EK_IDENT) and (Exprs[eId].B >= 0) then
      begin
        if OffEqStr(Exprs[a].CanonOff, PChar('chr')) then
        begin
          v64 := EvalConstInt(Exprs[eId].B);
          SbChar(sb, Byte(v64 and 255));
          Exit(True);
        end;
        if OffEqStr(Exprs[a].CanonOff, PChar('pchar')) or OffEqStr(Exprs[a].CanonOff, PChar('pansichar')) or
           OffEqStr(Exprs[a].CanonOff, PChar('ansistring')) or OffEqStr(Exprs[a].CanonOff, PChar('shortstring')) then
          Exit(EvalConstStr(Exprs[eId].B, sb));
      end;
      Exit(False);
    end;
  end;
  Result := False;
end;

procedure PreInternConstExpr(tyId, eId: Int32);
var
  t, elTy, it, f, off: Int32;
  sb: TStrBuf;
begin
  if (eId < 0) or (tyId < 0) then Exit;
  t := ResolveType(tyId);
  case Types[t].Kind of
    TY_ARRAY:
    begin
      elTy := ResolveType(Types[t].ElemTy);
      if Exprs[eId].Kind = EK_PAREN_LIT then
      begin
        it := Exprs[eId].B;
        while it >= 0 do
        begin
          PreInternConstExpr(elTy, it);
          it := Exprs[it].Next;
        end;
      end;
    end;
    TY_RECORD, TY_OBJECT:
    begin
      if Exprs[eId].Kind = EK_REC_LIT then
      begin
        it := Exprs[eId].B;
        while it >= 0 do
        begin
          f := FindRecordField(t, Exprs[it].CanonOff);
          if f >= 0 then PreInternConstExpr(Fields[f].TyId, Exprs[it].A);
          it := Exprs[it].Next;
        end;
      end;
    end;
    TY_STR, TY_PTR:
    begin
      SbInit(sb);
      if EvalConstStr(eId, sb) then
      begin
        if (sb.Len > 0) or (Types[t].Kind = TY_PTR) then
        begin
          off := PoolAddN(sb.Data, sb.Len);
          InternStrLitN(off, sb.Len);
        end;
      end;
      FreeMem(Pointer(sb.Data));
    end;
  end;
end;

procedure EvalConstSetBits(eId: Int32; bits: PChar);
var
  it, cId, i: Int32;
  lo, hi, v: Int64;
  subB: array[0..31] of Byte;
begin
  if eId < 0 then Exit;
  case Exprs[eId].Kind of
    EK_BRACKET_LIT:
    begin
      it := Exprs[eId].B;
      while it >= 0 do
      begin
        if Exprs[it].Kind = EK_RANGE then
        begin
          lo := EvalConstInt(Exprs[it].A);
          hi := EvalConstInt(Exprs[it].B);
          if lo < 0 then lo := 0;
          if hi > 255 then hi := 255;
          v := lo;
          while v <= hi do
          begin
            bits[v shr 3] := bits[v shr 3] or Byte(1 shl (v and 7));
            v := v + 1;
          end;
        end
        else
        begin
          v := EvalConstInt(it);
          if (v >= 0) and (v <= 255) then
            bits[v shr 3] := bits[v shr 3] or Byte(1 shl (v and 7));
        end;
        it := Exprs[it].Next;
      end;
    end;
    EK_BINOP:
    begin
      if Exprs[eId].Op = BOP_ADD then
      begin
        EvalConstSetBits(Exprs[eId].A, bits);
        EvalConstSetBits(Exprs[eId].B, bits);
      end
      else if Exprs[eId].Op = BOP_SUB then
      begin
        EvalConstSetBits(Exprs[eId].A, bits);
        for i := 0 to 31 do subB[i] := 0;
        EvalConstSetBits(Exprs[eId].B, PChar(@subB[0]));
        for i := 0 to 31 do bits[i] := bits[i] and (not subB[i]);
      end
      else if Exprs[eId].Op = BOP_MUL then
      begin
        EvalConstSetBits(Exprs[eId].A, bits);
        for i := 0 to 31 do subB[i] := 0;
        EvalConstSetBits(Exprs[eId].B, PChar(@subB[0]));
        for i := 0 to 31 do bits[i] := bits[i] and subB[i];
      end
      else if Exprs[eId].Op = BOP_SYMDIF then
      begin
        EvalConstSetBits(Exprs[eId].A, bits);
        for i := 0 to 31 do subB[i] := 0;
        EvalConstSetBits(Exprs[eId].B, PChar(@subB[0]));
        for i := 0 to 31 do bits[i] := bits[i] xor subB[i];
      end;
    end;
    EK_IDENT, EK_FIELD:
    begin
      cId := LookupConst(Exprs[eId].CanonOff);
      if (cId >= 0) and (Consts[cId].ExprId >= 0) then
        EvalConstSetBits(Consts[cId].ExprId, bits);
    end;
  end;
end;

procedure EmitEscapedBytes(var sb: TStrBuf; s: PChar; slen: Int64);
var
  k: Int64;
  c: Byte;
  hex: array[0..7] of Byte;
begin
  for k := 0 to slen - 1 do
  begin
    c := s[k];
    if c = 10 then SbStr(sb, PChar('\n'))
    else if c = 13 then SbStr(sb, PChar('\r'))
    else if c = 9 then SbStr(sb, PChar('\t'))
    else if c = 92 then SbStr(sb, PChar('\\'))
    else if c = 34 then SbStr(sb, PChar('\"'))
    else if (c < 32) or (c >= 127) then
    begin
      c_snprintf(PChar(@hex[0]), 8, PChar('\x%02x'), Int32(c));
      SbStr(sb, PChar(@hex[0]));
    end
    else
      SbChar(sb, c);
  end;
end;

procedure EmitStaticConstData(tyId, eId: Int32);
var
  t, elTy, it, f, bestF, bestItem, symId, off, fnIdx, gIdx, cId, clsTy, i, j: Int32;
  sz, curOff, minOff, emitted, v64, maxL, cpLen, w64: Int64;
  bits: array[0..31] of Byte;
  sb: TStrBuf;
  ok: Boolean;
begin
  t := ResolveType(tyId);
  ComputeLayout(t);
  sz := Types[t].Size;
  if sz < 1 then Exit;
  if eId < 0 then
  begin
    SbStr(DataBuf, PChar('    .zero ')); SbInt(DataBuf, sz); SbNl(DataBuf);
    Exit;
  end;

  case Types[t].Kind of
    TY_SHORTSTR:
    begin
      maxL := Int64(Types[t].ElemTy);
      if maxL < 1 then maxL := 255;
      SbInit(sb);
      ok := EvalConstStr(eId, sb);
      if ok then
      begin
        cpLen := sb.Len;
        if cpLen > maxL then cpLen := maxL;
        SbStr(DataBuf, PChar('    .i8 ')); SbInt(DataBuf, cpLen); SbNl(DataBuf);
        if cpLen > 0 then
        begin
          SbStr(DataBuf, PChar('    .bytes "'));
          EmitEscapedBytes(DataBuf, sb.Data, cpLen);
          SbChar(DataBuf, 34); SbNl(DataBuf);
        end;
        if maxL > cpLen then
        begin
          SbStr(DataBuf, PChar('    .zero ')); SbInt(DataBuf, maxL - cpLen); SbNl(DataBuf);
        end;
      end
      else
      begin
        SbStr(DataBuf, PChar('    .zero ')); SbInt(DataBuf, sz); SbNl(DataBuf);
      end;
      FreeMem(Pointer(sb.Data));
      Exit;
    end;

    TY_ARRAY:
    begin
      elTy := ResolveType(Types[t].ElemTy);
      ComputeLayout(elTy);
      if Exprs[eId].Kind = EK_PAREN_LIT then
      begin
        emitted := 0;
        it := Exprs[eId].B;
        while (it >= 0) and (emitted < Types[t].ArrLen) do
        begin
          EmitStaticConstData(elTy, it);
          emitted := emitted + 1;
          it := Exprs[it].Next;
        end;
        if emitted < Types[t].ArrLen then
        begin
          SbStr(DataBuf, PChar('    .zero '));
          SbInt(DataBuf, (Types[t].ArrLen - emitted) * Types[elTy].Size);
          SbNl(DataBuf);
        end;
        Exit;
      end;
      if (Types[elTy].Kind = TY_U8) then
      begin
        SbInit(sb);
        ok := EvalConstStr(eId, sb);
        if ok then
        begin
          cpLen := sb.Len;
          if cpLen > sz then cpLen := sz;
          if cpLen > 0 then
          begin
            SbStr(DataBuf, PChar('    .bytes "'));
            EmitEscapedBytes(DataBuf, sb.Data, cpLen);
            SbChar(DataBuf, 34); SbNl(DataBuf);
          end;
          if sz > cpLen then
          begin
            SbStr(DataBuf, PChar('    .zero ')); SbInt(DataBuf, sz - cpLen); SbNl(DataBuf);
          end;
          FreeMem(Pointer(sb.Data));
          Exit;
        end;
        FreeMem(Pointer(sb.Data));
      end;
      SbStr(DataBuf, PChar('    .zero ')); SbInt(DataBuf, sz); SbNl(DataBuf);
      Exit;
    end;

    TY_RECORD, TY_OBJECT:
    begin
      if Exprs[eId].Kind = EK_REC_LIT then
      begin
        curOff := 0;
        while curOff < sz do
        begin
          { Find specified field with smallest Offset >= curOff }
          bestF := -1; bestItem := -1; minOff := sz + 1;
          it := Exprs[eId].B;
          while it >= 0 do
          begin
            f := FindRecordField(t, Exprs[it].CanonOff);
            if (f >= 0) and (Fields[f].Offset >= curOff) and (Fields[f].Offset < minOff) then
            begin
              minOff := Fields[f].Offset;
              bestF := f;
              bestItem := it;
            end;
            it := Exprs[it].Next;
          end;
          if bestF < 0 then Break;
          if minOff > curOff then
          begin
            SbStr(DataBuf, PChar('    .zero ')); SbInt(DataBuf, minOff - curOff); SbNl(DataBuf);
            curOff := minOff;
          end;
          elTy := ResolveType(Fields[bestF].TyId);
          ComputeLayout(elTy);
          EmitStaticConstData(elTy, Exprs[bestItem].A);
          curOff := curOff + Types[elTy].Size;
        end;
        if curOff < sz then
        begin
          SbStr(DataBuf, PChar('    .zero ')); SbInt(DataBuf, sz - curOff); SbNl(DataBuf);
        end;
        Exit;
      end;
      SbStr(DataBuf, PChar('    .zero ')); SbInt(DataBuf, sz); SbNl(DataBuf);
      Exit;
    end;

    TY_SET:
    begin
      for i := 0 to 31 do bits[i] := 0;
      EvalConstSetBits(eId, PChar(@bits[0]));
      if Types[t].SetBytes <= 8 then
      begin
        w64 := 0;
        for j := 7 downto 0 do w64 := (w64 shl 8) or Int64(bits[j]);
        SbStr(DataBuf, PChar('    .i64 ')); SbInt(DataBuf, w64); SbNl(DataBuf);
      end
      else
      begin
        for i := 0 to (Types[t].SetBytes div 8) - 1 do
        begin
          w64 := 0;
          for j := 7 downto 0 do w64 := (w64 shl 8) or Int64(bits[i * 8 + j]);
          SbStr(DataBuf, PChar('    .i64 ')); SbInt(DataBuf, w64); SbNl(DataBuf);
        end;
      end;
      Exit;
    end;

    TY_STR, TY_PTR, TY_FUNCPTR, TY_CLASSREF, TY_CLASS, TY_DYNARR:
    begin
      if Exprs[eId].Kind = EK_NIL then
      begin
        SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
        Exit;
      end;
      if (Types[t].Kind = TY_STR) or (Types[t].Kind = TY_PTR) then
      begin
        SbInit(sb);
        ok := EvalConstStr(eId, sb);
        if ok then
        begin
          if (sb.Len = 0) and (Types[t].Kind = TY_STR) then
          begin
            SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
          end
          else
          begin
            off := PoolAddN(sb.Data, sb.Len);
            symId := InternStrLitN(off, sb.Len);
            SbStr(DataBuf, PChar('    .ptr @__str_')); SbInt(DataBuf, Int64(symId));
            if (UseBlaiseRt = 1) or (UseFpcRt = 1) then SbStr(DataBuf, PChar(' + 24'));
            SbNl(DataBuf);
          end;
          FreeMem(Pointer(sb.Data));
          Exit;
        end;
        FreeMem(Pointer(sb.Data));
      end;
      if Exprs[eId].Kind = EK_ADDROF then
      begin
        if Exprs[Exprs[eId].A].Kind = EK_FIELD then
        begin
          if Exprs[Exprs[Exprs[eId].A].A].Kind = EK_IDENT then
          begin
            clsTy := LookupTypeByName(Exprs[Exprs[Exprs[eId].A].A].CanonOff);
            if (clsTy >= 0) and ((Types[clsTy].Kind = TY_CLASS) or (Types[clsTy].Kind = TY_RECORD) or (Types[clsTy].Kind = TY_OBJECT)) then
            begin
              fnIdx := FindClassMethodInChain(clsTy, Exprs[Exprs[eId].A].CanonOff, -1);
              if fnIdx >= 0 then
              begin
                SbStr(DataBuf, PChar('    .ptr @'));
                if Funcs[fnIdx].IsExtern = 1 then SbStr(DataBuf, PoolAt(Funcs[fnIdx].LinkOff))
                else SbStr(DataBuf, PoolAt(Funcs[fnIdx].EmitNameOff));
                SbNl(DataBuf);
                Exit;
              end;
            end;
            fnIdx := FindUnitIndex(Exprs[Exprs[Exprs[eId].A].A].CanonOff);
            if fnIdx >= 0 then
            begin
              ForceUnitIdx := fnIdx;
              gIdx := LookupGlobal(Exprs[Exprs[eId].A].CanonOff);
              ForceUnitIdx := -1;
              if gIdx >= 0 then
              begin
                SbStr(DataBuf, PChar('    .ptr ')); SbGlobalSym(DataBuf, gIdx); SbNl(DataBuf);
                Exit;
              end;
              ForceUnitIdx := fnIdx;
              fnIdx := LookupFunc(Exprs[Exprs[eId].A].CanonOff);
              ForceUnitIdx := -1;
              if fnIdx >= 0 then
              begin
                SbStr(DataBuf, PChar('    .ptr @'));
                if Funcs[fnIdx].IsExtern = 1 then SbStr(DataBuf, PoolAt(Funcs[fnIdx].LinkOff))
                else SbStr(DataBuf, PoolAt(Funcs[fnIdx].EmitNameOff));
                SbNl(DataBuf);
                Exit;
              end;
            end;
          end;
        end;
        if Exprs[Exprs[eId].A].Kind = EK_IDENT then
        begin
          gIdx := LookupGlobal(Exprs[Exprs[eId].A].CanonOff);
          if gIdx >= 0 then
          begin
            SbStr(DataBuf, PChar('    .ptr ')); SbGlobalSym(DataBuf, gIdx); SbNl(DataBuf);
            Exit;
          end;
          fnIdx := LookupFunc(Exprs[Exprs[eId].A].CanonOff);
          if fnIdx >= 0 then
          begin
            SbStr(DataBuf, PChar('    .ptr @'));
            if Funcs[fnIdx].IsExtern = 1 then SbStr(DataBuf, PoolAt(Funcs[fnIdx].LinkOff))
            else SbStr(DataBuf, PoolAt(Funcs[fnIdx].EmitNameOff));
            SbNl(DataBuf);
            Exit;
          end;
        end;
      end;
      if Exprs[eId].Kind = EK_IDENT then
      begin
        clsTy := LookupTypeByName(Exprs[eId].CanonOff);
        if (clsTy >= 0) and (Types[clsTy].Kind = TY_CLASS) then
        begin
          SbStr(DataBuf, PChar('    .ptr @vtable_')); SbInt(DataBuf, Int64(clsTy)); SbNl(DataBuf);
          Exit;
        end;
        fnIdx := LookupFunc(Exprs[eId].CanonOff);
        if fnIdx >= 0 then
        begin
          SbStr(DataBuf, PChar('    .ptr @'));
          if Funcs[fnIdx].IsExtern = 1 then SbStr(DataBuf, PoolAt(Funcs[fnIdx].LinkOff))
          else SbStr(DataBuf, PoolAt(Funcs[fnIdx].EmitNameOff));
          SbNl(DataBuf);
          Exit;
        end;
      end;
      if (Exprs[eId].Kind = EK_CALL) and (Exprs[eId].B >= 0) and (Exprs[Exprs[eId].B].Next < 0) then
      begin
        EmitStaticConstData(t, Exprs[eId].B);
        Exit;
      end;
      SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
      Exit;
    end;

    TY_F32, TY_F64:
    begin
      if Exprs[eId].Kind = EK_FLOAT then
      begin
        SbStr(DataBuf, PChar('    .')); SbStr(DataBuf, PirTypeName(t));
        SbChar(DataBuf, 32); SbStr(DataBuf, PoolAt(Exprs[eId].TextOff)); SbNl(DataBuf);
      end
      else
      begin
        v64 := EvalConstInt(eId);
        SbStr(DataBuf, PChar('    .')); SbStr(DataBuf, PirTypeName(t));
        SbChar(DataBuf, 32); SbInt(DataBuf, v64); SbStr(DataBuf, PChar('.0')); SbNl(DataBuf);
      end;
      Exit;
    end;
  end;

  { Scalar integer / boolean / enum / subrange }
  v64 := EvalConstInt(eId);
  SbStr(DataBuf, PChar('    .')); SbStr(DataBuf, PirTypeName(t));
  SbChar(DataBuf, 32); SbInt(DataBuf, v64); SbNl(DataBuf);
end;

procedure EmitGlobalVars;
var
  i, t, elTy, it, symId: Int32;
  al, sz, v64: Int64;
begin
  for i := 0 to GlobalCount - 1 do
  begin
    if Globals[i].AliasOff >= 0 then
    begin
      CurEmitUnitIdx := Globals[i].UnitIdx;
      symId := LookupGlobal(Globals[i].AliasOff);
      CurEmitUnitIdx := -1;
      if (symId >= 0) and (symId <> i) then Continue;
    end;
    t := ResolveType(Globals[i].TyId);
    al := Types[t].Align;
    if al < 1 then al := 1;
    if (UseFpcRt = 1) and (Globals[i].InitExpr >= 0) then
    begin
      CurEmitUnitIdx := Globals[i].UnitIdx;
      PreInternConstExpr(t, Globals[i].InitExpr);
      SbStr(DataBuf, PChar('.data '));
      SbGlobalSym(DataBuf, i);
      if not IsAggType(t) then
      begin
        SbStr(DataBuf, PChar(', '));
        SbStr(DataBuf, PirTypeName(t));
      end;
      SbStr(DataBuf, PChar(', align '));
      SbInt(DataBuf, al);
      SbNl(DataBuf);
      EmitStaticConstData(t, Globals[i].InitExpr);
      SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
      CurEmitUnitIdx := -1;
      Continue;
    end;
    if (Globals[i].InitExpr >= 0) and (Types[t].Kind = TY_ARRAY) and (Exprs[Globals[i].InitExpr].Kind = EK_PAREN_LIT) then
    begin
      elTy := ResolveType(Types[t].ElemTy);
      { Pre-intern any string literals so they appear before the array data }
      if Types[elTy].Kind = TY_STR then
      begin
        it := Exprs[Globals[i].InitExpr].B;
        while it >= 0 do
        begin
          if Exprs[it].Kind = EK_STR then InternStrLitN(Exprs[it].TextOff, Exprs[it].IVal);
          it := Exprs[it].Next;
        end;
      end;
      SbStr(DataBuf, PChar('.rodata '));
      SbGlobalSym(DataBuf, i);
      SbStr(DataBuf, PChar(', align '));
      SbInt(DataBuf, al);
      SbNl(DataBuf);
      it := Exprs[Globals[i].InitExpr].B;
      while it >= 0 do
      begin
        if Types[elTy].Kind = TY_STR then
        begin
          if Exprs[it].Kind = EK_STR then
          begin
            symId := InternStrLitN(Exprs[it].TextOff, Exprs[it].IVal);
            SbStr(DataBuf, PChar('    .ptr @__str_')); SbInt(DataBuf, Int64(symId));
            if UseBlaiseRt = 1 then SbStr(DataBuf, PChar(' + 24'));
            SbNl(DataBuf);
          end
          else
          begin
            SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
          end;
        end
        else
        begin
          v64 := EvalConstInt(it);
          SbStr(DataBuf, PChar('    .'));
          SbStr(DataBuf, PirTypeName(elTy));
          SbChar(DataBuf, 32);
          SbInt(DataBuf, v64);
          SbNl(DataBuf);
        end;
        it := Exprs[it].Next;
      end;
      SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
      Continue;
    end;
    SbStr(DataBuf, PChar('.data '));
    SbGlobalSym(DataBuf, i);
    if IsAggType(t) then
    begin
      sz := Types[t].Size;
      if sz < 1 then sz := 1;
      SbStr(DataBuf, PChar(', align '));
      SbInt(DataBuf, al);
      SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .zero '));
      SbInt(DataBuf, sz);
      SbNl(DataBuf);
    end
    else if IsPtrLike(t) then
    begin
      SbStr(DataBuf, PChar(', ptr, align '));
      SbInt(DataBuf, al);
      SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .ptr null'));
      SbNl(DataBuf);
    end
    else if IsFloatType(t) then
    begin
      SbStr(DataBuf, PChar(', '));
      SbStr(DataBuf, PirTypeName(t));
      SbStr(DataBuf, PChar(', align '));
      SbInt(DataBuf, al);
      SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .'));
      SbStr(DataBuf, PirTypeName(t));
      SbStr(DataBuf, PChar(' 0.0'));
      SbNl(DataBuf);
    end
    else
    begin
      SbStr(DataBuf, PChar(', '));
      SbStr(DataBuf, PirTypeName(t));
      SbStr(DataBuf, PChar(', align '));
      SbInt(DataBuf, al);
      SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .'));
      SbStr(DataBuf, PirTypeName(t));
      SbStr(DataBuf, PChar(' 0'));
      SbNl(DataBuf);
    end;
    SbStr(DataBuf, PChar('.enddata'));
    SbNl(DataBuf);
  end;
end;

procedure EmitFunc(fIdx: Int32);
var
  retTy, pidx, argIdx, p, pty, l, lty, slot, envIdx, envCnt, eSlot, pSlot: Int32;
  al: Int64;
  dummy: TVal;
  hasKids: Boolean;
begin
  if (Funcs[fIdx].IsExtern = 1) or (Funcs[fIdx].BodyStmt < 0) then Exit;

  NextReg := 0;
  NextBlk := 1;
  BlockTerm := 0;
  LoopDepth := 0;
  TryDepth := 0;
  SbReset(CurAllocaBuf);
  SbReset(CurBodyBuf);

  retTy := ResolveType(Funcs[fIdx].RetTy);
  CurRetTy := retTy;
  if IsAggType(retTy) then CurRetIsAgg := 1 else CurRetIsAgg := 0;

  CurFuncIdx := fIdx;
  CurFileName := PoolAt(Funcs[fIdx].EmitNameOff);
  CurOwnerTy := -1;
  CurSelfReg := 0;
  CurExcReg := -1;
  CurEnvReg := -1;
  CurEnvPtrReg := -1;
  WithCount := 0;
  if Funcs[fIdx].OwnerOff >= 0 then
    CurOwnerTy := LookupTypeByName(Funcs[fIdx].OwnerOff)
  else if Funcs[fIdx].ParentFunc >= 0 then
  begin
    pSlot := Funcs[fIdx].ParentFunc;
    while (pSlot >= 0) and (Funcs[pSlot].OwnerOff < 0) do
      pSlot := Funcs[pSlot].ParentFunc;
    if pSlot >= 0 then
      CurOwnerTy := LookupTypeByName(Funcs[pSlot].OwnerOff);
  end;

  LocalSymBase := SymCount;

  SbStr(FuncsBuf, PChar('.proc @'));
  SbStr(FuncsBuf, PoolAt(Funcs[fIdx].EmitNameOff));
  SbStr(FuncsBuf, PChar(' ('));
  pidx := 0;
  if CurRetIsAgg = 1 then
  begin
    SbStr(FuncsBuf, PChar('%__ret: ptr'));
    pidx := 1;
  end;

  { Hidden env pointer for nested procs / closures }
  if Funcs[fIdx].HasEnv = 1 then
  begin
    if pidx > 0 then SbStr(FuncsBuf, PChar(', '));
    SbStr(FuncsBuf, PChar('%__env: ptr'));
    pidx := pidx + 1;
    slot := EmitAlloca(8, 8);
    SbStr(CurBodyBuf, PChar('    store.ptr %__env, ')); SbReg(CurBodyBuf, slot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
    CurEnvReg := FreshReg();
    SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, CurEnvReg);
    SbStr(CurBodyBuf, PChar(' = load.ptr ')); SbReg(CurBodyBuf, slot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
    if (CurOwnerTy >= 0) and (Funcs[fIdx].OwnerOff < 0) then
    begin
      pty := TID_PTR_VOID;
      envIdx := 0;
      pSlot := FindParentLocalSlotD(PoolAdd(PChar('self')), pty, envIdx);
      if pSlot >= 0 then
        CurSelfReg := EmitLoad(EmitPtrOffset(EmitEnvAtDepth(envIdx), Int64(pSlot) * 8), TID_PTR_VOID, 8).Reg;
    end;
  end;

  argIdx := 0;
  p := Funcs[fIdx].FirstParam;
  while p >= 0 do
  begin
    if pidx > 0 then SbStr(FuncsBuf, PChar(', '));
    SbStr(FuncsBuf, PChar('%arg_'));
    SbInt(FuncsBuf, Int64(argIdx));
    SbStr(FuncsBuf, PChar(': '));
    pty := ResolveType(Params[p].TyId);
    if (Params[p].ByRef = 1) or IsAggType(pty) then
    begin
      SbStr(FuncsBuf, PChar('ptr'));
      PushLocalSym(Params[p].NameOff, SYMK_PARAM, pty, -1 - argIdx, Params[p].ByRef);
    end
    else
    begin
      SbStr(FuncsBuf, PirTypeName(pty));
      al := Types[pty].Align;
      if al < 1 then al := 1;
      slot := EmitAlloca(Types[pty].Size, al);
      SbStr(CurBodyBuf, PChar('    store.')); SbStr(CurBodyBuf, PirTypeName(pty));
      SbStr(CurBodyBuf, PChar(' %arg_')); SbInt(CurBodyBuf, Int64(argIdx));
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, slot);
      SbStr(CurBodyBuf, PChar(', align ')); SbInt(CurBodyBuf, al); SbNl(CurBodyBuf);
      PushLocalSym(Params[p].NameOff, SYMK_PARAM, pty, slot, 0);
      if (argIdx = 0) and (CurOwnerTy >= 0) and (Funcs[fIdx].OwnerOff >= 0) and
         ((Funcs[fIdx].IsStatic = 0) or (UseFpcRt = 1)) then
        CurSelfReg := slot;
    end;
    pidx := pidx + 1;
    argIdx := argIdx + 1;
    p := Params[p].Next;
  end;

  SbStr(FuncsBuf, PChar(') : '));
  if CurRetIsAgg = 1 then SbStr(FuncsBuf, PChar('void'))
  else SbStr(FuncsBuf, PirTypeName(retTy));
  if (UseBlaiseRt = 1) or (UseFpcRt = 1) then
    SbStr(FuncsBuf, PChar(', cc "c"'))
  else
    SbStr(FuncsBuf, PChar(', cc "internal"'));
  SbNl(FuncsBuf);
  SbStr(FuncsBuf, PChar('entry:')); SbNl(FuncsBuf);
  CurEmitUnitIdx := Funcs[fIdx].UnitIdx;

  { Implicit Result local for non-void functions }
  if Types[retTy].Kind <> TY_VOID then
  begin
    slot := EmitAlloca(Types[retTy].Size, Types[retTy].Align);
    ZeroInitSlot(slot, retTy);
    PushLocalSym(PoolAdd(PChar('result')), SYMK_LOCAL, retTy, slot, 0);
    if (UseFpcRt = 1) and (Funcs[fIdx].MethOff >= 0) then
      PushLocalSym(Funcs[fIdx].MethOff, SYMK_LOCAL, retTy, slot, 0);
  end;

  { Local variables }
  l := Funcs[fIdx].FirstLocal;
  while l >= 0 do
  begin
    lty := ResolveType(Locals[l].TyId);
    if Locals[l].AliasOff >= 0 then
    begin
      pSlot := LookupLocalSym(Locals[l].AliasOff);
      if pSlot >= 0 then
        PushLocalSym(Locals[l].NameOff, SYMK_LOCAL, lty, Syms[pSlot].SlotReg, 0)
      else
      begin
        pSlot := LookupGlobal(Locals[l].AliasOff);
        if pSlot >= 0 then
        begin
          slot := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, slot);
          SbStr(CurBodyBuf, PChar(' = addr ')); SbGlobalSym(CurBodyBuf, pSlot); SbNl(CurBodyBuf);
          PushLocalSym(Locals[l].NameOff, SYMK_LOCAL, lty, slot, 0);
        end
        else
        begin
          slot := EmitAlloca(Types[lty].Size, Types[lty].Align);
          ZeroInitSlot(slot, lty);
          PushLocalSym(Locals[l].NameOff, SYMK_LOCAL, lty, slot, 0);
        end;
      end;
    end
    else
    begin
      slot := EmitAlloca(Types[lty].Size, Types[lty].Align);
      ZeroInitSlot(slot, lty);
      PushLocalSym(Locals[l].NameOff, SYMK_LOCAL, lty, slot, 0);
    end;
    l := Locals[l].Next;
  end;

  { If this function has nested child functions, populate env table of slot pointers }
  hasKids := FuncHasChildren(fIdx);
  if hasKids then
  begin
    envCnt := Funcs[fIdx].ParamCount + 2;
    l := Funcs[fIdx].FirstLocal;
    while l >= 0 do begin envCnt := envCnt + 1; l := Locals[l].Next; end;
    if envCnt < 2 then envCnt := 2;
    CurEnvPtrReg := EmitAlloca(Int64(envCnt) * 8, 8);
    { Slot 0: parent static link pointer }
    if CurEnvReg >= 0 then
    begin
      SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, CurEnvReg);
      SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, CurEnvPtrReg); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
    end
    else
    begin
      SbStr(CurBodyBuf, PChar('    store.ptr null, ')); SbReg(CurBodyBuf, CurEnvPtrReg); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
    end;
    envIdx := 1;
    p := Funcs[fIdx].FirstParam;
    while p >= 0 do
    begin
      pSlot := LookupLocalSym(Params[p].NameOff);
      if pSlot >= 0 then
      begin
        eSlot := EmitPtrOffset(CurEnvPtrReg, Int64(envIdx) * 8);
        SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, Syms[pSlot].SlotReg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, eSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      end;
      envIdx := envIdx + 1;
      p := Params[p].Next;
    end;
    l := Funcs[fIdx].FirstLocal;
    while l >= 0 do
    begin
      pSlot := LookupLocalSym(Locals[l].NameOff);
      if pSlot >= 0 then
      begin
        eSlot := EmitPtrOffset(CurEnvPtrReg, Int64(envIdx) * 8);
        SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, Syms[pSlot].SlotReg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, eSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      end;
      envIdx := envIdx + 1;
      l := Locals[l].Next;
    end;
    if Types[retTy].Kind <> TY_VOID then
    begin
      pSlot := LookupLocalSym(PoolAdd(PChar('result')));
      if pSlot >= 0 then
      begin
        eSlot := EmitPtrOffset(CurEnvPtrReg, Int64(envIdx) * 8);
        SbStr(CurBodyBuf, PChar('    store.ptr ')); SbReg(CurBodyBuf, Syms[pSlot].SlotReg);
        SbStr(CurBodyBuf, PChar(', ')); SbReg(CurBodyBuf, eSlot); SbStr(CurBodyBuf, PChar(', align 8')); SbNl(CurBodyBuf);
      end;
    end;
  end;

  EmitStmt(Funcs[fIdx].BodyStmt);

  if BlockTerm = 0 then
  begin
    dummy.Reg := 0; dummy.TyId := TID_VOID; dummy.IsAddr := 0; dummy.AlignOvr := 0;
    EmitReturnVal(False, dummy);
  end;

  SbStrN(FuncsBuf, CurAllocaBuf.Data, CurAllocaBuf.Len);
  SbStrN(FuncsBuf, CurBodyBuf.Data, CurBodyBuf.Len);
  SbStr(FuncsBuf, PChar('.endproc'));
  SbNl(FuncsBuf);
  SbNl(FuncsBuf);

  SymCount := LocalSymBase;
end;

procedure EmitMainFunc;
var
  acp, avp, u, f, ot: Int32;
begin
  NextReg := 0;
  NextBlk := 1;
  BlockTerm := 0;
  LoopDepth := 0;
  CurRetTy := TID_I32;
  CurRetIsAgg := 0;
  CurOwnerTy := -1;
  CurSelfReg := 0;
  CurFuncIdx := -1;
  CurExcReg := -1;
  LocalSymBase := SymCount;
  SbReset(CurAllocaBuf);
  SbReset(CurBodyBuf);

  { Run class constructors in FPC mode before unit initializations }
  if UseFpcRt = 1 then
  begin
    for f := 0 to FuncCount - 1 do
    begin
      if (Funcs[f].IsCtor = 1) and (Funcs[f].IsStatic = 1) and (Funcs[f].OwnerOff >= 0) and (Funcs[f].BodyStmt >= 0) then
      begin
        ot := LookupTypeByName(Funcs[f].OwnerOff);
        if (ot >= 0) and (Types[ot].Kind = TY_CLASS) then
        begin
          acp := FreshReg();
          SbStr(CurBodyBuf, PChar('    ')); SbReg(CurBodyBuf, acp);
          SbStr(CurBodyBuf, PChar(' = addr @vtable_')); SbInt(CurBodyBuf, Int64(ot)); SbNl(CurBodyBuf);
          SbStr(CurBodyBuf, PChar('    call @')); SbStr(CurBodyBuf, PoolAt(Funcs[f].EmitNameOff));
          SbChar(CurBodyBuf, 40); SbReg(CurBodyBuf, acp); SbChar(CurBodyBuf, 41); SbNl(CurBodyBuf);
        end;
      end;
    end;
  end;

  { Run unit initializations in load order }
  for u := 0 to UnitCount - 1 do
  begin
    if UnitInitStmts[u] >= 0 then
    begin
      CurEmitUnitIdx := u;
      EmitStmt(UnitInitStmts[u]);
    end;
  end;

  { Emit body first to discover if main uses ParamCount/ParamStr too }
  CurEmitUnitIdx := -1;
  EmitStmt(MainBodyStmt);

  { Run unit finalizations in reverse load order }
  for u := UnitCount - 1 downto 0 do
  begin
    if (BlockTerm = 0) and (UnitFiniStmts[u] >= 0) then
    begin
      CurEmitUnitIdx := u;
      EmitStmt(UnitFiniStmts[u]);
    end;
  end;
  CurEmitUnitIdx := -1;

  if BlockTerm = 0 then
  begin
    SbStr(CurBodyBuf, PChar('    ret 0')); SbNl(CurBodyBuf);
  end;

  if UseFpcRt = 1 then
  begin
    EnsureLibcExtern(PChar('fpc_pir_set_args'), PChar('.proc extern @fpc_pir_set_args (%argc: i32, %argv: ptr) : void, cc "c"'));
    SbStr(FuncsBuf, PChar('.proc export @main (%__argc: i32, %__argv: ptr) : i32, cc "c"')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('entry:')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('    call @fpc_pir_set_args(%__argc, %__argv)')); SbNl(FuncsBuf);
  end
  else if UseBlaiseRt = 1 then
  begin
    EnsureLibcExtern(PChar('_SetArgs'), PChar('.proc extern @_SetArgs (%argc: i32, %argv: ptr) : void, cc "c"'));
    EnsureLibcExtern(PChar('_BlaiseInit'), PChar('.proc extern @_BlaiseInit () : void, cc "c"'));
    SbStr(FuncsBuf, PChar('.proc export @main (%__argc: i32, %__argv: ptr) : i32, cc "c"')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('entry:')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('    call @_SetArgs(%__argc, %__argv)')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('    call @_BlaiseInit()')); SbNl(FuncsBuf);
  end
  else if UsesCliArgs = 1 then
  begin
    SbStr(DataBuf, PChar('.data @__boot_argc, i32, align 4')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('    .i32 0')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('.data @__boot_argv, ptr, align 8')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
    SbStr(FuncsBuf, PChar('.proc export @main (%__argc: i32, %__argv: ptr) : i32, cc "c"')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('entry:')); SbNl(FuncsBuf);
    acp := FreshReg(); avp := FreshReg();
    SbStr(FuncsBuf, PChar('    ')); SbReg(FuncsBuf, acp); SbStr(FuncsBuf, PChar(' = addr @__boot_argc')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('    store.i32 %__argc, ')); SbReg(FuncsBuf, acp); SbStr(FuncsBuf, PChar(', align 4')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('    ')); SbReg(FuncsBuf, avp); SbStr(FuncsBuf, PChar(' = addr @__boot_argv')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('    store.ptr %__argv, ')); SbReg(FuncsBuf, avp); SbStr(FuncsBuf, PChar(', align 8')); SbNl(FuncsBuf);
  end
  else
  begin
    SbStr(FuncsBuf, PChar('.proc export @main () : i32, cc "c"')); SbNl(FuncsBuf);
    SbStr(FuncsBuf, PChar('entry:')); SbNl(FuncsBuf);
  end;

  SbStrN(FuncsBuf, CurAllocaBuf.Data, CurAllocaBuf.Len);
  SbStrN(FuncsBuf, CurBodyBuf.Data, CurBodyBuf.Len);
  SbStr(FuncsBuf, PChar('.endproc'));
  SbNl(FuncsBuf);

  SymCount := LocalSymBase;
end;

procedure EmitClassAndIntfRTTI;
var
  i, t, c, d, s, vm, imp, it, fnIdx, cnameSym, firstIt, nSlots, baseSlot: Int32;
  chain: array[0..31] of Int32;
  slots: array[0..511] of Int32;
  cnameOff: Int32;
begin
  if (UseBlaiseRt = 0) and (UseFpcRt = 0) then Exit;
  if UseBlaiseRt = 1 then
  begin
    EnsureLibcExtern(PChar('TObject_Destroy'), PChar('.proc extern @TObject_Destroy (%self: ptr) : void, cc "c"'));
    EnsureLibcExtern(PChar('TObject_ToString'), PChar('.proc extern @TObject_ToString (%self: ptr) : ptr, cc "c"'));
    EnsureLibcExtern(PChar('TObject_AfterConstruction'), PChar('.proc extern @TObject_AfterConstruction (%self: ptr) : void, cc "c"'));
    EnsureLibcExtern(PChar('_AbstractMethodError'), PChar('.proc extern @_AbstractMethodError () : void, cc "c"'));
  end
  else
  begin
    EnsureLibcExtern(PChar('fpc_pir_halt'), PChar('.proc extern @fpc_pir_halt (%c: i32) : void, cc "c"'));
  end;

  { Emit Interface TypeInfo structs }
  for i := 15 to TypeCount - 1 do
  begin
    if Types[i].Kind <> TY_INTF then Continue;
    cnameOff := Types[i].RawNameOff;
    if cnameOff < 0 then cnameOff := Types[i].NameOff;
    cnameSym := InternStrLitN(cnameOff, -1);
    SbStr(DataBuf, PChar('.rodata @typeinfo_')); SbInt(DataBuf, Int64(i));
    SbStr(DataBuf, PChar(', align 8')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('    .ptr null, null, @__str_'));
    SbInt(DataBuf, Int64(cnameSym)); SbStr(DataBuf, PChar(' + 24')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
  end;

  { Emit Class Itabs, ImplLists, VTables, and TypeInfo structs }
  for i := 15 to TypeCount - 1 do
  begin
    if Types[i].Kind <> TY_CLASS then Continue;
    cnameOff := Types[i].RawNameOff;
    if cnameOff < 0 then cnameOff := Types[i].NameOff;
    cnameSym := InternStrLitN(cnameOff, -1);

    { Emit interface itabs and impllist if class implements any interfaces }
    if Types[i].FirstImpl >= 0 then
    begin
      imp := Types[i].FirstImpl;
      while imp >= 0 do
      begin
        it := ResolveType(IntfImpls[imp].IntfTy);
        SbStr(DataBuf, PChar('.rodata @itab_')); SbInt(DataBuf, Int64(i));
        SbChar(DataBuf, 95); SbInt(DataBuf, Int64(it));
        SbStr(DataBuf, PChar(', align 8')); SbNl(DataBuf);
        { Collect interface chain from root interface down to it }
        d := 0; t := it;
        while (t >= 0) and (d < 32) do
        begin
          chain[d] := t; d := d + 1;
          if Types[t].ParentTy = t then Break;
          t := Types[t].ParentTy;
        end;
        firstIt := 1;
        for c := d - 1 downto 0 do
        begin
          vm := Types[chain[c]].FirstVM;
          while vm >= 0 do
          begin
            firstIt := 0;
            fnIdx := FindClassMethodInChain(i, VMethods[vm].NameOff, -1);
            if (fnIdx >= 0) and (Funcs[fnIdx].BodyStmt >= 0) then
            begin
              SbStr(DataBuf, PChar('    .ptr @')); SbStr(DataBuf, PoolAt(Funcs[fnIdx].EmitNameOff)); SbNl(DataBuf);
            end
            else
            begin
              SbStr(DataBuf, PChar('    .ptr @_AbstractMethodError')); SbNl(DataBuf);
            end;
            vm := VMethods[vm].Next;
          end;
        end;
        if firstIt = 1 then
        begin
          SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
        end;
        SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
        imp := IntfImpls[imp].Next;
      end;

      SbStr(DataBuf, PChar('.rodata @impllist_')); SbInt(DataBuf, Int64(i));
      SbStr(DataBuf, PChar(', align 8')); SbNl(DataBuf);
      imp := Types[i].FirstImpl;
      while imp >= 0 do
      begin
        it := ResolveType(IntfImpls[imp].IntfTy);
        SbStr(DataBuf, PChar('    .ptr @typeinfo_')); SbInt(DataBuf, Int64(it));
        SbStr(DataBuf, PChar(', @itab_')); SbInt(DataBuf, Int64(i));
        SbChar(DataBuf, 95); SbInt(DataBuf, Int64(it)); SbNl(DataBuf);
        imp := IntfImpls[imp].Next;
      end;
      SbStr(DataBuf, PChar('    .ptr null, null')); SbNl(DataBuf);
      SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
    end;

    { Build vtable slots by walking inheritance chain from TObject down to i }
    if UseFpcRt = 1 then baseSlot := 9 else baseSlot := 4;
    nSlots := Types[i].VTableCount;
    if nSlots < baseSlot then nSlots := baseSlot;
    if nSlots > 512 then nSlots := 512;
    for s := 0 to nSlots - 1 do slots[s] := -1;

    d := 0; t := i;
    while (t >= 0) and (d < 32) do
    begin
      chain[d] := t; d := d + 1;
      if Types[t].ParentTy = t then Break;
      t := Types[t].ParentTy;
    end;
    for c := d - 1 downto 0 do
    begin
      vm := Types[chain[c]].FirstVM;
      while vm >= 0 do
      begin
        s := VMethods[vm].SlotIdx;
        if (s >= 1) and (s < nSlots) and (VMethods[vm].FuncIdx >= 0) then
          slots[s] := VMethods[vm].FuncIdx;
        vm := VMethods[vm].Next;
      end;
    end;

    SbStr(DataBuf, PChar('.rodata @vtable_')); SbInt(DataBuf, Int64(i));
    SbStr(DataBuf, PChar(', align 8')); SbNl(DataBuf);
    if UseFpcRt = 1 then
    begin
      { FPC VMT header: [0] InstSize, [8] -InstSize, [16] ParentVMT, [24] ClassNameCstr, [32] ImplList, [40] RTTI }
      SbStr(DataBuf, PChar('    .i64 ')); SbInt(DataBuf, Types[i].InstSize); SbNl(DataBuf);
      SbStr(DataBuf, PChar('    .i64 ')); SbInt(DataBuf, -Types[i].InstSize); SbNl(DataBuf);
      if (Types[i].ParentTy >= 0) and (Types[i].ParentTy <> i) then
      begin
        SbStr(DataBuf, PChar('    .ptr @vtable_')); SbInt(DataBuf, Int64(Types[i].ParentTy)); SbNl(DataBuf);
      end
      else
      begin
        SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
      end;
      SbStr(DataBuf, PChar('    .ptr @__str_')); SbInt(DataBuf, Int64(cnameSym));
      SbStr(DataBuf, PChar(' + 24')); SbNl(DataBuf);
      if Types[i].FirstImpl >= 0 then
      begin
        SbStr(DataBuf, PChar('    .ptr @impllist_')); SbInt(DataBuf, Int64(i)); SbNl(DataBuf);
      end
      else
      begin
        SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
      end;
      SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
      for s := 6 to nSlots - 1 do
      begin
        if slots[s] >= 0 then
        begin
          SbStr(DataBuf, PChar('    .ptr @'));
          SbStr(DataBuf, PoolAt(Funcs[slots[s]].EmitNameOff)); SbNl(DataBuf);
        end
        else
        begin
          SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
        end;
      end;
      SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
      Continue;
    end;
    SbStr(DataBuf, PChar('    .ptr @typeinfo_')); SbInt(DataBuf, Int64(i)); SbNl(DataBuf);
    for s := 1 to nSlots - 1 do
    begin
      SbStr(DataBuf, PChar('    .ptr @'));
      if slots[s] >= 0 then
        SbStr(DataBuf, PoolAt(Funcs[slots[s]].EmitNameOff))
      else if s = 1 then SbStr(DataBuf, PChar('TObject_Destroy'))
      else if s = 2 then SbStr(DataBuf, PChar('TObject_ToString'))
      else if s = 3 then SbStr(DataBuf, PChar('TObject_AfterConstruction'))
      else SbStr(DataBuf, PChar('_AbstractMethodError'));
      SbNl(DataBuf);
    end;
    SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);

    { TypeInfo: [0] ParentTI, [8] ImplList, [16] ClassNameStr, [24] PubMethods,
                [32] TotalSize, [40] FieldCleanup, [48] VTable, [56] ClassAttrs, [64] MethodAttrs }
    SbStr(DataBuf, PChar('.rodata @typeinfo_')); SbInt(DataBuf, Int64(i));
    SbStr(DataBuf, PChar(', align 8')); SbNl(DataBuf);
    if (Types[i].ParentTy >= 0) and (Types[i].ParentTy <> i) then
    begin
      SbStr(DataBuf, PChar('    .ptr @typeinfo_')); SbInt(DataBuf, Int64(Types[i].ParentTy)); SbNl(DataBuf);
    end
    else
    begin
      SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
    end;
    if Types[i].FirstImpl >= 0 then
    begin
      SbStr(DataBuf, PChar('    .ptr @impllist_')); SbInt(DataBuf, Int64(i)); SbNl(DataBuf);
    end
    else
    begin
      SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
    end;
    SbStr(DataBuf, PChar('    .ptr @__str_')); SbInt(DataBuf, Int64(cnameSym));
    SbStr(DataBuf, PChar(' + 24')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('    .i64 ')); SbInt(DataBuf, Types[i].InstSize); SbNl(DataBuf);
    if slots[1] >= 0 then
    begin
      SbStr(DataBuf, PChar('    .ptr @')); SbStr(DataBuf, PoolAt(Funcs[slots[1]].EmitNameOff)); SbNl(DataBuf);
    end
    else
    begin
      SbStr(DataBuf, PChar('    .ptr null')); SbNl(DataBuf);
    end;
    SbStr(DataBuf, PChar('    .ptr @vtable_')); SbInt(DataBuf, Int64(i)); SbNl(DataBuf);
    SbStr(DataBuf, PChar('    .ptr null, null')); SbNl(DataBuf);
    SbStr(DataBuf, PChar('.enddata')); SbNl(DataBuf);
  end;
end;

procedure EmitModule(outFile: Pointer);
var
  i: Int32;
  hdr: TStrBuf;
begin
  SbInit(SigsBuf);
  SbInit(DataBuf);
  SbInit(ExternsBuf);
  SbInit(FuncsBuf);
  SbInit(CurAllocaBuf);
  SbInit(CurBodyBuf);
  SbInit(hdr);

  EmitClassAndIntfRTTI();
  EmitGlobalVars();
  EmitExternDecls();
  for i := 0 to FuncCount - 1 do
    EmitFunc(i);
  EmitMainFunc();

  SbStr(hdr, PChar('; Generated by blaise_s0 (PIR v1.0.0 HIR)')); SbNl(hdr);
  SbStr(hdr, PChar('.target "'));
  SbStr(hdr, TargetTriple);
  SbChar(hdr, 34); SbNl(hdr); SbNl(hdr);

  c_fwrite(Pointer(hdr.Data), 1, hdr.Len, outFile);
  if SigsBuf.Len > 0 then
  begin
    c_fwrite(Pointer(SigsBuf.Data), 1, SigsBuf.Len, outFile);
    SbReset(hdr); SbNl(hdr);
    c_fwrite(Pointer(hdr.Data), 1, hdr.Len, outFile);
  end;
  if DataBuf.Len > 0 then
  begin
    c_fwrite(Pointer(DataBuf.Data), 1, DataBuf.Len, outFile);
    c_fwrite(Pointer(PChar('')), 1, 0, outFile);
    SbReset(hdr); SbNl(hdr);
    c_fwrite(Pointer(hdr.Data), 1, hdr.Len, outFile);
  end;
  if ExternsBuf.Len > 0 then
  begin
    c_fwrite(Pointer(ExternsBuf.Data), 1, ExternsBuf.Len, outFile);
    SbReset(hdr); SbNl(hdr);
    c_fwrite(Pointer(hdr.Data), 1, hdr.Len, outFile);
  end;
  if FuncsBuf.Len > 0 then
    c_fwrite(Pointer(FuncsBuf.Data), 1, FuncsBuf.Len, outFile);

  FreeMem(Pointer(hdr.Data));
  FreeMem(Pointer(SigsBuf.Data));
  FreeMem(Pointer(DataBuf.Data));
  FreeMem(Pointer(ExternsBuf.Data));
  FreeMem(Pointer(FuncsBuf.Data));
  FreeMem(Pointer(CurAllocaBuf.Data));
  FreeMem(Pointer(CurBodyBuf.Data));
end;

{ ========================================================================= }
{ Main Driver & CLI Parsing                                                 }
{ ========================================================================= }

function StartsWith(s, prefix: PChar): Boolean;
var
  i, plen: Int64;
begin
  plen := c_strlen(prefix);
  if c_strlen(s) < plen then Exit(False);
  for i := 0 to plen - 1 do
  begin
    if s[i] <> prefix[i] then Exit(False);
  end;
  Result := True;
end;

function ContainsStr(hay, ndl: PChar): Boolean;
var
  hlen, nlen, i, j: Int64;
  ok: Boolean;
begin
  hlen := c_strlen(hay);
  nlen := c_strlen(ndl);
  if nlen = 0 then Exit(True);
  if hlen < nlen then Exit(False);
  for i := 0 to hlen - nlen do
  begin
    ok := True;
    for j := 0 to nlen - 1 do
    begin
      if hay[i + j] <> ndl[j] then begin ok := False; Break; end;
    end;
    if ok then Exit(True);
  end;
  Result := False;
end;

procedure AddUnitPath(p: PChar);
begin
  if (p = nil) or (p[0] = 0) then Exit;
  if UnitPathCount < MAX_UPATHS then
  begin
    UnitPaths[UnitPathCount] := p;
    UnitPathCount := UnitPathCount + 1;
  end;
end;

procedure AddIncludePath(p: PChar);
begin
  if (p = nil) or (p[0] = 0) then Exit;
  if IncludePathCount < MAX_IPATHS then
  begin
    IncludePaths[IncludePathCount] := p;
    IncludePathCount := IncludePathCount + 1;
  end;
end;

function DirNameOf(p: PChar): PChar;
var
  n, i: Int64;
  off: Int32;
begin
  n := c_strlen(p);
  for i := n - 1 downto 0 do
  begin
    if (p[i] = 47) or (p[i] = 92) then
    begin
      off := PoolAddN(p, i);
      Exit(PoolAt(off));
    end;
  end;
  Result := PChar('.');
end;

var
  argc, argi: Int32;
  arg: string;
  inPath, outPath: PChar;
  outIsFile: Boolean;
begin
  ErrFp := c_fdopen(2, PChar('w'));
  TargetTriple := PChar('aarch64-apple-darwin');
  CurFileName := nil;
  UseBlaiseRt := 0;
  UseFpcRt := 0;
  CurShortStrMode := 0;
  CurUnitIdx := -1;
  CurEmitUnitIdx := -1;
  ForceUnitIdx := -1;
  NextUnionId := 0;
  inPath := nil;
  outPath := nil;
  UnitPathCount := 0;
  IncludePathCount := 0;
  DefineCount := 0;

  { Allocate compiler pools early so CLI -d can intern defines into StrPool }
  StrPool := PChar(GetMem(MAX_STR_POOL));
  StrPoolLen := 0;
  Tokens := nil;
  TokCap := 0;
  TokCount := 0;
  Types := PType(GetMem(Int64(MAX_TYPES) * SizeOf(TType)));
  Fields := PField(GetMem(Int64(MAX_FIELDS) * SizeOf(TField)));
  Props := PProp(GetMem(Int64(MAX_PROPS) * SizeOf(TProp)));
  VMethods := PVMethod(GetMem(Int64(MAX_VMETHODS) * SizeOf(TVMethod)));
  IntfImpls := PIntfImpl(GetMem(Int64(MAX_IMPLS) * SizeOf(TIntfImpl)));
  Exprs := PExpr(GetMem(Int64(MAX_EXPRS) * SizeOf(TExpr)));
  Stmts := PStmt(GetMem(Int64(MAX_STMTS) * SizeOf(TStmt)));
  CaseArms := PCaseArm(GetMem(Int64(MAX_CASE_ARMS) * SizeOf(TCaseArm)));
  CasePats := PCasePat(GetMem(Int64(MAX_CASE_PATS) * SizeOf(TCasePat)));
  Params := PParam(GetMem(Int64(MAX_PARAMS) * SizeOf(TParam)));
  Locals := PLocal(GetMem(Int64(MAX_LOCALS) * SizeOf(TLocal)));
  Funcs := PFunc(GetMem(Int64(MAX_FUNCS) * SizeOf(TFunc)));
  Globals := PGlobal(GetMem(Int64(MAX_GLOBALS) * SizeOf(TGlobal)));
  Consts := PConst(GetMem(Int64(MAX_CONSTS) * SizeOf(TConst)));
  Syms := PSym(GetMem(Int64(MAX_SYMS) * SizeOf(TSym)));
  StrLits := PStrLit(GetMem(Int64(MAX_STRLITS) * SizeOf(TStrLit)));
  Generics := PGenericDef(GetMem(Int64(MAX_GENERICS) * SizeOf(TGenericDef)));
  GenSpecs := PGenSpec(GetMem(Int64(MAX_SPEC_INST) * SizeOf(TGenSpec)));
  GenTokCap := 8192;
  GenToks := PToken(GetMem(Int64(GenTokCap) * SizeOf(TToken)));
  GenTokCount := 0;

  argc := ParamCount();
  argi := 1;
  while argi <= argc do
  begin
    arg := ParamStr(argi);
    if (arg = '-o') or (arg = '--output') then
    begin
      argi := argi + 1;
      if argi > argc then Fatal(PChar('missing filename after -o'));
      outPath := PChar(ParamStr(argi));
    end
    else if StartsWith(PChar(arg), PChar('--output=')) then
      outPath := PChar(arg) + 9
    else if arg = '--source' then
    begin
      argi := argi + 1;
      if argi > argc then Fatal(PChar('missing filename after --source'));
      inPath := PChar(ParamStr(argi));
    end
    else if StartsWith(PChar(arg), PChar('--source=')) then
      inPath := PChar(arg) + 9
    else if arg = '--target' then
    begin
      argi := argi + 1;
      if argi > argc then Fatal(PChar('missing triple after --target'));
      TargetTriple := PChar(ParamStr(argi));
    end
    else if StartsWith(PChar(arg), PChar('--target=')) then
      TargetTriple := PChar(arg) + 9
    else if arg = '--unit-path' then
    begin
      argi := argi + 1;
      if argi > argc then Fatal(PChar('missing dir after --unit-path'));
      AddUnitPath(PChar(ParamStr(argi)));
    end
    else if StartsWith(PChar(arg), PChar('--unit-path=')) then
      AddUnitPath(PChar(arg) + 12)
    else if StartsWith(PChar(arg), PChar('-Fu')) and (c_strlen(PChar(arg)) > 3) then
      AddUnitPath(PChar(arg) + 3)
    else if StartsWith(PChar(arg), PChar('-Fi')) and (c_strlen(PChar(arg)) > 3) then
      AddIncludePath(PChar(arg) + 3)
    else if StartsWith(PChar(arg), PChar('-I')) and (c_strlen(PChar(arg)) > 2) then
      AddUnitPath(PChar(arg) + 2)
    else if (arg = '-d') or (arg = '--define') then
    begin
      argi := argi + 1;
      if argi > argc then Fatal(PChar('missing symbol after -d'));
      AddDefine(PChar(ParamStr(argi)));
    end
    else if (StartsWith(PChar(arg), PChar('-d')) or StartsWith(PChar(arg), PChar('-D'))) and (c_strlen(PChar(arg)) > 2) then
      AddDefine(PChar(arg) + 2)
    else if (arg = '--blaise-rt') or (arg = '--rt') then
      UseBlaiseRt := 1
    else if arg = '--fpc-rt' then
      UseFpcRt := 1
    else if inPath = nil then
      inPath := PChar(arg)
    else
      Fatal(PChar('unexpected argument'));
    argi := argi + 1;
  end;

  if inPath = nil then
  begin
    c_fprintf(ErrFp, PChar('usage: blaise_s0 <input.pas> [-o <out.pir>] [--target=<triple>] [--unit-path=<dir>] [-Fu<dir>] [-Fi<dir>] [-d <sym>] [--blaise-rt|--fpc-rt]%c'), 10);
    c_exit(1);
  end;

  { Predefine standard target OS/CPU symbols }
  if UseFpcRt = 1 then
  begin
    AddDefine(PChar('fpc'));
    AddDefine(PChar('ver3'));
    AddDefine(PChar('ver3_2'));
    AddDefine(PChar('ver3_2_4'));
    AddDefine(PChar('fpc_little_endian'));
    AddDefine(PChar('endian_little'));
    AddDefine(PChar('fpc_has_type_double'));
    AddDefine(PChar('fpc_has_type_single'));
    AddDefine(PChar('fpc_has_ansistring'));
    AddDefine(PChar('fpc_has_unicodestring'));
    AddDefine(PChar('fpc_objfpc'));
    AddDefine(PChar('fpc_has_cvar'));
  end
  else
    AddDefine(PChar('blaise'));
  AddDefine(PChar('pir'));
  if ContainsStr(TargetTriple, PChar('darwin')) then
  begin
    AddDefine(PChar('darwin')); AddDefine(PChar('bsd')); AddDefine(PChar('posix')); AddDefine(PChar('unix')); AddDefine(PChar('hasunix'));
    if UseFpcRt = 0 then AddDefine(PChar('macos'));
  end
  else if ContainsStr(TargetTriple, PChar('freebsd')) then
  begin
    AddDefine(PChar('freebsd')); AddDefine(PChar('bsd')); AddDefine(PChar('posix')); AddDefine(PChar('unix')); AddDefine(PChar('hasunix'));
  end
  else if ContainsStr(TargetTriple, PChar('windows')) then
  begin
    AddDefine(PChar('windows')); AddDefine(PChar('win64'));
  end
  else
  begin
    AddDefine(PChar('linux')); AddDefine(PChar('posix')); AddDefine(PChar('unix')); AddDefine(PChar('hasunix'));
  end;
  if ContainsStr(TargetTriple, PChar('aarch64')) or ContainsStr(TargetTriple, PChar('arm64')) then
  begin
    AddDefine(PChar('arm64')); AddDefine(PChar('aarch64')); AddDefine(PChar('cpuaarch64')); AddDefine(PChar('cpu64'));
  end
  else if ContainsStr(TargetTriple, PChar('x86_64')) then
  begin
    AddDefine(PChar('x86_64')); AddDefine(PChar('cpux86_64')); AddDefine(PChar('amd64')); AddDefine(PChar('cpu64'));
  end;

  AddUnitPath(DirNameOf(inPath));

  FieldCount := 0;
  PropCount := 0;
  VMethodCount := 0;
  IntfImplCount := 0;
  ExprCount := 0;
  StmtCount := 0;
  CaseArmCount := 0;
  CasePatCount := 0;
  ParamCount2 := 0;
  LocalCount := 0;
  FuncCount := 0;
  GlobalCount := 0;
  ConstCount := 0;
  SymCount := 0;
  StrLitCount := 0;
  ExternCount := 0;
  SigCount := 0;
  UnitCount := 0;
  InUnitInterface := 0;
  CurParseFunc := -1;
  GenericCount := 0;
  GenSpecCount := 0;
  DefAnonCount := 0;
  CapCount := 0;
  TryDepth := 0;
  UsesCliArgs := 0;
  MainBodyStmt := -1;

  InitBuiltinTypes();
  if UseFpcRt = 1 then
  begin
    outPath := outPath; { keep var live }
    if LocateUnitFile(PoolAdd(PChar('system')), PoolAdd(PChar('system'))) <> nil then
      LoadAndParseFile(LocateUnitFile(PoolAdd(PChar('system')), PoolAdd(PChar('system'))), False);
  end;
  LoadAndParseFile(inPath, True);
  InstantiateAllGenerics();
  ResolveAllDecls();

  outIsFile := False;
  if outPath <> nil then
  begin
    OutFp := c_fopen(outPath, PChar('wb'));
    if OutFp = nil then
      FatalLineSym(0, PChar('cannot open output file'), outPath);
    outIsFile := True;
  end
  else
    OutFp := c_fdopen(1, PChar('w'));

  EmitModule(OutFp);
  c_fflush(OutFp);
  if outIsFile then c_fclose(OutFp);
end.
