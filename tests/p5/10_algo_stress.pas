program AlgoStress(output);
const
  LIMIT = 1000;
var
  isprime: array [2..LIMIT] of boolean;
  arr: array [1..20] of integer;
  i, j, cnt: integer;

procedure QSort(lo, hi: integer);
var
  i, j, pivot, tmp: integer;
begin
  i := lo; j := hi;
  pivot := arr[(lo + hi) div 2];
  repeat
    while arr[i] < pivot do i := i + 1;
    while arr[j] > pivot do j := j - 1;
    if i <= j then begin
      tmp := arr[i]; arr[i] := arr[j]; arr[j] := tmp;
      i := i + 1; j := j - 1
    end
  until i > j;
  if lo < j then QSort(lo, j);
  if i < hi then QSort(i, hi)
end;

function Ack(m, n: integer): integer;
begin
  if m = 0 then Ack := n + 1
  else if n = 0 then Ack := Ack(m - 1, 1)
  else Ack := Ack(m - 1, Ack(m, n - 1))
end;

begin
  for i := 2 to LIMIT do isprime[i] := true;
  for i := 2 to 32 do
    if isprime[i] then begin
      j := i * i;
      while j <= LIMIT do begin
        isprime[j] := false;
        j := j + i
      end
    end;
  cnt := 0;
  for i := 2 to LIMIT do if isprime[i] then cnt := cnt + 1;
  writeln('primes_1000=', cnt:1);

  for i := 1 to 20 do arr[i] := ((i * 37 + 13) mod 100);
  QSort(1, 20);
  write('sorted=');
  for i := 1 to 5 do write(arr[i]:1, ',');
  writeln(arr[20]:1);

  writeln('ack_3_4=', Ack(3, 4):1)
end.
