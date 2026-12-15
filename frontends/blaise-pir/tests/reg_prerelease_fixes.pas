program reg_prerelease_fixes;

uses
  SysUtils;

type
  TIntOpenArrFn = function(const A: array of Int32): Int32;
  TIntOpenArrMeth = function(const A: array of Int32): Int32 of object;
  TIntOpenArrRef = reference to function(const A: array of Int32): Int32;
  TIntDyn = array of Int32;
  TIntStat3 = array[0..2] of Int32;

  TSummer = class
  public
    Bias: Int32;
    constructor Create(ABias: Int32);
    function SumOpen(const A: array of Int32): Int32;
  end;

  TTrackedEnum = class
  private
    FIdx: Int32;
    FLimit: Int32;
  public
    constructor Create(ALimit: Int32);
    destructor Destroy; override;
    function MoveNext: Boolean;
    function GetCurrent: Int32;
    property Current: Int32 read GetCurrent;
  end;

  TTrackedRange = class
  private
    FLimit: Int32;
  public
    constructor Create(ALimit: Int32);
    function GetEnumerator: TTrackedEnum;
  end;

function rt_abs_i32(N: Int32): Int32; cdecl; external name '_AbsInt';
function rt_abs_i64(N: Int64): Int64; cdecl; external name '_AbsInt64';
function rt_fmt_float_spec(V: Float64; Spec: Int32; Prec: Int32): string; cdecl; external name '_FormatFloatSpec';

var
  GEnumCreated: Int32;
  GEnumDestroyed: Int32;

constructor TSummer.Create(ABias: Int32);
begin
  inherited Create();
  Bias := ABias;
end;

function TSummer.SumOpen(const A: array of Int32): Int32;
var
  I: Int32;
begin
  Result := Bias;
  for I := 0 to High(A) do
    Result := Result + A[I];
end;

constructor TTrackedEnum.Create(ALimit: Int32);
begin
  inherited Create();
  FIdx := 0;
  FLimit := ALimit;
  Inc(GEnumCreated);
end;

destructor TTrackedEnum.Destroy;
begin
  Inc(GEnumDestroyed);
  inherited Destroy();
end;

function TTrackedEnum.MoveNext: Boolean;
begin
  if FIdx < FLimit then
  begin
    Inc(FIdx);
    Result := True;
  end
  else
    Result := False;
end;

function TTrackedEnum.GetCurrent: Int32;
begin
  Result := FIdx * 10;
end;

constructor TTrackedRange.Create(ALimit: Int32);
begin
  inherited Create();
  FLimit := ALimit;
end;

function TTrackedRange.GetEnumerator: TTrackedEnum;
begin
  Result := TTrackedEnum.Create(FLimit);
end;

{ BLAISE-2: proc var taking open array }
function FreeSumOpen(const A: array of Int32): Int32;
var
  I: Int32;
begin
  Result := 0;
  for I := 0 to High(A) do
    Result := Result + A[I];
end;

function ForwardViaProcVar(Fn: TIntOpenArrFn; const A: array of Int32): Int32;
begin
  Result := Fn(A);
end;

procedure TestProcVarOpenArray;
var
  Fn: TIntOpenArrFn;
  Meth: TIntOpenArrMeth;
  RefFn: TIntOpenArrRef;
  Obj: TSummer;
  StatArr: TIntStat3;
  DynArr: TIntDyn;
  Scale: Int32;
  R1, R2, R3, R4, R5, R6, R7: Int32;
begin
  Fn := @FreeSumOpen;
  StatArr[0] := 1; StatArr[1] := 2; StatArr[2] := 3;
  SetLength(DynArr, 4);
  DynArr[0] := 4; DynArr[1] := 5; DynArr[2] := 6; DynArr[3] := 7;

  R1 := Fn([10, 20, 30]);
  R2 := Fn([]);
  R3 := Fn(StatArr);
  R4 := Fn(DynArr);
  R5 := ForwardViaProcVar(Fn, [100, 23]);

  Obj := TSummer.Create(5);
  Meth := @Obj.SumOpen;
  R6 := Meth([10, 20]);

  Scale := 2;
  RefFn := function(const A: array of Int32): Int32
  var
    I: Int32;
  begin
    Result := 0;
    for I := 0 to High(A) do
      Result := Result + A[I] * Scale;
  end;
  R7 := RefFn(DynArr);

  WriteLn('oa_pv=', R1, ',', R2, ',', R3, ',', R4, ',', R5, ',', R6, ',', R7);
end;

{ BLAISE-3: int + ptr arithmetic }
procedure TestIntPlusPtr;
var
  Arr: array[0..4] of Int32;
  P, Q1, Q2, Q3: ^Int32;
  Bytes: array[0..3] of UInt8;
  BP, BQ: ^UInt8;
  Idx32: Int32;
  Idx64: Int64;
