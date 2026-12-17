{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit Math;

{$mode objfpc}
{$H-}

interface

type
  TFPUException = (exInvalidOp, exDenormalized, exZeroDivide, exOverflow, exUnderflow, exPrecision);
  TFPUExceptionMask = set of TFPUException;
  TFPURoundingMode = (rmNearest, rmDown, rmUp, rmTruncate);

function GetExceptionMask: TFPUExceptionMask;
function SetExceptionMask(const Mask: TFPUExceptionMask): TFPUExceptionMask;
function Min(a, b: LongInt): LongInt; overload;
function Min(a, b: Int64): Int64; overload;
function Min(a, b: Double): Double; overload;
function Max(a, b: LongInt): LongInt; overload;
function Max(a, b: Int64): Int64; overload;
function Max(a, b: Double): Double; overload;
function Power(base, exponent: Double): Double;
function Floor(x: Double): Int64;
function Ceil(x: Double): Int64;
function IsNaN(x: Double): Boolean;
function IsInfinite(x: Double): Boolean;
function Log2(x: Double): Double;
function Log10(x: Double): Double;
function Sign(x: LongInt): LongInt; overload;
function Sign(x: Int64): LongInt; overload;
function Sign(x: Double): LongInt; overload;

implementation

function rt_pow(a, b: Double): Double; cdecl; external 'c' name 'fpc_pir_pow';
function rt_ln(x: Double): Double; cdecl; external 'c' name 'fpc_pir_ln';
function rt_trunc(x: Double): Int64; cdecl; external 'c' name 'fpc_pir_trunc';

var
  CurExcMask: TFPUExceptionMask;

function GetExceptionMask: TFPUExceptionMask;
begin
  Result := CurExcMask;
end;

function SetExceptionMask(const Mask: TFPUExceptionMask): TFPUExceptionMask;
begin
  Result := CurExcMask;
  CurExcMask := Mask;
end;

function Min(a, b: LongInt): LongInt;
begin
  if a < b then Result := a else Result := b;
end;

function Min(a, b: Int64): Int64;
begin
  if a < b then Result := a else Result := b;
end;

function Min(a, b: Double): Double;
begin
  if a < b then Result := a else Result := b;
end;

function Max(a, b: LongInt): LongInt;
begin
  if a > b then Result := a else Result := b;
end;

function Max(a, b: Int64): Int64;
begin
  if a > b then Result := a else Result := b;
end;

function Max(a, b: Double): Double;
begin
  if a > b then Result := a else Result := b;
end;

function Power(base, exponent: Double): Double;
begin
  Result := rt_pow(base, exponent);
end;

function Floor(x: Double): Int64;
var
  t: Int64;
begin
  t := rt_trunc(x);
  if (x < 0.0) and (Double(t) <> x) then Result := t - 1
  else Result := t;
end;

function Ceil(x: Double): Int64;
var
  t: Int64;
begin
  t := rt_trunc(x);
  if (x > 0.0) and (Double(t) <> x) then Result := t + 1
  else Result := t;
end;

function IsNaN(x: Double): Boolean;
begin
  Result := x <> x;
end;

function IsInfinite(x: Double): Boolean;
begin
  Result := (x = x) and ((x - x) <> 0.0);
end;

function Log2(x: Double): Double;
begin
  Result := rt_ln(x) / 0.693147180559945309417;
end;

function Log10(x: Double): Double;
begin
  Result := rt_ln(x) / 2.30258509299404568402;
end;

function Sign(x: LongInt): LongInt;
begin
  if x < 0 then Result := -1
  else if x > 0 then Result := 1
  else Result := 0;
end;

function Sign(x: Int64): LongInt;
begin
  if x < 0 then Result := -1
  else if x > 0 then Result := 1
  else Result := 0;
end;

function Sign(x: Double): LongInt;
begin
  if x < 0.0 then Result := -1
  else if x > 0.0 then Result := 1
  else Result := 0;
end;

end.
