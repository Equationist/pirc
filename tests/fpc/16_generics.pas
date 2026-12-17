program t16_generics;
{$mode objfpc}
{$H+}

type
  generic TPair<T> = record
    First, Second: T;
  end;

  generic TBox<T> = class
  private
    FVal: T;
  public
    constructor Create(AVal: T);
    function Get: T;
    procedure SetVal(AVal: T);
  end;

  TIntPair = specialize TPair<LongInt>;
  TIntBox = specialize TBox<LongInt>;
  TStrBox = specialize TBox<AnsiString>;

constructor TBox.Create(AVal: T);
begin
  inherited Create;
  FVal := AVal;
end;

function TBox.Get: T;
begin
  Result := FVal;
end;

procedure TBox.SetVal(AVal: T);
begin
  FVal := AVal;
end;

generic function MaxVal<T>(a, b: T): T;
begin
  if a > b then Result := a else Result := b;
end;

var
  p: TIntPair;
  ib: TIntBox;
  sb: TStrBox;
begin
  p.First := 14;
  p.Second := 28;
  WriteLn(p.First + p.Second);

  ib := TIntBox.Create(77);
  WriteLn(ib.Get);
  ib.SetVal(88);
  WriteLn(ib.Get);
  ib.Free;

  sb := TStrBox.Create('gen_ok');
  WriteLn(sb.Get);
  sb.Free;

  WriteLn(specialize MaxVal<LongInt>(19, 42));
  WriteLn(specialize MaxVal<LongInt>(100, 3));
end.
