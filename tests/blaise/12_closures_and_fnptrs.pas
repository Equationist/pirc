program TestClosuresAndFnPtrs;

type
  TIntOp = function(X: Int32): Int32;
  TClosureOp = reference to function(X: Int32): Int32;
  TMethodOp = function(X: Int32): Int32 of object;

  TAdder = class
  private
    FBase: Int32;
  public
    constructor Create(ABase: Int32);
    function AddTo(X: Int32): Int32;
  end;

constructor TAdder.Create(ABase: Int32);
begin
  FBase := ABase;
end;

function TAdder.AddTo(X: Int32): Int32;
begin
  Result := FBase + X;
end;

function DoubleIt(X: Int32): Int32;
begin
  Result := X * 2;
end;

function Apply(F: TIntOp; V: Int32): Int32;
begin
  Result := F(V);
end;

function MakeScaler(Factor: Int32): TClosureOp;
begin
  Result := function(X: Int32): Int32
  begin
    Result := X * Factor;
  end;
end;

procedure TestLoopCapture;
var
  i: Int32;
  fns: array of TClosureOp;
  f: TClosureOp;
begin
  SetLength(fns, 4);
  for i := 0 to 3 do
  begin
    var k: Int32 := i * 10;
    f := (x) -> x + k;
    fns[i] := f;
  end;
  WriteLn('loopcap=', fns[0](1), ',', fns[1](1), ',', fns[2](1), ',', fns[3](1));
end;

var
  fn: TIntOp;
  a: TAdder;
  mp: TMethodOp;
  cl1, cl2: TClosureOp;
begin
  fn := @DoubleIt;
  WriteLn('fnptr=', Apply(fn, 21));

  a := TAdder.Create(100);
  mp := @a.AddTo;
  WriteLn('methptr=', mp(23));

  cl1 := MakeScaler(3);
  cl2 := MakeScaler(5);
  WriteLn('closure=', cl1(7), ',', cl2(7));

  TestLoopCapture();
end.
