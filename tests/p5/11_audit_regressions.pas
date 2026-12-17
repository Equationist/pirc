{ Errors in program: 1 }
program AuditRegressions(output);
const
  NegOne = -1;
  LongStr =
    'A123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123M5678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678Z';
type
  IntSet = set of 0..255;
  BigArr = array [1..64] of integer;
  SmallArr = array [1..4] of integer;
  Sub10 = 1..10;
  Sub100 = 0..100;
  Tag12 = 1..2;
  Str250 = packed array [1..250] of char;
  Color = (red, green, blue);
  UndiscRec = record
    case Tag12 of
      1: (a: integer);
      2: (b: real)
  end;
  OverlapVar = record
    pad: packed array [1..7] of char;
    case boolean of
      true:  (i: integer);
      false: (b0, b1: char)
  end;
  HeapNode = record
    buf: array [1..128] of integer
  end;
  HeapPtr = ^HeapNode;
var
  ghit: integer;
  s250: Str250;

{ --- 1. OP_CUP + OP_CIP live VK_RETBUF --- }
function DirectInt(x: integer): integer;
begin
  DirectInt := x * 100
end;

function FormalInt(x: integer): integer;
begin
  FormalInt := x + 10
end;

function DirectReal(x: real): real;
begin
  DirectReal := x * 100.0
end;

function FormalReal(x: real): real;
begin
  FormalReal := x + 10.25
end;

function MixInt(function f(x: integer): integer): integer;
begin
  MixInt := f(1) + DirectInt(2)
end;

function MixRealInt(function f(x: real): real): real;
begin
  MixRealInt := f(1.5) + DirectInt(2)
end;

function MixRealReal(function f(x: real): real): real;
begin
  MixRealReal := f(1.5) + DirectReal(2.25)
end;

procedure TestRetbuf;
begin
  writeln('retbuf=', MixInt(FormalInt):1, ',',
          MixRealInt(FormalReal):1:2, ',',
          MixRealReal(FormalReal):1:2)
end;

{ --- 2. Unreachable case statement after goto --- }
procedure TestDeadCase(x: integer);
label 99;
var res: integer;
begin
  res := 77;
  goto 99;
  case x of
    1: res := 10;
    2: res := 20;
    3: res := 30
  end;
99:
  writeln('dead_case=', res:1)
end;

{ --- 3. Local promotion > 128 locals with overlapping local variant record --- }
procedure TestManyLocalsVariant;
var
  v: OverlapVar;
  x001, x002, x003, x004, x005, x006, x007, x008, x009, x010: integer;
  x011, x012, x013, x014, x015, x016, x017, x018, x019, x020: integer;
  x021, x022, x023, x024, x025, x026, x027, x028, x029, x030: integer;
  x031, x032, x033, x034, x035, x036, x037, x038, x039, x040: integer;
  x041, x042, x043, x044, x045, x046, x047, x048, x049, x050: integer;
  x051, x052, x053, x054, x055, x056, x057, x058, x059, x060: integer;
  x061, x062, x063, x064, x065, x066, x067, x068, x069, x070: integer;
  x071, x072, x073, x074, x075, x076, x077, x078, x079, x080: integer;
  x081, x082, x083, x084, x085, x086, x087, x088, x089, x090: integer;
  x091, x092, x093, x094, x095, x096, x097, x098, x099, x100: integer;
  x101, x102, x103, x104, x105, x106, x107, x108, x109, x110: integer;
  x111, x112, x113, x114, x115, x116, x117, x118, x119, x120: integer;
  x121, x122, x123, x124, x125, x126, x127, x128, x129, x130: integer;
  sum: integer;
