program PvsConformance(output, extbin, exttxt);
type
  SmallSub = 0..10;
  Tag2 = 1..2;
  Tag3 = 3..4;
  PairRec = record
    tag: integer;
    ch: char
  end;
  BinFile = file of PairRec;
  TxtFile = text;
  VarRec = record
    case t1: boolean of
      false: (q: integer);
      true: (case t2: Tag2 of
               1: (b: boolean);
               2: (case t3: Tag3 of
                     3: (r: boolean);
                     4: (s, t: integer)))
  end;
  { Valid sibling/nested forward pointer scopes (must NOT false-positive DEV043) }
  FwdSib1 = record p: ^FwdTarget end;
  FwdSib2 = record FwdTarget: integer end;
  FwdNest = record
    p: ^FwdTarget;
    inner: record FwdTarget: integer end
  end;
  FwdTarget = integer;

var
  extbin: BinFile;
  exttxt: TxtFile;
  cs: set of char;
  n: integer;
  vr: ^VarRec;
  pr: PairRec;
  f1: FwdSib1;
  f2: FwdSib2;
  fn: FwdNest;
  ch1, ch2, ch3, ch4: char;
  sok: boolean;

{ CONF105: parameter identifier does not shadow function result-type identifier }
function fshadow(SmallSub: integer): SmallSub;
begin
  fshadow := SmallSub
end;

function applyshadow(function g(SmallSub: integer): SmallSub; v: integer): SmallSub;
begin
  applyshadow := g(v)
end;

begin
  { CONF064 / CONF146: mixed runtime + constant set constructors }
  n := 2;
  cs := [chr(0), ';', ' ', '0'..'9', 'a'..'z', 'A'..'Z'];
  sok := (chr(0) in cs) and (';' in cs) and ('0' in cs) and ('z' in cs) and ('Z' in cs);
  writeln('mixed_set=', sok, ',', ([1, 2, n, succ(n), 1] = [1..3]));

  { CONF105: function & formal-function result type scope }
  writeln('shadow_ret=', fshadow(7):1, ',', applyshadow(fshadow, 9):1);

  { CONF212: external binary file parameter }
  rewrite(extbin);
  pr.tag := 42; pr.ch := 'K';
  write(extbin, pr);
  reset(extbin);
  pr.tag := 0; pr.ch := ' ';
  read(extbin, pr);
  writeln('extbin=', pr.tag:1, pr.ch, ',', eof(extbin));

  { CONF213 & CONF207: external text file parameter + page() implicit newline }
  rewrite(exttxt);
  write(exttxt, 'A');
  page(exttxt);
  write(exttxt, 'B');
  writeln(exttxt);
  page(exttxt);
  write(exttxt, 'C');
  writeln(exttxt);
  reset(exttxt);
  read(exttxt, ch1);
  if eoln(exttxt) then readln(exttxt);
  read(exttxt, ch2, ch3);
  readln(exttxt);
  read(exttxt, ch4);
  writeln('page_txt=', ch1, ',', ord(ch2):1, ',', ch3, ',', ord(ch4):1);

  { CONF216: short new(p) followed by long dispose(p, ...) }
  new(vr);
  vr^.t1 := true;
  vr^.t2 := 2;
  vr^.t3 := 3;
  vr^.r := true;
  dispose(vr, true, 2, 3);
  writeln('long_dispose=ok');

  { Valid forward pointer records }
  new(f1.p); f1.p^ := 13;
  f2.FwdTarget := 29;
  new(fn.p); fn.p^ := 5; fn.inner.FwdTarget := 7;
  writeln('fwd_ok=', (f1.p^ + f2.FwdTarget + fn.p^ + fn.inner.FwdTarget):1);
  dispose(f1.p);
  dispose(fn.p)
end.
