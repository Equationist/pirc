-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANA; use DIANA;
with DIANAMAN; use DIANAMAN;
with DIANATTR; use DIANATTR;

package Diana_Util is

   -- Unique 32-bit key for any DIANA TREE pointer
   function Tree_Key (T : TREE) return Unsigned_32;
   function Tree_Key_Str (T : TREE) return String;

   -- Safe identifier/name extraction
   function Sym_Name (T : TREE) return String;
   function Lower_Name (S : String) return String;
   function Sanitize_Ident (S : String) return String;

   -- Canonicalize a subprogram / exception / type declaration node
   function Get_Name_Defn (Name_Node : TREE) return TREE;
   function Canonical_Def (Id : TREE) return TREE;
   function Canonical_Exc (Exc_Id : TREE) return TREE;
   function Resolve_Type_Spec (T : TREE) return TREE;
   function Base_Type_Spec (T : TREE) return TREE;

   -- Universal integer and real decoding from DIANA SM_VALUE nodes
   function Safe_SM_Value (Node : TREE) return TREE;
   function Has_Static_Val (T : TREE) return Boolean;
   function Eval_Int64 (Val_Node : TREE) return Integer_64;
   procedure Eval_Int64_Checked
     (Val_Node   : TREE;
      Val        : out Integer_64;
      Overflowed : out Boolean);
   function Eval_Float64 (Val_Node : TREE) return IEEE_Float_64;
   function Format_Float64 (V : IEEE_Float_64) return String;

   -- Type classification helpers
   function Is_Void_Tree (T : TREE) return Boolean;
   function Is_Boolean_Type (T : TREE) return Boolean;
   function Is_Character_Type (T : TREE) return Boolean;
   function Is_Discrete_Type (T : TREE) return Boolean;
   function Is_Integer_Type (T : TREE) return Boolean;
   function Is_Float_Type (T : TREE) return Boolean;
   function Is_Fixed_Type (T : TREE) return Boolean;
   function Is_Access_Type (T : TREE) return Boolean;
   function Is_Scalar_Type (T : TREE) return Boolean;
   function Is_Record_Type (T : TREE) return Boolean;
   function Is_Task_Type (T : TREE) return Boolean;
   function Is_Constrained_Array (T : TREE) return Boolean;
   function Is_Unconstrained_Array (T : TREE) return Boolean;
   function Is_Array_Type (T : TREE) return Boolean;
   function Is_String_Type (T : TREE) return Boolean;

   -- Generic iterator over component identifiers in a record component list's AS_DECL_S
   generic
      with procedure On_Comp_Id (Comp_Id : TREE; Var_Decl : TREE);
   procedure For_Each_Comp_Decl (CL : TREE);

   -- Generic recursive check whether a type directly or transitively contains a task component
   generic
      with function Resolve_T (T : TREE) return TREE;
      with function Base_T (T : TREE) return TREE;
   function Type_Contains_Task_Generic (Raw_T : TREE; Depth : Natural := 0) return Boolean;

   function Type_Contains_Task_AST (Raw_T : TREE; Depth : Natural := 0) return Boolean;

   -- Scalar bit-width & PIR scalar type name
   type Enum_Rep_Info is record
      Rep_Type  : TREE := (0, 0, 0); -- DN_ENUMERATION carrying active non-identity SM_REP (CONST_VOID if none)
      Has_Any   : Boolean := False;  -- True iff an explicit SM_REP clause exists on this type or an ancestor
      Has_Own   : Boolean := False;  -- True iff this enum's own base type carries an explicit SM_REP clause
      Non_Ident : Boolean := False;  -- True iff any literal has SM_REP /= SM_POS
      Has_Neg   : Boolean := False;  -- True iff any literal has SM_REP < 0
      Has_Range : Boolean := False;  -- True iff at least one literal fell in Lo_Pos .. Hi_Pos
      Min_Rep   : Integer_64 := 0;
      Max_Rep   : Integer_64 := 0;
   end record;

   function Query_Enum_Rep
     (T      : TREE;
      Lo_Pos : Integer_64 := Integer_64'First;
      Hi_Pos : Integer_64 := Integer_64'Last) return Enum_Rep_Info;

   function Scalar_Bits (T : TREE) return Natural;
   function Pir_Scalar_Type (T : TREE) return String;
   function Fixed_Small (T : TREE) return IEEE_Float_64;
   function Fixed_Attr_Small (T : TREE) return IEEE_Float_64;
   function Fixed_Delta (T : TREE) return IEEE_Float_64;

   -- Static range extraction for DN_RANGE nodes and discrete subtypes (returns False if dynamic)
   procedure Get_Range_Bounds
     (Range_Node : TREE;
      Lo, Hi     : out A83_Bits.Integer_64;
      Valid      : out Boolean);

   procedure Get_Discrete_Bounds
     (T      : TREE;
      Static : out Boolean;
      First  : out Integer_64;
      Last   : out Integer_64);

   -- True for unsigned scalar storage (all enumerations, and unsigned exact-width integers)
   function Is_Unsigned_Scalar (T : TREE; Pir_Type : String) return Boolean;

   -- Check if a symbol belongs to a predefined RTL package (STANDARD, TEXT_IO, CALENDAR, etc.)
   function Enclosing_Package_Name (Id : TREE) return String;
   function Qualified_Ada_Name (Id : TREE) return String;
   function Selected_Name_Chain
     (N        : TREE;
      Sep      : String := ".";
      Sanitize : Boolean := False) return String;
   function Is_Library_Level (Id : TREE) return Boolean;
   function Is_Predefined_Standard_Pkg (Pkg_Id : TREE) return Boolean;
   function Is_Predefined_Top_Decl (Id : TREE) return Boolean;
   function Is_Predefined_Top_Pkg (Pkg_Id : TREE; Name : String) return Boolean;
   function Is_Task_Body_Local (Id : TREE) return Boolean;

   -- Convert a DIANA string literal node's symbol text into raw characters (unquoting "")
   function Decode_Ada_String_Lit (Raw : String) return String;

   -- Exact rational representation of a fixed-point type's base 'Small (Num / Den)
   procedure Fixed_Small_Rational_U64
     (T   : TREE;
      Ok  : out Boolean;
      Num : out Unsigned_64;
      Den : out Unsigned_64);

   procedure Fixed_Small_Rational
     (T   : TREE;
      Ok  : out Boolean;
      Num : out Integer_64;
      Den : out Integer_64);

   -- Exact arbitrary-precision comparison of two static DN_REAL_VAL / DN_NUM_VAL trees
   -- Cmp = -1 (A < B), 0 (A = B), +1 (A > B)
   procedure Compare_Static_Real_Exact
     (A   : TREE;
      B   : TREE;
      Cmp : out Integer;
      Ok  : out Boolean);

   -- Exact rational fixed-point tick evaluation with asymmetric [-2^(Bits-1) .. 2^(Bits-1)-1] overflow check
   procedure Eval_Fixed_Ticks_Exact_Checked
     (SV                     : TREE;
      Fixed_T                : TREE;
      Val                    : out Integer_64;
      Ovf                    : out Boolean;
      Force_64               : Boolean := False;
      Round_Outward          : Boolean := False;
      Allow_Upper_Bound_Clamp : Boolean := False);

   -- Exact arbitrary-precision fixed-point 'Aft (LRM 3.5.10(8)): returns 0 if unavailable.
   function Fixed_Delta_Aft_Exact (Del_T : TREE) return Integer;

   -- Safe discriminant list accessor for record type specs
   function Rec_Disc_S (BT : TREE) return TREE;

   -- Safe source position extraction (line, col) from any DIANA AST node
   procedure Get_Source_Pos
     (Node  : TREE;
      Line  : out Natural;
      Col   : out Natural;
      Valid : out Boolean);

   -- Extract source file path from DIANA User_Root (or empty string if unavailable)
   function Get_Source_File_Name (User_Root : TREE) return String;

end Diana_Util;