begin
  v.i := 258;
  x001 := 1;   x002 := 2;   x003 := 3;   x004 := 4;   x005 := 5;
  x006 := 6;   x007 := 7;   x008 := 8;   x009 := 9;   x010 := 10;
  x011 := 11;  x012 := 12;  x013 := 13;  x014 := 14;  x015 := 15;
  x016 := 16;  x017 := 17;  x018 := 18;  x019 := 19;  x020 := 20;
  x021 := 21;  x022 := 22;  x023 := 23;  x024 := 24;  x025 := 25;
  x026 := 26;  x027 := 27;  x028 := 28;  x029 := 29;  x030 := 30;
  x031 := 31;  x032 := 32;  x033 := 33;  x034 := 34;  x035 := 35;
  x036 := 36;  x037 := 37;  x038 := 38;  x039 := 39;  x040 := 40;
  x041 := 41;  x042 := 42;  x043 := 43;  x044 := 44;  x045 := 45;
  x046 := 46;  x047 := 47;  x048 := 48;  x049 := 49;  x050 := 50;
  x051 := 51;  x052 := 52;  x053 := 53;  x054 := 54;  x055 := 55;
  x056 := 56;  x057 := 57;  x058 := 58;  x059 := 59;  x060 := 60;
  x061 := 61;  x062 := 62;  x063 := 63;  x064 := 64;  x065 := 65;
  x066 := 66;  x067 := 67;  x068 := 68;  x069 := 69;  x070 := 70;
  x071 := 71;  x072 := 72;  x073 := 73;  x074 := 74;  x075 := 75;
  x076 := 76;  x077 := 77;  x078 := 78;  x079 := 79;  x080 := 80;
  x081 := 81;  x082 := 82;  x083 := 83;  x084 := 84;  x085 := 85;
  x086 := 86;  x087 := 87;  x088 := 88;  x089 := 89;  x090 := 90;
  x091 := 91;  x092 := 92;  x093 := 93;  x094 := 94;  x095 := 95;
  x096 := 96;  x097 := 97;  x098 := 98;  x099 := 99;  x100 := 100;
  x101 := 101; x102 := 102; x103 := 103; x104 := 104; x105 := 105;
  x106 := 106; x107 := 107; x108 := 108; x109 := 109; x110 := 110;
  x111 := 111; x112 := 112; x113 := 113; x114 := 114; x115 := 115;
  x116 := 116; x117 := 117; x118 := 118; x119 := 119; x120 := 120;
  x121 := 121; x122 := 122; x123 := 123; x124 := 124; x125 := 125;
  x126 := 126; x127 := 127; x128 := 128; x129 := 129; x130 := 130;
  sum :=
    x001+x002+x003+x004+x005+x006+x007+x008+x009+x010+
    x011+x012+x013+x014+x015+x016+x017+x018+x019+x020+
    x021+x022+x023+x024+x025+x026+x027+x028+x029+x030+
    x031+x032+x033+x034+x035+x036+x037+x038+x039+x040+
    x041+x042+x043+x044+x045+x046+x047+x048+x049+x050+
    x051+x052+x053+x054+x055+x056+x057+x058+x059+x060+
    x061+x062+x063+x064+x065+x066+x067+x068+x069+x070+
    x071+x072+x073+x074+x075+x076+x077+x078+x079+x080+
    x081+x082+x083+x084+x085+x086+x087+x088+x089+x090+
    x091+x092+x093+x094+x095+x096+x097+x098+x099+x100+
    x101+x102+x103+x104+x105+x106+x107+x108+x109+x110+
    x111+x112+x113+x114+x115+x116+x117+x118+x119+x120+
    x121+x122+x123+x124+x125+x126+x127+x128+x129+x130;
  writeln('promo130=', sum:1, ',', ord(v.b0):1, ',', ord(v.b1):1)
end;

{ --- 4a. Set pool > 32 non-aliasing (12 a + b set expressions) --- }
procedure Check12Sets(s1, s2, s3, s4, s5, s6, s7, s8, s9, s10, s11, s12: IntSet);
begin
  writeln('set_pool=', (1 in s1):5, ',', (99 in s1):5, ',',
          (99 in s12):5, ',', (1 in s12):5, ',', (50 in s6):5)
end;

procedure TestSetPool;
var
  a1, b1, a2, b2, a3, b3, a4, b4, a5, b5, a6, b6: IntSet;
  a7, b7, a8, b8, a9, b9, a10, b10, a11, b11, a12, b12: IntSet;
begin
  a1 := [1];   b1 := [2];
  a2 := [10];  b2 := [11];
  a3 := [20];  b3 := [21];
  a4 := [30];  b4 := [31];
  a5 := [40];  b5 := [41];
  a6 := [50];  b6 := [51];
  a7 := [60];  b7 := [61];
  a8 := [70];  b8 := [71];
  a9 := [80];  b9 := [81];
  a10 := [90]; b10 := [91];
  a11 := [95]; b11 := [96];
  a12 := [98]; b12 := [99];
  Check12Sets(a1 + b1, a2 + b2, a3 + b3, a4 + b4, a5 + b5, a6 + b6,
              a7 + b7, a8 + b8, a9 + b9, a10 + b10, a11 + b11, a12 + b12)
