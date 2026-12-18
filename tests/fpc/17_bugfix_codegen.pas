program bugfix_codegen;
{$mode objfpc}
{$H+}
{$goto on}

uses
  SysUtils;

type
  TMyDiv = record
    quot: LongInt;
    rem: LongInt;
  end;

  TMyLDiv = record
    quot: Int64;
    rem: Int64;
  end;

  TInAddr = record
    s_addr: LongWord;
  end;

  TPackedInner = packed record
    tag: Byte;
    val: Int64;
    w: Word;
  end;

  TPackedOuter = packed record
    pad: Byte;
    inner: TPackedInner;
    tail: Byte;
  end;

  TBigRec = record
    a, b, c, d: Int64;
  end;

  TClassBase = class
  public
    class function Kind: LongInt; virtual;
  end;

  TClassSub = class(TClassBase)
  public
    class function Kind: LongInt; override;
  end;

  TClassRef = class of TClassBase;
  TClassKindFn = function: LongInt of object;

  TSmallSet = set of 0..31;

function c_div(numer, denom: LongInt): TMyDiv; cdecl; external 'c' name 'div';
function c_ldiv(numer, denom: Int64): TMyLDiv; cdecl; external 'c' name 'ldiv';
function c_inet_ntoa(addr: TInAddr): PChar; cdecl; external 'c' name 'inet_ntoa';
function pal_getpid: LongInt; cdecl; external name '__pir_os_getpid';

class function TClassBase.Kind: LongInt;
begin
  Result := 10;
end;

class function TClassSub.Kind: LongInt;
begin
  Result := 20;
end;

{ Bug 1: ByteBool normalization & boolean xor }
procedure TestByteBool;
var
  b1, b2: ByteBool;
  pb: Boolean;
  r1, r2, r3, r4, r5: LongInt;
begin
  b1 := ByteBool(Byte(2));
  b2 := ByteBool(Byte(3));
  pb := True;

  if b1 then r1 := 1 else r1 := 0;
  if not b1 then r2 := 1 else r2 := 0;
  if (b1 xor b2) then r3 := 1 else r3 := 0;      { True xor True = False -> 0 }
  if (b1 xor pb) then r4 := 1 else r4 := 0;      { True xor True = False -> 0 }
  if (b1 xor False) then r5 := 1 else r5 := 0;   { True xor False = True -> 1 }
  WriteLn('bbool:', r1, ' ', r2, ' ', r3, ' ', r4, ' ', r5);
end;

{ Bug 2: Nested unaligned packed record fields & unaligned Fill/Index }
procedure TestPackedAndUnaligned;
var
  po: TPackedOuter;
  p: ^Int64;
  buf: array[0..31] of Byte;
  iw, id: SizeInt;
  qval: QWord;
begin
  po.pad := $AA;
  po.inner.tag := $55;
  po.inner.val := $1122334455667788;
  po.inner.w := $BEEF;
  po.tail := $CC;
  Inc(po.inner.val, 2);
  p := @po.inner.val;
  WriteLn('packed:', po.pad, ' ', po.inner.tag, ' ', Unaligned(p^), ' ', po.inner.w, ' ', po.tail);

  FillChar(buf[0], SizeOf(buf), 0);
  FillWord(buf[1], 4, $1234);
  iw := IndexWord(buf[1], 4, $1234);
  FillDWord(buf[3], 3, $89ABCDEF);
  id := IndexDWord(buf[3], 3, $89ABCDEF);
  FillQWord(buf[5], 2, $0102030405060708);
  Move(buf[5], qval, SizeOf(qval));
  WriteLn('unaligned:', iw, ' ', id, ' ', qval);
end;

{ Bug 3: Mixed-width right shift }
procedure TestMixedShift;
var
  x: LongInt;
  s: Int64;
  r1: LongInt;
  u: LongWord;
  r2: LongWord;
begin
  x := -1;
  s := 1;
  r1 := x shr s;
  u := $80000000;
  r2 := u shr s;
  WriteLn('shift:', r1, ' ', r2);
end;

