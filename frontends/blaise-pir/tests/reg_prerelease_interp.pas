program reg_prerelease_interp;

type
  TTracked = class
  public
    Id: Int32;
    constructor Create(AId: Int32);
    destructor Destroy; override;
  end;

  TTrackedArr = array of TTracked;
  TStrArr = array of string;
  TIntArr = array of Int32;
  TInt2D = array of TIntArr;

var
  GDestroyed: Int32;

constructor TTracked.Create(AId: Int32);
begin
  inherited Create();
  Id := AId;
end;

destructor TTracked.Destroy;
begin
  Inc(GDestroyed);
  inherited Destroy();
end;

procedure TestDynArrayClassHooks;
var
  Arr: TTrackedArr;
  D0, D1, D2, D3: Int32;
begin
  GDestroyed := 0;
  SetLength(Arr, 3);
  Arr[0] := TTracked.Create(10);
  Arr[1] := TTracked.Create(20);
  Arr[2] := TTracked.Create(30);
  D0 := GDestroyed;

  { Grow: must retain copied elements before releasing old backing buffer }
  SetLength(Arr, 5);
  D1 := GDestroyed;

  { Shrink: must retain kept element 0 and release dropped elements 1 and 2 }
  SetLength(Arr, 1);
  D2 := GDestroyed;

  { Clear: must release final element 0 }
  SetLength(Arr, 0);
  D3 := GDestroyed;

  WriteLn('da_cls=', D0, ',', D1, ',', D2, ',', D3);
end;

procedure TestDynArrayStringAndNested;
var
  SA: TStrArr;
  M: TInt2D;
  S0, S1: string;
begin
  SetLength(SA, 2);
  SA[0] := 'hel' + 'lo';
  SA[1] := 'wor' + 'ld';
  SetLength(SA, 4);
  SA[2] := '!';
  SetLength(SA, 2);
  S0 := SA[0];
  S1 := SA[1];
  SetLength(SA, 0);

  SetLength(M, 2);
  SetLength(M[0], 2);
  M[0][0] := 7;
  M[0][1] := 8;
  SetLength(M[1], 1);
  M[1][0] := 9;
  SetLength(M, 3);
  SetLength(M, 1);
  WriteLn('da_str=', S0, '-', S1, ' da_2d=', M[0][0], ',', M[0][1]);
  SetLength(M, 0);
end;

begin
  TestDynArrayClassHooks();
  TestDynArrayStringAndNested();
end.
