program bugfix_rtl;
{$mode objfpc}
{$H+}

uses
  SysUtils;

type
  TStr5Guard = record
    pre: LongInt;
    s: string[5];
    post: LongInt;
  end;

  TAnimal = class
  end;

  TDog = class(TAnimal)
  end;

{ Bug 13: ShortString string[5] clamping without overflowing adjacent memory }
procedure TestShortStringClamp;
var
  g: TStr5Guard;
  a: AnsiString;
  s2: string[5];
begin
  g.pre := $11223344;
  g.post := $55667788;
  g.s := 'abcdefghij';
  WriteLn('s5_assign:', Length(g.s), ':', g.s, ':', g.pre, ':', g.post);

  g.s := 'abc';
  g.s := g.s + 'defgh';
  WriteLn('s5_concat:', Length(g.s), ':', g.s, ':', g.pre, ':', g.post);

  a := '123456789';
  g.s := a;
  WriteLn('s5_ansi:', Length(g.s), ':', g.s, ':', g.pre, ':', g.post);

  g.s := 'ab';
  Insert('XYZ99', g.s, 2);
  WriteLn('s5_ins:', Length(g.s), ':', g.s, ':', g.pre, ':', g.post);

  Str(1234567, s2);
  WriteLn('s5_str:', Length(s2), ':', s2);
end;

{ Bug 15 & 16: TObject.ClassName, ClassNameIs, ToString, ClassParent }
procedure TestClassVmt;
var
  d: TDog;
  p1, p2, p3: TClass;
begin
  d := TDog.Create;
  try
    WriteLn('clsname:', d.ClassName, '|', d.ClassNameIs('tdog'), '|',
            d.ClassNameIs('TAnimal'), '|', d.ToString);
    p1 := d.ClassParent;
    p2 := p1.ClassParent;
    p3 := p2.ClassParent;
    WriteLn('clsparent:', p1.ClassName, '|', p2.ClassName, '|', p3 = nil);
  finally
    d.Free;
  end;
end;

{ Bug 17: SysUtils.CreateDir & ForceDirectories }
procedure TestDirs;
var
  base, sub, deep: AnsiString;
  r1, r2, e1, e2: Boolean;
begin
  base := 'fpc_pir_test_dir_' + IntToStr(LongInt(PtrUInt(@base) and $FFFF));
  sub := base + '/sub';
  deep := base + '/a/b';
  r1 := CreateDir(base);
  e1 := DirectoryExists(base);
  r2 := ForceDirectories(deep);
  e2 := DirectoryExists(deep);
  RmDir(deep);
  RmDir(base + '/a');
  RmDir(base);
  WriteLn('dirs:', r1, ' ', e1, ' ', r2, ' ', e2, ' ', DirectoryExists(base));
end;

{ Bug 18: UniqueString COW on AnsiString and UnicodeString }
procedure TestCowStrings;
var
  a1, a2: AnsiString;
  u1, u2: UnicodeString;
begin
  a1 := 'hello';
  a1 := a1 + '_world';
  a2 := a1;
  UniqueString(a2);
  a2[1] := 'H';
  WriteLn('ansi_cow:', a1, '|', a2);

  u1 := 'alpha';
  u1 := u1 + '_beta';
  u2 := u1;
  UniqueString(u2);
  u2[1] := 'A';
  WriteLn('ustr_cow:', AnsiString(u1), '|', AnsiString(u2));
end;

{ Bug 19: Multi-dim SetLength & Delete/Insert on dynarrays }
procedure TestDynArrayOps;
var
  m: array of array of LongInt;
  i, j, sum: LongInt;
  arr, ins: array of LongInt;
begin
  SetLength(m, 3, 4);
  for i := 0 to 2 do
    for j := 0 to 3 do
      m[i][j] := i * 10 + j;
  sum := 0;
  for i := 0 to 2 do
    for j := 0 to 3 do
      sum := sum + m[i][j];
  WriteLn('mdim:', Length(m), ' ', Length(m[0]), ' ', Length(m[2]), ' ', m[2][3], ' ', sum);

  SetLength(arr, 5);
  for i := 0 to 4 do arr[i] := (i + 1) * 10; { 10 20 30 40 50 }
  Delete(arr, 1, 2);                         { 10 40 50 }
  SetLength(ins, 2);
  ins[0] := 99;
  ins[1] := 88;
  Insert(ins, arr, 1);                       { 10 99 88 40 50 }
  WriteLn('daops:', Length(arr), ':', arr[0], ',', arr[1], ',', arr[2], ',', arr[3], ',', arr[4]);
end;

{ Bug 20 (InOutRes): InOutRes / IOResult synchronization }
procedure TestInOutRes;
var
  r1, r2: Word;
begin
  InOutRes := 42;
  r1 := IOResult;
  r2 := IOResult;
  WriteLn('iores:', r1, ' ', r2);
end;

{ Bug 21: Format precision, Exception.CreateFmt, StringReplace rfIgnoreCase }
procedure TestSysUtilsFixes;
var
  s1, s2, s3: AnsiString;
begin
  s1 := Format('%.3f|%.4g', [3.14159, 3.14159]);
  try
    raise Exception.CreateFmt('err=%d:%s', [42, 'ok']);
  except
    on E: Exception do
      s2 := E.Message;
  end;
  s3 := StringReplace('FooBarFOO_foo', 'foo', 'X', [rfIgnoreCase, rfReplaceAll]);
  WriteLn('fmt:', s1, '|', s2, '|', s3);
end;

{ Runtime Val overflow & INT64_MIN & TryStrToQWord negative rejection }
procedure TestValOverflow;
var
  i64, i64Min: Int64;
  q: QWord;
  c1, c2, c3: LongInt;
  ok1, ok2: Boolean;
begin
  i64 := 0;
  Val('-9223372036854775808', i64Min, c1);
  Val('9223372036854775808', i64, c2);
  Val('-9223372036854775809', i64, c3);
  ok1 := TryStrToQWord('-1', q);
  ok2 := TryStrToQWord('18446744073709551615', q);
  WriteLn('val:', c1, ' ', i64Min = Low(Int64), ' ', c2 <> 0, ' ', c3 <> 0, ' ',
          ok1, ' ', ok2, ' ', q = High(QWord));
end;

begin
  TestShortStringClamp;
  TestClassVmt;
  TestDirs;
  TestCowStrings;
  TestDynArrayOps;
  TestInOutRes;
  TestSysUtilsFixes;
  TestValOverflow;
end.
