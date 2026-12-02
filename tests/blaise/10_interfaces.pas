program TestInterfaces;

type
  IGreeter = interface
    function Greet(const Who: string): string;
  end;

  ICounter = interface
    procedure Bump(Delta: Int32);
    function Value: Int32;
  end;

  TRobot = class(TObject, IGreeter, ICounter)
  private
    FPrefix: string;
    FCount: Int32;
  public
    constructor Create(const APrefix: string);
    function Greet(const Who: string): string;
    procedure Bump(Delta: Int32);
    function Value: Int32;
  end;

constructor TRobot.Create(const APrefix: string);
begin
  FPrefix := APrefix;
  FCount := 0;
end;

function TRobot.Greet(const Who: string): string;
begin
  Result := FPrefix + ' ' + Who;
end;

procedure TRobot.Bump(Delta: Int32);
begin
  FCount := FCount + Delta;
end;

function TRobot.Value: Int32;
begin
  Result := FCount;
end;

procedure UseGreeter(const G: IGreeter);
begin
  WriteLn(G.Greet('World'));
end;

var
  r: TRobot;
  g: IGreeter;
  c: ICounter;
begin
  r := TRobot.Create('Beep');
  g := r;
  UseGreeter(g);
  WriteLn('is=', (r is IGreeter), ',', (r is ICounter));
  WriteLn('sup1=', Supports(r, ICounter));
  if Supports(r, ICounter, c) then
  begin
    c.Bump(5);
    c.Bump(7);
    WriteLn('cnt=', c.Value());
  end;
  WriteLn('as=', (r as IGreeter).Greet('PIR'));
end.
