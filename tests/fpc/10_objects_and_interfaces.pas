program t10_objects_and_interfaces;
{$mode objfpc}
{$H+}

type
  { Turbo Pascal object }
  TBaseObj = object
    X: LongInt;
    constructor Init(AX: LongInt);
    function Compute: LongInt; virtual;
  end;

  TDerivedObj = object(TBaseObj)
    Y: LongInt;
    constructor Init(AX, AY: LongInt);
    function Compute: LongInt; virtual;
  end;

  { COM/CORBA Interface }
  IGreeter = interface
    function Greet(n: LongInt): LongInt;
  end;

  TGreeterImpl = class(TInterfacedObject, IGreeter)
  private
    FBase: LongInt;
  public
    constructor Create(ABase: LongInt);
    function Greet(n: LongInt): LongInt;
  end;

constructor TBaseObj.Init(AX: LongInt);
begin
  X := AX;
end;

function TBaseObj.Compute: LongInt;
begin
  Result := X * 2;
end;

constructor TDerivedObj.Init(AX, AY: LongInt);
begin
  inherited Init(AX);
  Y := AY;
end;

function TDerivedObj.Compute: LongInt;
begin
  Result := inherited Compute + Y;
end;

constructor TGreeterImpl.Create(ABase: LongInt);
begin
  inherited Create;
  FBase := ABase;
end;

function TGreeterImpl.Greet(n: LongInt): LongInt;
begin
  Result := FBase + n * 3;
end;

var
  b: TBaseObj;
  d: TDerivedObj;
  p: ^TBaseObj;
  g: IGreeter;
begin
  b.Init(10);
  d.Init(10, 7);
  WriteLn(b.Compute);
  WriteLn(d.Compute);
  p := @d;
  WriteLn(p^.Compute);

  g := TGreeterImpl.Create(100);
  WriteLn(g.Greet(5));
  WriteLn(g.Greet(12));
  g := nil;
end.
