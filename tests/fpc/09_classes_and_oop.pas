program t09_classes_and_oop;
{$mode objfpc}
{$H+}

type
  TAnimal = class
  private
    FName: AnsiString;
    FAge: LongInt;
  public
    constructor Create(const AName: AnsiString; AAge: LongInt); virtual;
    destructor Destroy; override;
    function Speak: AnsiString; virtual;
    class function KindTag: LongInt; virtual;
    property Name: AnsiString read FName;
    property Age: LongInt read FAge write FAge;
  end;

  TAnimalClass = class of TAnimal;

  TDog = class(TAnimal)
  public
    function Speak: AnsiString; override;
    class function KindTag: LongInt; override;
  end;

constructor TAnimal.Create(const AName: AnsiString; AAge: LongInt);
begin
  inherited Create;
  FName := AName;
  FAge := AAge;
end;

destructor TAnimal.Destroy;
begin
  WriteLn('destroy:', FName);
  inherited Destroy;
end;

function TAnimal.Speak: AnsiString;
begin
  Result := FName + ':sound';
end;

class function TAnimal.KindTag: LongInt;
begin
  Result := 10;
end;

function TDog.Speak: AnsiString;
begin
  Result := inherited Speak + '+woof';
end;

class function TDog.KindTag: LongInt;
begin
  Result := 20;
end;

var
  a: TAnimal;
  d: TDog;
  cls: TAnimalClass;
begin
  cls := TDog;
  a := cls.Create('Rex', 4);
  WriteLn(a.Name, ' ', a.Age);
  a.Age := 5;
  WriteLn(a.Age);
  WriteLn(a.Speak);
  WriteLn(cls.KindTag, ' ', TAnimal.KindTag);
  WriteLn(Ord(a is TDog), ' ', Ord(a is TAnimal));
  d := a as TDog;
  WriteLn(d.Speak);
  a.Free;
end.
