program BlaiseRecordsMethods;

{ Exercises record methods via PML type-shape guards:
    when recv : Struct(T)      -> Call(Qual(T, meth), [ AddrOf(recv), ..args ])
    when recv : Ptr(Struct(T)) -> Call(Qual(T, meth), [ recv, ..args ])
  plus packed records, enums, explicit-bound arrays, nested hygienic for loops,
  var/out params, and slice indexing. }

type
  TColor = (cRed, cGreen = 10, cBlue);

  TVec2 = record
    X, Y: Int32;
    function Dot(const Other: TVec2): Int32;
    procedure Scale(K: Int32);
    function LenSq: Int32;
  end;

  TPacked = packed record
    A: Byte;
    B: Int32;
    C: Byte;
  end;

  TIntSlice = record
    ptr: ^Int32;
    len: PtrInt;
  end;

function TVec2.Dot(const Other: TVec2): Int32;
begin
  Result := X * Other.X + Y * Other.Y;
end;

procedure TVec2.Scale(K: Int32);
begin
  X := X * K;
  Y := Y * K;
end;

function TVec2.LenSq: Int32;
begin
  Result := X * X + Y * Y;
end;

function MakeVec(ax, ay: Int32): TVec2;
begin
  Result.X := ax;
  Result.Y := ay;
end;

procedure Swap(var a, b: Int32);
var
  t: Int32;
begin
  t := a;
  a := b;
  b := t;
end;

function SumSlice(s: array of Int32): Int32;
var
  i: Int64;
begin
  Result := 0;
  for i := 0 to Length(s) - 1 do
    Result := Result + s[i];
end;

var
  u, v: TVec2;
  pv: ^TVec2;
  pk: TPacked;
  arr: array[1..5] of Int32;
  sl: array of Int32;
  i, j, total: Int32;
  x, y: Int32;
begin
  u := MakeVec(3, 4);
  v := MakeVec(1, 2);
  WriteLn('dot=', u.Dot(v));
  WriteLn('lensq=', u.LenSq());

  pv := @u;
  pv.Scale(3);
  WriteLn('scaled=', u.X, ',', u.Y, ' ptr-lensq=', pv.LenSq());

  pk.A := 7; pk.B := 1000; pk.C := 9;
  WriteLn('packed=', SizeOf(TPacked), ':', pk.A, ',', pk.B, ',', pk.C);

  WriteLn('enum=', Ord(cRed), ',', Ord(cGreen), ',', Ord(cBlue));

  for i := 1 to 5 do
    arr[i] := i * 10;
  WriteLn('arr=', Low(arr), '..', High(arr), ' len=', Length(arr), ' a3=', arr[3]);

  { Exercise Slice type-shape rewrite: Index(base, idx) when base : Slice(_) }
  sl.ptr := @arr[1];
  sl.len := 5;
  WriteLn('slice=', SumSlice(sl));

  { Nested hygienic for-to loops ($cur/$hi must not collide) }
  total := 0;
  for i := 1 to 4 do
    for j := 1 to 3 do
    begin
      if j = 2 then Continue;
      total := total + i * 10 + j;
    end;
  WriteLn('nested=', total);

  x := 11; y := 22;
  Swap(x, y);
  WriteLn('swap=', x, ',', y);
end.