{ Bug 4: Nested procedure loadparentfpn across sibling & multi-level parents }
function TestNestedParentFP(base: LongInt): LongInt;
var
  outerVal: LongInt;

  function Sib(k: LongInt): LongInt;
  begin
    Result := outerVal + k;
  end;

  function Mid(m: LongInt): LongInt;
  var
    midVal: LongInt;

    function Leaf(n: LongInt): LongInt;
    begin
      { Leaf calls Sib (parent is TestNestedParentFP, depth delta = 2)
        and reads both midVal (depth 1) and outerVal (depth 2). }
      Result := Sib(n) + midVal + outerVal;
    end;

  begin
    midVal := m * 10;
    Result := Leaf(m + 1) + Sib(2);
  end;

begin
  outerVal := base;
  Result := Mid(3);
end;

{ Bug 5: Nested procedure accessing outer sret Result (record and ShortString) }
function TestNestedSretRec(x: Int64): TBigRec;

  procedure FillIt;
  begin
    Result.a := x;
    Result.b := x + 1;
    Result.c := x + 2;
    Result.d := x + 3;
  end;

begin
  FillIt;
end;

function TestNestedSretSStr(const s: ShortString): ShortString;

  procedure SetRes;
  begin
    Result := s + '!';
  end;

begin
  SetRes;
end;

{ Bug 6: Exit / Break / Continue / goto inside try..finally and try..except }
var
  UnwindLog: AnsiString;

procedure AppendLog(const s: AnsiString);
begin
  if UnwindLog <> '' then
    UnwindLog := UnwindLog + ',';
  UnwindLog := UnwindLog + s;
end;

function TestExitInTryFinally: LongInt;
begin
  Result := 0;
  try
    try
      AppendLog('e1');
      Result := 42;
      Exit;
    finally
      AppendLog('f_inner');
    end;
  finally
    AppendLog('f_outer');
  end;
  AppendLog('unreachable');
end;

procedure TestBreakContinueInTry;
var
  i: LongInt;
begin
  for i := 1 to 4 do
  begin
    try
      if i = 2 then
      begin
        AppendLog('cont2');
        Continue;
      end;
      if i = 3 then
      begin
        AppendLog('brk3');
        Break;
      end;
      AppendLog('i' + IntToStr(i));
    finally
      AppendLog('fl' + IntToStr(i));
    end;
  end;
end;

procedure TestGotoInTry;
label
  SkipLbl;
begin
  try
    try
      AppendLog('g_in');
      goto SkipLbl;
      AppendLog('g_bad');
    SkipLbl:
      AppendLog('g_lbl');
    finally
      AppendLog('gf_in');
    end;
  finally
    AppendLog('gf_out');
  end;
  AppendLog('g_done');
end;

procedure TestExitInTryExceptAndSubsequentExc;
  procedure LeaveExcept;
  begin
    try
      AppendLog('te_enter');
      Exit;
    except
      AppendLog('te_bad');
    end;
  end;
