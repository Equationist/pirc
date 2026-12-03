-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ASIS -> PIR expression code generation, scalar operations (signed, modular,
-- float, ordinary & decimal fixed), conversions, and runtime checks.

with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;
with A95_Ids; use A95_Ids;
with A95_CG_State; use A95_CG_State;

package A95_CG_Expr is

   type Expr_Kind is
     (EK_Scalar,
      EK_Addr,      -- ptr to composite (record, tagged, constrained array, protected)
      EK_Slice,     -- unconstrained/dynamic array or slice: (Ptr, First(1..N), Last(1..N))
      EK_Fat_Subp,  -- ptr to { fn_ptr, static_link }
      EK_Void);

   type Expr_Val is record
      Kind          : Expr_Kind := EK_Void;
      Reg           : Unbounded_String;
      Pir_Type      : Unbounded_String;
      Ada_Type      : Node_Id := Nil_Node_Id;
      Align         : Natural := 4;
      NDims         : Natural := 0;
      First_Regs    : Str_Array;
      Last_Regs     : Str_Array;
      Is_Bit_Packed    : Boolean := False;
      Bit_Idx_Reg      : Unbounded_String;
      Is_Bitfield      : Boolean := False;
      Bit_Off          : Natural := 0;
      Bit_Size         : Natural := 0;
      Field_Span_Bytes : Natural := 0;
   end record;

   function Emit_Expr (Ctx : in out Context; Expr : Node_Id; Target_Type : Node_Id := Nil_Node_Id) return Expr_Val;
   function Emit_LValue (Ctx : in out Context; Node : Node_Id) return Expr_Val;

   -- Scalar constants, conversions, and checks
   function Int_Bits_Of_Pir (Pir_Ty : String) return Natural;
   function Emit_Int_Const (Ctx : in out Context; Val : Integer_64; Pir_Ty : String; Prefix : String := "c") return String;
   function Emit_Float_Const (Ctx : in out Context; FV : IEEE_Float_64; Pir_Ty : String; Prefix : String := "fc") return String;
   function Emit_Widen_To_I64 (Ctx : in out Context; Val_Reg : String; Pir_Ty : String; Is_Unsigned : Boolean) return String;
   function Emit_Int_Convert (Ctx : in out Context; Val_Reg : String; From_Ty, To_Ty : String; Is_Unsigned : Boolean := False) return String;
   function Emit_Typed_Scalar_Convert
     (Ctx         : in out Context;
      Val_Reg     : String;
      Src_Type    : Node_Id;
      Src_Pir     : String;
      Dst_Type    : Node_Id;
      Dst_Pir     : String;
      Check_Range : Boolean := True) return String;
   function Emit_Scale_I128_To_I64
     (Ctx             : in out Context;
      Val128          : String;
      Num             : Integer_64;
      Den             : Integer_64;
      Round_Half_Away : Boolean;
      Check_Overflow  : Boolean;
      Dst_Unsigned_64 : Boolean := False;
      Safe_Mul        : Boolean := True) return String;
   function Emit_F64_To_I64_Round_Away
     (Ctx             : in out Context;
      X_F64           : String;
      Check_Overflow  : Boolean;
      Dst_Unsigned_64 : Boolean := False) return String;

   -- Runtime checks
   procedure Emit_Check_Fail_If (Ctx : in out Context; Cond_Reg : String; Tag : String := "");
   procedure Emit_Range_Check (Ctx : in out Context; Val_Reg : String; Val_Pir : String; Sub_Type : Node_Id);
   procedure Emit_Null_Check (Ctx : in out Context; Ptr_Reg : String);
   procedure Emit_Tag_Check (Ctx : in out Context; Obj_Ptr : String; Target_Tagged : Node_Id; Exact : Boolean := False);
   function Emit_Tag_Membership (Ctx : in out Context; Obj_Ptr : String; Target_Tagged : Node_Id) return String;

   -- Modular masking (mod M wrap-around for power-of-2 and non-power-of-2 moduli!)
   function Emit_Mod_Mask (Ctx : in out Context; Val_Reg : String; Pir_Ty : String; Mod_Type : Node_Id) return String;

   -- Discrete range emission
   procedure Emit_Discrete_Range
     (Ctx      : in out Context;
      Rng_Node : Node_Id;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String);

   procedure Emit_Type_Bounds
     (Ctx      : in out Context;
      T        : Node_Id;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String);

   -- Duration -> i64 nanoseconds
   function Emit_Duration_Ns (Ctx : in out Context; Dur_Expr : Node_Id) return String;

   -- Enumeration representation code (returns ordinal pos if no rep clause)
   function Lookup_Enum_Rep (Ctx : Context; Lit_Def : Node_Id) return Integer_64;
   function Emit_Enum_Pos_To_Rep
     (Ctx     : in out Context;
      Pos_Reg : String;
      Pos_Pir : String;
      Enum_T  : Node_Id) return String;
   function Emit_Enum_Rep_To_Pos
     (Ctx     : in out Context;
      Rep_Reg : String;
      Rep_Pir : String;
      Enum_T  : Node_Id) return String;

end A95_CG_Expr;
