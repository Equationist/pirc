{ Pascal-S demonstration program showcasing Wirth's Pascal-S subset:
  const, type (record, enum, 1-based & 2D arrays), var, procedure/function
  with var params & recursive function-name return, case, repeat, for to/downto. }

program PascalSDemo(output);

const
  N = 5;
  BaseTemp = 20.0;

type
  Grade = (Fail, Pass, Merit);
  IntVec = array [1..N] of integer;
  Matrix = array [1..2, 1..3] of integer;
  Point = record
    x, y: integer;
  end;

var
  i, j, sum, a, b: integer;
  v: IntVec;
  m: Matrix;
  p: Point;
  msg: string;
  g: Grade;

{ Classic Pascal-S recursion: assigns return value to function name `Fact` }
function Fact(k: integer): integer;
begin
  if k <= 1 then
    Fact := 1
  else
    Fact := k * Fact(k - 1)
end;

{ Pass-by-reference `var` parameters }
procedure Swap(var x, y: integer);
var
  tmp: integer;
begin
  tmp := x;
  x := y;
  y := tmp
end;

{ Euclid's GCD using while loop and `mod` }
function Gcd(u, w: integer): integer;
var
  r: integer;
begin
  while w <> 0 do
  begin
    r := u mod w;
    u := w;
    w := r
  end;
  Gcd := u
end;

function Classify(score: integer): Grade;
begin
  case score of
    0..49:   Classify := Fail;
    50..79:  Classify := Pass;
    80..100: Classify := Merit;
  else
    Classify := Fail
  end
end;

begin
  (* 1. Recursion, var parameters, and GCD *)
  writeln('fact5=', Fact(5), ' gcd=', Gcd(48, 18));
  a := 10;
  b := 25;
  Swap(a, b);
  writeln('swap=', a, ',', b);

  (* 2. 1-based array + for..to / for..downto *)
  sum := 0;
  for i := 1 to N do
    v[i] := sqr(i);
  for i := N downto 1 do
    sum := sum + v[i];
  writeln('sumsq=', sum, ' v3=', v[3]);

  (* 3. Multi-dimensional Pascal array m[i, j] *)
  for i := 1 to 2 do
    for j := 1 to 3 do
      m[i, j] := i * 10 + j;
  writeln('mat=', m[1, 1], ',', m[2, 3]);

  (* 4. Records, repeat..until, odd/succ/pred, real division *)
  p.x := succ(6);
  p.y := pred(5);
  i := 0;
  repeat
    i := i + 1
  until (i >= 4) and odd(i);
  writeln('pt=', p.x, ',', p.y, ' rep=', i, ' avg=', (BaseTemp + 5.0) / 2.0);

  (* 5. Case with ranges, enums, and 1-based Pascal string indexing *)
  g := Classify(85);
  msg := 'Pascal-S';
  writeln('grade=', ord(g), ' ch1=', ord(msg[1]), ' ch8=', ord(msg[8]))
end.