end;

{ --- 4b. Proc pool > 16 non-aliasing (17 procedural parameters) --- }
procedure P01; begin ghit := 1 end;
procedure P02; begin ghit := 2 end;
procedure P03; begin ghit := 3 end;
procedure P04; begin ghit := 4 end;
procedure P05; begin ghit := 5 end;
procedure P06; begin ghit := 6 end;
procedure P07; begin ghit := 7 end;
procedure P08; begin ghit := 8 end;
procedure P09; begin ghit := 9 end;
procedure P10; begin ghit := 10 end;
procedure P11; begin ghit := 11 end;
procedure P12; begin ghit := 12 end;
procedure P13; begin ghit := 13 end;
procedure P14; begin ghit := 14 end;
procedure P15; begin ghit := 15 end;
procedure P16; begin ghit := 16 end;
procedure P17; begin ghit := 17 end;

procedure Call17Procs(
  procedure a1; procedure a2; procedure a3; procedure a4;
  procedure a5; procedure a6; procedure a7; procedure a8;
  procedure a9; procedure a10; procedure a11; procedure a12;
  procedure a13; procedure a14; procedure a15; procedure a16;
  procedure a17);
var r1, r2, r17: integer;
begin
  a1; r1 := ghit;
  a2; r2 := ghit;
  a17; r17 := ghit;
  writeln('proc_pool=', r1:1, ',', r2:1, ',', r17:1)
end;

{ --- 5. OP_MOV self-assignment --- }
procedure CopyArr(var dst, src: BigArr);
begin
  dst := src
end;

procedure TestSelfMove;
var
  big: BigArr;
  i: integer;
begin
  for i := 1 to 64 do big[i] := i * 3;
  CopyArr(big, big);
  writeln('self_mov=', big[1]:1, ',', big[32]:1, ',', big[64]:1)
end;

{ --- 6. Undiscriminated variant record with 1-byte subrange tag --- }
procedure TestUndiscVariant;
var r: UndiscRec;
begin
  r.a := 42;
  writeln('undisc=', r.a:1)
end;

{ --- 7. Formal procedure parameter BEFORE value array parameter --- }
procedure AddHit(v: integer);
begin
  ghit := ghit + v
end;

procedure FormalBeforeArr(procedure cb(v: integer); a: SmallArr);
begin
  cb(a[1] + a[4])
end;

procedure TestFormalBeforeArr;
var sa: SmallArr;
begin
  sa[1] := 17; sa[2] := 2; sa[3] := 3; sa[4] := 25;
  ghit := 0;
  FormalBeforeArr(AddHit, sa);
  writeln('formal_arr=', ghit:1)
end;

{ --- 8. Forward procedure with formal procedure param + local vars --- }
procedure RunFwd(procedure cb(v: integer); x: integer); forward;

procedure RunFwd;
var l1, l2, l3, l4: integer;
begin
  l1 := 10; l2 := 20; l3 := 30; l4 := 40;
  cb(x + l1 + l2 + l3 + l4)
end;

procedure TestForwardFormal;
begin
  ghit := 0;
  RunFwd(AddHit, 10);
  writeln('fwd_formal=', ghit:1)
end;

{ --- 9. Function returning 1-byte subrange --- }
function RetSub: Sub10;
begin
  RetSub := 7
end;

{ --- 10. Binary file of real --- }
procedure TestBinRealFile;
var
  rf: file of real;
  r: real;
begin
  rewrite(rf);
  write(rf, 3.14);
  reset(rf);
  read(rf, r);
  writeln('bin_real=', r:1:2)
end;

{ --- 11. Binary file of 0..100 -> integer AND file of integer -> 0..100 array --- }
procedure TestBinSubrangeFile;
var
  sf: file of Sub100;
  intf: file of integer;
  iv: integer;
  ba: array [1..4] of Sub100;
