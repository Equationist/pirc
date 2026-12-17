program ProcsNestedFormal(output);
var
  acc, x, y: integer;

function Apply(function f(x: integer): integer; n: integer): integer;
begin
  Apply := f(n) + f(n + 1)
end;

procedure RunTwice(procedure p(k: integer); v: integer);
begin
  p(v);
  p(v * 2)
end;

function Level1(base: integer): integer;
  var bonus: integer;

  function Level2(x: integer): integer;
    function Level3(y: integer): integer;
    begin
      Level3 := base + bonus + x + y
    end;
  begin
    Level2 := Level3(x * 2)
  end;

  procedure AddToBonus(d: integer);
  begin
    bonus := bonus + d
  end;

begin
  bonus := 5;
  RunTwice(AddToBonus, 10);
  Level1 := Apply(Level2, 3)
end;

function Fib(n: integer): integer;
begin
  if n <= 1 then Fib := n
  else Fib := Fib(n - 1) + Fib(n - 2)
end;

procedure Swap(var x, y: integer);
var t: integer;
begin
  t := x; x := y; y := t
end;

begin
  acc := Level1(100);
  writeln('nested=', acc:1);
  writeln('fib10=', Fib(10):1);
  x := 11; y := 99;
  Swap(x, y);
  writeln('swap=', x:1, ',', y:1)
end.
