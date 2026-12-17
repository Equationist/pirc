program t11_procvars_and_methods;
{$mode objfpc}
{$H+}

type
  TIntOp = function(a, b: LongInt): LongInt;
  TNotifyOp = function(x: LongInt): LongInt of object;

  TAdder = class
    Offset: LongInt;
    constructor Create(AOff: LongInt);
    function Apply(x: LongInt): LongInt;
  end;

function AddOp(a, b: LongInt): LongInt;
begin
  Result := a + b;
end;

function MulOp(a, b: LongInt): LongInt;
begin
  Result := a * b;
end;

function ApplyBin(op: TIntOp; x, y: LongInt): LongInt;
begin
  Result := op(x, y);
end;

constructor TAdder.Create(AOff: LongInt);
begin
  Offset := AOff;
end;

function TAdder.Apply(x: LongInt): LongInt;
begin
  Result := x + Offset;
end;

var
  op: TIntOp;
  m: TNotifyOp;
  adder: TAdder;
begin
  op := @AddOp;
  WriteLn(op(3, 4));
  WriteLn(ApplyBin(@MulOp, 6, 7));

  adder := TAdder.Create(50);
  m := @adder.Apply;
  WriteLn(m(12));
  adder.Offset := 100;
  WriteLn(m(23));
  adder.Free;
end.
