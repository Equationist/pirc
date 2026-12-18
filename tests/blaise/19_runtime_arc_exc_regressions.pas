program TestRuntimeArcExcRegressions;

uses
  SysUtils, u_shadow_helper;

type
  TIntFn = reference to function(X: Int32): Int32;

  TColor = (clRed, clGreen, clBlue);

  { Bug #2: anonymous closure inside class method accessing implicit Self }
  TSelfClosure = class
  private
    FFactor: Int32;
    FOffset: Int32;
    function Helper(V: Int32): Int32;
  public
    constructor Create(AFactor, AOffset: Int32);
    function MakeMapper: TIntFn;
  end;

  { Bug #7, #10, #12: ARC-tracked class and interface }
  ITracked = interface
    function Id: Int32;
  end;

  TTracked = class(TObject, ITracked)
  private
    FId: Int32;
  public
    constructor Create(AId: Int32);
    destructor Destroy; override;
    function Id: Int32;
  end;

  { Bug #7: record and static array with managed fields inside dynamic array }
  TManagedRec = record
    Tag: string;
    Obj: TTracked;
  end;

  TStrPair = array[0..1] of string;

  { Bug #10: packed record with misaligned managed fields }
  TPackedManaged = packed record
    Flag: Byte;
    Name: string;
    Item: TTracked;
    Code: Int32;
  end;

  { Bug #11 & #12: custom exception classes }
  EOuterExc = class(Exception)
  end;

  EInnerExc = class(Exception)
  end;

  ETrackedExc = class(Exception)
  public
    destructor Destroy; override;
  end;

  { Bug #13: ClassCreate(MetaClass, ...args) + virtual constructor + AfterConstruction }
  TShape = class
  public
    KindName: string;
    Scale: Int32;
    AfterRan: Boolean;
    constructor Create(AScale: Int32); virtual;
    procedure AfterConstruction; override;
  end;

  TCircle = class(TShape)
  public
    constructor Create(AScale: Int32); override;
  end;

  TShapeClass = class of TShape;

  { Bug #16: virtual property getter VSlot fallback }
  TPropBase = class
  public
    function GetVal: Int32; virtual;
    property Val: Int32 read GetVal;
  end;

  TPropDerived = class(TPropBase)
  public
    function GetVal: Int32; override;
  end;

{ Bug #16: external memmove returning Pointer (ForcePtrRet) }
function c_memmove(ADst, ASrc: Pointer; ALen: Int64): Pointer; external 'c' name 'memmove';

var
  GTrackedAlive: Int32;
  GTrackedDestroyed: Int32;
  GExcDestroyed: Int32;

constructor TSelfClosure.Create(AFactor, AOffset: Int32);
begin
  FFactor := AFactor;
  FOffset := AOffset;
end;

function TSelfClosure.Helper(V: Int32): Int32;
begin
  Result := V * FFactor + FOffset;
end;

function TSelfClosure.MakeMapper: TIntFn;
begin
  Result := function(X: Int32): Int32
  begin
    Result := Helper(X) + FOffset;
  end;
end;

constructor TTracked.Create(AId: Int32);
begin
  FId := AId;
  GTrackedAlive := GTrackedAlive + 1;
end;

destructor TTracked.Destroy;
begin
  GTrackedAlive := GTrackedAlive - 1;
  GTrackedDestroyed := GTrackedDestroyed + 1;
  inherited Destroy();
end;

function TTracked.Id: Int32;
begin
  Result := FId;
end;

destructor ETrackedExc.Destroy;
begin
  GExcDestroyed := GExcDestroyed + 1;
  inherited Destroy();
end;

constructor TShape.Create(AScale: Int32);
begin
  KindName := 'shape';
  Scale := AScale;
end;

procedure TShape.AfterConstruction;
begin
  AfterRan := True;
end;

constructor TCircle.Create(AScale: Int32);
begin
  inherited Create(AScale * 2);
  KindName := 'circle';
end;

function TPropBase.GetVal: Int32;
begin
  Result := 10;
end;

function TPropDerived.GetVal: Int32;
begin
  Result := 99;
end;

{ Bug #8 & Upstream #5: BorrowedStr on const string param }
function CheckBorrowedStr(const S: string; Idx: Int): Boolean;
var
  BeforePtr: Pointer;
  ElemPtr: ^Byte;
begin
  BeforePtr := Pointer(S);
  ElemPtr := @S[Idx];
  Result := (Pointer(S) = BeforePtr) and (ElemPtr^ = Ord('e'));
end;

{ Bug #12 helpers }
function TakeTracked(Obj: TTracked): Int32;
begin
  Result := Obj.Id();
end;

function TakeIntf(const Intf: ITracked): Int32;
begin
  Result := Intf.Id();
end;

function MakeManagedRec(const ATag: string; AId: Int32): TManagedRec;
begin
  Result.Tag := ATag;
  Result.Obj := TTracked.Create(AId);
end;

{ Bug #14: array of const boxing + forwarding to Format }
function ForwardFmt(const Fmt: string; const Args: array of const): string;
begin
  Result := Format(Fmt, Args);
end;

function SummarizeVarRecs(const Args: array of const): string;
var
  I: Int;
  OutS: string;
begin
  OutS := '';
  for I := 0 to High(Args) do
  begin
    if I > 0 then OutS := OutS + ',';
    OutS := OutS + IntToStr(Args[I].VType);
  end;
  Result := OutS;
end;

procedure TestDynArrayManaged;
var
  A, B, C: array of TManagedRec;
  SP: array of TStrPair;
  BaseAlive: Int32;
begin
  BaseAlive := GTrackedAlive;
  SetLength(A, 2);
  A[0].Tag := 'r0';
  A[0].Obj := TTracked.Create(10);
  A[1].Tag := 'r1';
  A[1].Obj := TTracked.Create(20);
  B := Copy(A, 0, 2);
  C := A + B;
  WriteLn('dynagg-len=', Length(C), ',', C[0].Tag, ',', C[2].Obj.Id(), ',', C[3].Obj.Id());
  SetLength(A, 1);
  SetLength(B, 0);
  SetLength(C, 0);
  SetLength(A, 0);

  SetLength(SP, 2);
  SP[0][0] := 'aa';
  SP[0][1] := 'bb';
  SP[1][0] := 'cc';
  SP[1][1] := 'dd';
  WriteLn('dynarr-static=', SP[0][1], ',', SP[1][0]);
  SetLength(SP, 0);
  WriteLn('dynagg-alive=', GTrackedAlive - BaseAlive);
end;

procedure TestPackedManaged;
var
  P1, P2: TPackedManaged;
  BaseAlive: Int32;
begin
  BaseAlive := GTrackedAlive;
  P1.Flag := 1;
  P1.Name := 'pack-' + 'str';
  P1.Item := TTracked.Create(77);
  P1.Code := 321;
  P2 := P1;
  WriteLn('pack-mgd=', P2.Flag, ',', P2.Name, ',', P2.Item.Id(), ',', P2.Code);
  P1.Item := nil;
  P2.Item := nil;
  WriteLn('pack-alive=', GTrackedAlive - BaseAlive);
end;

procedure TestExceptionsReraise;
var
  FinSawInner: string;
  OuterMsg1, OuterMsg2: string;
begin
  FinSawInner := '';
  OuterMsg1 := '';
  try
    try
      raise EOuterExc.Create('outer-fin');
    finally
      try
        raise EInnerExc.Create('inner-fin');
      except
        on E: EInnerExc do
          FinSawInner := E.Message;
      end;
    end;
  except
    on E: EOuterExc do
      OuterMsg1 := E.Message;
  end;

  OuterMsg2 := '';
  try
    try
      raise EOuterExc.Create('outer-bare');
    except
      on E: Exception do
      begin
        try
          raise EInnerExc.Create('inner-bare');
        except
          on E2: EInnerExc do
            FinSawInner := FinSawInner + '+' + E2.Message;
        end;
        raise;
      end;
    end;
  except
    on E: EOuterExc do
      OuterMsg2 := E.Message;
  end;
  WriteLn('exc-reraise=', OuterMsg1, ',', OuterMsg2, ',', FinSawInner);
end;

procedure TestArcTemps;
var
  BaseAlive, R1, R2, R3: Int32;
  MR: TManagedRec;
  S: string;
begin
  BaseAlive := GTrackedAlive;
  R1 := TTracked.Create(1).Id();
  R2 := TakeTracked(TTracked.Create(2));
  R3 := TakeIntf(TTracked.Create(3));
  MR := MakeManagedRec('one', 4);
  MR := MakeManagedRec('two', 5);
  WriteLn('arc-vals=', R1, ',', R2, ',', R3, ',', MR.Tag, ',', MR.Obj.Id());
  MR.Obj := nil;

  GExcDestroyed := 0;
  try
    raise ETrackedExc.Create('tracked-boom');
  except
    on E: ETrackedExc do
      S := E.Message;
  end;
  WriteLn('arc-exc=', S, ',', GExcDestroyed, ',', GTrackedAlive - BaseAlive);
end;

procedure TestIndexCheck;
var
  Arr: array[1..3] of Int32;
  Idx, V: Int32;
  Caught: Boolean;
begin
  Arr[1] := 11;
  Arr[2] := 22;
  Arr[3] := 33;
  Idx := 2;
  WriteLn('idx-ok=', Arr[Idx]);
  Caught := False;
  Idx := 5;
  try
    V := Arr[Idx];
    WriteLn('should-not-print=', V);
  except
    on E: ERangeError do
      Caught := True;
  end;
  WriteLn('idx-oob=', Caught);
end;

var
  SC: TSelfClosure;
  Fn: TIntFn;
  S1, S2: string;
  PB: ^Byte;
  Meta: TShapeClass;
  Sh: TShape;
  PBObj: TPropBase;
  Buf: array[0..7] of Byte;
  RetPtr: Pointer;
  ConvCaught: Boolean;
  FmtS, VarRecTypes: string;
  Big64: Int64;
begin
  { Bug #2: anonymous closure inside class method accessing implicit Self }
  SC := TSelfClosure.Create(3, 5);
  Fn := SC.MakeMapper();
  WriteLn('self-closure=', Fn(4), ',', Fn(10));

  { Bug #7: dynamic array of managed records & static arrays }
  TestDynArrayManaged();

  { Bug #8 & Upstream #5: @S[I] COW + BorrowedStr }
  S1 := 'he' + 'llo';
  S2 := S1;
  PB := @S1[1];
  PB^ := Ord('E');
  WriteLn('cow-str=', S1, ',', S2, ',', CheckBorrowedStr(S2, 1));

  { Bug #10: packed record with managed fields }
  TestPackedManaged();

  { Bug #11: exception re-raise in finally + bare raise in except }
  TestExceptionsReraise();

  { Bug #12: ARC temporary leaks }
  TestArcTemps();

  { Bug #13: ClassCreate(MetaClass, ...args) }
  Meta := TCircle;
  Sh := ClassCreate(Meta, 7);
  WriteLn('classcreate=', Sh.KindName, ',', Sh.Scale, ',', Sh.AfterRan);

  { Bug #14: array of const boxing + forwarded Format }
  Big64 := 5000000000;
  FmtS := ForwardFmt('i=%d s=%s f=%.2f b=%d q=%d e=%d', [42, 'hi', 3.5, True, Big64, clBlue]);
  VarRecTypes := SummarizeVarRecs([42, True, 3.5, 'hi', Sh, Big64, clGreen]);
  WriteLn('varrec-fmt=', FmtS);
  WriteLn('varrec-types=', VarRecTypes);

  { Bug #16: runtime semantics }
  WriteLn('pos=', Pos('', 'abc'), ',', Pos('bc', 'abc'));
  WriteLn('copy=', Copy('abcdef', -2, 3), ',', Copy('abcdef', 2, -1));
  WriteLn('round=', Round(2.5), ',', Round(3.5), ',', Round(-2.5), ',', Round(-3.5));
  WriteLn('fmt-prec=', Format('%.3d %.4x %.2s %.4X', [7, 255, 'hello', 10]));
  ConvCaught := False;
  try
    WriteLn(StrToInt('99999999999999'));
  except
    on E: EConvertError do
      ConvCaught := True;
  end;
  WriteLn('strtoint=', StrToInt('42'), ',', ConvCaught);

  PBObj := TPropDerived.Create();
  WriteLn('vprop=', PBObj.Val);

  Buf[0] := 65; Buf[1] := 66; Buf[2] := 67; Buf[3] := 68;
  RetPtr := c_memmove(@Buf[2], @Buf[0], 4);
  WriteLn('memmove=', (RetPtr = @Buf[2]), ',', Buf[2], ',', Buf[5]);

  { Upstream #2: __IndexCheck bounds checking }
  TestIndexCheck();

  { Upstream #1: Halt(0) runs unit finalization via _HaltProgram/_RunProgramTeardown }
  WriteLn('final-alive=', GTrackedAlive);
  Halt(0);
end.
