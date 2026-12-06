program BlaiseS0Smoke;

{ Comprehensive smoke test for Stage-0 Blaise compiler (boot/stage0/blaise_s0.pas).
  Exercises functions, recursion, loops, records & methods, arrays, pointers,
  heap allocation, enums, var params, case/switch, and Write/WriteLn. }

const
  ARR_HI = 5;

type
  TKind = (kZero, kOne, kTen = 10, kEleven);

  TPair = record
    A, B: Int64;
    function Sum: Int64;
    procedure AddTo(dx, dy: Int64);
  end;

  TPackedRec = packed record
    Tag: Byte;
    Val: Int32;
    Flag: Byte;
  end;

function TPair.Sum: Int64;
begin
  Result := A + B;
end;

procedure TPair.AddTo(dx, dy: Int64);
begin
  A := A + dx;
  B := B + dy;
end;

function Fib(n: Int64): Int64;
begin
  if n <= 1 then Exit(n);
  Result := Fib(n - 1) + Fib(n - 2);
end;

function Fact(n: Int64): Int64;
begin
  if n <= 1 then Exit(1);
  Result := n * Fact(n - 1);
end;

procedure Swap64(var x, y: Int64);
var
  t: Int64;
begin
  t := x;
  x := y;
  y := t;
end;

function MakePair(a, b: Int64): TPair;
begin
  Result.A := a;
  Result.B := b;
end;

function Classify(n: Int64): string;
begin
  case n of
    0: Exit('zero');
    1..3: Exit('small');
    4, 5, 6: Result := 'mid';
  else
    Result := 'big';
  end;
end;

var
  i, sum, x, y: Int64;
  arr: array[1..ARR_HI] of Int64;
  p: TPair;
  pp: ^TPair;
  pk: TPackedRec;
  heapBuf: ^Int64;
  cur: ^Int64;
  k: TKind;
  s: string;
begin
  { Recursion }
  WriteLn('fib10=', Fib(10), ' fact6=', Fact(6));

  { For-to, continue, break }
  sum := 0;
  for i := 1 to 10 do
  begin
    if i = 3 then Continue;
    if i = 8 then Break;
    sum := sum + i;
  end;
  WriteLn('forto=', sum);

  { For-downto }
  sum := 0;
  for i := 5 downto 1 do
    sum := sum * 10 + i;
  WriteLn('fordown=', sum);

  { While & Repeat }
  i := 0;
  sum := 0;
  while i < 5 do
  begin
    Inc(i);
    sum := sum + i * i;
  end;
  Write('while=', sum);
  i := 0;
  repeat
    Inc(i, 2);
  until i >= 10;
  Dec(i, 3);
  WriteLn(' repeat=', i, ' abs=', Abs(-42));

  { Arrays with explicit bounds }
  for i := 1 to ARR_HI do
    arr[i] := i * 11;
  WriteLn('arr=', Low(arr), '..', High(arr), ' len=', Length(arr), ' a4=', arr[4]);

  { Records & methods (value + pointer receiver) & packed record }
  p := MakePair(10, 20);
  WriteLn('pair=', p.Sum());
  pp := @p;
  pp.AddTo(5, 7);
  WriteLn('pair2=', p.A, ',', p.B, ' sum=', pp.Sum());
  pk.Tag := 7; pk.Val := 1234; pk.Flag := 9;
  WriteLn('packed=', SizeOf(TPackedRec), ':', pk.Tag, ',', pk.Val, ',', pk.Flag);

  { Var params & pointers & heap }
  x := 100; y := 200;
  Swap64(x, y);
  WriteLn('swap=', x, ',', y);

  heapBuf := Pointer(GetMem(4 * SizeOf(Int64)));
  for i := 0 to 3 do
    heapBuf[i] := (i + 1) * 100;
  cur := heapBuf + 2;
  WriteLn('ptr=', cur^, ',', (heapBuf + 3)^);
  FreeMem(Pointer(heapBuf));

  { Enums, Ord/Chr, Case (int & string) }
  k := kEleven;
  WriteLn('enum=', Ord(kZero), ',', Ord(kTen), ',', Ord(k), ' chr=', Ord(Chr(65)));
  WriteLn('case=', Classify(0), ',', Classify(2), ',', Classify(5), ',', Classify(99));

  s := 'blaise';
  case s of
    'alpha': WriteLn('strcase=A');
    'blaise': WriteLn('strcase=B');
  else
    WriteLn('strcase=Z');
  end;
end.
