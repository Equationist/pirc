unit u_math_helper;

interface

type
  TAccumulator = class
  private
    FSum: Int32;
  public
    constructor Create(AStart: Int32);
    procedure Add(V: Int32);
    function Total: Int32;
  end;

var
  GUnitInitCount: Int32;

function Square(X: Int32): Int32;

implementation

constructor TAccumulator.Create(AStart: Int32);
begin
  FSum := AStart;
end;

procedure TAccumulator.Add(V: Int32);
begin
  FSum := FSum + V;
end;

function TAccumulator.Total: Int32;
begin
  Result := FSum;
end;

function Square(X: Int32): Int32;
begin
  Result := X * X;
end;

initialization
  GUnitInitCount := 100;
  WriteLn('unit-init');
finalization
  WriteLn('unit-fini');
end.
