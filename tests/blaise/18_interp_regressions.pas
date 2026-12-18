program TestInterpRegressions;

uses
  u_shadow_helper;

type
  TMyByte = Byte;
  TMyInt32 = Int32;

  { Bug #3: nested procedure inside record method accessing implicit Self }
  TRecAcc = record
    Total: Int32;
    Steps: Int32;
    procedure AddTwice(Delta: Int32);
  end;

  { Bug #5: interface inheritance }
  IParent = interface
    function ParentVal: Int32;
  end;

  IChild = interface(IParent)
    function ChildVal: Int32;
  end;

  TChildImpl = class(TObject, IChild)
  private
    FBase: Int32;
  public
    constructor Create(ABase: Int32);
    function ParentVal: Int32;
    function ChildVal: Int32;
  end;

  { Bug #6 & Upstream #4: interface implemented by virtual; abstract; methods }
  IWorker = interface
    function Work(X: Int32): Int32;
  end;

  TBaseWorker = class(TObject, IWorker)
  public
    function Work(X: Int32): Int32; virtual; abstract;
  end;

  TDoubleWorker = class(TBaseWorker)
  public
    function Work(X: Int32): Int32; override;
  end;

  TPlusTenWorker = class(TBaseWorker)
  public
    function Work(X: Int32): Int32; override;
  end;

  { Bug #10: packed record misaligned fields + nested packed record + implicit Self }
  TInnerPacked = packed record
    Flag: Byte;
    Code: Int32;
  end;

  TOuterPacked = packed record
    Tag: Byte;
    Num32: Int32;
    Pad: Byte;
    Num64: Int64;
    ValF: Float64;
    Inner: TInnerPacked;
    function SumAll: Int64;
    procedure Bump(D: Int32);
  end;

  { Upstream #3: record constants & typed consts }
  TPointRec = record
    X: Int32;
    Y: Int32;
    LabelText: string;
  end;

const
  { Bug #15: const arrays with aliased element types }
  CAliasBytes: array[0..3] of TMyByte = (10, 20, 30, 40);
  CUnitBytes: array[0..2] of TUnitByte = (3, 6, 9);
  CAliasInts: array[0..2] of TMyInt32 = (-5, 0, 42);

  { Upstream #3: record constant }
  COrigin: TPointRec = (X: 7; Y: 13; LabelText: 'origin');

var
  { Bug #9: program global shadowing imported unit global }
  GSharedName: Int32;
  { Upstream #3: initialized global record var }
  GPoint: TPointRec = (X: 100; Y: 200; LabelText: 'global');

procedure TRecAcc.AddTwice(Delta: Int32);
  procedure AddOnce(D: Int32);
  begin
    Total := Total + D;
    Steps := Steps + 1;
  end;
begin
  AddOnce(Delta);
  AddOnce(Delta * 2);
end;

constructor TChildImpl.Create(ABase: Int32);
begin
  FBase := ABase;
end;

function TChildImpl.ParentVal: Int32;
begin
  Result := FBase + 10;
end;

function TChildImpl.ChildVal: Int32;
begin
  Result := FBase + 20;
end;

function TDoubleWorker.Work(X: Int32): Int32;
begin
  Result := X * 2;
end;

function TPlusTenWorker.Work(X: Int32): Int32;
begin
  Result := X + 10;
end;

function TOuterPacked.SumAll: Int64;
begin
  Result := Int64(Tag) + Int64(Num32) + Int64(Pad) + Num64 + Int64(Inner.Flag) + Int64(Inner.Code);
end;

procedure TOuterPacked.Bump(D: Int32);
begin
  Num32 := Num32 + D;
  Num64 := Num64 + Int64(D) * 10;
  Inner.Code := Inner.Code + D;
end;

{ Upstream #3: local typed const record }
function UseLocalRecConst(Scale: Int32): Int32;
const
  Base: TPointRec = (X: 3; Y: 10; LabelText: 'ctr');
var
  CopyRec: TPointRec;
begin
  CopyRec := Base;
  CopyRec.X := CopyRec.X * Scale;
  Result := CopyRec.X * 100 + CopyRec.Y;
end;

{ Upstream #5: overloaded nested routines (NestedOwnEmitName) }
function TestNestedOverloads(A: Int32): Int32;
  function Mix(X: Int32): Int32; overload;
  begin
    Result := X + A;
  end;
  function Mix(X, Y: Int32): Int32; overload;
  begin
    Result := X * Y + A;
  end;
begin
  Result := Mix(3) + Mix(4, 5);
end;

var
  S8: Int8;
  S16: Int16;
  S32: Int32;
  Sh32: Int32;
  Sh64: Int64;
  F32: Float32;
  F64: Float64;
  Acc: TRecAcc;
  ObjC: TChildImpl;
  IP: IParent;
  IC: IChild;
  B1, B2: TBaseWorker;
  W1, W2: IWorker;
  Pk: TOuterPacked;
  CastVal: Int64;
begin
  { Bug #1: logical right shift shr on signed <64-bit integers }
  S8 := -1;
  S16 := -1;
  S32 := -1;
  Sh32 := 1;
  Sh64 := 1;
  WriteLn('shr=', (S8 shr 1), ',', (S8 shr Sh64), ',',
          (S16 shr 1), ',', (S16 shr Sh64), ',',
          (S32 shr 1), ',', (S32 shr Sh32), ',', (S32 shr Sh64));

  { Bug #3: nested procedure inside record method accessing implicit Self }
  Acc.Total := 5;
  Acc.Steps := 0;
  Acc.AddTwice(4);
  WriteLn('rec-nested=', Acc.Total, ',', Acc.Steps);

  { Bug #4: Sqrt(Float32) and Sqrt(Float64) }
  F32 := 9.0;
  F64 := 16.0;
  WriteLn('sqrt=', Trunc(Sqrt(F32)), ',', Trunc(Sqrt(F64)));

  { Bug #5: interface inheritance }
  ObjC := TChildImpl.Create(5);
  WriteLn('intfinh-is=', (ObjC is IParent), ',', (ObjC is IChild), ',',
          Supports(ObjC, IParent), ',', Supports(ObjC, IChild));
  IP := ObjC;
  IC := ObjC as IChild;
  WriteLn('intfinh-call=', IP.ParentVal(), ',', IC.ParentVal(), ',', IC.ChildVal());
  if Supports(ObjC, IParent, IP) then
    WriteLn('intfinh-sup=', IP.ParentVal());

  { Bug #6 & Upstream #4: virtual abstract interface methods }
  B1 := TDoubleWorker.Create();
  B2 := TPlusTenWorker.Create();
  W1 := B1;
  W2 := B2;
  WriteLn('virt-intf=', W1.Work(7), ',', W2.Work(7));

  { Bug #9: program global shadowing imported unit global }
  GSharedName := 999;
  WriteLn('shadow1=', GSharedName, ',', u_shadow_helper.GSharedName, ',',
          ReadUnitGlobal(), ',', GUnitOnly, ',', ReadUnitTag());
  WriteUnitGlobal(333);
  WriteLn('shadow2=', GSharedName, ',', u_shadow_helper.GSharedName, ',', ReadUnitGlobal());

  { Bug #10: packed record misaligned access + implicit Self }
  Pk.Tag := 3;
  Pk.Num32 := 100000;
  Pk.Pad := 7;
  Pk.Num64 := 5000000000;
  Pk.ValF := 2.5;
  Pk.Inner.Flag := 11;
  Pk.Inner.Code := 2000;
  Pk.Bump(5);
  WriteLn('packed=', Pk.SumAll(), ',', Trunc(Pk.ValF * 2.0), ',', Pk.Inner.Code);

  { Bug #15: const arrays with aliased element types }
  WriteLn('const-arr=', CAliasBytes[0] + CAliasBytes[3], ',',
          CUnitBytes[1], ',', CAliasInts[0] + CAliasInts[2]);

  { Upstream #3: record constants & typed consts }
  WriteLn('rec-const=', COrigin.X, ',', COrigin.Y, ',', COrigin.LabelText, ',',
          GPoint.X, ',', GPoint.Y, ',', GPoint.LabelText);
  WriteLn('typed-const=', UseLocalRecConst(2), ',', UseLocalRecConst(4));

  { Upstream #5: overloaded nested routines + type alias cast }
  CastVal := 12345;
  WriteLn('nested-ovl=', TestNestedOverloads(2), ',', TMyInt32(CastVal));
end.
