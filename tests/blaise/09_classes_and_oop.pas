program TestClassesAndOOP;

type
  TAnimal = class
  private
    FName: string;
    FScore: Int32;
    function GetScore: Int32;
    procedure SetScore(V: Int32);
  public
    static var AliveCount: Int32;
    constructor Create(const AName: string);
    destructor Destroy; override;
    function Speak: string; virtual;
    property Name: string read FName;
    property Score: Int32 read GetScore write SetScore;
    static function KindTag: string;
  end;

  TDog = class(TAnimal)
  public
    function Speak: string; override;
  end;

  THolder = class
  public
    [Weak] Target: TAnimal;
  end;

constructor TAnimal.Create(const AName: string);
begin
  FName := AName;
  FScore := 0;
  Inc(TAnimal.AliveCount);
end;

destructor TAnimal.Destroy;
begin
  Dec(TAnimal.AliveCount);
end;

function TAnimal.GetScore: Int32;
begin
  Result := FScore * 2;
end;

procedure TAnimal.SetScore(V: Int32);
begin
  FScore := V + 1;
end;

function TAnimal.Speak: string;
begin
  Result := FName + ':...';
end;

static function TAnimal.KindTag: string;
begin
  Result := 'ANIMAL';
end;

function TDog.Speak: string;
begin
  Result := inherited Speak() + ' woof!';
end;

var
  a: TAnimal;
  d: TDog;
  h: THolder;
begin
  WriteLn('static=', TAnimal.KindTag());
  d := TDog.Create('Rex');
  d.Score := 10;
  a := d;
  WriteLn('speak=', a.Speak());
  WriteLn('prop=', a.Name, ',', a.Score);
  WriteLn('rtti=', a.ClassName, ',', (a is TDog), ',', (a is TAnimal), ',', (a as TDog).Name);
  WriteLn('alive1=', TAnimal.AliveCount);

  h := THolder.Create();
  h.Target := d;
  WriteLn('weak1=', Assigned(h.Target));
  a := nil;
  d := nil;
  WriteLn('weak2=', Assigned(h.Target), ' alive2=', TAnimal.AliveCount);
end.
