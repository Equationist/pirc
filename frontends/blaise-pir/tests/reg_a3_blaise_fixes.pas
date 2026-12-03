program reg_a3_blaise_fixes;

uses
  SysUtils;

type
  TNode = class
  public
    Val: Int32;
    Next: TNode;
    constructor Create(AVal: Int32; ANext: TNode);
  end;

  TFoo = class
  public
    Tag: Int32;
    OnMake: function: String of object;
    constructor Create(ATag: Int32);
    function Work: Int32;
    function MakeStr: String; virtual;
  end;

  TBar = class(TFoo)
  public
    function MakeStr: String; override;
    procedure CallInheritedDiscard;
  end;

  TMethodFn = function: Int32 of object;
  TClosureFn = reference to function: Int32;
  TIntDyn = array of Int32;

  TFloatRec = record
    static var
      RecF: Float64;
    var
      X: Int32;
  end;

  TGenFloat<T> = class
  public
    static var
      GF: Float64;
    var
      Val: T;
  end;

constructor TNode.Create(AVal: Int32; ANext: TNode);
begin
  inherited Create();
  Val := AVal;
  Next := ANext;
end;

constructor TFoo.Create(ATag: Int32);
begin
  inherited Create();
  Tag := ATag;
end;

function TFoo.Work: Int32;
begin
  Result := Tag;
end;

function TFoo.MakeStr: String;
begin
  Result := 'foo-' + IntToStr(Tag);
end;

function TBar.MakeStr: String;
begin
  Result := 'bar-' + IntToStr(Tag);
end;

procedure TBar.CallInheritedDiscard;
begin
  inherited MakeStr();
end;

var
  GLog: String;

function ExitInTryFinally(ABail: Boolean): Int32;
begin
  Result := 10;
  try
    try
      if ABail then
        Exit(42);
      Result := 99;
    finally
      GLog := GLog + 'inner;';
    end;
  finally
    GLog := GLog + 'outer;';
  end;
end;

function ExitInTryExcept: Int32;
begin
  try
    Exit(77);
  except
    Result := -1;
  end;
end;

procedure TestTryUnwind;
var
  I, R: Int32;
  Caught: Boolean;
begin
  GLog := '';
  R := ExitInTryFinally(True);
  WriteLn('exit_tf=', R, ' log=', GLog);

  R := ExitInTryExcept();
  WriteLn('exit_te=', R);

  { Verify g_exc_top is clean after Exit inside try..finally / try..except }
  Caught := False;
  try
    raise Exception.Create('after-exit');
  except
    on E: Exception do
      Caught := (E.Message = 'after-exit');
  end;
  WriteLn('raise_after_exit=', Caught);

  { Continue and Break inside try..finally and try..except in a loop }
  GLog := '';
  for I := 1 to 4 do
  begin
    try
      try
        if I = 2 then Continue;
        if I = 3 then Break;
        GLog := GLog + IntToStr(I) + ':';
      except
        GLog := GLog + 'ex:';
      end;
    finally
      GLog := GLog + 'f' + IntToStr(I) + ';';
    end;
  end;
  WriteLn('loop_unwind=', GLog);

  { Verify g_exc_top has no self-cycle after Continue inside try }
  Caught := False;
  try
    raise Exception.Create('after-loop');
  except
    on E: Exception do
      Caught := (E.Message = 'after-loop');
  end;
  WriteLn('raise_after_loop=', Caught);
end;

procedure MutateStringParam(S: String);
begin
  S := 'new' + '-' + 'val';
end;

function WalkNodeParam(N: TNode): Int32;
begin
  Result := 0;
  while N <> nil do
  begin
    Result := Result + N.Val;
    N := N.Next;
  end;
end;

procedure MutateDynParam(A: TIntDyn);
begin
  A := [99, 100];
end;

procedure TestByValManagedParams;
var
  X: String;
  N1, N2: TNode;
  Arr: TIntDyn;
