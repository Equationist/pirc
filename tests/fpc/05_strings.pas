program t05_strings;
{$mode objfpc}
{$H+}

uses SysUtils;

var
  ss1, ss2: ShortString;
  as1, as2, as3: AnsiString;
  us1: UnicodeString;
  v, code: LongInt;
  tmp: ShortString;
begin
  ss1 := 'Hello';
  ss2 := ss1 + ', World!';
  WriteLn(ss2);
  WriteLn(Length(ss2));
  WriteLn(Copy(ss2, 8, 5));
  WriteLn(Pos('World', ss2));

  as1 := 'FreePascal';
  as2 := as1 + '->PIR';
  WriteLn(as2);
  WriteLn(Length(as2));
  as3 := Copy(as2, 5, 6);
  WriteLn(as3);

  Delete(as2, 5, 6);
  WriteLn(as2);
  Insert('PASCAL', as2, 5);
  WriteLn(as2);

  Str(12345, tmp);
  WriteLn(tmp);
  Val('-987', v, code);
  WriteLn(v, ' ', code);

  WriteLn(UpCase('a'), UpCase('z'), UpCase('5'));
  WriteLn(LowerCase('HeLLo_PIR'));
  WriteLn(UpperCase('HeLLo_PIR'));

  us1 := 'WideOK';
  WriteLn(Length(us1));
  as1 := AnsiString(us1);
  WriteLn(as1);

  WriteLn(Format('%s=%d', ['ans', 42]));
end.
