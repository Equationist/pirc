program TestStrFieldRawMemRttiSelf;

uses
  SysUtils, Compression.Deflate;

type
  TRunProc = procedure of object;

  TTagAttr = class(TCustomAttribute)
  public
    LabelText: string;
    constructor Create(const ALabel: string);
  end;

  [TTagAttr('tagged')]
  THolder = class(TObject)
  public
    S: string;
    A: array of Int32;
    Pinged: Int32;
    static var CS: string;
    static var CA: array[-2..2] of Int32;
  published
    procedure Ping;
  end;

  TSubHolder = class(THolder)
  end;

  THolderClass = class of THolder;

  TRecBox<T> = record
    Val: T;
    Tag: string;
    function GetVal: T;
    function Describe: string;
  end;

constructor TTagAttr.Create(const ALabel: string);
begin
  Self.LabelText := ALabel;
end;

procedure THolder.Ping;
begin
  Self.Pinged := Self.Pinged + 1;
end;

function TRecBox<T>.GetVal: T;
begin
  Result := Self.Val;
end;

function TRecBox<T>.Describe: string;
begin
  Result := Self.Tag;
end;

var
  H: THolder;
  SH: TSubHolder;
  Cls: THolderClass;
  Attr: TObject;
  M: TMethod;
  RunP: TRunProc;
  RI: TRecBox<Int32>;
  RS: TRecBox<string>;
  P: ^Byte;
  Buf, Dst: array[0..5] of Byte;
  DA: array of Byte;
  S, C, U: string;
  B: Byte;
  CP: Int32;
  SB, SCP: Int64;
  I: Int;
begin
  { 1. String field char read/compare, @Obj.S[i], and COW write }
  H := THolder.Create();
  H.S := 'abcd';
  WriteLn('ch=', (H.S[0] = H.S[0]), ',', (H.S[0] = H.S[1]), ',', H.S[2]);
  S := H.S;
  H.S[1] := Ord('Z');
  P := @H.S[2];
  WriteLn('cow=', S, ',', H.S, ',', P^);

  { 2. Static class var element writes (string + non-zero static array) }
  THolder.CS := 'xyz';
  THolder.CS[1] := Ord('Y');
  for I := -2 to 2 do
    THolder.CA[I] := I * 10;
  WriteLn('clsvar=', THolder.CS, ',', THolder.CA[-2], ',', THolder.CA[2]);

  { 3. Raw-memory FillByte and Move (pre-wrapped TAddrOfExpr args) }
  FillByte(Buf[0], 6, 65);
  Move(Buf[0], Dst[0], 6);
  SetLength(DA, 4);
  for I := 0 to 3 do DA[I] := Byte(66 + I);
  SetLength(S, 4);
  P := Pointer(S);
  Move(DA[0], P^, 4);
  WriteLn('raw=', Dst[0], ',', Dst[5], ',', S);

  { 4. Record methods using explicit Self (generic & managed fields) }
  RI.Val := 123;
  RI.Tag := 'int';
  RS.Val := 'gen';
  RS.Tag := 'str';
  WriteLn('self=', RI.GetVal(), ',', RI.Describe(), ',', RS.GetVal(), ',', RS.Describe());

  { 5. for-in over string bytes and UTF-8 code points }
  S := 'A' + #$C3 + #$A9 + 'Z';
  SB := 0;
  for B in S do SB := SB + B;
  SCP := 0;
  for CP in S do SCP := SCP * 1000 + CP;
  WriteLn('utf8=', SB, ',', SCP);

  { 6. InheritsFrom on metaclass/instance, Has/GetClassAttribute, MethodAddress + TMethod cast }
  SH := TSubHolder.Create();
  Cls := TSubHolder;
  Attr := GetClassAttribute(Cls, TTagAttr);
  M.Code := MethodAddress(H, 'Ping');
  M.Data := H;
  RunP := TRunProc(M);
  RunP();
  WriteLn('rtti=', Cls.InheritsFrom(THolder), ',', SH.InheritsFrom(THolder), ',',
          H.InheritsFrom(TSubHolder), ',', HasClassAttribute(Cls, TTagAttr), ',',
          TTagAttr(Attr).LabelText, ',', H.Pinged);

  { 7. Compression.Deflate + Inflate roundtrip (exercises Obj.S[i] cmp + Move) }
  C := Deflate('hello hello hello blaise pir!');
  U := Inflate(C);
  WriteLn('deflate=', U);

  SH.Free();
  H.Free();
end.
