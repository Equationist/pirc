{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT

  Minimal portable FPC System unit for fpc-pir (compiled with -Us).
}
unit system;

{$mode objfpc}
{$modeswitch advancedrecords}
{$H-}
{$interfaces corba}

interface

const
  MaxInt      = 2147483647;
  MaxLongint  = 2147483647;
  MaxSmallint = 32767;
  MaxInt64    = 9223372036854775807;
  LineEnding  = #10;
  sLineBreak  = #10;
  DirectorySeparator = '/';
  DriveSeparator     = ':';
  ExtensionSeparator = '.';
  PathSeparator      = ':';
  PathDelim          = '/';
  PathSep            = ':';
  DriveDelim         = ':';
  AllFilesMask       = '*';
  AllowDirectorySeparators: set of Char = ['/', '\'];
  AllowDriveSeparators: set of Char = [':'];
  DefaultTextLineBreakStyle = 0;

  fmClosed = $D7B0;
  fmInput  = $D7B1;
  fmOutput = $D7B2;
  fmInOut  = $D7B3;

  vtInteger       = 0;
  vtBoolean       = 1;
  vtChar          = 2;
  vtExtended      = 3;
  vtString        = 4;
  vtPointer       = 5;
  vtPChar         = 6;
  vtObject        = 7;
  vtClass         = 8;
  vtWideChar      = 9;
  vtPWideChar     = 10;
  vtAnsiString    = 11;
  vtCurrency      = 12;
  vtVariant       = 13;
  vtInterface     = 14;
  vtWideString    = 15;
  vtInt64         = 16;
  vtQWord         = 17;
  vtUnicodeString = 18;

  CP_ACP   = 0;
  CP_OEMCP = 1;
  CP_UTF8  = 65001;
  CP_NONE  = $FFFF;

type
  HRESULT = LongInt;
  TSystemCodePage = Word;

  Integer    = LongInt;
  Cardinal   = LongWord;
  DWord      = LongWord;
  SizeInt    = Int64;
  SizeUInt   = QWord;
  Int8       = ShortInt;
  UInt8      = Byte;
  Int16      = SmallInt;
  UInt16     = Word;
  Int32      = LongInt;
  UInt32     = Cardinal;
  UInt64     = QWord;
  PInt8      = ^Int8;
  PUInt8     = ^UInt8;
  PInt16     = ^Int16;
  PUInt16    = ^UInt16;
  PInt32     = ^Int32;
  PUInt32    = ^UInt32;
  PUInt64    = ^UInt64;
  PtrInt     = Int64;
  PtrUInt    = QWord;
  NativeInt  = Int64;
  NativeUInt = QWord;
  ValSInt    = Int64;
  ValUInt    = QWord;
  CodeInt    = LongInt;
  Real       = Double;
  ValReal    = Double;
  Comp       = Int64;

  AnsiChar      = Char;
  UnicodeChar   = WideChar;
  UCS4Char      = DWord;
  PAnsiChar     = ^AnsiChar;
  PChar         = ^Char;
  PWideChar     = ^WideChar;
  PUnicodeChar  = ^UnicodeChar;
  PPointer      = ^Pointer;
  PByte         = ^Byte;
  PShortInt     = ^ShortInt;
  PWord         = ^Word;
  PSmallInt     = ^SmallInt;
  PLongInt      = ^LongInt;
  PLongWord     = ^LongWord;
  PDWord        = ^DWord;
  PInt64        = ^Int64;
  PQWord        = ^QWord;
  PPtrInt       = ^PtrInt;
  PPtrUInt      = ^PtrUInt;
  PSizeInt      = ^SizeInt;
  PBoolean      = ^Boolean;
  PSingle       = ^Single;
  PDouble       = ^Double;
  PReal         = ^Real;
  PExtended     = ^Extended;
  PComp         = ^Comp;
  PCurrency     = ^Currency;
  PValReal      = ^ValReal;
  PShortString  = ^ShortString;
  PString       = ^ShortString;
  PAnsiString   = ^AnsiString;
  PUnicodeString = ^UnicodeString;
  RawByteString = AnsiString;
  UTF8String    = AnsiString;
  TProcedure    = procedure;

  TTypeKind = (
    tkUnknown, tkInteger, tkChar, tkEnumeration, tkFloat,
    tkSet, tkMethod, tkSString, tkLString, tkAString,
    tkWString, tkVariant, tkArray, tkRecord, tkInterface,
    tkClass, tkObject, tkWChar, tkBool, tkInt64, tkQWord,
    tkDynArray, tkInterfaceRaw, tkProcVar, tkUString, tkUChar,
    tkHelper, tkFile, tkClassRef, tkPointer
  );

  jmp_buf = record
    buf: array[0..47] of QWord;
  end;
  TJmpBuf = jmp_buf;
  pjmp_buf = ^jmp_buf;

  PExceptAddr = ^TExceptAddr;
  TExceptAddr = record
    buf: pjmp_buf;
    next: PExceptAddr;
    frametype: LongInt;
  end;

  PGUID = ^TGuid;
  TGuid = packed record
    case Integer of
      1: (
        Data1: DWord;
        Data2: Word;
        Data3: Word;
        Data4: array[0..7] of Byte;
      );
      2: (
        D1: DWord;
        D2: Word;
        D3: Word;
        D4: array[0..7] of Byte;
      );
  end;

  TMethod = record
    Code, Data: Pointer;
  end;

  Int64Rec = packed record
    Lo, Hi: DWord;
  end;

  TFloatSpecial = (fsZero, fsNZero, fsDenormal, fsNDenormal, fsPositive, fsNegative, fsInf, fsNInf, fsNaN);

  TDoubleRec = packed record
    function GetSpecialType: TFloatSpecial;
    function GetMantissa: QWord;
    function GetExponent: Word;
    function GetSign: Boolean;
    property SpecialType: TFloatSpecial read GetSpecialType;
    property Mantissa: QWord read GetMantissa;
    property Exponent: Word read GetExponent;
    property Sign: Boolean read GetSign;
    case Integer of
      0: (Bytes: array[0..7] of Byte);
      1: (Words: array[0..3] of Word);
      2: (Data: QWord);
  end;

  TSingleRec = packed record
    case Integer of
      0: (Bytes: array[0..3] of Byte);
      1: (Words: array[0..1] of Word);
      2: (Data: DWord);
  end;

  TFPCHeapStatus = record
    MaxHeapSize: PtrUInt;
    MaxHeapUsed: PtrUInt;
    CurrHeapSize: PtrUInt;
    CurrHeapUsed: PtrUInt;
    CurrHeapFree: PtrUInt;
  end;

  TextFile = Text;

  CodePointer = Pointer;
  Float32Rec = packed record
    case Integer of
      0: (Value: Single);
      1: (Bits: DWord);
  end;
  Float64 = Double;

  TextRec = record
    Handle: Pointer;
    Mode: LongInt;
    RecSize: LongInt;
    IsText: LongInt;
    Pad: LongInt;
    Path: Pointer;
    Reserved: array[0..3] of QWord;
  end;

  FileRec = record
    Handle: Pointer;
    Mode: LongInt;
    RecSize: LongInt;
    IsText: LongInt;
    Pad: LongInt;
    Path: Pointer;
    Reserved: array[0..3] of QWord;
  end;

  PVarData = ^TVarData;
  TVarData = record
    VType: Word;
    Reserved1, Reserved2, Reserved3: Word;
    VData: array[0..1] of QWord;
  end;

  TInterfaceEntryType = (
    etStandard,
    etVirtualMethodResult,
    etStaticMethodResult,
    etFieldValue,
    etVirtualMethodClass,
    etStaticMethodClass,
    etFieldValueClass
  );

  PInterfaceEntry = ^TInterfaceEntry;
  TInterfaceEntry = record
    IID: PGUID;
    VTable: Pointer;
    IOffset: SizeUInt;
    IIDStr: PShortString;
    IType: TInterfaceEntryType;
  end;

  PInterfaceTable = ^TInterfaceTable;
  TInterfaceTable = record
    EntryCount: SizeUInt;
    Entries: array[0..0] of TInterfaceEntry;
  end;

  TMsgStrTable = record
    Name: PShortString;
    Method: CodePointer;
  end;

  PStringMessageTable = ^TStringMessageTable;
  TStringMessageTable = record
    Count: LongInt;
    MsgStrTable: array[0..0] of TMsgStrTable;
  end;

  TResourceStringRecord = record
    Name: AnsiString;
    CurrentValue: AnsiString;
    DefaultValue: AnsiString;
    HashValue: LongWord;
  end;

  TRelocateThreadVarHandler = function(Offset: DWord): Pointer;

  PVmt = ^TVmt;
  PPVmt = ^PVmt;
  TVmt = record
    vInstanceSize: SizeInt;
    vInstanceSize2: SizeInt;
    vParentRef: PPVmt;
    vClassName: PShortString;
    vDynamicTable: Pointer;
    vMethodTable: Pointer;
    vFieldTable: Pointer;
    vTypeInfo: Pointer;
    vInitTable: Pointer;
    vAutoTable: Pointer;
    vIntfTable: PInterfaceTable;
    vMsgStrPtr: PStringMessageTable;
    vDestroy: CodePointer;
    vNewInstance: CodePointer;
    vFreeInstance: CodePointer;
    vSafeCallException: CodePointer;
    vDefaultHandler: CodePointer;
    vAfterConstruction: CodePointer;
    vBeforeDestruction: CodePointer;
    vDefaultHandlerStr: CodePointer;
    vDispatch: CodePointer;
    vDispatchStr: CodePointer;
    vEquals: CodePointer;
    vGetHashCode: CodePointer;
    vToString: CodePointer;
  private
    function GetvParent: PVmt;
  public
    property vParent: PVmt read GetvParent;
  end;

  TObject = class;
  TClass = class of TObject;

  TObject = class
  public
    constructor Create;
    destructor Destroy; virtual;
    class function NewInstance: TObject; virtual;
    procedure FreeInstance; virtual;
    function SafeCallException(exceptobject: TObject; exceptaddr: CodePointer): HRESULT; virtual;
    procedure DefaultHandler(var message); virtual;
    procedure Free;
    class function InitInstance(instance: Pointer): TObject;
    procedure CleanupInstance;
    function ClassType: TClass;
    class function ClassInfo: Pointer;
    class function ClassName: ShortString;
    class function ClassNameIs(const name: ShortString): Boolean;
    class function ClassParent: TClass;
    class function InstanceSize: PtrInt;
    class function InheritsFrom(AClass: TClass): Boolean;
    procedure AfterConstruction; virtual;
    procedure BeforeDestruction; virtual;
    procedure DefaultHandlerStr(var message); virtual;
    procedure Dispatch(var message); virtual;
    procedure DispatchStr(var message); virtual;
    function Equals(Obj: TObject): Boolean; virtual;
    function GetHashCode: PtrInt; virtual;
    function ToString: AnsiString; virtual;
  end;

  IUnknown = interface
    function QueryInterface(const iid: TGuid; out obj): LongInt;
    function _AddRef: LongInt;
    function _Release: LongInt;
  end;
  IInterface = IUnknown;

  TInterfacedObject = class(TObject, IUnknown)
  protected
    FRefCount: LongInt;
  public
    function QueryInterface(const iid: TGuid; out obj): LongInt;
    function _AddRef: LongInt;
    function _Release: LongInt;
  end;

  TVarRec = record
    case Integer of
      0: (VInteger: LongInt; _pad0: LongInt; VType: Byte);
      1: (VBoolean: Boolean);
      2: (VChar: AnsiChar);
      3: (VExtended: PDouble);
      4: (VString: PShortString);
      5: (VPointer: Pointer);
      6: (VPChar: PAnsiChar);
      7: (VObject: TObject);
      8: (VClass: TClass);
      9: (VWideChar: WideChar);
      10: (VPWideChar: PWideChar);
      11: (VAnsiString: Pointer);
      16: (VInt64: PInt64);
      17: (VQWord: PQWord);
      18: (VUnicodeString: Pointer);
  end;

var
  Input, Output, StdErr: Text;
  {$ifndef FPC_PIR_STAGE0}
  ExitCode: LongInt; external name 'fpc_pir_exitcode';
  InOutRes: Word; external name 'fpc_pir_inoutres';
  {$else}
  ExitCode: LongInt;
  InOutRes: Word;
  {$endif}
  FileMode: Byte;
  DefaultSystemCodePage: TSystemCodePage;

procedure GetMem(out p: Pointer; size: PtrInt); overload;
function GetMem(size: PtrInt): Pointer; overload;
function AllocMem(size: PtrInt): Pointer;
procedure FreeMem(p: Pointer); overload;
procedure FreeMem(p: Pointer; size: PtrInt); overload;
function ReallocMem(var p: Pointer; size: PtrInt): Pointer;
procedure FillChar(var x; count: SizeInt; value: Byte); overload;
procedure FillChar(var x; count: SizeInt; value: AnsiChar); overload;
procedure FillChar(var x; count: SizeInt; value: Boolean); overload;
procedure FillByte(var x; count: SizeInt; value: Byte);
procedure FillWord(var x; count: SizeInt; value: Word);
procedure FillDWord(var x; count: SizeInt; value: DWord);
procedure FillQWord(var x; count: SizeInt; value: QWord);
procedure Move(const source; var dest; count: SizeInt);
function CompareByte(const buf1, buf2; len: SizeInt): SizeInt;
function CompareChar(const buf1, buf2; len: SizeInt): SizeInt;
function CompareWord(const buf1, buf2; len: SizeInt): SizeInt;
function CompareDWord(const buf1, buf2; len: SizeInt): SizeInt;
function IndexByte(const buf; len: SizeInt; b: Byte): SizeInt;
function IndexWord(const buf; len: SizeInt; b: Word): SizeInt;
function IndexDWord(const buf; len: SizeInt; b: DWord): SizeInt;

function ParamCount: LongInt;
function ParamStr(l: LongInt): AnsiString;
function GetProcessID: SizeUInt;
function get_caller_addr(framebp: Pointer): CodePointer;
function get_caller_frame(framebp: Pointer): Pointer;
procedure prefetch(const mem);
procedure Halt(errnum: LongInt); overload;
procedure Halt; overload;
procedure RunError(w: Word); overload;
procedure RunError; overload;
function IOResult: Word;

procedure Assign(var t: Text; const s: AnsiString); overload;
procedure Assign(var f: File; const s: AnsiString); overload;
procedure Reset(var t: Text); overload;
procedure Reset(var f: File; l: LongInt); overload;
procedure Reset(var f: File); overload;
procedure Rewrite(var t: Text); overload;
procedure Rewrite(var f: File; l: LongInt); overload;
procedure Rewrite(var f: File); overload;
procedure Append(var t: Text);
procedure Close(var t: Text); overload;
procedure Close(var f: File); overload;
procedure Flush(var t: Text);
procedure SetTextBuf(var t: Text; var buf); overload;
procedure SetTextBuf(var t: Text; var buf; size: SizeInt); overload;
procedure AssignFile(var t: Text; const name: AnsiString); overload;
procedure AssignFile(var f: File; const name: AnsiString); overload;
procedure CloseFile(var t: Text); overload;
procedure CloseFile(var f: File); overload;
function GetFileHandle(var f: File): LongInt; overload;
function GetFileHandle(var t: Text): LongInt; overload;
function EOF(var t: Text): Boolean; overload;
function EOF(var f: File): Boolean; overload;
function EOF: Boolean; overload;
function EOLn(var t: Text): Boolean; overload;
function EOLn: Boolean; overload;
procedure BlockRead(var f: File; var buf; count: Int64; var result: Int64); overload;
procedure BlockRead(var f: File; var buf; count: LongInt; var result: LongInt); overload;
procedure BlockRead(var f: File; var buf; count: LongInt); overload;
procedure BlockWrite(var f: File; const buf; count: Int64; var result: Int64); overload;
procedure BlockWrite(var f: File; const buf; count: LongInt; var result: LongInt); overload;
procedure BlockWrite(var f: File; const buf; count: LongInt); overload;
function FileSize(var f: File): Int64;
function FilePos(var f: File): Int64;
procedure Seek(var f: File; pos: Int64);
procedure Erase(var f: File); overload;
procedure Erase(var t: Text); overload;
procedure Rename(var f: File; const s: AnsiString); overload;
procedure Rename(var t: Text; const s: AnsiString); overload;
procedure GetDir(drivenr: Byte; var dir: AnsiString); overload;
procedure GetDir(drivenr: Byte; var dir: ShortString); overload;
procedure ChDir(const s: AnsiString);
procedure MkDir(const s: AnsiString);

function UpCase(c: AnsiChar): AnsiChar; overload;
function UpCase(const s: ShortString): ShortString; overload;
function UpCase(const s: AnsiString): AnsiString; overload;
function LowerCase(c: AnsiChar): AnsiChar; overload;
function LowerCase(const s: ShortString): ShortString; overload;
function LowerCase(const s: AnsiString): AnsiString; overload;
function StringOfChar(c: AnsiChar; l: SizeInt): AnsiString;
function Pos(const substr: ShortString; const s: ShortString): SizeInt; overload;
function Pos(const substr: AnsiString; const s: AnsiString): SizeInt; overload;
function Pos(c: AnsiChar; const s: ShortString): SizeInt; overload;
function Pos(c: AnsiChar; const s: AnsiString): SizeInt; overload;
function Chr(b: Byte): AnsiChar;

function Abs(l: LongInt): LongInt; overload;
function Abs(l: Int64): Int64; overload;
function Abs(d: Double): Double; overload;
function Sqr(l: LongInt): LongInt; overload;
function Sqr(l: Int64): Int64; overload;
function Sqr(l: QWord): QWord; overload;
function Sqr(d: Double): Double; overload;
function Sqrt(d: Double): Double;
function Sin(d: Double): Double;
function Cos(d: Double): Double;
function ArcTan(d: Double): Double;
function Ln(d: Double): Double;
function Exp(d: Double): Double;
function Frac(d: Double): Double;
function Int(d: Double): Double;
function Trunc(d: Double): Int64;
function Round(d: Double): Int64;
function Odd(l: LongInt): Boolean; overload;
function Odd(l: Int64): Boolean; overload;
function Swap(x: Word): Word; overload;
function Swap(x: SmallInt): SmallInt; overload;
function Swap(x: DWord): DWord; overload;
function Swap(x: LongInt): LongInt; overload;
function Hi(x: Word): Byte; overload;
function Hi(x: DWord): Word; overload;
function Lo(x: Word): Byte; overload;
function Lo(x: DWord): Word; overload;

function BsfByte(v: Byte): Byte;
function BsfWord(v: Word): Byte;
function BsfDWord(v: DWord): Byte;
function BsfQWord(v: QWord): Byte;
function BsrByte(v: Byte): Byte;
function BsrWord(v: Word): Byte;
function BsrDWord(v: DWord): Byte;
function BsrQWord(v: QWord): Byte;
function PopCnt(v: QWord): Byte; overload;
function PopCnt(v: DWord): Byte; overload;
function PopCnt(v: Word): Byte; overload;
function PopCnt(v: Byte): Byte; overload;
function SwapEndian(v: SmallInt): SmallInt; overload;
function SwapEndian(v: Word): Word; overload;
function SwapEndian(v: LongInt): LongInt; overload;
function SwapEndian(v: DWord): DWord; overload;
function SwapEndian(v: Int64): Int64; overload;
function SwapEndian(v: QWord): QWord; overload;
function NtoLE(v: SmallInt): SmallInt; overload;
function NtoLE(v: Word): Word; overload;
function NtoLE(v: LongInt): LongInt; overload;
function NtoLE(v: DWord): DWord; overload;
function NtoLE(v: Int64): Int64; overload;
function NtoLE(v: QWord): QWord; overload;
function LEtoN(v: SmallInt): SmallInt; overload;
function LEtoN(v: Word): Word; overload;
function LEtoN(v: LongInt): LongInt; overload;
function LEtoN(v: DWord): DWord; overload;
function LEtoN(v: Int64): Int64; overload;
function LEtoN(v: QWord): QWord; overload;
function NtoBE(v: SmallInt): SmallInt; overload;
function NtoBE(v: Word): Word; overload;
function NtoBE(v: LongInt): LongInt; overload;
function NtoBE(v: DWord): DWord; overload;
function NtoBE(v: Int64): Int64; overload;
function NtoBE(v: QWord): QWord; overload;
function BEtoN(v: SmallInt): SmallInt; overload;
function BEtoN(v: Word): Word; overload;
function BEtoN(v: LongInt): LongInt; overload;
function BEtoN(v: DWord): DWord; overload;
function BEtoN(v: Int64): Int64; overload;
function BEtoN(v: QWord): QWord; overload;
function RolByte(v: Byte; d: Byte): Byte;
function RorByte(v: Byte; d: Byte): Byte;
function RolWord(v: Word; d: Byte): Word;
function RorWord(v: Word; d: Byte): Word;
function RolDWord(v: DWord; d: Byte): DWord;
function RorDWord(v: DWord; d: Byte): DWord;
function RolQWord(v: QWord; d: Byte): QWord;
function RorQWord(v: QWord; d: Byte): QWord;
function SarShortint(v: ShortInt; s: Byte): ShortInt;
function SarSmallint(v: SmallInt; s: Byte): SmallInt;
function SarLongint(v: LongInt; s: Byte): LongInt;
function SarInt64(v: Int64; s: Byte): Int64;
function HexStr(val: Int64; cnt: Byte): ShortString; overload;
function HexStr(val: QWord; cnt: Byte): ShortString; overload;
function HexStr(val: Pointer): ShortString; overload;
function OctStr(val: Int64; cnt: Byte): ShortString;
function BinStr(val: Int64; cnt: Byte): ShortString;
function GetFPCHeapStatus: TFPCHeapStatus;
procedure UniqueString(var s: AnsiString); overload;
procedure UniqueString(var s: UnicodeString); overload;
procedure SetCodePage(var s: RawByteString; cp: TSystemCodePage; convert: Boolean = True);
function StringCodePage(const s: RawByteString): TSystemCodePage;
{$ifdef FPC_PIR_STAGE0}
procedure SetString(var s: AnsiString; buf: PAnsiChar; len: SizeInt); overload;
procedure SetString(var s: ShortString; buf: PAnsiChar; len: SizeInt); overload;
{$endif}
function StrLen(p: PAnsiChar): SizeInt;
function StrPas(p: PAnsiChar): ShortString;
function NewStr(const s: ShortString): PShortString;
procedure DisposeStr(p: PShortString);
procedure RmDir(const s: AnsiString);
procedure Truncate(var f: File);
function UnicodeToUtf8(dest: PAnsiChar; maxDestBytes: SizeUInt; source: PUnicodeChar; sourceChars: SizeUInt): SizeUInt; overload;
function UnicodeToUtf8(dest: PAnsiChar; source: PUnicodeChar; maxBytes: SizeInt): SizeInt; overload;
function Utf8ToUnicode(dest: PUnicodeChar; maxDestChars: SizeUInt; source: PAnsiChar; sourceBytes: SizeUInt): SizeUInt;
function Utf8Encode(const s: UnicodeString): RawByteString;
function Utf8Decode(const s: RawByteString): UnicodeString;
function Utf8CodePointLen(P: PAnsiChar; MaxLookAhead: SizeInt; IncludeCombiningDiacriticalMarks: Boolean): SizeInt;
function Align(Addr: PtrUInt; Alignment: PtrUInt): PtrUInt; overload;
function Align(Addr: Pointer; Alignment: PtrUInt): Pointer; overload;

{$ifndef FPC_PIR_STAGE0}
type
  TDynArrayIndex = SizeInt;
  PDynArrayIndex = ^TDynArrayIndex;
  PText = ^Text;
  fpc_stub_dynarray = array of Byte;

function fpc_getmem(size: PtrUInt): Pointer; cdecl; external 'c' name 'fpc_pir_getmem'; compilerproc;
procedure fpc_freemem(p: Pointer); cdecl; external 'c' name 'fpc_pir_freemem'; compilerproc;
procedure fpc_zeromem(p: Pointer; len: SizeUInt); cdecl; external 'c' name 'fpc_rt_zeromem'; compilerproc;
procedure fpc_fillmem(out data; len: SizeUInt; b: Byte); cdecl; external 'c' name 'fpc_pir_fillchar'; compilerproc;

procedure fpc_Shortstr_SetLength(var s: OpenString; len: SizeInt); external 'c' name 'fpc_rt_sstr_setlength'; compilerproc;
procedure fpc_shortstr_assign(len: LongInt; sstr, dstr: Pointer); cdecl; external 'c' name 'fpc_rt_sstr_assign'; compilerproc;
procedure fpc_shortstr_to_shortstr(out res: OpenString; const sstr: ShortString); external 'c' name 'fpc_rt_sstr_to_sstr'; compilerproc;
procedure fpc_shortstr_concat(var dests: OpenString; const s1, s2: ShortString); external 'c' name 'fpc_rt_sstr_concat'; compilerproc;
procedure fpc_shortstr_concat_multi(var dests: OpenString; const sarr: array of PShortString); external 'c' name 'fpc_rt_sstr_concat_multi'; compilerproc;
procedure fpc_shortstr_append_shortstr(var s1: OpenString; const s2: ShortString); external 'c' name 'fpc_rt_sstr_append'; compilerproc;
function fpc_shortstr_compare(const left, right: ShortString): LongInt; cdecl; external 'c' name 'fpc_pir_sstr_cmp'; compilerproc;
function fpc_shortstr_compare_equal(const left, right: ShortString): LongInt; cdecl; external 'c' name 'fpc_pir_sstr_cmp'; compilerproc;
procedure fpc_pchar_to_shortstr(out res: OpenString; p: PChar); external 'c' name 'fpc_rt_pchar_to_sstr'; compilerproc;
function fpc_pchar_length(p: PChar): SizeInt; cdecl; external 'c' name 'fpc_rt_pchar_len'; compilerproc;
function fpc_pwidechar_length(p: PWideChar): SizeInt; cdecl; external 'c' name 'fpc_rt_pwidechar_len'; compilerproc;
procedure fpc_chararray_to_shortstr(out res: OpenString; const arr: array of Char; zerobased: Boolean = True); external 'c' name 'fpc_rt_chararr_to_sstr'; compilerproc;
procedure fpc_shortstr_to_chararray(out res: array of Char; const src: ShortString); external 'c' name 'fpc_rt_sstr_to_chararr'; compilerproc;
function fpc_shortstr_Copy(const s: ShortString; index, count: SizeInt): ShortString; cdecl; external 'c' name 'fpc_rt_sstr_copy'; compilerproc;
function fpc_char_copy(c: Char; index, count: SizeInt): ShortString; cdecl; external 'c' name 'fpc_rt_char_copy'; compilerproc;
procedure fpc_shortstr_delete(var s: ShortString; index, count: SizeInt); cdecl; external 'c' name 'fpc_pir_sstr_delete'; compilerproc;
procedure fpc_shortstr_insert(const source: ShortString; var s: OpenString; index: SizeInt); external 'c' name 'fpc_rt_sstr_insert'; compilerproc;
procedure fpc_shortstr_insert_char(source: Char; var s: OpenString; index: SizeInt); external 'c' name 'fpc_rt_sstr_insert_char'; compilerproc;

function fpc_dynarray_copy(psrc, ti: Pointer; lowidx, count: TDynArrayIndex): fpc_stub_dynarray; cdecl; external 'c' name 'fpc_rt_dynarr_copy'; compilerproc;
function fpc_dynarray_length(p: Pointer): TDynArrayIndex; cdecl; external 'c' name 'fpc_pir_dynarr_len'; compilerproc;
function fpc_dynarray_high(p: Pointer): TDynArrayIndex; cdecl; external 'c' name 'fpc_pir_dynarr_high'; compilerproc;
procedure fpc_dynarray_clear(var p: Pointer; ti: Pointer); cdecl; external 'c' name 'fpc_rt_dynarr_clear'; compilerproc;
procedure fpc_dynarray_decr_ref(var p: Pointer; ti: Pointer); cdecl; external 'c' name 'fpc_rt_dynarr_decr'; compilerproc;
procedure fpc_dynarray_incr_ref(p: Pointer); cdecl; external 'c' name 'fpc_rt_dynarr_incr'; compilerproc;
procedure fpc_dynarray_setlength(var p: Pointer; pti: Pointer; dimcount: SizeInt; dims: PDynArrayIndex); cdecl; external 'c' name 'fpc_rt_dynarr_setlength'; compilerproc;
procedure fpc_dynarray_assign(var dest: Pointer; src, ti: Pointer); cdecl; external 'c' name 'fpc_rt_dynarr_assign'; compilerproc;
procedure fpc_dynarray_delete(var p: Pointer; source, count: SizeInt; pti: Pointer); cdecl; external 'c' name 'fpc_rt_dynarr_delete'; compilerproc;
procedure fpc_dynarray_insert(var p: Pointer; source: SizeInt; data: Pointer; count: SizeInt; pti: Pointer); cdecl; external 'c' name 'fpc_rt_dynarr_insert'; compilerproc;
procedure fpc_dynarray_concat(var dest: Pointer; pti: Pointer; const src1, src2: Pointer); cdecl; external 'c' name 'fpc_rt_dynarr_concat'; compilerproc;
procedure fpc_dynarray_concat_multi(var dest: Pointer; pti: Pointer; const sarr: array of Pointer); external 'c' name 'fpc_rt_dynarr_concat_multi'; compilerproc;

procedure fpc_ShortStr_sint(v: ValSInt; len: SizeInt; out s: OpenString); external 'c' name 'fpc_rt_sstr_sint'; compilerproc;
procedure fpc_shortstr_uint(v: ValUInt; len: SizeInt; out s: OpenString); external 'c' name 'fpc_rt_sstr_uint'; compilerproc;
procedure fpc_ShortStr_Float(d: ValReal; len, fr, rt: SizeInt; out s: OpenString); external 'c' name 'fpc_rt_sstr_float'; compilerproc;
procedure fpc_shortstr_bool(b: Boolean; len: SizeInt; out s: OpenString); external 'c' name 'fpc_rt_sstr_bool'; compilerproc;
procedure fpc_shortstr_enum(ordinal, len: SizeInt; typinfo, ord2strindex: Pointer; out s: OpenString); external 'c' name 'fpc_rt_sstr_enum'; compilerproc;
procedure fpc_shortstr_currency(c: Currency; len, fr: SizeInt; out s: OpenString); external 'c' name 'fpc_rt_sstr_curr'; compilerproc;
procedure fpc_AnsiStr_sint(v: ValSInt; Len: SizeInt; out S: RawByteString; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_ansi_sint'; compilerproc;
procedure fpc_AnsiStr_uint(v: ValUInt; Len: SizeInt; out S: RawByteString; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_ansi_uint'; compilerproc;
procedure fpc_AnsiStr_Float(d: ValReal; len, fr, rt: SizeInt; out s: RawByteString; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_ansi_float'; compilerproc;
procedure fpc_ansistr_bool(b: Boolean; len: SizeInt; out s: RawByteString; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_ansi_bool'; compilerproc;
procedure fpc_ansistr_enum(ordinal, len: SizeInt; typinfo, ord2strindex: Pointer; out s: RawByteString; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_ansi_enum'; compilerproc;
procedure fpc_ansistr_currency(c: Currency; len, fr: SizeInt; out s: RawByteString; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_ansi_curr'; compilerproc;

function fpc_Val_Real_ShortStr(const s: ShortString; out code: ValSInt): ValReal; cdecl; external 'c' name 'fpc_rt_val_real_sstr'; compilerproc;
function fpc_Val_SInt_ShortStr(DestSize: SizeInt; const S: ShortString; out Code: ValSInt): ValSInt; cdecl; external 'c' name 'fpc_rt_val_sint_sstr'; compilerproc;
function fpc_Val_UInt_Shortstr(const S: ShortString; out Code: ValSInt): ValUInt; cdecl; external 'c' name 'fpc_rt_val_uint_sstr'; compilerproc;
function fpc_Val_Real_AnsiStr(const S: RawByteString; out Code: ValSInt): ValReal; cdecl; external 'c' name 'fpc_rt_val_real_ansi'; compilerproc;
function fpc_Val_UInt_AnsiStr(const S: RawByteString; out Code: ValSInt): ValUInt; cdecl; external 'c' name 'fpc_rt_val_uint_ansi'; compilerproc;
function fpc_Val_SInt_AnsiStr(DestSize: SizeInt; const S: RawByteString; out Code: ValSInt): ValSInt; cdecl; external 'c' name 'fpc_rt_val_sint_ansi'; compilerproc;
function fpc_Val_Currency_ShortStr(const s: ShortString; out Code: ValSInt): Currency; cdecl; external 'c' name 'fpc_rt_val_curr_sstr'; compilerproc;
function fpc_Val_Currency_AnsiStr(const s: RawByteString; out Code: ValSInt): Currency; cdecl; external 'c' name 'fpc_rt_val_curr_ansi'; compilerproc;
function fpc_val_enum_shortstr(str2ordindex: Pointer; const s: ShortString; out code: ValSInt): LongInt; cdecl; external 'c' name 'fpc_rt_val_enum_sstr'; compilerproc;
function fpc_Val_enum_ansistr(str2ordindex: Pointer; const s: RawByteString; out code: ValSInt): LongInt; cdecl; external 'c' name 'fpc_rt_val_enum_ansi'; compilerproc;

procedure fpc_ansistr_decr_ref(var S: Pointer); cdecl; external 'c' name 'fpc_rt_ansi_decr'; compilerproc;
procedure fpc_ansistr_incr_ref(S: Pointer); cdecl; external 'c' name 'fpc_pir_ansi_incref'; compilerproc;
procedure fpc_AnsiStr_Assign(var DestS: Pointer; S2: Pointer); cdecl; external 'c' name 'fpc_pir_ansi_assign'; compilerproc;
procedure fpc_AnsiStr_Concat(var DestS: RawByteString; const S1, S2: RawByteString; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_ansi_concat'; compilerproc;
procedure fpc_AnsiStr_Concat_multi(var DestS: RawByteString; const sarr: array of RawByteString; cp: TSystemCodePage); external 'c' name 'fpc_rt_ansi_concat_multi'; compilerproc;
procedure fpc_AnsiStr_To_ShortStr(out res: OpenString; const S2: RawByteString); external 'c' name 'fpc_rt_ansi_to_sstr'; compilerproc;
function fpc_AnsiStr_To_AnsiStr(const S: RawByteString; cp: TSystemCodePage): RawByteString; cdecl; external 'c' name 'fpc_rt_ansi_to_ansi'; compilerproc;
function fpc_ShortStr_To_AnsiStr(const S2: ShortString; cp: TSystemCodePage): RawByteString; cdecl; external 'c' name 'fpc_rt_sstr_to_ansi'; compilerproc;
function fpc_Char_To_AnsiStr(const c: AnsiChar; cp: TSystemCodePage): RawByteString; cdecl; external 'c' name 'fpc_rt_char_to_ansi'; compilerproc;
function fpc_PChar_To_AnsiStr(const p: PAnsiChar; cp: TSystemCodePage): RawByteString; cdecl; external 'c' name 'fpc_rt_pchar_to_ansi'; compilerproc;
function fpc_CharArray_To_AnsiStr(const arr: array of AnsiChar; cp: TSystemCodePage; zerobased: Boolean = True): RawByteString; external 'c' name 'fpc_rt_chararr_to_ansi'; compilerproc;
procedure fpc_ansistr_to_chararray(out res: array of AnsiChar; const src: RawByteString); external 'c' name 'fpc_rt_ansi_to_chararr'; compilerproc;
function fpc_AnsiStr_Compare(const S1, S2: RawByteString): SizeInt; cdecl; external 'c' name 'fpc_rt_ansi_cmp'; compilerproc;
function fpc_AnsiStr_Compare_equal(const S1, S2: RawByteString): SizeInt; cdecl; external 'c' name 'fpc_rt_ansi_cmp'; compilerproc;
procedure fpc_AnsiStr_RangeCheck(p: Pointer; index: SizeInt); cdecl; external 'c' name 'fpc_rt_ansi_rangecheck'; compilerproc;
procedure fpc_AnsiStr_SetLength(var S: RawByteString; l: SizeInt; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_ansi_setlength'; compilerproc;
function fpc_ansistr_Copy(const S: RawByteString; Index, Size: SizeInt): RawByteString; cdecl; external 'c' name 'fpc_pir_ansi_copy'; compilerproc;
procedure fpc_ansistr_insert(const Source: RawByteString; var S: RawByteString; Index: SizeInt); cdecl; external 'c' name 'fpc_pir_ansi_insert'; compilerproc;
procedure fpc_ansistr_delete(var S: RawByteString; Index, Size: SizeInt); cdecl; external 'c' name 'fpc_pir_ansi_delete'; compilerproc;
function fpc_ansistr_Unique(var S: Pointer): Pointer; cdecl; external 'c' name 'fpc_pir_ansi_unique'; compilerproc;

procedure fpc_UnicodeStr_Decr_Ref(var S: Pointer); cdecl; external 'c' name 'fpc_rt_ustr_decr'; compilerproc;
procedure fpc_UnicodeStr_Incr_Ref(S: Pointer); cdecl; external 'c' name 'fpc_rt_ustr_incr'; compilerproc;
procedure fpc_UnicodeStr_To_ShortStr(out res: OpenString; const S2: UnicodeString); external 'c' name 'fpc_rt_ustr_to_sstr'; compilerproc;
function fpc_ShortStr_To_UnicodeStr(const S2: ShortString): UnicodeString; cdecl; external 'c' name 'fpc_rt_sstr_to_ustr'; compilerproc;
function fpc_UnicodeStr_To_AnsiStr(const S2: UnicodeString; cp: TSystemCodePage): AnsiString; cdecl; external 'c' name 'fpc_rt_ustr_to_ansi'; compilerproc;
function fpc_AnsiStr_To_UnicodeStr(const S2: RawByteString): UnicodeString; cdecl; external 'c' name 'fpc_pir_ustr_from_ansi'; compilerproc;
procedure fpc_UnicodeStr_Assign(var S1: Pointer; S2: Pointer); cdecl; external 'c' name 'fpc_rt_ustr_assign'; compilerproc;
procedure fpc_UnicodeStr_Concat(var DestS: UnicodeString; const S1, S2: UnicodeString); cdecl; external 'c' name 'fpc_rt_ustr_concat'; compilerproc;
procedure fpc_UnicodeStr_Concat_multi(var DestS: UnicodeString; const sarr: array of UnicodeString); external 'c' name 'fpc_rt_ustr_concat_multi'; compilerproc;
function fpc_Char_To_UnicodeStr(const c: Char): UnicodeString; cdecl; external 'c' name 'fpc_rt_char_to_ustr'; compilerproc;
function fpc_PChar_To_UnicodeStr(const p: PChar): UnicodeString; cdecl; external 'c' name 'fpc_rt_pchar_to_ustr'; compilerproc;
function fpc_UnicodeStr_Compare(const S1, S2: UnicodeString): SizeInt; cdecl; external 'c' name 'fpc_rt_ustr_cmp'; compilerproc;
function fpc_UnicodeStr_Compare_equal(const S1, S2: UnicodeString): SizeInt; cdecl; external 'c' name 'fpc_rt_ustr_cmp'; compilerproc;
procedure fpc_UnicodeStr_SetLength(var S: UnicodeString; l: SizeInt); cdecl; external 'c' name 'fpc_pir_ustr_setlength'; compilerproc;
function fpc_unicodestr_Copy(const S: UnicodeString; Index, Size: SizeInt): UnicodeString; cdecl; external 'c' name 'fpc_rt_ustr_copy'; compilerproc;
function fpc_unicodestr_Unique(var S: Pointer): Pointer; cdecl; external 'c' name 'fpc_rt_ustr_unique'; compilerproc;
function fpc_Char_To_UChar(const c: Char): UnicodeChar; cdecl; external 'c' name 'fpc_rt_char_to_uchar'; compilerproc;
function fpc_UChar_To_Char(const c: UnicodeChar): Char; cdecl; external 'c' name 'fpc_rt_uchar_to_char'; compilerproc;
function fpc_UChar_To_UnicodeStr(const c: UnicodeChar): UnicodeString; cdecl; external 'c' name 'fpc_rt_uchar_to_ustr'; compilerproc;
function fpc_UChar_To_AnsiStr(const c: UnicodeChar; cp: TSystemCodePage): AnsiString; cdecl; external 'c' name 'fpc_rt_uchar_to_ansi'; compilerproc;
function fpc_UChar_To_ShortStr(const c: WideChar): ShortString; cdecl; external 'c' name 'fpc_rt_uchar_to_sstr'; compilerproc;
function fpc_PWideChar_To_UnicodeStr(const p: PWideChar): UnicodeString; cdecl; external 'c' name 'fpc_rt_pwidechar_to_ustr'; compilerproc;
function fpc_PWideChar_To_AnsiStr(const p: PWideChar; cp: TSystemCodePage): AnsiString; cdecl; external 'c' name 'fpc_rt_pwidechar_to_ansi'; compilerproc;
procedure fpc_PWideChar_To_ShortStr(out res: OpenString; const p: PWideChar); external 'c' name 'fpc_rt_pwidechar_to_sstr'; compilerproc;

function fpc_get_input: PText; cdecl; external 'c' name 'fpc_rt_get_input'; compilerproc;
function fpc_get_output: PText; cdecl; external 'c' name 'fpc_rt_get_output'; compilerproc;
procedure fpc_Write_End(var f: Text); cdecl; external 'c' name 'fpc_rt_write_end'; compilerproc;
procedure fpc_Writeln_End(var f: Text); cdecl; external 'c' name 'fpc_rt_writeln_end'; compilerproc;
procedure fpc_Write_Text_ShortStr(Len: LongInt; var f: Text; const s: String); cdecl; external 'c' name 'fpc_rt_write_sstr'; compilerproc;
procedure fpc_Write_Text_Pchar_as_Array(Len: LongInt; var f: Text; const s: array of Char; zerobased: Boolean = True); external 'c' name 'fpc_rt_write_chararr'; compilerproc;
procedure fpc_Write_Text_PChar_As_Pointer(Len: LongInt; var f: Text; p: PChar); cdecl; external 'c' name 'fpc_rt_write_pchar'; compilerproc;
procedure fpc_Write_Text_AnsiStr(Len: LongInt; var f: Text; const S: RawByteString); cdecl; external 'c' name 'fpc_rt_write_ansi'; compilerproc;
procedure fpc_Write_Text_UnicodeStr(Len: LongInt; var f: Text; const S: UnicodeString); cdecl; external 'c' name 'fpc_rt_write_ustr'; compilerproc;
procedure fpc_Write_Text_SInt(Len: LongInt; var t: Text; l: ValSInt); cdecl; external 'c' name 'fpc_rt_write_i64'; compilerproc;
procedure fpc_Write_Text_UInt(Len: LongInt; var t: Text; l: ValUInt); cdecl; external 'c' name 'fpc_rt_write_u64'; compilerproc;
procedure fpc_Write_Text_Float(rt, fixkomma, Len: LongInt; var t: Text; r: ValReal); cdecl; external 'c' name 'fpc_rt_write_f64'; compilerproc;
procedure fpc_Write_Text_Boolean(Len: LongInt; var t: Text; b: Boolean); cdecl; external 'c' name 'fpc_rt_write_bool'; compilerproc;
procedure fpc_Write_Text_Char(Len: LongInt; var t: Text; c: Char); cdecl; external 'c' name 'fpc_rt_write_char'; compilerproc;
procedure fpc_Write_Text_WideChar(Len: LongInt; var t: Text; c: WideChar); cdecl; external 'c' name 'fpc_rt_write_widechar'; compilerproc;
procedure fpc_Write_Text_Enum(typinfo, ord2strindex: Pointer; len: SizeInt; var t: Text; ordinal: LongInt); cdecl; external 'c' name 'fpc_rt_write_enum'; compilerproc;
procedure fpc_Write_Text_Currency(fixkomma, Len: LongInt; var t: Text; c: Currency); cdecl; external 'c' name 'fpc_rt_write_curr'; compilerproc;
procedure fpc_Read_Text_Enum(str2ordindex: Pointer; var t: Text; out ordinal: LongInt); cdecl; external 'c' name 'fpc_rt_read_enum'; compilerproc;
procedure fpc_Read_Text_Currency(var f: Text; out v: Currency); cdecl; external 'c' name 'fpc_rt_read_curr'; compilerproc;
procedure fpc_Read_End(var f: Text); cdecl; external 'c' name 'fpc_rt_read_end'; compilerproc;
procedure fpc_ReadLn_End(var f: Text); cdecl; external 'c' name 'fpc_rt_readln_end'; compilerproc;
procedure fpc_Read_Text_ShortStr(var f: Text; out s: OpenString); external 'c' name 'fpc_rt_read_sstr'; compilerproc;
procedure fpc_Read_Text_AnsiStr(var f: Text; out s: RawByteString; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_read_ansi'; compilerproc;
procedure fpc_Read_Text_Char(var f: Text; out c: Char); cdecl; external 'c' name 'fpc_rt_read_char'; compilerproc;
procedure fpc_Read_Text_SInt(var f: Text; out l: ValSInt); cdecl; external 'c' name 'fpc_rt_read_i64'; compilerproc;
procedure fpc_Read_Text_UInt(var f: Text; out u: ValUInt); cdecl; external 'c' name 'fpc_rt_read_u64'; compilerproc;
procedure fpc_Read_Text_Float(var f: Text; out v: ValReal); cdecl; external 'c' name 'fpc_rt_read_f64'; compilerproc;

function fpc_abs_real(d: ValReal): ValReal; cdecl; external 'c' name 'fabs'; compilerproc;
function fpc_arctan_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_pir_arctan'; compilerproc;
function fpc_cos_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_pir_cos'; compilerproc;
function fpc_exp_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_pir_exp'; compilerproc;
function fpc_frac_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_pir_frac'; compilerproc;
function fpc_int_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_pir_int'; compilerproc;
function fpc_ln_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_pir_ln'; compilerproc;
function fpc_sin_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_pir_sin'; compilerproc;
function fpc_sqr_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_rt_sqr_f64'; compilerproc;
function fpc_sqrt_real(d: ValReal): ValReal; cdecl; external 'c' name 'fpc_pir_sqrt'; compilerproc;
function fpc_round_real(d: ValReal): Int64; cdecl; external 'c' name 'fpc_pir_round'; compilerproc;
function fpc_trunc_real(d: ValReal): Int64; cdecl; external 'c' name 'fpc_pir_trunc'; compilerproc;

function fpc_do_is(aclass: TClass; aobject: TObject): Boolean; cdecl; external 'c' name 'fpc_rt_is'; compilerproc;
function fpc_do_as(aclass: TClass; aobject: TObject): TObject; cdecl; external 'c' name 'fpc_rt_as'; compilerproc;
procedure fpc_intf_decr_ref(var i: Pointer); cdecl; external 'c' name 'fpc_rt_intf_decr'; compilerproc;
procedure fpc_intf_incr_ref(i: Pointer); cdecl; external 'c' name 'fpc_rt_intf_incr'; compilerproc;
procedure fpc_intf_assign(var D: Pointer; const S: Pointer); cdecl; external 'c' name 'fpc_rt_intf_assign'; compilerproc;

function fpc_PushExceptAddr(Ft: LongInt; _buf, _newaddr: Pointer): pjmp_buf; cdecl; external 'c' name 'fpc_rt_push_exc'; compilerproc;
procedure fpc_Raiseexception(Obj: TObject; AnAddr: CodePointer; AFrame: Pointer); cdecl; external 'c' name 'fpc_rt_raise'; compilerproc;
procedure fpc_PopAddrStack; cdecl; external 'c' name 'fpc_rt_pop_exc'; compilerproc;
function fpc_PopObjectStack: TObject; cdecl; external 'c' name 'fpc_rt_pop_obj'; compilerproc;
function fpc_PopSecondObjectStack: TObject; cdecl; external 'c' name 'fpc_rt_pop_obj2'; compilerproc;
procedure fpc_ReRaise; cdecl; external 'c' name 'fpc_rt_reraise'; compilerproc;
function fpc_Catches(Objtype: TClass): TObject; cdecl; external 'c' name 'fpc_rt_catches'; compilerproc;
function fpc_safecallhandler(obj: TObject): HRESULT; cdecl; external 'c' name 'fpc_rt_safecall_handler'; compilerproc;
function fpc_safecallcheck(res: HRESULT): HRESULT; cdecl; external 'c' name 'fpc_rt_safecall_check'; compilerproc;
procedure fpc_doneexception; cdecl; external 'c' name 'fpc_rt_done_exc'; compilerproc;
procedure fpc_raise_nested; cdecl; external 'c' name 'fpc_rt_raise_nested'; compilerproc;

function fpc_help_constructor(_self: Pointer; var _vmt: Pointer; _vmt_pos: Cardinal): Pointer; cdecl; external 'c' name 'fpc_rt_help_ctor'; compilerproc;
procedure fpc_help_destructor(_self, _vmt: Pointer; vmt_pos: Cardinal); cdecl; external 'c' name 'fpc_rt_help_dtor'; compilerproc;
procedure fpc_help_fail(_self: Pointer; var _vmt: Pointer; vmt_pos: Cardinal); cdecl; external 'c' name 'fpc_rt_help_fail'; compilerproc;
procedure fpc_check_object(_vmt: Pointer); cdecl; external 'c' name 'fpc_rt_check_obj'; compilerproc;
procedure fpc_check_object_ext(vmt, expvmt: Pointer); cdecl; external 'c' name 'fpc_rt_check_obj_ext'; compilerproc;

procedure fpc_Initialize(Data, TypeInfo: Pointer); cdecl; external 'c' name 'fpc_rt_init_rtti'; compilerproc;
procedure fpc_finalize(Data, TypeInfo: Pointer); cdecl; external 'c' name 'fpc_rt_fini_rtti'; compilerproc;
procedure fpc_Addref(Data, TypeInfo: Pointer); cdecl; external 'c' name 'fpc_rt_addref_rtti'; compilerproc;
procedure fpc_DecRef(Data, TypeInfo: Pointer); cdecl; external 'c' name 'fpc_rt_decref_rtti'; compilerproc;
procedure fpc_initialize_array(data, typeinfo: Pointer; count: SizeInt); cdecl; external 'c' name 'fpc_rt_init_arr'; compilerproc;
procedure fpc_finalize_array(data, typeinfo: Pointer; count: SizeInt); cdecl; external 'c' name 'fpc_rt_fini_arr'; compilerproc;
procedure fpc_addref_array(data, typeinfo: Pointer; count: SizeInt); cdecl; external 'c' name 'fpc_rt_addref_arr'; compilerproc;
procedure fpc_decref_array(data, typeinfo: Pointer; count: SizeInt); cdecl; external 'c' name 'fpc_rt_decref_arr'; compilerproc;
function fpc_Copy(Src, Dest, TypeInfo: Pointer): SizeInt; cdecl; external 'c' name 'fpc_rt_copy_rtti'; compilerproc;
procedure fpc_Copy_proc(Src, Dest, TypeInfo: Pointer); cdecl; external 'c' name 'fpc_rt_copy_rtti_proc'; compilerproc;

procedure fpc_varset_load(const l; sourcesize: PtrInt; var dest; size: PtrInt; srcminusdstbase: PtrInt); cdecl; external 'c' name 'fpc_rt_set_load'; compilerproc;
procedure fpc_varset_create_element(b, size: PtrInt; var data); cdecl; external 'c' name 'fpc_rt_set_elem'; compilerproc;
procedure fpc_varset_set(const source; var dest; b, size: PtrInt); cdecl; external 'c' name 'fpc_rt_set_incl'; compilerproc;
procedure fpc_varset_unset(const source; var dest; b, size: PtrInt); cdecl; external 'c' name 'fpc_rt_set_excl'; compilerproc;
procedure fpc_varset_set_range(const orgset; var dest; l, h, size: PtrInt); cdecl; external 'c' name 'fpc_rt_set_range'; compilerproc;
procedure fpc_varset_add_sets(const set1, set2; var dest; size: PtrInt); cdecl; external 'c' name 'fpc_rt_set_union'; compilerproc;
procedure fpc_varset_mul_sets(const set1, set2; var dest; size: PtrInt); cdecl; external 'c' name 'fpc_rt_set_inter'; compilerproc;
procedure fpc_varset_sub_sets(const set1, set2; var dest; size: PtrInt); cdecl; external 'c' name 'fpc_rt_set_diff'; compilerproc;
procedure fpc_varset_symdif_sets(const set1, set2; var dest; size: PtrInt); cdecl; external 'c' name 'fpc_rt_set_symdiff'; compilerproc;
function fpc_varset_comp_sets(const set1, set2; size: PtrInt): Boolean; cdecl; external 'c' name 'fpc_rt_set_eq'; compilerproc;
function fpc_varset_contains_sets(const set1, set2; size: PtrInt): Boolean; cdecl; external 'c' name 'fpc_rt_set_sub'; compilerproc;

procedure fpc_objecterror; cdecl; external 'c' name 'fpc_rt_objecterror'; compilerproc;
procedure fpc_rangeerror; cdecl; external 'c' name 'fpc_rt_rangeerror'; compilerproc;
procedure fpc_divbyzero; cdecl; external 'c' name 'fpc_rt_divbyzero'; compilerproc;
procedure fpc_overflow; cdecl; external 'c' name 'fpc_rt_overflow'; compilerproc;
procedure fpc_iocheck; cdecl; external 'c' name 'fpc_rt_iocheck'; compilerproc;
procedure fpc_stackcheck(stack_size: SizeUInt); cdecl; external 'c' name 'fpc_rt_stackcheck'; compilerproc;
procedure fpc_InitializeUnits; cdecl; external 'c' name 'fpc_rt_init_units'; compilerproc;
procedure fpc_LibInitializeUnits; cdecl; external 'c' name 'fpc_rt_init_units'; compilerproc;
procedure fpc_do_exit; cdecl; external 'c' name 'fpc_rt_do_exit'; compilerproc;
procedure fpc_HandleError(Errno: LongInt); cdecl; external 'c' name 'fpc_pir_runerror'; compilerproc;
procedure fpc_AbstractErrorIntern; cdecl; external 'c' name 'fpc_rt_abstract_error'; compilerproc;
procedure fpc_assert(const Msg, FName: ShortString; LineNo: LongInt; ErrorAddr: Pointer); cdecl; external 'c' name 'fpc_rt_assert'; compilerproc;
function fpc_setjmp(var s: jmp_buf): LongInt; cdecl; external 'c' name '__pir_setjmp'; compilerproc;
procedure fpc_longjmp(var s: jmp_buf; value: LongInt); cdecl; external 'c' name 'longjmp'; compilerproc;
procedure fpc_reset_typed(var f: TypedFile; Size: LongInt); cdecl; external 'c' name 'fpc_rt_reset_typed'; compilerproc;
procedure fpc_rewrite_typed(var f: TypedFile; Size: LongInt); cdecl; external 'c' name 'fpc_rt_rewrite_typed'; compilerproc;
procedure fpc_typed_write(TypeSize: LongInt; var f: TypedFile; const Buf); cdecl; external 'c' name 'fpc_rt_typed_write'; compilerproc;
procedure fpc_typed_read(TypeSize: LongInt; var f: TypedFile; out Buf); cdecl; external 'c' name 'fpc_rt_typed_read'; compilerproc;
procedure fpc_setstring_shortstr(out s: OpenString; buf: PAnsiChar; len: SizeInt); external 'c' name 'fpc_rt_setstring_sstr'; compilerproc;
procedure fpc_setstring_ansistr_pansichar(out s: RawByteString; buf: PAnsiChar; len: SizeInt; cp: TSystemCodePage); cdecl; external 'c' name 'fpc_rt_setstring_ansi'; compilerproc;
procedure fpc_setstring_unicodestr_pwidechar(out s: UnicodeString; buf: PUnicodeChar; len: SizeInt); cdecl; external 'c' name 'fpc_rt_setstring_ustr'; compilerproc;
procedure AbstractError; cdecl; external 'c' name 'fpc_rt_abstract_error';
procedure fpc_dynarray_rangecheck(p: Pointer; i: SizeInt); cdecl; external 'c' name 'fpc_rt_dynarr_rangecheck'; compilerproc;
procedure fpc_variant_init(var v: TVarData); cdecl; external 'c' name 'fpc_rt_var_init'; compilerproc;
procedure fpc_variant_clear(var v: TVarData); cdecl; external 'c' name 'fpc_rt_var_clear'; compilerproc;
procedure fpc_variant_copy(var d: TVarData; const s: TVarData); cdecl; external 'c' name 'fpc_rt_var_copy'; compilerproc;
procedure fpc_variant_copy_overwrite(const s: TVarData; var d: TVarData); cdecl; external 'c' name 'fpc_rt_var_copy_ow'; compilerproc;
function fpc_sarint64(v: Int64; shift: Byte): Int64; cdecl; external 'c' name 'fpc_rt_sar64'; compilerproc;
{$endif}

implementation

function rt_getmem(sz: Int64): Pointer; cdecl; external 'c' name 'fpc_pir_getmem';
function rt_allocmem(sz: Int64): Pointer; cdecl; external 'c' name 'fpc_pir_allocmem';
procedure rt_freemem(p: Pointer); cdecl; external 'c' name 'fpc_pir_freemem';
function rt_reallocmem(p: Pointer; sz: Int64): Pointer; cdecl; external 'c' name 'fpc_pir_reallocmem';
procedure rt_fillchar(dst: Pointer; cnt: Int64; v: Byte); cdecl; external 'c' name 'fpc_pir_fillchar';
procedure rt_fillword(dst: Pointer; cnt: Int64; v: Word); cdecl; external 'c' name 'fpc_pir_fillword';
procedure rt_filldword(dst: Pointer; cnt: Int64; v: DWord); cdecl; external 'c' name 'fpc_pir_filldword';
procedure rt_fillqword(dst: Pointer; cnt: Int64; v: QWord); cdecl; external 'c' name 'fpc_pir_fillqword';
procedure rt_move(src, dst: Pointer; cnt: Int64); cdecl; external 'c' name 'fpc_pir_move';
function rt_comparebyte(a, b: Pointer; len: Int64): Int64; cdecl; external 'c' name 'fpc_pir_comparebyte';
function rt_indexbyte(buf: Pointer; len: Int64; v: Byte): Int64; cdecl; external 'c' name 'fpc_pir_indexbyte';
function rt_indexword(buf: Pointer; len: Int64; v: Word): Int64; cdecl; external 'c' name 'fpc_pir_indexword';
function rt_indexdword(buf: Pointer; len: Int64; v: DWord): Int64; cdecl; external 'c' name 'fpc_pir_indexdword';
function rt_paramcount: LongInt; cdecl; external 'c' name 'fpc_pir_paramcount';
function rt_paramstr(i: LongInt): AnsiString; cdecl; external 'c' name 'fpc_pir_paramstr';
function rt_getpid: Int64; cdecl; external 'c' name 'fpc_pir_getpid';
procedure rt_halt(code: LongInt); cdecl; external 'c' name 'fpc_pir_halt';
procedure rt_runerror(code: LongInt); cdecl; external 'c' name 'fpc_pir_runerror';
function rt_get_inoutres: LongInt; cdecl; external 'c' name 'fpc_pir_get_inoutres';
procedure rt_file_assign(f: Pointer; p: PAnsiChar); cdecl; external 'c' name 'fpc_pir_file_assign';
procedure rt_file_reset(f: Pointer; rsz, istxt: LongInt); cdecl; external 'c' name 'fpc_pir_file_reset';
procedure rt_file_rewrite(f: Pointer; rsz, istxt: LongInt); cdecl; external 'c' name 'fpc_pir_file_rewrite';
procedure rt_file_append(f: Pointer); cdecl; external 'c' name 'fpc_pir_file_append';
procedure rt_file_close(f: Pointer); cdecl; external 'c' name 'fpc_pir_file_close';
procedure rt_flush(f: Pointer); cdecl; external 'c' name 'fpc_pir_flush';
function rt_file_eof(f: Pointer): LongInt; cdecl; external 'c' name 'fpc_pir_file_eof';
function rt_file_eoln(f: Pointer): LongInt; cdecl; external 'c' name 'fpc_pir_file_eoln';
function rt_file_blockread(f, buf: Pointer; cnt: Int64): Int64; cdecl; external 'c' name 'fpc_pir_file_blockread';
function rt_file_blockwrite(f, buf: Pointer; cnt: Int64): Int64; cdecl; external 'c' name 'fpc_pir_file_blockwrite';
function rt_file_size(f: Pointer): Int64; cdecl; external 'c' name 'fpc_pir_file_size';
function rt_file_pos(f: Pointer): Int64; cdecl; external 'c' name 'fpc_pir_file_pos';
procedure rt_file_seek(f: Pointer; pos: Int64); cdecl; external 'c' name 'fpc_pir_file_seek';
procedure rt_file_erase(f: Pointer); cdecl; external 'c' name 'fpc_pir_file_erase';
procedure rt_file_rename(f: Pointer; newn: PAnsiChar); cdecl; external 'c' name 'fpc_pir_file_rename';
function rt_get_current_dir: AnsiString; cdecl; external 'c' name 'fpc_pir_get_current_dir';
function rt_set_current_dir(p: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_set_current_dir';
function rt_mkdir(p: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_mkdir';
function rt_rmdir(p: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_rmdir';
function rt_ansi_unique(ps: Pointer): Pointer; cdecl; external 'c' name 'fpc_pir_ansi_unique';
function rt_ustr_unique(ps: Pointer): Pointer; cdecl; external 'c' name 'fpc_rt_ustr_unique';
function rt_ansi_upcase(const s: AnsiString): AnsiString; cdecl; external 'c' name 'fpc_pir_ansi_upcase';
function rt_ansi_lowercase(const s: AnsiString): AnsiString; cdecl; external 'c' name 'fpc_pir_ansi_lowercase';
function rt_str_of_char(c: Byte; l: Int64): AnsiString; cdecl; external 'c' name 'fpc_pir_str_of_char';
function rt_ansi_pos(const sub, s: AnsiString): Int64; cdecl; external 'c' name 'fpc_pir_ansi_pos';
function rt_ansi_pos_char(c: Byte; const s: AnsiString): Int64; cdecl; external 'c' name 'fpc_pir_ansi_pos_char';
function rt_sstr_pos(sub, s: Pointer): Int64; cdecl; external 'c' name 'fpc_pir_sstr_pos';
function rt_sqrt(x: Double): Double; cdecl; external 'c' name 'fpc_pir_sqrt';
function rt_sin(x: Double): Double; cdecl; external 'c' name 'fpc_pir_sin';
function rt_cos(x: Double): Double; cdecl; external 'c' name 'fpc_pir_cos';
function rt_arctan(x: Double): Double; cdecl; external 'c' name 'fpc_pir_arctan';
function rt_ln(x: Double): Double; cdecl; external 'c' name 'fpc_pir_ln';
function rt_exp(x: Double): Double; cdecl; external 'c' name 'fpc_pir_exp';
function rt_frac(x: Double): Double; cdecl; external 'c' name 'fpc_pir_frac';
function rt_int(x: Double): Double; cdecl; external 'c' name 'fpc_pir_int';
function rt_trunc(x: Double): Int64; cdecl; external 'c' name 'fpc_pir_trunc';
function rt_round(x: Double): Int64; cdecl; external 'c' name 'fpc_pir_round';
function rt_inherits_from(vmt, target: Pointer): LongInt; cdecl; external 'c' name 'fpc_pir_inherits_from';
function rt_class_parent(vmt: Pointer): Pointer; cdecl; external 'c' name 'fpc_pir_class_parent';
function rt_class_name_ansi(vmt: Pointer): AnsiString; cdecl; external 'c' name 'fpc_pir_class_name_ansi';
function rt_obj_alloc(vmt: Pointer): Pointer; cdecl; external 'c' name 'fpc_pir_obj_alloc_fpc';
procedure rt_obj_free(o: Pointer); cdecl; external 'c' name 'fpc_pir_obj_free';

constructor TObject.Create;
begin
end;

destructor TObject.Destroy;
begin
end;

class function TObject.NewInstance: TObject;
begin
  Result := TObject(rt_obj_alloc(Pointer(Self)));
end;

procedure TObject.FreeInstance;
begin
  CleanupInstance;
  rt_obj_free(Pointer(Self));
end;

function TObject.SafeCallException(exceptobject: TObject; exceptaddr: CodePointer): HRESULT;
begin
  Result := 0;
end;

procedure TObject.DefaultHandler(var message);
begin
end;

class function TObject.InitInstance(instance: Pointer): TObject;
begin
  if instance <> nil then
    PPointer(instance)^ := Pointer(Self);
  Result := TObject(instance);
end;

procedure TObject.CleanupInstance;
begin
end;

procedure TObject.Free;
begin
  if Self <> nil then
    Destroy;
end;

class function TObject.ClassInfo: Pointer;
begin
  Result := nil;
end;

class function TObject.ClassNameIs(const name: ShortString): Boolean;
begin
  Result := UpCase(ClassName) = UpCase(name);
end;

class function TObject.ClassParent: TClass;
begin
  if Self = nil then Exit(nil);
  Result := TClass(rt_class_parent(Pointer(Self)));
end;

procedure TObject.DefaultHandlerStr(var message);
begin
end;

procedure TObject.Dispatch(var message);
begin
end;

procedure TObject.DispatchStr(var message);
begin
end;

function TObject.Equals(Obj: TObject): Boolean;
begin
  Result := Pointer(Self) = Pointer(Obj);
end;

function TObject.GetHashCode: PtrInt;
begin
  Result := PtrInt(Pointer(Self));
end;

function TObject.ClassType: TClass;
var
  p: PPointer;
begin
  p := PPointer(Self);
  Result := TClass(p^);
end;

class function TObject.ClassName: ShortString;
var
  p: PShortString;
begin
  if Self = nil then Exit('');
  p := PVmt(Self)^.vClassName;
  if p <> nil then Result := p^
  else Result := '';
end;

class function TObject.InheritsFrom(AClass: TClass): Boolean;
begin
  Result := rt_inherits_from(Pointer(Self), Pointer(AClass)) <> 0;
end;

class function TObject.InstanceSize: PtrInt;
var
  p: PInt64;
begin
  p := PInt64(Self);
  Result := p^;
end;

procedure TObject.AfterConstruction;
begin
end;

procedure TObject.BeforeDestruction;
begin
end;

function TObject.ToString: AnsiString;
begin
  Result := ClassName;
end;

function TInterfacedObject.QueryInterface(const iid: TGuid; out obj): LongInt;
begin
  Result := -1;
end;

function TInterfacedObject._AddRef: LongInt;
begin
  FRefCount := FRefCount + 1;
  Result := FRefCount;
end;

function TInterfacedObject._Release: LongInt;
begin
  FRefCount := FRefCount - 1;
  Result := FRefCount;
end;

function TVmt.GetvParent: PVmt;
begin
  Result := PVmt(rt_class_parent(Pointer(@Self)));
end;

function TDoubleRec.GetSign: Boolean;
begin
  Result := (Data shr 63) <> 0;
end;

function TDoubleRec.GetExponent: Word;
begin
  Result := Word((Data shr 52) and $7FF);
end;

function TDoubleRec.GetMantissa: QWord;
begin
  Result := Data and QWord($000FFFFFFFFFFFFF);
end;

function TDoubleRec.GetSpecialType: TFloatSpecial;
var
  e: Word;
  m: QWord;
  s: Boolean;
begin
  s := GetSign;
  e := GetExponent;
  m := GetMantissa;
  if e = 0 then
  begin
    if m = 0 then
    begin
      if s then Result := fsNZero else Result := fsZero;
    end
    else
    begin
      if s then Result := fsNDenormal else Result := fsDenormal;
    end;
  end
  else if e = $7FF then
  begin
    if m = 0 then
    begin
      if s then Result := fsNInf else Result := fsInf;
    end
    else
      Result := fsNaN;
  end
  else
  begin
    if s then Result := fsNegative else Result := fsPositive;
  end;
end;

procedure GetMem(out p: Pointer; size: PtrInt);
begin
  p := rt_getmem(size);
end;

function GetMem(size: PtrInt): Pointer;
begin
  Result := rt_getmem(size);
end;

function AllocMem(size: PtrInt): Pointer;
begin
  Result := rt_allocmem(size);
end;

procedure FreeMem(p: Pointer);
begin
  rt_freemem(p);
end;

procedure FreeMem(p: Pointer; size: PtrInt);
begin
  rt_freemem(p);
end;

function ReallocMem(var p: Pointer; size: PtrInt): Pointer;
begin
  p := rt_reallocmem(p, size);
  Result := p;
end;

procedure FillChar(var x; count: SizeInt; value: Byte);
begin
  rt_fillchar(@x, count, value);
end;

procedure FillChar(var x; count: SizeInt; value: AnsiChar);
begin
  rt_fillchar(@x, count, Byte(value));
end;

procedure FillChar(var x; count: SizeInt; value: Boolean);
begin
  rt_fillchar(@x, count, Byte(value));
end;

procedure FillByte(var x; count: SizeInt; value: Byte);
begin
  rt_fillchar(@x, count, value);
end;

procedure FillWord(var x; count: SizeInt; value: Word);
begin
  rt_fillword(@x, count, value);
end;

procedure FillDWord(var x; count: SizeInt; value: DWord);
begin
  rt_filldword(@x, count, value);
end;

procedure FillQWord(var x; count: SizeInt; value: QWord);
begin
  rt_fillqword(@x, count, value);
end;

procedure Move(const source; var dest; count: SizeInt);
begin
  rt_move(@source, @dest, count);
end;

function CompareByte(const buf1, buf2; len: SizeInt): SizeInt;
begin
  Result := rt_comparebyte(@buf1, @buf2, len);
end;

function CompareChar(const buf1, buf2; len: SizeInt): SizeInt;
begin
  Result := rt_comparebyte(@buf1, @buf2, len);
end;

function CompareWord(const buf1, buf2; len: SizeInt): SizeInt;
var
  p1, p2: PWord;
  i: SizeInt;
begin
  p1 := @buf1; p2 := @buf2;
  for i := 0 to len - 1 do
  begin
    if p1[i] <> p2[i] then
    begin
      if p1[i] < p2[i] then Result := -1 else Result := 1;
      Exit;
    end;
  end;
  Result := 0;
end;

function CompareDWord(const buf1, buf2; len: SizeInt): SizeInt;
var
  p1, p2: PDWord;
  i: SizeInt;
begin
  p1 := @buf1; p2 := @buf2;
  for i := 0 to len - 1 do
  begin
    if p1[i] <> p2[i] then
    begin
      if p1[i] < p2[i] then Result := -1 else Result := 1;
      Exit;
    end;
  end;
  Result := 0;
end;

function IndexByte(const buf; len: SizeInt; b: Byte): SizeInt;
begin
  Result := rt_indexbyte(@buf, len, b);
end;

function IndexWord(const buf; len: SizeInt; b: Word): SizeInt;
begin
  Result := rt_indexword(@buf, len, b);
end;

function IndexDWord(const buf; len: SizeInt; b: DWord): SizeInt;
begin
  Result := rt_indexdword(@buf, len, b);
end;

function ParamCount: LongInt;
begin
  Result := rt_paramcount();
end;

function ParamStr(l: LongInt): AnsiString;
begin
  Result := rt_paramstr(l);
end;

function GetProcessID: SizeUInt;
begin
  Result := SizeUInt(rt_getpid);
end;

function get_caller_addr(framebp: Pointer): CodePointer;
begin
  Result := nil;
end;

function get_caller_frame(framebp: Pointer): Pointer;
begin
  Result := nil;
end;

procedure prefetch(const mem);
begin
end;

procedure Halt(errnum: LongInt);
begin
  rt_halt(errnum);
end;

procedure Halt;
begin
  rt_halt(ExitCode);
end;

procedure RunError(w: Word);
begin
  rt_runerror(LongInt(w));
end;

procedure RunError;
begin
  rt_runerror(1);
end;

function IOResult: Word;
begin
  Result := Word(rt_get_inoutres());
end;

procedure Assign(var t: Text; const s: AnsiString);
begin
  rt_file_assign(@t, PAnsiChar(s));
end;

procedure Assign(var f: File; const s: AnsiString);
begin
  rt_file_assign(@f, PAnsiChar(s));
end;

procedure Reset(var t: Text);
begin
  rt_file_reset(@t, 1, 1);
end;

procedure Reset(var f: File; l: LongInt);
begin
  rt_file_reset(@f, l, 0);
end;

procedure Reset(var f: File);
begin
  rt_file_reset(@f, 128, 0);
end;

procedure Rewrite(var t: Text);
begin
  rt_file_rewrite(@t, 1, 1);
end;

procedure Rewrite(var f: File; l: LongInt);
begin
  rt_file_rewrite(@f, l, 0);
end;

procedure Rewrite(var f: File);
begin
  rt_file_rewrite(@f, 128, 0);
end;

procedure Append(var t: Text);
begin
  rt_file_append(@t);
end;

procedure Close(var t: Text);
begin
  rt_file_close(@t);
end;

procedure Close(var f: File);
begin
  rt_file_close(@f);
end;

procedure Flush(var t: Text);
begin
  rt_flush(@t);
end;

procedure SetTextBuf(var t: Text; var buf);
begin
end;

procedure SetTextBuf(var t: Text; var buf; size: SizeInt);
begin
end;

procedure AssignFile(var t: Text; const name: AnsiString);
begin
  Assign(t, name);
end;

procedure AssignFile(var f: File; const name: AnsiString);
begin
  Assign(f, name);
end;

procedure CloseFile(var t: Text);
begin
  Close(t);
end;

procedure CloseFile(var f: File);
begin
  Close(f);
end;

function GetFileHandle(var f: File): LongInt;
begin
  Result := 0;
end;

function GetFileHandle(var t: Text): LongInt;
begin
  Result := 0;
end;

function EOF(var t: Text): Boolean;
begin
  Result := rt_file_eof(@t) <> 0;
end;

function EOF(var f: File): Boolean;
begin
  Result := rt_file_eof(@f) <> 0;
end;

function EOF: Boolean;
begin
  Result := rt_file_eof(nil) <> 0;
end;

function EOLn(var t: Text): Boolean;
begin
  Result := rt_file_eoln(@t) <> 0;
end;

function EOLn: Boolean;
begin
  Result := rt_file_eoln(nil) <> 0;
end;

procedure BlockRead(var f: File; var buf; count: Int64; var result: Int64);
begin
  result := rt_file_blockread(@f, @buf, count);
end;

procedure BlockRead(var f: File; var buf; count: LongInt; var result: LongInt);
begin
  result := LongInt(rt_file_blockread(@f, @buf, Int64(count)));
end;

procedure BlockRead(var f: File; var buf; count: LongInt);
begin
  rt_file_blockread(@f, @buf, Int64(count));
end;

procedure BlockWrite(var f: File; const buf; count: Int64; var result: Int64);
begin
  result := rt_file_blockwrite(@f, @buf, count);
end;

procedure BlockWrite(var f: File; const buf; count: LongInt; var result: LongInt);
begin
  result := LongInt(rt_file_blockwrite(@f, @buf, Int64(count)));
end;

procedure BlockWrite(var f: File; const buf; count: LongInt);
begin
  rt_file_blockwrite(@f, @buf, Int64(count));
end;

function FileSize(var f: File): Int64;
begin
  Result := rt_file_size(@f);
end;

function FilePos(var f: File): Int64;
begin
  Result := rt_file_pos(@f);
end;

procedure Seek(var f: File; pos: Int64);
begin
  rt_file_seek(@f, pos);
end;

procedure Erase(var f: File);
begin
  rt_file_erase(@f);
end;

procedure Erase(var t: Text);
begin
  rt_file_erase(@t);
end;

procedure Rename(var f: File; const s: AnsiString);
begin
  rt_file_rename(@f, PAnsiChar(s));
end;

procedure Rename(var t: Text; const s: AnsiString);
begin
  rt_file_rename(@t, PAnsiChar(s));
end;

procedure GetDir(drivenr: Byte; var dir: AnsiString);
begin
  dir := rt_get_current_dir();
end;

procedure GetDir(drivenr: Byte; var dir: ShortString);
begin
  dir := rt_get_current_dir();
end;

procedure ChDir(const s: AnsiString);
begin
  rt_set_current_dir(PAnsiChar(s));
end;

procedure MkDir(const s: AnsiString);
begin
  rt_mkdir(PAnsiChar(s));
end;

function UpCase(c: AnsiChar): AnsiChar;
begin
  if (c >= 'a') and (c <= 'z') then Result := AnsiChar(Byte(c) - 32)
  else Result := c;
end;

function UpCase(const s: ShortString): ShortString;
var
  i: Integer;
begin
  Result := s;
  for i := 1 to Length(Result) do
    Result[i] := UpCase(Result[i]);
end;

function UpCase(const s: AnsiString): AnsiString;
begin
  Result := rt_ansi_upcase(s);
end;

function LowerCase(c: AnsiChar): AnsiChar;
begin
  if (c >= 'A') and (c <= 'Z') then Result := AnsiChar(Byte(c) + 32)
  else Result := c;
end;

function LowerCase(const s: ShortString): ShortString;
var
  i: Integer;
begin
  Result := s;
  for i := 1 to Length(Result) do
    Result[i] := LowerCase(Result[i]);
end;

function LowerCase(const s: AnsiString): AnsiString;
begin
  Result := rt_ansi_lowercase(s);
end;

function StringOfChar(c: AnsiChar; l: SizeInt): AnsiString;
begin
  Result := rt_str_of_char(Byte(c), l);
end;

function Pos(const substr: ShortString; const s: ShortString): SizeInt;
begin
  Result := rt_sstr_pos(@substr, @s);
end;

function Pos(const substr: AnsiString; const s: AnsiString): SizeInt;
begin
  Result := rt_ansi_pos(substr, s);
end;

function Pos(c: AnsiChar; const s: ShortString): SizeInt;
var
  i: SizeInt;
begin
  for i := 1 to Length(s) do
    if s[i] = c then Exit(i);
  Result := 0;
end;

function Pos(c: AnsiChar; const s: AnsiString): SizeInt;
begin
  Result := rt_ansi_pos_char(Byte(c), s);
end;

function Chr(b: Byte): AnsiChar;
begin
  Result := AnsiChar(b);
end;

function Abs(l: LongInt): LongInt;
begin
  if l < 0 then Result := -l else Result := l;
end;

function Abs(l: Int64): Int64;
begin
  if l < 0 then Result := -l else Result := l;
end;

function Abs(d: Double): Double;
begin
  if d < 0.0 then Result := -d else Result := d;
end;

function Sqr(l: LongInt): LongInt;
begin
  Result := l * l;
end;

function Sqr(l: Int64): Int64;
begin
  Result := l * l;
end;

function Sqr(l: QWord): QWord;
begin
  Result := l * l;
end;

function Sqr(d: Double): Double;
begin
  Result := d * d;
end;

function Sqrt(d: Double): Double;
begin
  Result := rt_sqrt(d);
end;

function Sin(d: Double): Double;
begin
  Result := rt_sin(d);
end;

function Cos(d: Double): Double;
begin
  Result := rt_cos(d);
end;

function ArcTan(d: Double): Double;
begin
  Result := rt_arctan(d);
end;

function Ln(d: Double): Double;
begin
  Result := rt_ln(d);
end;

function Exp(d: Double): Double;
begin
  Result := rt_exp(d);
end;

function Frac(d: Double): Double;
begin
  Result := rt_frac(d);
end;

function Int(d: Double): Double;
begin
  Result := rt_int(d);
end;

function Trunc(d: Double): Int64;
begin
  Result := rt_trunc(d);
end;

function Round(d: Double): Int64;
begin
  Result := rt_round(d);
end;

function Odd(l: LongInt): Boolean;
begin
  Result := (l and 1) <> 0;
end;

function Odd(l: Int64): Boolean;
begin
  Result := (l and 1) <> 0;
end;

function Swap(x: Word): Word;
begin
  Result := Word(((x and $FF) shl 8) or ((x shr 8) and $FF));
end;

function Swap(x: SmallInt): SmallInt;
begin
  Result := SmallInt(Swap(Word(x)));
end;

function Swap(x: DWord): DWord;
begin
  Result := ((x and $FFFF) shl 16) or ((x shr 16) and $FFFF);
end;

function Swap(x: LongInt): LongInt;
begin
  Result := LongInt(Swap(DWord(x)));
end;

function Hi(x: Word): Byte;
begin
  Result := Byte(x shr 8);
end;

function Hi(x: DWord): Word;
begin
  Result := Word(x shr 16);
end;

function Lo(x: Word): Byte;
begin
  Result := Byte(x and $FF);
end;

function Lo(x: DWord): Word;
begin
  Result := Word(x and $FFFF);
end;

function BsfByte(v: Byte): Byte;
var i: Byte;
begin
  if v = 0 then Exit(255);
  for i := 0 to 7 do if ((v shr i) and 1) <> 0 then Exit(i);
  Result := 255;
end;

function BsfWord(v: Word): Byte;
var i: Byte;
begin
  if v = 0 then Exit(255);
  for i := 0 to 15 do if ((v shr i) and 1) <> 0 then Exit(i);
  Result := 255;
end;

function BsfDWord(v: DWord): Byte;
var i: Byte;
begin
  if v = 0 then Exit(255);
  for i := 0 to 31 do if ((v shr i) and 1) <> 0 then Exit(i);
  Result := 255;
end;

function BsfQWord(v: QWord): Byte;
var i: Byte;
begin
  if v = 0 then Exit(255);
  for i := 0 to 63 do if ((v shr i) and 1) <> 0 then Exit(i);
  Result := 255;
end;

function BsrByte(v: Byte): Byte;
var i: Integer;
begin
  if v = 0 then Exit(255);
  for i := 7 downto 0 do if ((v shr i) and 1) <> 0 then Exit(Byte(i));
  Result := 255;
end;

function BsrWord(v: Word): Byte;
var i: Integer;
begin
  if v = 0 then Exit(255);
  for i := 15 downto 0 do if ((v shr i) and 1) <> 0 then Exit(Byte(i));
  Result := 255;
end;

function BsrDWord(v: DWord): Byte;
var i: Integer;
begin
  if v = 0 then Exit(255);
  for i := 31 downto 0 do if ((v shr i) and 1) <> 0 then Exit(Byte(i));
  Result := 255;
end;

function BsrQWord(v: QWord): Byte;
var i: Integer;
begin
  if v = 0 then Exit(255);
  for i := 63 downto 0 do if ((v shr i) and 1) <> 0 then Exit(Byte(i));
  Result := 255;
end;

function PopCnt(v: QWord): Byte;
var c: Byte;
begin
  c := 0;
  while v <> 0 do begin c := c + Byte(v and 1); v := v shr 1; end;
  Result := c;
end;

function PopCnt(v: DWord): Byte;
begin
  Result := PopCnt(QWord(v));
end;

function PopCnt(v: Word): Byte;
begin
  Result := PopCnt(QWord(v));
end;

function PopCnt(v: Byte): Byte;
begin
  Result := PopCnt(QWord(v));
end;

function SwapEndian(v: Word): Word;
begin
  Result := Word(((v and $FF) shl 8) or ((v shr 8) and $FF));
end;

function SwapEndian(v: SmallInt): SmallInt;
begin
  Result := SmallInt(SwapEndian(Word(v)));
end;

function SwapEndian(v: DWord): DWord;
begin
  Result := ((v and $FF) shl 24) or ((v and $FF00) shl 8) or ((v shr 8) and $FF00) or ((v shr 24) and $FF);
end;

function SwapEndian(v: LongInt): LongInt;
begin
  Result := LongInt(SwapEndian(DWord(v)));
end;

function SwapEndian(v: QWord): QWord;
var lo32, hi32: DWord;
begin
  lo32 := SwapEndian(DWord(v and $FFFFFFFF));
  hi32 := SwapEndian(DWord(v shr 32));
  Result := (QWord(lo32) shl 32) or QWord(hi32);
end;

function SwapEndian(v: Int64): Int64;
begin
  Result := Int64(SwapEndian(QWord(v)));
end;

function NtoLE(v: SmallInt): SmallInt; begin Result := v; end;
function NtoLE(v: Word): Word; begin Result := v; end;
function NtoLE(v: LongInt): LongInt; begin Result := v; end;
function NtoLE(v: DWord): DWord; begin Result := v; end;
function NtoLE(v: Int64): Int64; begin Result := v; end;
function NtoLE(v: QWord): QWord; begin Result := v; end;
function LEtoN(v: SmallInt): SmallInt; begin Result := v; end;
function LEtoN(v: Word): Word; begin Result := v; end;
function LEtoN(v: LongInt): LongInt; begin Result := v; end;
function LEtoN(v: DWord): DWord; begin Result := v; end;
function LEtoN(v: Int64): Int64; begin Result := v; end;
function LEtoN(v: QWord): QWord; begin Result := v; end;
function NtoBE(v: SmallInt): SmallInt; begin Result := SwapEndian(v); end;
function NtoBE(v: Word): Word; begin Result := SwapEndian(v); end;
function NtoBE(v: LongInt): LongInt; begin Result := SwapEndian(v); end;
function NtoBE(v: DWord): DWord; begin Result := SwapEndian(v); end;
function NtoBE(v: Int64): Int64; begin Result := SwapEndian(v); end;
function NtoBE(v: QWord): QWord; begin Result := SwapEndian(v); end;
function BEtoN(v: SmallInt): SmallInt; begin Result := SwapEndian(v); end;
function BEtoN(v: Word): Word; begin Result := SwapEndian(v); end;
function BEtoN(v: LongInt): LongInt; begin Result := SwapEndian(v); end;
function BEtoN(v: DWord): DWord; begin Result := SwapEndian(v); end;
function BEtoN(v: Int64): Int64; begin Result := SwapEndian(v); end;
function BEtoN(v: QWord): QWord; begin Result := SwapEndian(v); end;

function RolByte(v: Byte; d: Byte): Byte;
var s: Byte;
begin
  s := d and 7;
  if s = 0 then Exit(v);
  Result := Byte((v shl s) or (v shr (8 - s)));
end;

function RorByte(v: Byte; d: Byte): Byte;
var s: Byte;
begin
  s := d and 7;
  if s = 0 then Exit(v);
  Result := Byte((v shr s) or (v shl (8 - s)));
end;

function RolWord(v: Word; d: Byte): Word;
var s: Byte;
begin
  s := d and 15;
  if s = 0 then Exit(v);
  Result := Word((v shl s) or (v shr (16 - s)));
end;

function RorWord(v: Word; d: Byte): Word;
var s: Byte;
begin
  s := d and 15;
  if s = 0 then Exit(v);
  Result := Word((v shr s) or (v shl (16 - s)));
end;

function RolDWord(v: DWord; d: Byte): DWord;
var s: Byte;
begin
  s := d and 31;
  if s = 0 then Exit(v);
  Result := (v shl s) or (v shr (32 - s));
end;

function RorDWord(v: DWord; d: Byte): DWord;
var s: Byte;
begin
  s := d and 31;
  if s = 0 then Exit(v);
  Result := (v shr s) or (v shl (32 - s));
end;

function RolQWord(v: QWord; d: Byte): QWord;
var s: Byte;
begin
  s := d and 63;
  if s = 0 then Exit(v);
  Result := (v shl s) or (v shr (64 - s));
end;

function RorQWord(v: QWord; d: Byte): QWord;
var s: Byte;
begin
  s := d and 63;
  if s = 0 then Exit(v);
  Result := (v shr s) or (v shl (64 - s));
end;

function SarShortint(v: ShortInt; s: Byte): ShortInt;
begin
  Result := ShortInt(SarInt64(Int64(v), s and 7));
end;

function SarSmallint(v: SmallInt; s: Byte): SmallInt;
begin
  Result := SmallInt(SarInt64(Int64(v), s and 15));
end;

function SarLongint(v: LongInt; s: Byte): LongInt;
begin
  Result := LongInt(SarInt64(Int64(v), s and 31));
end;

function SarInt64(v: Int64; s: Byte): Int64;
var k: Byte;
begin
  k := s and 63;
  if v >= 0 then Result := Int64(QWord(v) shr k)
  else Result := Int64((QWord(v) shr k) or (not (QWord($FFFFFFFFFFFFFFFF) shr k)));
end;

function HexStr(val: QWord; cnt: Byte): ShortString;
const
  HexDigits: array[0..15] of AnsiChar = ('0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F');
var
  i: Integer;
  c: Integer;
begin
  c := cnt;
  if c > 16 then c := 16;
  if c < 1 then c := 1;
  SetLength(Result, c);
  for i := c downto 1 do
  begin
    Result[i] := HexDigits[val and 15];
    val := val shr 4;
  end;
end;

function HexStr(val: Int64; cnt: Byte): ShortString;
begin
  Result := HexStr(QWord(val), cnt);
end;

function HexStr(val: Pointer): ShortString;
begin
  Result := HexStr(QWord(PtrUInt(val)), 16);
end;

function OctStr(val: Int64; cnt: Byte): ShortString;
var
  i, c: Integer;
  u: QWord;
begin
  c := cnt;
  if c > 22 then c := 22;
  if c < 1 then c := 1;
  u := QWord(val);
  SetLength(Result, c);
  for i := c downto 1 do
  begin
    Result[i] := AnsiChar(48 + Byte(u and 7));
    u := u shr 3;
  end;
end;

function BinStr(val: Int64; cnt: Byte): ShortString;
var
  i, c: Integer;
  u: QWord;
begin
  c := cnt;
  if c > 64 then c := 64;
  if c < 1 then c := 1;
  u := QWord(val);
  SetLength(Result, c);
  for i := c downto 1 do
  begin
    Result[i] := AnsiChar(48 + Byte(u and 1));
    u := u shr 1;
  end;
end;

function GetFPCHeapStatus: TFPCHeapStatus;
begin
  Result.MaxHeapSize := 0;
  Result.MaxHeapUsed := 0;
  Result.CurrHeapSize := 0;
  Result.CurrHeapUsed := 0;
  Result.CurrHeapFree := 0;
end;

procedure UniqueString(var s: AnsiString);
begin
  rt_ansi_unique(@s);
end;

procedure UniqueString(var s: UnicodeString);
begin
  rt_ustr_unique(@s);
end;

procedure SetCodePage(var s: RawByteString; cp: TSystemCodePage; convert: Boolean);
begin
end;

function StringCodePage(const s: RawByteString): TSystemCodePage;
begin
  Result := 65001;
end;

function rt_ansi_new(p: PAnsiChar; l: Int64): AnsiString; cdecl; external 'c' name 'fpc_pir_ansi_new';
function c_sys_strlen(p: PAnsiChar): Int64; cdecl; external 'c' name 'strlen';

{$ifdef FPC_PIR_STAGE0}
procedure SetString(var s: AnsiString; buf: PAnsiChar; len: SizeInt);
begin
  s := rt_ansi_new(buf, len);
end;

procedure SetString(var s: ShortString; buf: PAnsiChar; len: SizeInt);
var
  i: SizeInt;
begin
  if len > 255 then len := 255;
  if len < 0 then len := 0;
  SetLength(s, len);
  if (buf <> nil) and (len > 0) then
    for i := 1 to len do s[i] := buf[i - 1];
end;
{$endif}

function StrLen(p: PAnsiChar): SizeInt;
begin
  if p = nil then Exit(0);
  Result := c_sys_strlen(p);
end;

function StrPas(p: PAnsiChar): ShortString;
begin
  SetString(Result, p, StrLen(p));
end;

function NewStr(const s: ShortString): PShortString;
begin
  if Length(s) = 0 then
  begin
    Result := nil;
    Exit;
  end;
  Result := PShortString(GetMem(Length(s) + 1));
  Result^ := s;
end;

procedure DisposeStr(p: PShortString);
begin
  if p <> nil then FreeMem(Pointer(p));
end;

procedure RmDir(const s: AnsiString);
begin
  rt_rmdir(PAnsiChar(s));
end;

procedure Truncate(var f: File);
begin
end;

function UnicodeToUtf8(dest: PAnsiChar; maxDestBytes: SizeUInt; source: PUnicodeChar; sourceChars: SizeUInt): SizeUInt;
var i: SizeUInt;
begin
  i := 0;
  while (i < sourceChars) and (i + 1 < maxDestBytes) do
  begin
    dest[i] := AnsiChar(Byte(Word(source[i]) and $FF));
    i := i + 1;
  end;
  if maxDestBytes > 0 then dest[i] := #0;
  Result := i + 1;
end;

function UnicodeToUtf8(dest: PAnsiChar; source: PUnicodeChar; maxBytes: SizeInt): SizeInt;
var n: SizeUInt;
begin
  n := 0;
  if source <> nil then
    while source[n] <> #0 do n := n + 1;
  Result := SizeInt(UnicodeToUtf8(dest, SizeUInt(maxBytes), source, n));
end;

function Utf8ToUnicode(dest: PUnicodeChar; maxDestChars: SizeUInt; source: PAnsiChar; sourceBytes: SizeUInt): SizeUInt;
var i: SizeUInt;
begin
  i := 0;
  while (i < sourceBytes) and (i + 1 < maxDestChars) do
  begin
    dest[i] := WideChar(Word(Byte(source[i])));
    i := i + 1;
  end;
  if maxDestChars > 0 then dest[i] := #0;
  Result := i + 1;
end;

function Utf8Encode(const s: UnicodeString): RawByteString;
begin
  Result := AnsiString(s);
end;

function Utf8Decode(const s: RawByteString): UnicodeString;
begin
  Result := UnicodeString(s);
end;

function Utf8CodePointLen(P: PAnsiChar; MaxLookAhead: SizeInt; IncludeCombiningDiacriticalMarks: Boolean): SizeInt;
var
  B: Byte;
begin
  if (P = nil) or (MaxLookAhead <= 0) then Exit(0);
  B := Byte(P[0]);
  if B < $80 then Result := 1
  else if (B and $E0) = $C0 then Result := 2
  else if (B and $F0) = $E0 then Result := 3
  else if (B and $F8) = $F0 then Result := 4
  else Result := 1;
  if Result > MaxLookAhead then Result := MaxLookAhead;
end;

function Align(Addr: PtrUInt; Alignment: PtrUInt): PtrUInt;
var
  Tmp: PtrUInt;
begin
  if Alignment <= 1 then Exit(Addr);
  Tmp := Addr + (Alignment - 1);
  Result := Tmp - (Tmp mod Alignment);
end;

function Align(Addr: Pointer; Alignment: PtrUInt): Pointer;
begin
  Result := Pointer(Align(PtrUInt(Addr), Alignment));
end;

end.
