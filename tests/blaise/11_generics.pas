program TestGenerics;

type
  TBox<T> = class
  private
    FVal: T;
  public
    constructor Create(const AVal: T);
    function Get: T;
    procedure SetVal(const AVal: T);
  end;

  TPair<K, V> = record
    Key: K;
    Val: V;
  end;

constructor TBox<T>.Create(const AVal: T);
begin
  FVal := AVal;
end;

function TBox<T>.Get: T;
begin
  Result := FVal;
end;

procedure TBox<T>.SetVal(const AVal: T);
begin
  FVal := AVal;
end;

function PickSecond<T>(const A, B: T): T;
begin
  Result := B;
end;

var
  bi: TBox<Int32>;
  bs: TBox<string>;
  p: TPair<string, Int32>;
begin
  bi := TBox<Int32>.Create(123);
  WriteLn('bi=', bi.Get());
  bi.SetVal(456);
  WriteLn('bi2=', bi.Get());

  bs := TBox<string>.Create('hello');
  WriteLn('bs=', bs.Get());

  p.Key := 'answer';
  p.Val := 42;
  WriteLn('pair=', p.Key, ':', p.Val);

  WriteLn('pick=', PickSecond<Int32>(10, 20), ',', PickSecond<string>('a', 'b'));
end.
