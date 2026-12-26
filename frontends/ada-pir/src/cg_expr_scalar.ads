-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Scalar is

   function Format_Int_Imm_For_Pir (Val : Integer_64; Pir_Ty : String) return String;

   function Emit_Int_Const
     (Ctx    : Context;
      Val    : Integer_64;
      Pir_Ty : String;
      Prefix : String := "c") return String;

   function Int_Bits_Of_Pir (Pir_Ty : String) return Natural;

   function Min_Signed_For_Pir (Pir_Ty : String) return Long_Integer;

   procedure Get_Pir_Int_Bounds
     (Pir_Ty      : String;
      Is_Unsigned : Boolean;
      Min_Val     : out Long_Integer;
      Max_Val     : out Long_Integer);

   function Fits_In_Pir_Ty
     (Val  : Integer_64;
      PT   : String;
      Is_U : Boolean) return Boolean;

   function Emit_Float_Const_Safe
     (Ctx               : Context;
      FV                : IEEE_Float_64;
      Pir_Ty            : String;
      Reg_Pfx           : String;
      Raise_On_Overflow : Boolean := True) return String;

   function Emit_Widen_To_I64
     (Ctx      : Context;
      Val_Reg  : String;
      Pir_Ty   : String;
      Ada_Type : TREE) return String;

   function Emit_Int_Convert
     (Ctx         : Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String;

   function Emit_F64_To_I64_Round
     (Ctx      : Context;
      F64_Reg  : String;
      Lo_64    : String;
      Hi_64    : String;
      Do_Check : Boolean;
      Tag      : String := "") return String;

   function Emit_Scalar_Coerce
     (Ctx         : Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String;

   function Emit_Fixed_Ticks_To_F64
     (Ctx     : Context;
      Val_Reg : String;
      Fixed_T : TREE;
      Prefix  : String := "fx") return String;

   function Emit_F64_To_Fixed_Ticks
     (Ctx     : Context;
      F_Reg   : String;
      F_Pir   : String;
      Fixed_T : TREE;
      Dst_Pir : String;
      Tag     : String := "") return String;

   -- Evaluate a fixed-point/universal-real bound expression and convert to Fixed_T ticks in Dst_Pir
   function Emit_Fixed_Expr_To_Ticks
     (Ctx         : Context;
      Expr_Node   : TREE;
      Fixed_T     : TREE;
      Dst_Pir     : String;
      Eval_Target : TREE := CONST_VOID) return String;

   -- Scale signed i64 value by rational (F1 * F2) / (G1 * G2) using exact integer arithmetic when possible
   procedure Try_Emit_Fixed_Rational_Scale_I64
     (Ctx        : Context;
      Val_I64    : String;
      F1_In      : Unsigned_64;
      F2_In      : Unsigned_64;
      G1_In      : Unsigned_64;
      G2_In      : Unsigned_64;
      Dst_Pir    : String;
      Dst_Type   : TREE;
      Check_Ovf  : Boolean;
      Result_Reg : out Unbounded_String;
      Handled    : out Boolean);

   function Emit_Static_Scalar_Value
     (Ctx         : Context;
      SV          : TREE;
      Raw_ET      : TREE;
      Target_Type : TREE;
      Reg_Pfx     : String) return Expr_Val;

   function Is_Bitfield (FE : Field_Entry) return Boolean;

   function Uses_Bitfield_Access
     (Ctx : Context; FE : Field_Entry; Comp_Type : TREE) return Boolean;

   function Lookup_Record_Field_Key
     (Ctx : Context; Rec_T : TREE; Def : TREE) return Unsigned_32;

   function Is_Non_Component_Object_Name (Ctx : Context; Node : TREE) return Boolean;

   procedure Try_Resolve_Bitfield_Target
     (Ctx          : Context;
      Node         : TREE;
      Found        : out Boolean;
      Rec_Ptr      : out Unbounded_String;
      FE           : out Field_Entry;
      Comp_T       : out TREE;
      Base_Var_Def : out TREE;
      Rec_Type     : out TREE);

   function Resolve_Scalar_Target
     (Ctx   : Context;
      Act_N : TREE) return Scalar_Target;

   function Emit_Load_Scalar_Target
     (Ctx     : Context;
      Tgt     : Scalar_Target;
      Dst_T   : TREE := CONST_VOID;
      Dst_Pir : String := "";
      Src_Exp : TREE := CONST_VOID) return String;

   procedure Emit_Store_Scalar_Target
     (Ctx             : Context;
      Tgt             : Scalar_Target;
      Val_Reg         : String;
      Val_Pir         : String;
      Val_T           : TREE;
      Val_Exp         : TREE := CONST_VOID;
      Trust_Src_Range : Boolean := False);

   function Emit_Mem_Encode_Scalar
     (Ctx     : Context;
      Val_Reg : String;
      Val_Pir : String;
      Ada_T   : TREE) return String;

   procedure Emit_Store_Scalar_Encoded
     (Ctx      : Context;
      Val_Reg  : String;
      Pir_Type : String;
      Ada_Type : TREE;
      Dst_Ptr  : String;
      Align    : Natural);

   function Emit_Mem_Decode_Scalar
     (Ctx     : Context;
      Raw_Reg : String;
      Raw_Pir : String;
      Ada_T   : TREE) return String;

   function Scalar_Needs_Bit_Sign_Ext
     (Ctx : Context;
      T   : TREE;
      TI  : Type_Info) return Boolean;

   function Emit_Scalar_Bits_To_I64
     (Ctx : Context;
      Val : Expr_Val;
      T   : TREE;
      TI  : Type_Info) return String;

   function Emit_I64_To_Scalar_Bits
     (Ctx       : Context;
      Raw64     : String;
      T         : TREE;
      TI        : Type_Info;
      Bit_Width : Natural := 64) return String;

   function Emit_Typed_Scalar_Convert
     (Ctx         : Context;
      Val_Reg     : String;
      Src_Type    : TREE;
      Src_Pir     : String;
      Dst_Type    : TREE;
      Dst_Pir     : String;
      Check_Range : Boolean := False;
      Src_Exp     : TREE := CONST_VOID) return String;

end Cg_Expr_Scalar;