begin
  LeaveExcept;
  { Verify exception stack wasn't corrupted by Exit out of try..except }
  try
    raise Exception.Create('after_exit');
  except
    on E: Exception do
      AppendLog('caught:' + E.Message);
  end;
end;

{ Bug 7: Nested try..except inside finally must not clobber outer exception }
procedure TestNestedExceptInFinally;
begin
  try
    try
      raise Exception.Create('outer_exc');
    finally
      try
        raise Exception.Create('inner_exc');
      except
        on E: Exception do
          AppendLog('fin_caught:' + E.Message);
      end;
    end;
  except
    on E: Exception do
      AppendLog('outer_caught:' + E.Message);
  end;
end;

{ Bug 8: Method pointer to virtual class method on metaclass }
procedure TestMetaClassMethodPtr;
var
  cr: TClassRef;
  fn: TClassKindFn;
  k1, k2: LongInt;
begin
  cr := TClassBase;
  fn := @cr.Kind;
  k1 := fn();
  cr := TClassSub;
  fn := @cr.Kind;
  k2 := fn();
  WriteLn('metaptr:', k1, ' ', k2);
end;

{ Bug 9: Small-set Include/Exclude & range with out-of-range ordinals }
procedure TestSmallSetBounds;
var
  s: TSmallSet;
  lo, hi: LongInt;
  c1, c2, c3, c4: LongInt;
begin
  s := [1, 3];
  lo := 64;
  Include(s, lo);       { must NOT wrap 64 mod 64 -> bit 0! }
  hi := 65;
  Exclude(s, hi);       { must NOT wrap 65 mod 64 -> clear bit 1! }
  if 0 in s then c1 := 1 else c1 := 0;
  if 1 in s then c2 := 1 else c2 := 0;
  if 3 in s then c3 := 1 else c3 := 0;

  lo := 5;
  hi := 2;
  s := [lo..hi];        { empty range }
  if (0 in s) or (2 in s) or (5 in s) then c4 := 1 else c4 := 0;
  WriteLn('setbounds:', c1, ' ', c2, ' ', c3, ' ', c4);
end;

{ Bug 10 & 11: leading underscore extern & C ABI struct-by-value }
procedure TestCAbiAndExtern;
var
  pid: LongInt;
  d: TMyDiv;
  ld: TMyLDiv;
  ia: TInAddr;
  ip: AnsiString;
  pidOk: LongInt;
begin
  pid := pal_getpid;
  if pid > 0 then pidOk := 1 else pidOk := 0;
  d := c_div(17, 5);
  ld := c_ldiv(10000000007, 1000);
  ia.s_addr := $0100007F; { 127.0.0.1 in network byte order (little-endian host) }
  ip := AnsiString(c_inet_ntoa(ia));
  WriteLn('cabi:', pidOk, ' ', d.quot, ' ', d.rem, ' ', ld.quot, ' ', ld.rem, ' ', ip);
end;

{ Bug 14: Arithmetic shift right SarShortint/SarSmallint/SarLongint }
procedure TestSar;
var
  a: ShortInt;
  b: SmallInt;
  c: LongInt;
begin
  a := -3;
  b := -3;
  c := -1;
  WriteLn('sar:', SarShortint(a, 1), ' ', SarSmallint(b, 1), ' ',
          SarLongint(c, 1), ' ', SarLongint(-3, 1));
end;

{ Bug 22: Lossless float bit constants, intrinsics, Abs(ShortInt) }
procedure TestFloatAndIntrinsics;
var
  dBits: QWord;
  sBits: LongWord;
  eBits: QWord;
  d, e: Double;
  s: Single;
  si: ShortInt;
  dw: LongWord;
begin
  d := -0.0;
  s := -0.0;
  { 1.0000000000000002 = 1 + 2^-52 (0x3FF0000000000001): lossy FloatToStr rounds to 1.0 }
  e := 1.0000000000000002;
  Move(d, dBits, 8);
  Move(s, sBits, 4);
  Move(e, eBits, 8);
  si := -5;
  dw := $12345678;
  WriteLn('floats:', dBits = QWord($8000000000000000), ' ',
          sBits = LongWord($80000000), ' ',
          eBits = QWord($3FF0000000000001));
  WriteLn('intr:', Abs(si), ' ', BsfDWord($00100000), ' ', BsrDWord($00100000), ' ',
          PopCnt(LongWord($F0F0)), ' ', SwapEndian(dw), ' ',
          RolDWord(LongWord($80000001), 1), ' ', RorDWord(LongWord($80000001), 1));
end;

var
  br: TBigRec;
  er: LongInt;
begin
  TestByteBool;
  TestPackedAndUnaligned;
  TestMixedShift;
  WriteLn('nestedfp:', TestNestedParentFP(7));
  br := TestNestedSretRec(100);
  WriteLn('sret:', br.a, ' ', br.b, ' ', br.c, ' ', br.d, ' ', TestNestedSretSStr('hi'));
  UnwindLog := '';
  er := TestExitInTryFinally;
  TestBreakContinueInTry;
  TestGotoInTry;
  TestExitInTryExceptAndSubsequentExc;
  TestNestedExceptInFinally;
  WriteLn('unwind:', er, '|', UnwindLog);
  TestMetaClassMethodPtr;
  TestSmallSetBounds;
  TestCAbiAndExtern;
  TestSar;
  TestFloatAndIntrinsics;
end.
