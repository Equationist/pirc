program reg_a5b_blaise_fixes;

type
  TPoint2D = record
    X: Float64;
    Y: Float64;
  end;

  TPackedHdr = packed record
    Tag: UInt8;
    Val: Int64;
  end;

  TSmallIntProc = function(A: Int8; B: UInt8; C: Int16; D: UInt16; E: Int32; F: UInt32): Int8;

const
  C_INT_FLOAT: Float64 = 7;
  C_ARR_FLOATS: array[0..2] of Float64 = (1, 2.5, 3);

var
  G_FLOAT_INIT: Float64 = 4;

function c_add_points(A, B: TPoint2D): TPoint2D; cdecl; external name 'a5b_c_add_points';
function c_bump_packed(H: TPackedHdr): TPackedHdr; cdecl; external name 'a5b_c_bump_packed';
function c_small_ext(A: Int8; B: UInt8; C: Int16; D: UInt16; E: Int32; F: UInt32): Int8; cdecl; external name 'a5b_c_small_ext';

function BlaiseSmallFn(A: Int8; B: UInt8; C: Int16; D: UInt16; E: Int32; F: UInt32): Int8;
begin
  Result := Int8(Int32(A) + Int32(B) + Int32(C) + Int32(D) + E + Int32(F));
end;

procedure TestIntToPtrSmall;
var
  B: UInt8;
  S8: Int8;
  W: UInt16;
  S16: Int16;
  P1, P2, P3, P4: Pointer;
begin
  B := 200;
  S8 := -5;
  W := 50000;
  S16 := -300;
  P1 := Pointer(B);
  P2 := Pointer(S8);
  P3 := Pointer(W);
  P4 := Pointer(S16);
  WriteLn('itp=', Int64(P1), ',', Int64(P2), ',', Int64(P3), ',', Int64(P4));
end;

procedure TestSmallIntAbi;
var
  Fn: TSmallIntProc;
  R1, R2: Int8;
begin
  Fn := @BlaiseSmallFn;
  R1 := Fn(-5, 200, -300, 110, 2, 3);
  R2 := c_small_ext(-5, 200, -300, 110, 2, 3);
  WriteLn('small_abi=', R1, ',', R2);
end;

procedure TestExternalRecords;
var
  A, B, S: TPoint2D;
  H, H2: TPackedHdr;
begin
  A.X := 1.25;
  A.Y := 2.5;
  B.X := 3.75;
  B.Y := 4.5;
  S := c_add_points(A, B);
  WriteLn('pt=', S.X, ',', S.Y);

  H.Tag := 9;
  H.Val := 1000000000000;
  H2 := c_bump_packed(H);
  WriteLn('packed=', H2.Tag, ',', H2.Val);
end;

procedure TestFloatLits;
begin
  WriteLn('flt=', C_INT_FLOAT, ',', G_FLOAT_INIT, ',', C_ARR_FLOATS[0], ',', C_ARR_FLOATS[1], ',', C_ARR_FLOATS[2]);
end;

begin
  TestIntToPtrSmall();
  TestSmallIntAbi();
  TestExternalRecords();
  TestFloatLits();
end.