begin
  Arr[0] := 11; Arr[1] := 22; Arr[2] := 33; Arr[3] := 44; Arr[4] := 55;
  P := @Arr[0];
  Idx32 := 3;
  Idx64 := 4;
  Q1 := 2 + P;
  Q2 := Idx32 + P;
  Q3 := Idx64 + P;

  Bytes[0] := 7; Bytes[1] := 8; Bytes[2] := 9; Bytes[3] := 10;
  BP := @Bytes[0];
  BQ := 2 + BP;

  WriteLn('int_ptr=', Q1^, ',', Q2^, ',', Q3^, ',', (P + 1)^, ',', (Q3 - 2)^, ',', BQ^);
end;

{ BLAISE-4: nested try..except / try..finally with 768-byte exception frame }
procedure RaiseInner;
begin
  raise Exception.Create('boom-768');
end;

procedure TestExceptions768;
var
  Log: string;
begin
  Log := '';
  try
    try
      try
        RaiseInner();
      finally
        Log := Log + 'fin1;';
      end;
    except
      on E: Exception do
      begin
        Log := Log + E.Message + ';';
        raise;
      end;
    end;
  except
    on E2: Exception do
      Log := Log + 'outer:' + E2.Message;
  end;
  WriteLn('exc768=', Log);
end;

{ BLAISE-5: for-in class enumerator released on normal end, Break, and early Exit }
function ForInNormal(R: TTrackedRange): Int32;
var
  X: Int32;
begin
  Result := 0;
  for X in R do
    Result := Result + X;
end;

function ForInBreak(R: TTrackedRange): Int32;
var
  X: Int32;
begin
  Result := 0;
  for X in R do
  begin
    Result := Result + X;
    if X = 20 then Break;
  end;
end;

function ForInEarlyExit(R: TTrackedRange): Int32;
var
  X: Int32;
begin
  for X in R do
    if X = 20 then Exit(X + 5);
  Result := -1;
end;

function ForInNestedEarlyExit(R1, R2: TTrackedRange): Int32;
var
  X, Y: Int32;
begin
  for X in R1 do
    for Y in R2 do
      if (X = 20) and (Y = 10) then
        Exit(X + Y);
  Result := -1;
end;

procedure TestForInCleanup;
var
  R1, R2: TTrackedRange;
  V1, V2, V3, V4: Int32;
  C1, D1, C2, D2, C3, D3, C4, D4: Int32;
begin
  GEnumCreated := 0;
  GEnumDestroyed := 0;
  R1 := TTrackedRange.Create(4);
  R2 := TTrackedRange.Create(3);

  V1 := ForInNormal(R1);
  C1 := GEnumCreated; D1 := GEnumDestroyed;

  V2 := ForInBreak(R1);
  C2 := GEnumCreated; D2 := GEnumDestroyed;

  V3 := ForInEarlyExit(R1);
  C3 := GEnumCreated; D3 := GEnumDestroyed;

  V4 := ForInNestedEarlyExit(R1, R2);
  C4 := GEnumCreated; D4 := GEnumDestroyed;

  WriteLn('forin_vals=', V1, ',', V2, ',', V3, ',', V4);
  WriteLn('forin_rc=', C1, ':', D1, ',', C2, ':', D2, ',', C3, ':', D3, ',', C4, ':', D4);
end;

{ BLAISE-7: _AbsInt/_AbsInt64 unsigned negation, _FormatFloatSpec validation, _ProcessExecute fd cleanup }
procedure TestRuntimeHardening;
var
  A1, A2, A3: Int32;
  B1, B2, B3: Int64;
  SValid, SBadS, SBadN, SBadZ: string;
  P: Pointer;
  Out1, Out2: string;
begin
  A1 := rt_abs_i32(-42);
  A2 := rt_abs_i32(42);
  A3 := rt_abs_i32(Low(Int32));

  B1 := rt_abs_i64(-1000000000000);
  B2 := rt_abs_i64(1000000000000);
  B3 := rt_abs_i64(Low(Int64));
  WriteLn('abs=', A1, ',', A2, ',', A3 = Low(Int32), ',', B1, ',', B2, ',', B3 = Low(Int64));

  SValid := rt_fmt_float_spec(1.5, Ord('f'), 2);
  SBadS := rt_fmt_float_spec(1.5, Ord('s'), 2);
  SBadN := rt_fmt_float_spec(1.5, Ord('n'), -1);
  SBadZ := rt_fmt_float_spec(1.5, 0, -1);
  WriteLn('fltspec=', SValid, ',', SBadS, ',', SBadN, ',', SBadZ);

  P := ProcessCreate();
  ProcessSetExe(P, '/bin/echo');
  ProcessAddArg(P, 'ok-proc');
  { Execute twice without reading first output to exercise closing prior out_fd }
  ProcessExecute(P);
  ProcessWaitOnExit(P);
  ProcessExecute(P);
  Out1 := Trim(ProcessReadOutput(P));
  ProcessWaitOnExit(P);
  Out2 := IntToStr(ProcessExitCode(P));
  ProcessFree(P);
  WriteLn('proc=', Out1, ',', Out2);
end;

begin
  TestProcVarOpenArray();
  TestIntPlusPtr();
  TestExceptions768();
  TestForInCleanup();
  TestRuntimeHardening();
end.