begin
  X := 'hello' + '-' + 'world';
  MutateStringParam(X);
  WriteLn('str_param=', X);

  N2 := TNode.Create(20, nil);
  N1 := TNode.Create(10, N2);
  WriteLn('cls_param=', WalkNodeParam(N1), ' head=', N1.Val, ' next=', N1.Next.Val);

  Arr := [1, 2, 3];
  MutateDynParam(Arr);
  WriteLn('dyn_param=', Length(Arr), ',', Arr[0], ',', Arr[2]);
end;

procedure TestFloatMod;
var
  D: Float64;
  S: Float32;
begin
  D := 5.5 mod 2.0;
  S := Float32(5.5) mod Float32(2.0);
  WriteLn('fmod_d=', D, ' fmod_s=', S);
end;

procedure TestSetBounds;
var
  Small: set of 0..31;
  Jumbo: set of 0..99;
  NegI: Int32;
  BigI: Int64;
  OobI: Int32;
begin
  Small := [0, 5];
  NegI := -32;
  BigI := 4294967296;
  OobI := 32;
  WriteLn('sm_in=', (0 in Small), ',', (5 in Small), ',',
          (OobI in Small), ',', (NegI in Small), ',', (BigI in Small));
  Include(Small, OobI);
  Include(Small, NegI);
  Exclude(Small, OobI);
  WriteLn('sm_after_ie=', (0 in Small), ',', (5 in Small));

  Jumbo := [1, 99];
  OobI := 200;
  NegI := -1;
  BigI := 4294967297;
  WriteLn('jm_in=', (1 in Jumbo), ',', (99 in Jumbo), ',',
          (100 in Jumbo), ',', (OobI in Jumbo), ',',
          (NegI in Jumbo), ',', (BigI in Jumbo));
  Include(Jumbo, OobI);
  Exclude(Jumbo, OobI);
  WriteLn('jm_after_ie=', (1 in Jumbo), ',', (99 in Jumbo));
end;

procedure TestMixedUInt32Cmp;
var
  U: UInt32;
  S1, S2, S3: Int32;
  B: Int8;
begin
  U := 3000000000;
  S1 := 1;
  S2 := -1;
  S3 := -1294967296;
  B := -5;
  WriteLn('u32_cmp=', (U > S1), ',', (S1 < U), ',', (U > S2), ',',
          (U < S1), ',', (U = S3), ',', (U <> S3), ',', (U > B));
end;

function MakeClosure(AVal: Int32): TClosureFn;
begin
  Result := function: Int32
  begin
    Result := AVal;
  end;
end;

procedure TestFatProcEqAndDiscard;
var
  A, B: TBar;
  P1, P2, P3: TMethodFn;
  C1, C2: TClosureFn;
  G: TGenFloat<Int32>;
begin
  A := TBar.Create(1);
  B := TBar.Create(2);
  P1 := @A.Work;
  P2 := @B.Work;
  P3 := @A.Work;
  WriteLn('meth_eq=', (P1 = P2), ',', (P1 <> P2), ',', (P1 = P3), ',',
          (P1 = nil), ',', (P1 <> nil));

  C1 := MakeClosure(10);
  C2 := MakeClosure(20);
  WriteLn('clos_eq=', (C1 = C2), ',', (C1 <> C2), ',', (C1 = C1), ',',
          (C1() + C2()));

  { Exercise previously-drifted discarded scalar returns & float class vars }
  A.OnMake := @A.MakeStr;
  A.OnMake();
  A.CallInheritedDiscard();
  TFloatRec.RecF := 1.25;
  G := TGenFloat<Int32>.Create();
  TGenFloat<Int32>.GF := 2.5;
  WriteLn('cls_flt=', TFloatRec.RecF, ',', TGenFloat<Int32>.GF);
end;

procedure TestLongFormat;
var
  S: String;
begin
  S := Format('%.200f', [1.0]);
  WriteLn('fmt_len=', Length(S), ' prefix=', Copy(S, 0, 5));
end;

begin
  TestTryUnwind();
  TestByValManagedParams();
  TestFloatMod();
  TestSetBounds();
  TestMixedUInt32Cmp();
  TestFatProcEqAndDiscard();
  TestLongFormat();
end.