begin
  rewrite(sf);
  write(sf, 5);
  reset(sf);
  iv := 1000000;
  read(sf, iv);

  ba[1] := 10; ba[2] := 20; ba[3] := 30; ba[4] := 40;
  rewrite(intf);
  write(intf, 77);
  reset(intf);
  read(intf, ba[1]);

  writeln('bin_sub=', iv:1, ';', ba[1]:1, ',', ba[2]:1, ',', ba[3]:1, ',', ba[4]:1)
end;

{ --- 12. pack / unpack on enumerated index type --- }
procedure TestPackEnum;
var
  a: array [Color] of integer;
  p: packed array [1..2] of integer;
begin
  a[red] := 11; a[green] := 22; a[blue] := 33;
  pack(a, red, p);
  unpack(p, a, green);
  writeln('pack_enum=', p[1]:1, ',', p[2]:1, ';',
          a[red]:1, ',', a[green]:1, ',', a[blue]:1)
end;

{ --- 13. 0-iteration for loop on subrange --- }
procedure TestZeroForSubrange;
var
  i: Sub10;
  cnt: integer;
begin
  cnt := 0;
  for i := 11 to 10 do cnt := cnt + 1;
  for i := 0 downto 1 do cnt := cnt + 1;
  writeln('zero_for=', cnt:1)
end;

{ --- 14. Mixed set constructor with empty constant ranges & cst..expr ranges --- }
procedure TestEmptySetRange;
var
  x: integer;
  idx: array [1..2] of integer;
  s1, s2, s3, s4, s5, s6: IntSet;
begin
  x := 7;
  idx[1] := 5;
  s1 := [x, 5..3];
  s2 := [10..NegOne];
  s3 := [300..260];
  s4 := [10..-1];
  s5 := [1..x + 1];
  s6 := [1..idx[1]];
  writeln('empty_set=', (7 in s1):5, ',', (4 in s1):5, ',',
          (0 in s2):5, ',', (10 in s2):5, ',',
          (0 in s3):5, ',', (255 in s3):5, ',',
          (5 in s4):5, ',', (8 in s5):5, ',', (9 in s5):5, ',',
          (5 in s6):5, ',', (6 in s6):5)
end;

{ --- 15 & 16. round precision & real formatting --- }
procedure TestRoundAndFormat;
begin
  writeln('round=', round(4503599627370497.0):1, ',',
          round(0.49999999999999994):1);
  writeln('fmt_neg0=|', -0.0:6:2, '|');
  writeln('fmt_sci=|', -1.5:30, '|')
end;

{ --- 17 & 18. Heap new/dispose churn (50,000 iterations) --- }
procedure TestHeapChurn;
var
  p: HeapPtr;
  k, last: integer;
begin
  last := 0;
  for k := 1 to 50000 do begin
    new(p);
    p^.buf[1] := k;
    last := p^.buf[1];
    dispose(p)
  end;
  writeln('heap_churn=', last:1)
end;

{ --- 19. Local text file opened/written/read 150 times --- }
function UseLocalText(k: integer): integer;
var
  tf: text;
  v: integer;
begin
  rewrite(tf);
  writeln(tf, k:1);
  reset(tf);
  readln(tf, v);
  UseLocalText := v
end;

procedure TestLocalTextFiles;
var
  k, acc: integer;
begin
  acc := 0;
  for k := 1 to 150 do
    acc := acc + UseLocalText(k);
  writeln('local_files=', acc:1)
end;

begin
  TestRetbuf;
  TestDeadCase(2);
  TestManyLocalsVariant;
  TestSetPool;
  Call17Procs(P01, P02, P03, P04, P05, P06, P07, P08,
              P09, P10, P11, P12, P13, P14, P15, P16, P17);
  TestSelfMove;
  TestUndiscVariant;
  TestFormalBeforeArr;
  TestForwardFormal;
  writeln('ret_sub=', RetSub:1);
  TestBinRealFile;
  TestBinSubrangeFile;
  TestPackEnum;
  TestZeroForSubrange;
  TestEmptySetRange;
  TestRoundAndFormat;
  writeln('eof_out=', eof(output):5);
  TestHeapChurn;
  TestLocalTextFiles;
  writeln('driver_str=', '*** Error: user message');
  s250 := LongStr;
  writeln('str250=', s250[1], ',', s250[125], ',', s250[250])
end.
