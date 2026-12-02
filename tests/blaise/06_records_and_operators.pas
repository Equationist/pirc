program TestRecordsAndOperators;

type
  TVec2 = record
    X: Int32;
    Y: Int32;
    function Dot(const Other: TVec2): Int32;
    procedure Scale(K: Int32);
    class operator Add(const A, B: TVec2): TVec2;
    class operator Equal(const A, B: TVec2): Boolean;
    class operator Negative(const A: TVec2): TVec2;
  end;

  TLabelled = record
    Tag: string;
    Val: Int32;
  end;

  TPacked = packed record
    A: Byte;
    B: Int32;
    C: Byte;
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

class operator TVec2.Add(const A, B: TVec2): TVec2;
begin
  Result.X := A.X + B.X;
  Result.Y := A.Y + B.Y;
end;

class operator TVec2.Equal(const A, B: TVec2): Boolean;
begin
  Result := (A.X = B.X) and (A.Y = B.Y);
end;

class operator TVec2.Negative(const A: TVec2): TVec2;
begin
  Result.X := -A.X;
  Result.Y := -A.Y;
end;

function MakeLabel(const T: string; V: Int32): TLabelled;
begin
  Result.Tag := T + '!';
  Result.Val := V;
end;

var
  u, v, w, negv: TVec2;
  lbl1, lbl2: TLabelled;
  pk: TPacked;
begin
  u.X := 3; u.Y := 4;
  v.X := 1; v.Y := 2;
  w := u + v;
  WriteLn('add=', w.X, ',', w.Y);
  WriteLn('dot=', u.Dot(v));
  negv := -v;
  WriteLn('neg=', negv.X, ',', negv.Y);
  WriteLn('eq=', (w = (u + v)), ',', (u = v));
  w.Scale(3);
  WriteLn('scaled=', w.X, ',', w.Y);

  lbl1 := MakeLabel('score', 99);
  lbl2 := lbl1;
  WriteLn('managed=', lbl1.Tag, ':', lbl1.Val, ',', lbl2.Tag, ':', lbl2.Val);

  pk.A := 7; pk.B := 1000; pk.C := 9;
  WriteLn('packed=', SizeOf(TPacked), ':', pk.A, ',', pk.B, ',', pk.C);
end.
