-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Annex K attribute reference code generation ('First, 'Last, 'Length,
-- 'Pos, 'Val, 'Image, 'Value, 'Width, 'Pred, 'Succ, 'Min, 'Max, 'Mod, 'Tag,
-- 'Access, 'Unchecked_Access, 'Address, 'Size, 'Alignment, 'Bit_Position,
-- 'Rounding, 'Floor, 'Ceiling, 'Truncation, 'Remainder, 'Callable, 'Terminated,
-- 'Count, 'Identity, 'Read, 'Write, 'Input, 'Output, etc.).

with A95_CG_Expr.Arrays;
with A95_CG_Expr.Call;
with A95_Sem;
with A95_Sem.Types;
with A95_Univ;
with Asis;
with Asis.Store; use Asis.Store;
with Pir_Emit;

package body A95_CG_Expr.Attrs is

   use A95_Sem;
   use A95_Sem.Types;
   use type A95_Univ.Static_Val_Kind;
   use all type Asis.Element_Kinds;
   use all type Asis.Declaration_Kinds;
   use all type Asis.Definition_Kinds;
   use all type Asis.Type_Kinds;
   use all type Asis.Mode_Kinds;
   use all type Asis.Expression_Kinds;
   use all type Asis.Attribute_Kinds;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Attr_Arg_Expr (Args : List_Slice; Idx : Positive) return Node_Id is
      N : Node_Id;
   begin
      if Idx > List_Length (Args) then
         return Nil_Node_Id;
      end if;
      N := List_Item (Args, Idx);
      if Get_Node (N).Elem_Kind = An_Association then
         return Get_Node (N).C2;
      end if;
      return N;
   end Attr_Arg_Expr;

   function Prefix_Def_Node (Pfx : Node_Id) return Node_Id is
      R : Node_Rec;
   begin
      if not Node_Valid (Pfx) then
         return Nil_Node_Id;
      end if;
      R := Get_Node (Pfx);
      if Node_Valid (R.Sem_Def) then
         return R.Sem_Def;
      end if;
      if R.Elem_Kind = An_Expression and then R.Expr_Kind = A_Selected_Component
        and then Node_Valid (R.C2)
      then
         return Get_Node (R.C2).Sem_Def;
      end if;
      return Nil_Node_Id;
   end Prefix_Def_Node;

   function Is_Type_Prefix (Pfx : Node_Id; Out_Type : out Node_Id) return Boolean is
      R   : Node_Rec;
      Def : Node_Id;
   begin
      Out_Type := Nil_Node_Id;
      if not Node_Valid (Pfx) then
         return False;
      end if;
      R := Get_Node (Pfx);
      if R.Elem_Kind = An_Expression and then R.Expr_Kind = An_Attribute_Reference
        and then R.Attr_Kind in A_Base_Attribute | A_Class_Attribute
      then
         Out_Type := R.Sem_Type;
         return Node_Valid (Out_Type);
      end if;
      Def := Prefix_Def_Node (Pfx);
      if Node_Valid (Def) then
         declare
            Decl : constant Node_Id := Decl_Of_Def_Name (Def);
         begin
            if Node_Valid (Decl)
              and then Get_Node (Decl).Decl_Kind in Asis.A_Type_Declaration
                                                  | A_Subtype_Declaration
                                                  | A_Formal_Type_Declaration
            then
               Out_Type := Decl;
               return True;
            end if;
         end;
      end if;
      return False;
   end Is_Type_Prefix;

   function Is_Subp_Prefix (Pfx : Node_Id; Out_Decl : out Node_Id) return Boolean is
      Def : constant Node_Id := Prefix_Def_Node (Pfx);
   begin
      Out_Decl := Nil_Node_Id;
      if not Node_Valid (Def) then
         return False;
      end if;
      declare
         Decl : constant Node_Id := Decl_Of_Def_Name (Def);
      begin
         if Node_Valid (Decl)
           and then Get_Node (Decl).Decl_Kind in A_Procedure_Declaration
                                               | A_Function_Declaration
                                               | A_Procedure_Body_Declaration
                                               | A_Function_Body_Declaration
                                               | A_Procedure_Renaming_Declaration
                                               | A_Function_Renaming_Declaration
                                               | A_Formal_Procedure_Declaration
                                               | A_Formal_Function_Declaration
                                               | A_Procedure_Body_Stub
                                               | A_Function_Body_Stub
                                               | A_Procedure_Instantiation
                                               | A_Function_Instantiation
         then
            Out_Decl := Decl;
            return True;
         end if;
      end;
      return False;
   end Is_Subp_Prefix;

   function Is_Intrinsic_Generic_Inst (Decl : Node_Id) return Boolean is
      DR : Node_Rec;
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      DR := Get_Node (Decl);
      if DR.Decl_Kind not in A_Procedure_Instantiation | A_Function_Instantiation then
         return False;
      end if;
      if Node_Valid (DR.C1) then
         declare
            GR  : constant Node_Rec := Get_Node (DR.C1);
            Nm  : constant String :=
              (if GR.Expr_Kind = A_Selected_Component and then Node_Valid (GR.C2)
               then To_Lower (Name_Text (Get_Node (GR.C2).Name))
               elsif GR.Name /= Nil_Name_Id
               then To_Lower (Name_Text (GR.Name))
               else "");
         begin
            if Nm = "unchecked_conversion" or else Nm = "unchecked_deallocation" then
               return True;
            end if;
         end;
      end if;
      return False;
   end Is_Intrinsic_Generic_Inst;

   function Is_Exception_Prefix (Pfx : Node_Id; Out_Decl : out Node_Id) return Boolean is
      Def : Node_Id := Prefix_Def_Node (Pfx);
   begin
      Out_Decl := Nil_Node_Id;
      if not Node_Valid (Def) and then Node_Valid (Pfx) then
         declare
            R : constant Node_Rec := Get_Node (Pfx);
         begin
            if Node_Valid (R.Sem_Decl) then
               Def := R.Sem_Decl;
            elsif R.Elem_Kind = An_Expression and then R.Expr_Kind = A_Selected_Component
              and then Node_Valid (R.C2) and then Node_Valid (Get_Node (R.C2).Sem_Decl)
            then
               Def := Get_Node (R.C2).Sem_Decl;
            end if;
         end;
      end if;
      if not Node_Valid (Def) then
         return False;
      end if;
      declare
         Decl : constant Node_Id :=
           (if Get_Node (Def).Elem_Kind = A_Defining_Name then Decl_Of_Def_Name (Def) else Def);
      begin
         if Node_Valid (Decl)
           and then Get_Node (Decl).Decl_Kind in An_Exception_Declaration | An_Exception_Renaming_Declaration
         then
            Out_Decl := (if Get_Node (Def).Elem_Kind = A_Defining_Name then Def else Decl);
            return True;
         end if;
      end;
      return False;
   end Is_Exception_Prefix;

   function Attr_Dim_Index (Ctx : Context; Args : List_Slice) return Positive is
      DExpr : constant Node_Id := Attr_Arg_Expr (Args, 1);
   begin
      if not Node_Valid (DExpr) then
         return 1;
      end if;
      if Ctx.Sem /= null and then Has_Sem (DExpr) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, DExpr);
         begin
            if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Int
              and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val)
            then
               return Positive (Integer_64'Max (1, A95_Univ.To_I64 (SI.Static_Val.Int_Val)));
            end if;
         end;
      end if;
      declare
         BI : A95_Univ.Big_Int;
         Ok : Boolean;
      begin
         A95_Univ.Parse_Ada_Int (Name_Text (Get_Node (DExpr).Name), BI, Ok);
         if Ok and then A95_Univ.Fits_I64 (BI) then
            return Positive (Integer_64'Max (1, A95_Univ.To_I64 (BI)));
         end if;
      end;
      return 1;
   end Attr_Dim_Index;

   function Ensure_Enum_Image_Table
     (Ctx      : in out Context;
      Enum_T   : Node_Id;
      Out_Cnt  : out Natural) return String
   is
      Full_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Enum_T));
      TDef   : constant Node_Id := (if Node_Valid (Full_T) then Get_Node (Full_T).C2 else Nil_Node_Id);
      Sym    : constant String := "@__ada_etbl_" & Mangle_Name (Ctx, Full_T, "e") (2 .. Mangle_Name (Ctx, Full_T, "e")'Last);
      Buf    : Unbounded_String;
   begin
      Out_Cnt := 0;
      if not Node_Valid (TDef)
        or else Get_Node (TDef).Def_Kind /= A_Type_Definition
        or else Get_Node (TDef).Type_Kind /= An_Enumeration_Type_Definition
      then
         -- Handle Standard.Boolean specially if synthetic
         if Ctx.Sem /= null and then Full_T = Ctx.Sem.Std.Boolean_Decl then
            Out_Cnt := 2;
            declare
               S0 : constant String := Intern_C_String (Ctx, "FALSE");
               S1 : constant String := Intern_C_String (Ctx, "TRUE");
            begin
               Pir_Emit.Add_Data_Decl
                 (Ctx.E, "@__ada_etbl_boolean",
                  "@__ada_etbl_boolean = data align 8 { ptr " & S0 & ", ptr " & S1 & " }");
               return "@__ada_etbl_boolean";
            end;
         end if;
         return "";
      end if;

      declare
         Lits : constant List_Slice := Get_Node (TDef).L1;
      begin
         Out_Cnt := List_Length (Lits);
         if Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            return Sym;
         end if;

         Buf := To_Unbounded_String (Sym & " = data align 8 { ");
         for I in 1 .. Out_Cnt loop
            if I > 1 then
               Append (Buf, ", ");
            end if;
            declare
               Lit : constant Node_Id := List_Item (Lits, I);
               DN  : constant Node_Id := First_Def_Name (Lit);
               Raw : constant String := (if Node_Valid (DN) then Name_Text (Get_Node (DN).Name) else "LIT");
               Img : constant String :=
                 (if Raw'Length >= 2 and then Raw (Raw'First) = '''
                  then Raw
                  else To_Upper (Raw));
               CS  : constant String := Intern_C_String (Ctx, Img);
            begin
               Append (Buf, "ptr " & CS);
            end;
         end loop;
         if Out_Cnt = 0 then
            Append (Buf, "ptr null");
         end if;
         Append (Buf, " }");
         Pir_Emit.Add_Data_Decl (Ctx.E, Sym, To_String (Buf));
         return Sym;
      end;
   end Ensure_Enum_Image_Table;

   function Make_String_Slice_From_Buf
     (Ctx     : in out Context;
      Buf_Ptr : String;
      Len_I32 : String) return Expr_Val
   is
      Str_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.String_Decl else Nil_Node_Id);
      Len64 : constant String := Emit_Widen_To_I64 (Ctx, Len_I32, "i32", False);
      One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "s1");
      Res   : Expr_Val;
   begin
      Res.Kind           := EK_Slice;
      Res.Reg            := To_Unbounded_String (Buf_Ptr);
      Res.Ada_Type       := Str_T;
      Res.Pir_Type       := To_Unbounded_String ("ptr");
      Res.Align          := 1;
      Res.NDims          := 1;
      Res.First_Regs (1) := To_Unbounded_String (One64);
      Res.Last_Regs (1)  := To_Unbounded_String (Len64);
      return Res;
   end Make_String_Slice_From_Buf;

   procedure Extract_String_Ptr_Len
     (Ctx     : in out Context;
      SV      : Expr_Val;
      Ptr_Reg : out Unbounded_String;
      Len_I32 : out Unbounded_String)
   is
      F64 : Unbounded_String;
      L64 : Unbounded_String;
   begin
      Ptr_Reg := SV.Reg;
      A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
      declare
         Len64 : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
      begin
         Len_I32 := To_Unbounded_String (Emit_Int_Convert (Ctx, Len64, "i64", "i32", False));
      end;
   end Extract_String_Ptr_Len;

   function Pick_Res_Pir_Type (Ctx : in out Context; Node, Target_Type : Node_Id; Default_Pir : String) return String is
      RT  : constant Node_Id := (if Node_Valid (Get_Node (Node).Sem_Type) then Get_Node (Node).Sem_Type else Target_Type);
      RTI : constant Type_Info := Get_Type_Info (Ctx, RT);
   begin
      if RTI.Kind = TK_Scalar and then Length (RTI.Pir_Type) > 0 then
         return To_String (RTI.Pir_Type);
      end if;
      return Default_Pir;
   end Pick_Res_Pir_Type;

   function Compute_Static_Link_For_Parent (Ctx : in out Context; Parent_Subp : Node_Id) return String is
      Cur_Sub : Node_Id := Ctx.Cur_Subp_Node;
      Cur_Ptr : Unbounded_String;
   begin
      if not Node_Valid (Parent_Subp) then
         return "null";
      end if;
      if Parent_Subp = Cur_Sub and then Length (Ctx.Cur_Frame_Reg) > 0 then
         return To_String (Ctx.Cur_Frame_Reg);
      end if;
      Cur_Ptr := Ctx.Cur_SL_Reg;
      if Length (Cur_Ptr) = 0 then
         return "null";
      end if;
      if Node_Valid (Cur_Sub) and then Ctx.Subps.Contains (Cur_Sub) then
         Cur_Sub := Ctx.Subps.Element (Cur_Sub).Parent_Subp;
      end if;
      while Node_Valid (Cur_Sub) and then Cur_Sub /= Parent_Subp loop
         exit when not Ctx.Subps.Contains (Cur_Sub);
         declare
            Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "sl");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = load.ptr " & To_String (Cur_Ptr) & ", align 8");
            Cur_Ptr := To_Unbounded_String (Nxt);
            Cur_Sub := Ctx.Subps.Element (Cur_Sub).Parent_Subp;
         end;
      end loop;
      return To_String (Cur_Ptr);
   end Compute_Static_Link_For_Parent;

   function Is_Std_Character_Type (Ctx : Context; T : Node_Id) return Boolean is
      FT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (T));
   begin
      if Ctx.Sem = null or else not Node_Valid (FT) then
         return False;
      end if;
      return FT = Ctx.Sem.Std.Character_Decl or else FT = Ctx.Sem.Std.Wide_Char_Decl;
   end Is_Std_Character_Type;

   function Eval_Array_Pfx (Ctx : in out Context; Pfx_Node : Node_Id) return Expr_Val is
      Pfx_T : constant Node_Id := Get_Node (Pfx_Node).Sem_Type;
   begin
      if Node_Valid (Pfx_T) and then Is_Access (Pfx_T) then
         declare
            Ptr_V  : constant Expr_Val  := Emit_Expr (Ctx, Pfx_Node);
            Des_T  : constant Node_Id   := Designated_Type (Pfx_T);
            Des_TI : constant Type_Info := Get_Type_Info (Ctx, Des_T);
            Out_V  : Expr_Val;
         begin
            Emit_Null_Check (Ctx, To_String (Ptr_V.Reg));
            if Des_TI.Kind = TK_Unconstrained_Array
              or else (Node_Valid (Des_T) and then Is_Unconstrained (Des_T) and then Is_Array (Des_T))
              or else (Des_TI.Kind = TK_Constrained_Array and then Des_TI.Is_Dynamic)
            then
               A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, To_String (Ptr_V.Reg), Des_T, Out_V);
               return Out_V;
            else
               Out_V.Kind     := EK_Addr;
               Out_V.Reg      := Ptr_V.Reg;
               Out_V.Pir_Type := To_Unbounded_String ("ptr");
               Out_V.Ada_Type := Des_T;
               Out_V.Align    := Natural'Max (1, Des_TI.Align);
               Out_V.NDims    := Des_TI.NDims;
               return Out_V;
            end if;
         end;
      else
         return Emit_Expr (Ctx, Pfx_Node);
      end if;
   end Eval_Array_Pfx;

   function Find_Real_Sem (Ctx : Context; T : Node_Id) return Sem_Info_Rec is
      Cur : Node_Id := T;
      Out_SI : Sem_Info_Rec;
      Has_D  : Boolean := False;
      Has_S  : Boolean := False;
      Has_Dg : Boolean := False;
      Has_Sc : Boolean := False;

      procedure Merge (N : Node_Id) is
      begin
         if Ctx.Sem /= null and then Node_Valid (N) and then Has_Sem (N) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, N);
            begin
               if not Has_S and then SI.Has_Small then
                  Out_SI.Has_Small := True;
                  Out_SI.Small_Val := SI.Small_Val;
                  Has_S := True;
               end if;
               if not Has_D and then SI.Has_Delta then
                  Out_SI.Has_Delta := True;
                  Out_SI.Delta_Val := SI.Delta_Val;
                  Has_D := True;
               end if;
               if not Has_Dg and then SI.Digits_Val > 0 then
                  Out_SI.Digits_Val := SI.Digits_Val;
                  Has_Dg := True;
               end if;
               if not Has_Sc and then (SI.Is_Decimal or else SI.Scale_Val /= 0) then
                  Out_SI.Is_Decimal := SI.Is_Decimal;
                  Out_SI.Scale_Val  := SI.Scale_Val;
                  Has_Sc := True;
               end if;
            end;
         end if;
      end Merge;
      function Resolve_Sub_Mark (M : Node_Id) return Node_Id is
         N : Node_Id := M;
      begin
         if not Node_Valid (N) then
            return Nil_Node_Id;
         end if;
         if Get_Node (N).Elem_Kind = A_Definition and then Get_Node (N).Def_Kind = A_Subtype_Indication then
            if Node_Valid (Get_Node (N).Sem_Type) then
               return Get_Node (N).Sem_Type;
            end if;
            N := Get_Node (N).C1;
         end if;
         if not Node_Valid (N) then
            return Nil_Node_Id;
         end if;
         declare
            NR : constant Node_Rec := Get_Node (N);
         begin
            if NR.Elem_Kind = A_Declaration then
               return N;
            elsif Node_Valid (NR.Sem_Type) then
               return NR.Sem_Type;
            elsif Node_Valid (NR.Sem_Def) then
               return Decl_Of_Def_Name (NR.Sem_Def);
            elsif NR.Elem_Kind = An_Expression and then NR.Expr_Kind = A_Selected_Component
              and then Node_Valid (NR.C2)
            then
               if Node_Valid (Get_Node (NR.C2).Sem_Type) then
                  return Get_Node (NR.C2).Sem_Type;
               elsif Node_Valid (Get_Node (NR.C2).Sem_Def) then
                  return Decl_Of_Def_Name (Get_Node (NR.C2).Sem_Def);
               end if;
            end if;
         end;
         return Nil_Node_Id;
      end Resolve_Sub_Mark;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         Merge (Cur);
         declare
            FT : constant Node_Id := Full_Type_Decl (Cur);
         begin
            if Node_Valid (FT) and then FT /= Cur then
               Merge (FT);
            end if;
            declare
               CR  : constant Node_Rec := Get_Node (Cur);
               FR  : constant Node_Rec := (if Node_Valid (FT) then Get_Node (FT) else CR);
               Nxt : Node_Id := Nil_Node_Id;
            begin
               if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication then
                  Nxt := Resolve_Sub_Mark (CR.C1);
               elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                 and then Node_Valid (CR.C2)
               then
                  Nxt := Resolve_Sub_Mark (CR.C2);
               elsif Node_Valid (FR.C2)
                 and then Get_Node (FR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (FR.C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (FR.C2).C1)
               then
                  Nxt := Resolve_Sub_Mark (Get_Node (FR.C2).C1);
               elsif Node_Valid (FT) and then Base_Type_Decl (FT) /= Cur and then Base_Type_Decl (FT) /= FT then
                  Nxt := Base_Type_Decl (FT);
               end if;
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return Out_SI;
   end Find_Real_Sem;

   function Attr_Fixed_Small_UR (Ctx : Context; T : Node_Id) return A95_Univ.Univ_Real is
      SI : Sem_Info_Rec;
   begin
      if not Node_Valid (T) then
         return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
      end if;
      if Ctx.Sem /= null and then Base_Type_Decl (T) = Ctx.Sem.Std.Duration_Decl then
         return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
      end if;
      SI := Find_Real_Sem (Ctx, T);
      if SI.Has_Small then
         return SI.Small_Val;
      elsif SI.Has_Delta then
         return SI.Delta_Val;
      end if;
      return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
   end Attr_Fixed_Small_UR;

   function Attr_Fixed_Small_F64 (Ctx : Context; T : Node_Id) return IEEE_Float_64 is
   begin
      return A95_Univ.To_F64 (Attr_Fixed_Small_UR (Ctx, T));
   end Attr_Fixed_Small_F64;

   function Pick_Real_Attr_Type (Ctx : Context; Res_T, Target_Type : Node_Id) return Node_Id is
   begin
      if Node_Valid (Res_T) and then (Ctx.Sem = null or else not Is_Universal (Ctx.Sem.all, Res_T)) then
         return Res_T;
      elsif Node_Valid (Target_Type) and then (Ctx.Sem = null or else not Is_Universal (Ctx.Sem.all, Target_Type)) then
         return Target_Type;
      elsif Node_Valid (Res_T) then
         return Res_T;
      else
         return Target_Type;
      end if;
   end Pick_Real_Attr_Type;

   function Emit_Real_Attr_Val
     (Ctx         : in out Context;
      UR          : A95_Univ.Univ_Real;
      Res_T       : Node_Id;
      Target_Type : Node_Id;
      Prefix      : String) return Expr_Val
   is
      ET  : constant Node_Id   := Pick_Real_Attr_Type (Ctx, Res_T, Target_Type);
      ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
      Res : Expr_Val;
   begin
      if ETI.Is_Fixed then
         declare
            use A95_Univ;
            PT   : constant String := (if Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type) else "i64");
            Bits : constant Natural := Int_Bits_Of_Pir (PT);
            Sm   : constant Univ_Real := Attr_Fixed_Small_UR (Ctx, ET);
            Min  : constant Integer_64 :=
              (case Bits is
                  when 8  => -128,
                  when 16 => -32768,
                  when 32 => -2_147_483_648,
                  when others => Integer_64'First);
            Max  : constant Integer_64 :=
              (case Bits is
                  when 8  => 127,
                  when 16 => 32767,
                  when 32 => 2_147_483_647,
                  when others => Integer_64'Last);
            Sc   : Integer_64 := 0;
            Fits : Boolean    := False;
         begin
            if Sm > Real_Zero then
               begin
                  declare
                     BI : constant Big_Int := Round_To_Int (UR / Sm);
                  begin
                     if Fits_I64 (BI) then
                        declare
                           V : constant Integer_64 := To_I64 (BI);
                        begin
                           if V >= Min and then V <= Max then
                              Sc   := V;
                              Fits := True;
                           end if;
                        end;
                     end if;
                  end;
               exception
                  when Constraint_Error =>
                     Fits := False;
               end;
            end if;
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := ET;
            Res.Pir_Type := To_Unbounded_String (PT);
            Res.Align    := Natural'Max (1, ETI.Align);
            if not Fits then
               Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
               Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, Prefix));
            else
               Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Sc, PT, Prefix));
            end if;
            return Res;
         end;
      else
         declare
            PT : constant String :=
              (if ETI.Is_Float and then Length (ETI.Pir_Type) > 0
               then To_String (ETI.Pir_Type)
               else "f64");
         begin
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := ET;
            Res.Pir_Type := To_Unbounded_String (PT);
            Res.Align    := (if PT = "f32" then 4 else 8);
            Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, A95_Univ.To_F64 (UR), PT, Prefix));
            return Res;
         end;
      end if;
   end Emit_Real_Attr_Val;

   function Emit_F64_Attr_Val
     (Ctx         : in out Context;
      FV          : IEEE_Float_64;
      Res_T       : Node_Id;
      Target_Type : Node_Id;
      Prefix      : String) return Expr_Val
   is
      ET  : constant Node_Id   := Pick_Real_Attr_Type (Ctx, Res_T, Target_Type);
      ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
      Res : Expr_Val;
   begin
      if ETI.Is_Fixed then
         return Emit_Real_Attr_Val (Ctx, A95_Univ.From_F64 (FV), Res_T, Target_Type, Prefix);
      else
         declare
            PT : constant String :=
              (if ETI.Is_Float and then Length (ETI.Pir_Type) > 0
               then To_String (ETI.Pir_Type)
               else "f64");
         begin
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := ET;
            Res.Pir_Type := To_Unbounded_String (PT);
            Res.Align    := (if PT = "f32" then 4 else 8);
            Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, FV, PT, Prefix));
            return Res;
         end;
      end if;
   end Emit_F64_Attr_Val;

   function Attr_Fixed_Aft (Ctx : Context; T : Node_Id) return Natural is
      function Aft_From_Delta (Delta_R : A95_Univ.Univ_Real) return Natural is
         use A95_Univ;
         Ten   : constant Big_Int := From_I64 (10);
         Pow10 : Big_Int := Ten;
         N     : Natural := 1;
      begin
         if not (Delta_R > Real_Zero) then
            return 1;
         end if;
         -- RM 3.5.10(5): smallest positive N such that (10 ** N) * Delta >= 1.0
         while N < 30 and then (From_Big_Int (Pow10) * Delta_R) < Real_One loop
            N     := N + 1;
            Pow10 := Pow10 * Ten;
         end loop;
         return N;
      end Aft_From_Delta;

      SI : Sem_Info_Rec;
   begin
      if Ctx.Sem /= null and then Node_Valid (T) then
         if Base_Type_Decl (T) = Ctx.Sem.Std.Duration_Decl then
            return 9;
         end if;
         SI := Find_Real_Sem (Ctx, T);
         if SI.Is_Decimal and then SI.Scale_Val > 0 then
            return Natural (SI.Scale_Val);
         elsif SI.Has_Delta then
            return Aft_From_Delta (SI.Delta_Val);
         end if;
      end if;
      return 1;
   end Attr_Fixed_Aft;

   -- Forward declarations for default stream helpers
   procedure Emit_Stream_Write_Type
     (Ctx       : in out Context;
      S_Ptr     : String;
      Item_Val  : Expr_Val;
      T         : Node_Id;
      Is_Output : Boolean);

   procedure Emit_Stream_Read_Type
     (Ctx     : in out Context;
      S_Ptr   : String;
      Dst_Ptr : String;
      T       : Node_Id);

   procedure Emit_Stream_Read_Raw
     (Ctx     : in out Context;
      S_Ptr   : String;
      Dst_Ptr : String;
      Len_I64 : String);

   -- =========================================================================
   -- Main Attribute Evaluator
   -- =========================================================================

   function Emit_Attribute
     (Ctx         : in out Context;
      Node        : Node_Id;
      Target_Type : Node_Id := Nil_Node_Id) return Expr_Val
   is
      Raw      : constant Node_Rec := Get_Node (Node);
      Is_FCall : constant Boolean :=
        Raw.Elem_Kind = An_Expression and then Raw.Expr_Kind = A_Function_Call
        and then Node_Valid (Raw.C1) and then Get_Node (Raw.C1).Expr_Kind = An_Attribute_Reference;
      R        : constant Node_Rec := (if Is_FCall then Get_Node (Raw.C1) else Raw);
      Pfx      : constant Node_Id := R.C1;
      Args     : constant List_Slice := (if Is_FCall then Raw.L1 else R.L1);
      AK       : constant Asis.Attribute_Kinds := R.Attr_Kind;
      Attr_Low : constant String :=
        (if Node_Valid (R.C2) then To_Lower (Name_Text (Get_Node (R.C2).Name)) else "");
      Res_T    : constant Node_Id :=
        (if Node_Valid (Raw.Sem_Type) then Raw.Sem_Type
         elsif Node_Valid (R.Sem_Type) then R.Sem_Type
         else Target_Type);
      Bool_T   : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
      Int_T    : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Integer_Decl else Nil_Node_Id);
      Res      : Expr_Val;
      Pfx_T    : Node_Id;
      Is_Ty    : constant Boolean := Is_Type_Prefix (Pfx, Pfx_T);
      Is_Base_Pfx : constant Boolean :=
        Node_Valid (Pfx)
        and then Get_Node (Pfx).Elem_Kind = An_Expression
        and then Get_Node (Pfx).Expr_Kind = An_Attribute_Reference
        and then Get_Node (Pfx).Attr_Kind = A_Base_Attribute;

      -- Emit the UNCONSTRAINED base-type bounds of scalar type T (RM 3.4(6), 3.5):
      -- ignores subtype constraints AND derived-type first-subtype constraints!
      procedure Emit_Unconstrained_Base_Bounds
        (T        : Node_Id;
         Pir_Ty   : out Unbounded_String;
         Low_Reg  : out Unbounded_String;
         High_Reg : out Unbounded_String)
      is
         TI : constant Type_Info := Get_Type_Info (Ctx, T);
         PT : constant String    := (if Length (TI.Pir_Type) > 0 then To_String (TI.Pir_Type) else "i32");
         function Emit_U64_Local (Val : Unsigned_64; P : String; Pfx_S : String) return String is
            R : constant String := Pir_Emit.Next_Reg (Ctx.E, Pfx_S);
            S : constant String := Unsigned_64'Image (Val);
            T : constant String := (if S'Length > 0 and then S (S'First) = ' ' then S (S'First + 1 .. S'Last) else S);
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = const." & P & " " & T);
            return R;
         end Emit_U64_Local;

         function SMin_Local (B : Natural) return Integer_64 is
         begin
            case B is
               when 8  => return -128;
               when 16 => return -32_768;
               when 32 => return -2_147_483_648;
               when others => return Integer_64'First;
            end case;
         end SMin_Local;

         function SMax_Local (B : Natural) return Integer_64 is
         begin
            case B is
               when 8  => return 127;
               when 16 => return 32_767;
               when 32 => return 2_147_483_647;
               when others => return Integer_64'Last;
            end case;
         end SMax_Local;
      begin
         Pir_Ty   := To_Unbounded_String (PT);
         Low_Reg  := Null_Unbounded_String;
         High_Reg := Null_Unbounded_String;
         if not Node_Valid (T) or else TI.Kind /= TK_Scalar then
            return;
         end if;

         if Is_Enumeration (T) then
            declare
               Root_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (T));
               RT_Use : constant Node_Id := (if Node_Valid (Root_T) then Root_T else T);
            begin
               if TI.Has_Enum_Rep then
                  declare
                     RTDef : constant Node_Id := (if Node_Valid (RT_Use) then Get_Node (RT_Use).C2 else Nil_Node_Id);
                  begin
                     if Node_Valid (RTDef) and then Get_Node (RTDef).Def_Kind = A_Type_Definition
                       and then Get_Node (RTDef).Type_Kind = An_Enumeration_Type_Definition
                     then
                        declare
                           N : constant Natural := List_Length (Get_Node (RTDef).L1);
                        begin
                           if N > 0 then
                              Low_Reg  := To_Unbounded_String
                                (Emit_Enum_Pos_To_Rep (Ctx, Emit_Int_Const (Ctx, 0, "i64", "ep0"), "i64", T));
                              High_Reg := To_Unbounded_String
                                (Emit_Enum_Pos_To_Rep (Ctx, Emit_Int_Const (Ctx, Integer_64 (N - 1), "i64", "epn"), "i64", T));
                           else
                              Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "blo"));
                              High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "bhi"));
                           end if;
                           return;
                        end;
                     end if;
                  end;
               end if;
               Emit_Type_Bounds (Ctx, RT_Use, Pir_Ty, Low_Reg, High_Reg);
               return;
            end;
         elsif TI.Is_Modular then
            Low_Reg := To_Unbounded_String (Emit_U64_Local (0, PT, "bmlo"));
            if TI.Modulus_U64 = 0 then
               High_Reg := To_Unbounded_String (Emit_U64_Local (Unsigned_64'Last, PT, "bmhi"));
            else
               High_Reg := To_Unbounded_String (Emit_U64_Local (TI.Modulus_U64 - 1, PT, "bmhi"));
            end if;
            return;
         elsif TI.Is_Float then
            if PT = "f32" then
               Low_Reg  := To_Unbounded_String (Emit_Float_Const (Ctx, -3.402823466E+38, "f32", "bflo"));
               High_Reg := To_Unbounded_String (Emit_Float_Const (Ctx,  3.402823466E+38, "f32", "bfhi"));
            else
               Low_Reg  := To_Unbounded_String (Emit_Float_Const (Ctx, -1.7976931348623157E+308, "f64", "bflo"));
               High_Reg := To_Unbounded_String (Emit_Float_Const (Ctx,  1.7976931348623157E+308, "f64", "bfhi"));
            end if;
            return;
         else
            declare
               Bits : constant Natural := Int_Bits_Of_Pir (PT);
            begin
               if TI.Is_Unsigned then
                  Low_Reg := To_Unbounded_String (Emit_U64_Local (0, PT, "bulo"));
                  if Bits >= 64 then
                     High_Reg := To_Unbounded_String (Emit_U64_Local (Unsigned_64'Last, PT, "buhi"));
                  else
                     High_Reg := To_Unbounded_String (Emit_U64_Local (Shift_Left (Unsigned_64 (1), Bits) - 1, PT, "buhi"));
                  end if;
               else
                  Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, SMin_Local (Bits), PT, "bslo"));
                  High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, SMax_Local (Bits), PT, "bshi"));
               end if;
               return;
            end;
         end if;
      end Emit_Unconstrained_Base_Bounds;

      procedure Emit_Base_Range_Check (Val_R : String; Val_Pir : String; T : Node_Id; Src_Uns : Boolean := False) is
         TI  : constant Type_Info := Get_Type_Info (Ctx, T);
         BTy, BLo, BHi : Unbounded_String;
      begin
         if not Ctx.Enable_Checks or else Pir_Emit.Is_Terminated (Ctx.E) or else TI.Kind /= TK_Scalar then
            return;
         end if;
         Emit_Unconstrained_Base_Bounds (T, BTy, BLo, BHi);
         if Length (BLo) = 0 or else Length (BHi) = 0 or else TI.Is_Float then
            return;
         end if;
         declare
            V64 : constant String := Emit_Widen_To_I64 (Ctx, Val_R, Val_Pir, Src_Uns);
            L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (BLo), To_String (BTy), TI.Is_Unsigned);
            H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (BHi), To_String (BTy), TI.Is_Unsigned);
            Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "brcb");
            BL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "brcl");
            BH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "brch");
         begin
            if TI.Is_Unsigned and then Src_Uns then
               Pir_Emit.Emit_Inst (Ctx.E, BL & " = cmp_lt_u.i64 " & V64 & ", " & L64);
               Pir_Emit.Emit_Inst (Ctx.E, BH & " = cmp_gt_u.i64 " & V64 & ", " & H64);
            elsif TI.Is_Unsigned and then not Src_Uns then
               -- Signed source to unsigned base: negative is always out of range
               declare
                  Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "brcn");
                  B1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "brc1");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Neg & " = cmp_lt_s.i64 " & V64 & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, BL  & " = cmp_lt_u.i64 " & V64 & ", " & L64);
                  Pir_Emit.Emit_Inst (Ctx.E, BH  & " = cmp_gt_u.i64 " & V64 & ", " & H64);
                  Pir_Emit.Emit_Inst (Ctx.E, B1  & " = or.i8 " & Neg & ", " & BL);
                  Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & BH);
                  Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                  return;
               end;
            else
               Pir_Emit.Emit_Inst (Ctx.E, BL & " = cmp_lt_s.i64 " & V64 & ", " & L64);
               Pir_Emit.Emit_Inst (Ctx.E, BH & " = cmp_gt_s.i64 " & V64 & ", " & H64);
            end if;
            Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & BL & ", " & BH);
            Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
         end;
      end Emit_Base_Range_Check;
   begin
      -- Handle 'Mod (Ada 2005 / modular attribute) by name check too
      if Attr_Low = "mod" then
         declare
            Arg_E : constant Node_Id := Attr_Arg_Expr (Args, 1);
            AV    : constant Expr_Val := Emit_Expr (Ctx, Arg_E);
            MT    : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
            MTI   : constant Type_Info := Get_Type_Info (Ctx, MT);
            PT    : constant String := To_String (MTI.Pir_Type);
            M     : constant Unsigned_64 := MTI.Modulus_U64;
            A64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), Get_Type_Info (Ctx, AV.Ada_Type).Is_Unsigned);
         begin
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := MT;
            Res.Pir_Type := To_Unbounded_String (PT);
            Res.Align    := MTI.Align;
            if M = 0 or else (M and (M - 1)) = 0 then
               declare
                  Narrow : constant String := Emit_Int_Convert (Ctx, A64, "i64", PT, True);
               begin
                  Res.Reg := To_Unbounded_String (Emit_Mod_Mask (Ctx, Narrow, PT, MT));
               end;
            else
               -- Euclidean A mod M: r = rem_s(A, M); if r < 0 then r + M else r
               declare
                  MC   : constant String := Emit_Int_Const (Ctx, Integer_64 (M), "i64", "mc");
                  Rem1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "mr");
                  Neg  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mn");
                  Fix  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mf");
                  Sel  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ms");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Rem1 & " = rem_s.i64 " & A64 & ", " & MC);
                  Pir_Emit.Emit_Inst (Ctx.E, Neg  & " = cmp_lt_s.i64 " & Rem1 & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, Fix  & " = add.i64 " & Rem1 & ", " & MC);
                  Pir_Emit.Emit_Inst (Ctx.E, Sel  & " = select.i64 " & Neg & ", " & Fix & ", " & Rem1);
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, Sel, "i64", PT, True));
               end;
            end if;
            return Res;
         end;
      end if;

      case AK is
         -- ===================================================================
         -- 'First, 'Last, 'Length (Scalar subtype OR Array type/object)
         -- ===================================================================
         when A_First_Attribute | A_Last_Attribute | A_Length_Attribute =>
            declare
               Dim : constant Positive := Attr_Dim_Index (Ctx, Args);
            begin
               if Is_Ty then
                  declare
                     TI : constant Type_Info := Get_Type_Info (Ctx, Pfx_T);
                  begin
                     if TI.Kind = TK_Scalar and then AK /= A_Length_Attribute then
                        declare
                           BTy : Unbounded_String;
                           Lo  : Unbounded_String;
                           Hi  : Unbounded_String;
                           RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, To_String (TI.Pir_Type));
                           Raw : Unbounded_String;
                        begin
                           if Is_Base_Pfx then
                              Emit_Unconstrained_Base_Bounds (Pfx_T, BTy, Lo, Hi);
                           else
                              Emit_Type_Bounds (Ctx, Pfx_T, BTy, Lo, Hi);
                           end if;
                           Raw := (if AK = A_First_Attribute then Lo else Hi);
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Pfx_T);
                           Res.Pir_Type := To_Unbounded_String (RP);
                           Res.Align    := Get_Type_Info (Ctx, Res.Ada_Type).Align;
                           if TI.Is_Float then
                              Res.Reg := To_Unbounded_String (Emit_Typed_Scalar_Convert (Ctx, To_String (Raw), Pfx_T, To_String (BTy), Res.Ada_Type, RP, False));
                           else
                              Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Raw), To_String (BTy), RP, TI.Is_Unsigned));
                           end if;
                           return Res;
                        end;
                     elsif TI.Kind = TK_Constrained_Array and then Dim <= TI.NDims then
                        if TI.Dims (Dim).Is_Static then
                           declare
                              Lo_V  : constant Integer_64 := TI.Dims (Dim).First;
                              Hi_V  : constant Integer_64 := TI.Dims (Dim).Last;
                              Len_V : constant Integer_64 := (if Hi_V >= Lo_V then Hi_V - Lo_V + 1 else 0);
                              Val   : constant Integer_64 :=
                                (if AK = A_First_Attribute then Lo_V
                                 elsif AK = A_Last_Attribute then Hi_V
                                 else Len_V);
                              Idx_T : constant Node_Id :=
                                (if Node_Valid (TI.Dims (Dim).Idx_Type) then TI.Dims (Dim).Idx_Type
                                 else Array_Index_Type (Pfx_T, Dim));
                              RP    : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
                              C_R   : constant String := Emit_Int_Const (Ctx, Val, "i64", "ab");
                              Out_R : Unbounded_String;
                           begin
                              if AK in A_First_Attribute | A_Last_Attribute
                                and then Node_Valid (Idx_T)
                                and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep
                              then
                                 declare
                                    Rep_R : constant String := Emit_Enum_Pos_To_Rep (Ctx, C_R, "i64", Idx_T);
                                    EPir  : constant String := To_String (Get_Type_Info (Ctx, Idx_T).Pir_Type);
                                 begin
                                    Out_R := To_Unbounded_String (Emit_Int_Convert (Ctx, Rep_R, EPir, RP, False));
                                 end;
                              else
                                 Out_R := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "ab"));
                              end if;
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                              Res.Pir_Type := To_Unbounded_String (RP);
                              Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                              Res.Reg      := Out_R;
                              return Res;
                           end;
                        else
                           -- Dynamic constrained array type: query bounds from dummy Expr_Val
                           declare
                              Dummy : Expr_Val;
                              F64   : Unbounded_String;
                              L64   : Unbounded_String;
                              RP    : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
                              V64   : Unbounded_String;
                           begin
                              Dummy.Kind     := EK_Addr;
                              Dummy.Ada_Type := Pfx_T;
                              Dummy.NDims    := TI.NDims;
                              A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, Dim, F64, L64);
                              if AK = A_First_Attribute then
                                 V64 := F64;
                              elsif AK = A_Last_Attribute then
                                 V64 := L64;
                              else
                                 V64 := To_Unbounded_String (A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64)));
                              end if;
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                              Res.Pir_Type := To_Unbounded_String (RP);
                              Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                              Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", RP, False));
                              return Res;
                           end;
                        end if;
                     end if;
                  end;
               end if;

               -- Array object (including access-to-unconstrained-array via Eval_Array_Pfx!)
               declare
                  Arr   : constant Expr_Val := Eval_Array_Pfx (Ctx, Pfx);
                  F64   : Unbounded_String;
                  L64   : Unbounded_String;
                  RP    : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
                  Idx_T : constant Node_Id :=
                    (if Node_Valid (Arr.Ada_Type) then Array_Index_Type (Arr.Ada_Type, Dim) else Nil_Node_Id);
                  V64   : Unbounded_String;
               begin
                  A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Arr, Dim, F64, L64);
                  if AK = A_First_Attribute then
                     V64 := F64;
                  elsif AK = A_Last_Attribute then
                     V64 := L64;
                  else
                     V64 := To_Unbounded_String (A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64)));
                  end if;
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                  Res.Pir_Type := To_Unbounded_String (RP);
                  Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                  if AK in A_First_Attribute | A_Last_Attribute
                    and then Node_Valid (Idx_T)
                    and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep
                  then
                     declare
                        Rep_R : constant String := Emit_Enum_Pos_To_Rep (Ctx, To_String (V64), "i64", Idx_T);
                        EPir  : constant String := To_String (Get_Type_Info (Ctx, Idx_T).Pir_Type);
                     begin
                        Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, Rep_R, EPir, RP, False));
                     end;
                  else
                     Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", RP, False));
                  end if;
                  return Res;
               end;
            end;

         -- ===================================================================
         -- 'Pos, 'Val
         -- ===================================================================
         when A_Pos_Attribute =>
            declare
               AV  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), Pfx_T);
               ET  : constant Node_Id := (if Is_Ty then Pfx_T else AV.Ada_Type);
               ATI : constant Type_Info := Get_Type_Info (Ctx, ET);
               RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Pos_R : constant String :=
                 (if ATI.Has_Enum_Rep
                  then Emit_Enum_Rep_To_Pos (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), ET)
                  else To_String (AV.Reg));
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String
                 (Emit_Int_Convert (Ctx, Pos_R, To_String (AV.Pir_Type), RP, (if ATI.Has_Enum_Rep then False else ATI.Is_Unsigned)));
               return Res;
            end;

         when A_Val_Attribute =>
            declare
               AV     : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1));
               DT     : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               Base_T : constant Node_Id := Base_Type_Decl (DT);
               DTI    : constant Type_Info := Get_Type_Info (Ctx, Base_T);
               PT     : constant String := To_String (DTI.Pir_Type);
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Base_T;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := DTI.Align;
               if DTI.Has_Enum_Rep then
                  -- RM 3.5.5(6) + RM 13.4: map ordinal pos to custom rep code (with 0 .. Count-1 check)
                  Res.Reg := To_Unbounded_String
                    (Emit_Enum_Pos_To_Rep (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), Base_T));
               else
                  -- RM 3.5.5(6): S'Val checks against S'Base (unconstrained base range), NOT subtype S!
                  declare
                     Src_Uns : constant Boolean :=
                       Node_Valid (AV.Ada_Type) and then Get_Type_Info (Ctx, AV.Ada_Type).Is_Unsigned;
                  begin
                     Emit_Base_Range_Check (To_String (AV.Reg), To_String (AV.Pir_Type), Base_T, Src_Uns);
                     Res.Reg := To_Unbounded_String
                       (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), PT, Src_Uns));
                  end;
               end if;
               return Res;
            end;

         -- ===================================================================
         -- 'Succ, 'Pred
         -- ===================================================================
         when A_Succ_Attribute | A_Pred_Attribute =>
            declare
               Is_Succ : constant Boolean := (AK = A_Succ_Attribute);
               DT      : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               Base_T  : constant Node_Id := Base_Type_Decl (DT);
               DTI     : constant Type_Info := Get_Type_Info (Ctx, Base_T);
               AV      : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               PT      : constant String := To_String (DTI.Pir_Type);
               VR      : constant String :=
                 (if To_String (AV.Pir_Type) = PT then To_String (AV.Reg)
                  elsif DTI.Is_Float then Emit_Typed_Scalar_Convert (Ctx, To_String (AV.Reg), AV.Ada_Type, To_String (AV.Pir_Type), Base_T, PT, False)
                  else Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), PT, DTI.Is_Unsigned));
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Base_T;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := DTI.Align;

               if DTI.Has_Enum_Rep then
                  -- Step logical ordinal position, then map back to custom rep code (with range check!)
                  declare
                     Pos_R  : constant String := Emit_Enum_Rep_To_Pos (Ctx, VR, PT, Base_T);
                     Pos64  : constant String := Emit_Widen_To_I64 (Ctx, Pos_R, PT, False);
                     Next64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "esp");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Next64 & " = " & (if Is_Succ then "add.i64 " else "sub.i64 ") & Pos64 & ", 1");
                     Res.Reg := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, Next64, "i64", Base_T));
                  end;
               elsif DTI.Is_Modular then
                  declare
                     One : constant String := Emit_Int_Const (Ctx, 1, PT, "one");
                     M   : constant Unsigned_64 := DTI.Modulus_U64;
                     R2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sp");
                  begin
                     if Is_Succ then
                        if M = 0 or else (M and (M - 1)) = 0 then
                           Pir_Emit.Emit_Inst (Ctx.E, R2 & " = add." & PT & " " & VR & ", " & One);
                           Res.Reg := To_Unbounded_String (Emit_Mod_Mask (Ctx, R2, PT, Base_T));
                        else
                           -- if VR = M - 1 then 0 else VR + 1
                           declare
                              M1  : constant String := Emit_Int_Const (Ctx, Integer_64 (M - 1), PT, "mm1");
                              Z   : constant String := Emit_Int_Const (Ctx, 0, PT, "z");
                              Eq  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eq");
                              Inc : constant String := Pir_Emit.Next_Reg (Ctx.E, "inc");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Eq  & " = cmp_eq." & PT & " " & VR & ", " & M1);
                              Pir_Emit.Emit_Inst (Ctx.E, Inc & " = add." & PT & " " & VR & ", " & One);
                              Pir_Emit.Emit_Inst (Ctx.E, R2  & " = select." & PT & " " & Eq & ", " & Z & ", " & Inc);
                              Res.Reg := To_Unbounded_String (R2);
                           end;
                        end if;
                     else
                        if M = 0 or else (M and (M - 1)) = 0 then
                           Pir_Emit.Emit_Inst (Ctx.E, R2 & " = sub." & PT & " " & VR & ", " & One);
                           Res.Reg := To_Unbounded_String (Emit_Mod_Mask (Ctx, R2, PT, Base_T));
                        else
                           -- if VR = 0 then M - 1 else VR - 1
                           declare
                              M1  : constant String := Emit_Int_Const (Ctx, Integer_64 (M - 1), PT, "mm1");
                              Z   : constant String := Emit_Int_Const (Ctx, 0, PT, "z");
                              Eq  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eq");
                              Dec : constant String := Pir_Emit.Next_Reg (Ctx.E, "dec");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Eq  & " = cmp_eq." & PT & " " & VR & ", " & Z);
                              Pir_Emit.Emit_Inst (Ctx.E, Dec & " = sub." & PT & " " & VR & ", " & One);
                              Pir_Emit.Emit_Inst (Ctx.E, R2  & " = select." & PT & " " & Eq & ", " & M1 & ", " & Dec);
                              Res.Reg := To_Unbounded_String (R2);
                           end;
                        end if;
                     end if;
                  end;
               elsif DTI.Is_Float then
                  if PT = "f64" then
                     -- IEEE 754 nextafter toward +Inf / -Inf
                     declare
                        Inf_Bits : constant Integer_64 :=
                          (if Is_Succ then 16#7FF0_0000_0000_0000# else -16#0010_0000_0000_0000#);
                        Inf_I    : constant String := Emit_Int_Const (Ctx, Inf_Bits, "i64", "infb");
                        Inf_F    : constant String := Pir_Emit.Next_Reg (Ctx.E, "inff");
                        Out_F    : Unbounded_String;
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Inf_F & " = bitcast.f64 " & Inf_I);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_f64_nextafter", VR & ", " & Inf_F, "f64", Out_F, Nounwind => True);
                        Res.Reg := Out_F;
                     end;
                  else
                     -- Exact IEEE 754 f32 nextafter handling +/-0.0 and negative numbers
                     declare
                        ZeroF : constant String := Emit_Float_Const (Ctx, 0.0, "f32", "fz");
                        IsZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fisz");
                        B     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fb");
                        IsNeg : constant String := Pir_Emit.Next_Reg (Ctx.E, "fneg");
                        B_Inc : constant String := Pir_Emit.Next_Reg (Ctx.E, "fbi");
                        B_Dec : constant String := Pir_Emit.Next_Reg (Ctx.E, "fbd");
                        Step  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fbst");
                        ZSub  : constant String := Emit_Int_Const (Ctx, (if Is_Succ then 1 else -2_147_483_647), "i32", "zsub");
                        FinI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fbfi");
                        FinF  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fn");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, IsZ   & " = fcmp_oeq.f32 " & VR & ", " & ZeroF);
                        Pir_Emit.Emit_Inst (Ctx.E, B     & " = bitcast.i32 " & VR);
                        Pir_Emit.Emit_Inst (Ctx.E, IsNeg & " = cmp_lt_s.i32 " & B & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, B_Inc & " = add.i32 " & B & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B_Dec & " = sub.i32 " & B & ", 1");
                        if Is_Succ then
                           Pir_Emit.Emit_Inst (Ctx.E, Step & " = select.i32 " & IsNeg & ", " & B_Dec & ", " & B_Inc);
                        else
                           Pir_Emit.Emit_Inst (Ctx.E, Step & " = select.i32 " & IsNeg & ", " & B_Inc & ", " & B_Dec);
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, FinI & " = select.i32 " & IsZ & ", " & ZSub & ", " & Step);
                        Pir_Emit.Emit_Inst (Ctx.E, FinF & " = bitcast.f32 " & FinI);
                        Res.Reg := To_Unbounded_String (FinF);
                     end;
                  end if;
               else
                  declare
                     One : constant String := Emit_Int_Const (Ctx, 1, PT, "one");
                     R2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sp");
                  begin
                     if Ctx.Enable_Checks and then not DTI.Is_Unsigned then
                        declare
                           Ovf : constant String := Pir_Emit.Next_Reg (Ctx.E, "ovf");
                           Op  : constant String := (if Is_Succ then "add_ovf_s." else "sub_ovf_s.");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, R2 & ", " & Ovf & " = " & Op & PT & " " & VR & ", " & One);
                           Emit_Check_Fail_If (Ctx, Ovf, Constraint_Error_Tag (Ctx));
                        end;
                     else
                        if Ctx.Enable_Checks then
                           declare
                              BTy : Unbounded_String;
                              Lo  : Unbounded_String;
                              Hi  : Unbounded_String;
                              Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "sbad");
                           begin
                              Emit_Unconstrained_Base_Bounds (Base_T, BTy, Lo, Hi);
                              if Is_Succ and then Length (Hi) > 0 then
                                 Pir_Emit.Emit_Inst (Ctx.E, Bad & " = cmp_ge_u." & PT & " " & VR & ", " & To_String (Hi));
                                 Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                              elsif not Is_Succ and then Length (Lo) > 0 then
                                 Pir_Emit.Emit_Inst (Ctx.E, Bad & " = cmp_le_u." & PT & " " & VR & ", " & To_String (Lo));
                                 Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                              end if;
                           end;
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, R2 & " = " & (if Is_Succ then "add." else "sub.") & PT & " " & VR & ", " & One);
                     end if;
                     Res.Reg := To_Unbounded_String (R2);
                  end;
               end if;
               return Res;
            end;

         -- ===================================================================
         -- 'Min, 'Max
         -- ===================================================================
         when A_Min_Attribute | A_Max_Attribute =>
            declare
               Is_Min : constant Boolean := (AK = A_Min_Attribute);
               DT     : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI    : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT     : constant String := To_String (DTI.Pir_Type);
               V1     : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               V2     : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2), DT);
               R1     : constant String :=
                 (if To_String (V1.Pir_Type) = PT then To_String (V1.Reg)
                  elsif DTI.Is_Float then Emit_Typed_Scalar_Convert (Ctx, To_String (V1.Reg), V1.Ada_Type, To_String (V1.Pir_Type), DT, PT, False)
                  else Emit_Int_Convert (Ctx, To_String (V1.Reg), To_String (V1.Pir_Type), PT, DTI.Is_Unsigned));
               R2     : constant String :=
                 (if To_String (V2.Pir_Type) = PT then To_String (V2.Reg)
                  elsif DTI.Is_Float then Emit_Typed_Scalar_Convert (Ctx, To_String (V2.Reg), V2.Ada_Type, To_String (V2.Pir_Type), DT, PT, False)
                  else Emit_Int_Convert (Ctx, To_String (V2.Reg), To_String (V2.Pir_Type), PT, DTI.Is_Unsigned));
               Out_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mm");
            begin
               if DTI.Is_Float then
                  Pir_Emit.Emit_Inst
                    (Ctx.E, Out_R & " = " & (if Is_Min then "fmin." else "fmax.") & PT & " " & R1 & ", " & R2);
               elsif DTI.Is_Unsigned then
                  Pir_Emit.Emit_Inst
                    (Ctx.E, Out_R & " = " & (if Is_Min then "min_u." else "max_u.") & PT & " " & R1 & ", " & R2);
               else
                  Pir_Emit.Emit_Inst
                    (Ctx.E, Out_R & " = " & (if Is_Min then "min_s." else "max_s.") & PT & " " & R1 & ", " & R2);
               end if;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := DTI.Align;
               Res.Reg      := To_Unbounded_String (Out_R);
               return Res;
            end;

         -- ===================================================================
         -- 'Modulus
         -- ===================================================================
         when A_Modulus_Attribute =>
            declare
               MT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               MTI : constant Type_Info := Get_Type_Info (Ctx, MT);
               RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (MTI.Modulus_U64), RP, "mod"));
               return Res;
            end;

         -- ===================================================================
         -- 'Image
         -- ===================================================================
         when An_Image_Attribute | A_Wide_Image_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Nil_Node_Id);
               AV  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               ET  : constant Node_Id := (if Node_Valid (DT) then DT else AV.Ada_Type);
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
               Buf : Unbounded_String;
               Len : Unbounded_String;
            begin
               if Is_Std_Character_Type (Ctx, ET) then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "16, 8", "ptr", Buf, Nounwind => True);
                  declare
                     C32 : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i32", True);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_img_char", C32 & ", " & To_String (Buf), "i32", Len);
                     return Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               elsif Is_Enumeration (ET) then
                  declare
                     Cnt   : Natural;
                     Tbl   : constant String := Ensure_Enum_Image_Table (Ctx, ET, Cnt);
                     TP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "et");
                     Pos_R : constant String :=
                       (if ETI.Has_Enum_Rep
                        then Emit_Enum_Rep_To_Pos (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), ET)
                        else To_String (AV.Reg));
                     Idx   : constant String := Emit_Widen_To_I64
                       (Ctx, Pos_R, To_String (AV.Pir_Type), (if ETI.Has_Enum_Rep then False else ETI.Is_Unsigned));
                     EP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ep");
                     SP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "es");
                  begin
                     if Ctx.Enable_Checks and then Cnt > 0 then
                        declare
                           Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "eb");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Bad & " = cmp_ge_u.i64 " & Idx & ", " & Pir_Emit.Img (Cnt));
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     end if;
                     Pir_Emit.Emit_Inst (Ctx.E, TP & " = addr " & Tbl);
                     Pir_Emit.Emit_Inst (Ctx.E, EP & " = elem_ptr ptr, " & TP & ", " & Idx);
                     Pir_Emit.Emit_Inst (Ctx.E, SP & " = load.ptr " & EP & ", align 8");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", SP, "i32", Len, Nounwind => True);
                     return Make_String_Slice_From_Buf (Ctx, SP, To_String (Len));
                  end;
               elsif ETI.Is_Float then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "64, 8", "ptr", Buf, Nounwind => True);
                  declare
                     F64  : Unbounded_String := AV.Reg;
                     Digs : Natural := (if To_String (ETI.Pir_Type) = "f32" then 6 else 15);
                  begin
                     if Ctx.Sem /= null and then Node_Valid (ET) then
                        if Has_Sem (ET) and then Get_Sem (Ctx.Sem.all, ET).Digits_Val > 0 then
                           Digs := Get_Sem (Ctx.Sem.all, ET).Digits_Val;
                        elsif Has_Sem (Full_Type_Decl (ET)) and then Get_Sem (Ctx.Sem.all, Full_Type_Decl (ET)).Digits_Val > 0 then
                           Digs := Get_Sem (Ctx.Sem.all, Full_Type_Decl (ET)).Digits_Val;
                        end if;
                     end if;
                     if To_String (AV.Pir_Type) = "f32" then
                        declare
                           E64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fe");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, E64 & " = fpext.f64 " & To_String (AV.Reg));
                           F64 := To_Unbounded_String (E64);
                        end;
                     end if;
                     Emit_Call_Or_Invoke
                       (Ctx, "@__ada_img_f64_prec",
                        To_String (F64) & ", " & Pir_Emit.Img (Digs) & ", " & To_String (Buf),
                        "i32", Len);
                     return Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               elsif ETI.Is_Fixed then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "64, 8", "ptr", Buf, Nounwind => True);
                  declare
                     F64 : constant String := Emit_Typed_Scalar_Convert
                       (Ctx, To_String (AV.Reg), ET, To_String (AV.Pir_Type),
                        (if Ctx.Sem /= null then Ctx.Sem.Std.Long_Float_Decl else Nil_Node_Id), "f64", False);
                     Aft : constant Natural := Attr_Fixed_Aft (Ctx, ET);
                  begin
                     Emit_Call_Or_Invoke
                       (Ctx, "@__ada_img_fixed",
                        F64 & ", " & Pir_Emit.Img (Aft) & ", " & To_String (Buf),
                        "i32", Len);
                     return Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               elsif ETI.Is_Modular then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "64, 8", "ptr", Buf, Nounwind => True);
                  declare
                     U64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), True);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_img_u64", U64 & ", " & To_String (Buf), "i32", Len);
                     return Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               else
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "64, 8", "ptr", Buf, Nounwind => True);
                  declare
                     I64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_img_i64", I64 & ", " & To_String (Buf), "i32", Len);
                     return Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               end if;
            end;

         -- ===================================================================
         -- 'Value
         -- ===================================================================
         when A_Value_Attribute | A_Wide_Value_Attribute =>
            declare
               DT     : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               Base_T : constant Node_Id := Base_Type_Decl (DT);
               DTI    : constant Type_Info := Get_Type_Info (Ctx, Base_T);
               SV     : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1));
               SP     : Unbounded_String;
               SL     : Unbounded_String;
               PT     : constant String := To_String (DTI.Pir_Type);
            begin
               Extract_String_Ptr_Len (Ctx, SV, SP, SL);
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Base_T;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := DTI.Align;

               if Is_Std_Character_Type (Ctx, DT) then
                  declare
                     R32 : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_val_char", To_String (SP) & ", " & To_String (SL), "i32", R32);
                     Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R32), "i32", PT, True));
                     return Res;
                  end;
               elsif Is_Enumeration (DT) then
                  declare
                     Cnt : Natural;
                     Tbl : constant String := Ensure_Enum_Image_Table (Ctx, DT, Cnt);
                     TP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "et");
                     R32 : Unbounded_String;
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, TP & " = addr " & Tbl);
                     Emit_Call_Or_Invoke
                       (Ctx, "@__ada_val_enum",
                        To_String (SP) & ", " & To_String (SL) & ", " & TP & ", " & Pir_Emit.Img (Cnt),
                        "i32", R32);
                     if DTI.Has_Enum_Rep then
                        Res.Reg := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, To_String (R32), "i32", Base_T));
                     else
                        Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R32), "i32", PT, DTI.Is_Unsigned));
                     end if;
                     return Res;
                  end;
               elsif DTI.Is_Float then
                  declare
                     RF : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_val_f64", To_String (SP) & ", " & To_String (SL), "f64", RF);
                     if PT = "f32" then
                        declare
                           F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (RF));
                           Res.Reg := To_Unbounded_String (F32);
                        end;
                     else
                        Res.Reg := RF;
                     end if;
                     return Res;
                  end;
               elsif DTI.Is_Fixed then
                  declare
                     RF  : Unbounded_String;
                     CV  : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_val_f64", To_String (SP) & ", " & To_String (SL), "f64", RF);
                     CV := To_Unbounded_String
                       (Emit_Typed_Scalar_Convert
                          (Ctx, To_String (RF),
                           (if Ctx.Sem /= null then Ctx.Sem.Std.Long_Float_Decl else Nil_Node_Id),
                           "f64", Base_T, PT, Check_Range => True));
                     Res.Reg := CV;
                     return Res;
                  end;
               else
                  declare
                     RI : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_val_i64", To_String (SP) & ", " & To_String (SL), "i64", RI);
                     -- RM 3.5(52): S'Value returns S'Base and checks S'Base bounds (not subtype S!)
                     Emit_Base_Range_Check (To_String (RI), "i64", Base_T, Src_Uns => False);
                     Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RI), "i64", PT, DTI.Is_Unsigned));
                     return Res;
                  end;
               end if;
            end;

         -- ===================================================================
         -- 'Width
         -- ===================================================================
         when A_Width_Attribute | A_Wide_Width_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Nil_Node_Id);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               W   : Integer_64 := 12;
               RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");

               function Int_Img_Width (V : Integer_64) return Integer_64 is
                  S : constant String := Integer_64'Image (V);
               begin
                  -- Integer_64'Image includes leading space for >= 0 and '-' for < 0 (matches Ada 'Image!)
                  return Integer_64 (S'Length);
               end Int_Img_Width;

               function U64_Img_Width (V : Unsigned_64) return Integer_64 is
                  S : constant String := Unsigned_64'Image (V);
               begin
                  return Integer_64 (S'Length);
               end U64_Img_Width;
            begin
               if Node_Valid (DT) then
                  declare
                     Got_Static : Boolean := False;
                  begin
                     if not Is_Base_Pfx and then Ctx.Sem /= null and then Has_Sem (DT) then
                        declare
                           SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, DT);
                        begin
                           if SI.Has_Static_Lo and then SI.Has_Static_Hi then
                              if Is_Enumeration (DT)
                                and then SI.Static_Lo.Kind = A95_Univ.SV_Enum
                                and then SI.Static_Hi.Kind = A95_Univ.SV_Enum
                              then
                                 declare
                                    Lo_P : constant Integer_64 := SI.Static_Lo.Enum_Pos;
                                    Hi_P : constant Integer_64 := SI.Static_Hi.Enum_Pos;
                                 begin
                                    Got_Static := True;
                                    if Lo_P > Hi_P then
                                       W := 0;
                                    elsif Is_Std_Character_Type (Ctx, DT) then
                                       -- Printable chars have width 3 ('X'); control chars like NBSP/RESERVED have larger width
                                       if Lo_P >= 32 and then Hi_P <= 126 then
                                          W := 3;
                                       elsif Hi_P >= 128 and then Lo_P <= 159 then
                                          W := 12;
                                       else
                                          W := 4;
                                       end if;
                                    else
                                       declare
                                          Full_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (DT));
                                          TDef   : constant Node_Id := (if Node_Valid (Full_T) then Get_Node (Full_T).C2 else Nil_Node_Id);
                                       begin
                                          W := 0;
                                          if Node_Valid (TDef) and then Get_Node (TDef).Type_Kind = An_Enumeration_Type_Definition then
                                             declare
                                                Lits : constant List_Slice := Get_Node (TDef).L1;
                                                Cnt  : constant Natural := List_Length (Lits);
                                                I_Lo : constant Positive := Positive (Integer_64'Max (1, Lo_P + 1));
                                                I_Hi : constant Natural  := Natural (Integer_64'Min (Integer_64 (Cnt), Hi_P + 1));
                                             begin
                                                for I in I_Lo .. I_Hi loop
                                                   declare
                                                      DN : constant Node_Id := First_Def_Name (List_Item (Lits, I));
                                                      L  : constant Integer_64 :=
                                                        (if Node_Valid (DN) then Integer_64 (Name_Text (Get_Node (DN).Name)'Length) else 0);
                                                   begin
                                                      if L > W then
                                                         W := L;
                                                      end if;
                                                   end;
                                                end loop;
                                             end;
                                          elsif Full_T = Ctx.Sem.Std.Boolean_Decl then
                                             -- FALSE (5) if 0 in range, else TRUE (4)
                                             W := (if Lo_P = 0 then 5 else 4);
                                          end if;
                                       end;
                                    end if;
                                 end;
                              elsif SI.Static_Lo.Kind = A95_Univ.SV_Int
                                and then SI.Static_Hi.Kind = A95_Univ.SV_Int
                              then
                                 if DTI.Is_Unsigned
                                   and then A95_Univ.Fits_U64 (SI.Static_Lo.Int_Val)
                                   and then A95_Univ.Fits_U64 (SI.Static_Hi.Int_Val)
                                 then
                                    declare
                                       Lo_U : constant Unsigned_64 := A95_Univ.To_U64 (SI.Static_Lo.Int_Val);
                                       Hi_U : constant Unsigned_64 := A95_Univ.To_U64 (SI.Static_Hi.Int_Val);
                                    begin
                                       Got_Static := True;
                                       if Lo_U > Hi_U then
                                          W := 0;
                                       else
                                          W := Integer_64'Max (U64_Img_Width (Lo_U), U64_Img_Width (Hi_U));
                                       end if;
                                    end;
                                 elsif A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val)
                                   and then A95_Univ.Fits_I64 (SI.Static_Hi.Int_Val)
                                 then
                                    declare
                                       Lo_I : constant Integer_64 := A95_Univ.To_I64 (SI.Static_Lo.Int_Val);
                                       Hi_I : constant Integer_64 := A95_Univ.To_I64 (SI.Static_Hi.Int_Val);
                                    begin
                                       Got_Static := True;
                                       if Lo_I > Hi_I then
                                          W := 0;
                                       else
                                          W := Integer_64'Max (Int_Img_Width (Lo_I), Int_Img_Width (Hi_I));
                                       end if;
                                    end;
                                 end if;
                              end if;
                           end if;
                        end;
                     end if;

                     if not Got_Static then
                        -- RM 3.5(39): Dynamic discrete subtype 'Width (evaluated from subtype bounds!)
                        if not Is_Enumeration (DT) and then DTI.Kind = TK_Scalar
                          and then not DTI.Is_Float and then not DTI.Is_Fixed
                        then
                           declare
                              BTy, Lo_R, Hi_R : Unbounded_String;

                              function Emit_Int_Width_I64 (Val64 : String) return String is
                                 Mag_R   : Unbounded_String;
                                 Cur_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdc_p");
                                 Len_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdl_p");
                                 Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wd_hdr");
                                 Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wd_bdy");
                                 End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wd_end");
                                 Cur_V   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdc");
                                 Ge10    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdg");
                                 Nxt_V   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdn");
                                 Cur_L   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdl");
                                 Nxt_L   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdln");
                                 Out_L   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdo");
                              begin
                                 if DTI.Is_Unsigned then
                                    Mag_R := To_Unbounded_String (Val64);
                                 else
                                    declare
                                       Z0     : constant String := Emit_Int_Const (Ctx, 0, "i64", "wdz");
                                       Is_Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdng");
                                       Neg_V  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdnv");
                                       Sel_V  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdmg");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, Is_Neg & " = cmp_lt_s.i64 " & Val64 & ", " & Z0);
                                       Pir_Emit.Emit_Inst (Ctx.E, Neg_V & " = sub.i64 " & Z0 & ", " & Val64);
                                       Pir_Emit.Emit_Inst (Ctx.E, Sel_V & " = select.i64 " & Is_Neg & ", " & Neg_V & ", " & Val64);
                                       Mag_R := To_Unbounded_String (Sel_V);
                                    end;
                                 end if;
                                 declare
                                    Ten_C : constant String := Emit_Int_Const (Ctx, 10, "i64", "wdt");
                                 begin
                                    Pir_Emit.Emit_Entry_Alloca (Ctx.E, Cur_P & " = alloca i64, align 8");
                                    Pir_Emit.Emit_Entry_Alloca (Ctx.E, Len_P & " = alloca i64, align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (Mag_R) & ", " & Cur_P & ", align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i64 2, " & Len_P & ", align 8");
                                    Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);

                                    Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                                    Pir_Emit.Emit_Inst (Ctx.E, Cur_V & " = load.i64 " & Cur_P & ", align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, Ge10 & " = cmp_ge_u.i64 " & Cur_V & ", " & Ten_C);
                                    Pir_Emit.Emit_Term (Ctx.E, "br " & Ge10 & ", " & Bdy_L & ", " & End_L);

                                    Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                                    Pir_Emit.Emit_Inst (Ctx.E, Nxt_V & " = div_u.i64 " & Cur_V & ", " & Ten_C);
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_V & ", " & Cur_P & ", align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, Cur_L & " = load.i64 " & Len_P & ", align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, Nxt_L & " = add.i64 " & Cur_L & ", 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_L & ", " & Len_P & ", align 8");
                                    Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);

                                    Pir_Emit.Emit_Label (Ctx.E, End_L);
                                    Pir_Emit.Emit_Inst (Ctx.E, Out_L & " = load.i64 " & Len_P & ", align 8");
                                    return Out_L;
                                 end;
                              end Emit_Int_Width_I64;
                           begin
                              if Is_Base_Pfx then
                                 Emit_Unconstrained_Base_Bounds (DT, BTy, Lo_R, Hi_R);
                              else
                                 Emit_Type_Bounds (Ctx, DT, BTy, Lo_R, Hi_R);
                              end if;
                              if Length (Lo_R) > 0 and then Length (Hi_R) > 0 then
                                 declare
                                    Lo64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (BTy), DTI.Is_Unsigned);
                                    Hi64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (BTy), DTI.Is_Unsigned);
                                    Is_Null : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdnl");
                                    W_Lo    : constant String := Emit_Int_Width_I64 (Lo64);
                                    W_Hi    : constant String := Emit_Int_Width_I64 (Hi64);
                                    Max_W   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdmx");
                                    Fin_W   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wdfn");
                                 begin
                                    if DTI.Is_Unsigned then
                                       Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_gt_u.i64 " & Lo64 & ", " & Hi64);
                                    else
                                       Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_gt_s.i64 " & Lo64 & ", " & Hi64);
                                    end if;
                                    Pir_Emit.Emit_Inst (Ctx.E, Max_W & " = max_s.i64 " & W_Lo & ", " & W_Hi);
                                    Pir_Emit.Emit_Inst (Ctx.E, Fin_W & " = select.i64 " & Is_Null & ", 0, " & Max_W);
                                    Res.Kind     := EK_Scalar;
                                    Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                                    Res.Pir_Type := To_Unbounded_String (RP);
                                    Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                                    Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Fin_W, "i64", RP, False));
                                    return Res;
                                 end;
                              end if;
                           end;
                        end if;

                        if Is_Std_Character_Type (Ctx, DT) then
                           W := 3;
                        elsif Is_Enumeration (DT) then
                           declare
                              Full_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (DT));
                              TDef   : constant Node_Id := (if Node_Valid (Full_T) then Get_Node (Full_T).C2 else Nil_Node_Id);
                           begin
                              W := 5;
                              if Node_Valid (TDef) and then Get_Node (TDef).Type_Kind = An_Enumeration_Type_Definition then
                                 W := 0;
                                 for I in 1 .. List_Length (Get_Node (TDef).L1) loop
                                    declare
                                       DN : constant Node_Id := First_Def_Name (List_Item (Get_Node (TDef).L1, I));
                                       L  : constant Integer_64 :=
                                         (if Node_Valid (DN) then Integer_64 (Name_Text (Get_Node (DN).Name)'Length) else 0);
                                    begin
                                       if L > W then
                                          W := L;
                                       end if;
                                    end;
                                 end loop;
                              end if;
                           end;
                        elsif DTI.Byte_Size <= 1 then
                           W := 4;
                        elsif DTI.Byte_Size <= 2 then
                           W := 6;
                        elsif DTI.Byte_Size <= 4 then
                           W := 11;
                        else
                           W := 20;
                        end if;
                     end if;
                  end;
               end if;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, W, RP, "wd"));
               return Res;
            end;

         -- ===================================================================
         -- 'Tag, 'External_Tag
         -- ===================================================================
         when A_Tag_Attribute =>
            declare
               RP      : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Tag_Ptr : Unbounded_String;
            begin
               if Is_Ty then
                  declare
                     TSym : constant String := Ensure_Tag_Descriptor (Ctx, Pfx_T);
                     R    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tg");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, R & " = addr " & TSym);
                     Tag_Ptr := To_Unbounded_String (R);
                  end;
               else
                  declare
                     Obj : constant Expr_Val := Emit_Expr (Ctx, Pfx);
                     R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tg");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, R & " = load.ptr " & To_String (Obj.Reg) & ", align 8");
                     Tag_Ptr := To_Unbounded_String (R);
                  end;
               end if;

               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Res_T;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := 8;
               if RP = "ptr" then
                  Res.Reg := Tag_Ptr;
               else
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Tag_Ptr), "ptr", RP, True));
               end if;
               return Res;
            end;

         when An_External_Tag_Attribute =>
            declare
               TSym : constant String := Ensure_Tag_Descriptor (Ctx, (if Is_Ty then Pfx_T else Get_Node (Pfx).Sem_Type));
               TP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tg");
               CS   : Unbounded_String;
               Len  : Unbounded_String;
            begin
               Pir_Emit.Emit_Inst (Ctx.E, TP & " = addr " & TSym);
               Emit_Call_Or_Invoke (Ctx, "@__ada_tag_external_tag", TP, "ptr", CS, Nounwind => True);
               Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", To_String (CS), "i32", Len, Nounwind => True);
               return Make_String_Slice_From_Buf (Ctx, To_String (CS), To_String (Len));
            end;

         -- ===================================================================
         -- 'Access, 'Unchecked_Access (Objects AND Subprograms!)
         -- ===================================================================
         when An_Access_Attribute | An_Unchecked_Access_Attribute =>
            declare
               Subp_Decl : Node_Id;
            begin
               if Is_Subp_Prefix (Pfx, Subp_Decl) then
                  -- Access-to-subprogram: fat pointer { thunk_ptr, sl_ptr }
                  declare
                     Info    : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Subp_Decl);
                     Thunk   : constant String := A95_CG_Expr.Call.Ensure_Subp_Thunk (Ctx, Subp_Decl);
                     Fat     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fat");
                     Fn_Addr : constant String := Pir_Emit.Next_Reg (Ctx.E, "fn");
                     P0      : constant String := Pir_Emit.Next_Reg (Ctx.E, "f0");
                     P1      : constant String := Pir_Emit.Next_Reg (Ctx.E, "f1");
                     SL_Reg  : Unbounded_String := To_Unbounded_String ("null");
                  begin
                     if Info.Needs_SL and then Node_Valid (Info.Parent_Subp) then
                        SL_Reg := To_Unbounded_String (Compute_Static_Link_For_Parent (Ctx, Info.Parent_Subp));
                     elsif Get_Node (Pfx).Expr_Kind = A_Selected_Component then
                        -- Check for protected object prefix P.Op'Access
                        declare
                           P1_T : constant Node_Id := Get_Node (Get_Node (Pfx).C1).Sem_Type;
                        begin
                           if Node_Valid (P1_T) and then Get_Type_Info (Ctx, P1_T).Kind = TK_Protected then
                              SL_Reg := Emit_LValue (Ctx, Get_Node (Pfx).C1).Reg;
                           end if;
                        end;
                     end if;

                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, Fat & " = alloca @AdaFatSubp, align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, Fn_Addr & " = addr " & Thunk);
                     Pir_Emit.Emit_Inst (Ctx.E, P0 & " = field_ptr @AdaFatSubp, " & Fat & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, P1 & " = field_ptr @AdaFatSubp, " & Fat & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & Fn_Addr & ", " & P0 & ", align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & To_String (SL_Reg) & ", " & P1 & ", align 8");

                     Res.Kind     := EK_Fat_Subp;
                     Res.Reg      := To_Unbounded_String (Fat);
                     Res.Ada_Type := Res_T;
                     Res.Pir_Type := To_Unbounded_String ("@AdaFatSubp");
                     Res.Align    := 8;
                     return Res;
                  end;
               else
                  -- Access-to-object: return address of aliased object (or descriptor for unconstrained array)
                  declare
                     LV    : constant Expr_Val := Emit_LValue (Ctx, Pfx);
                     Des_T : constant Node_Id := (if Node_Valid (Res_T) then Designated_Type (Res_T) else Nil_Node_Id);
                     DTI   : constant Type_Info := Get_Type_Info (Ctx, Des_T);
                  begin
                     if LV.Kind = EK_Slice and then DTI.Kind = TK_Unconstrained_Array then
                        declare
                           ND   : constant Natural := Positive'Max (1, LV.NDims);
                           DTy  : constant String := Get_Arr_Desc_Type (Ctx, ND);
                           Desc : constant String := Pir_Emit.Next_Reg (Ctx.E, "ad");
                        begin
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, Desc & " = alloca " & DTy & ", align 8");
                           A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                             (Ctx, Desc, To_String (LV.Reg), LV.First_Regs, LV.Last_Regs, ND);
                           Res.Kind     := EK_Scalar;
                           Res.Reg      := To_Unbounded_String (Desc);
                           Res.Ada_Type := Res_T;
                           Res.Pir_Type := To_Unbounded_String ("ptr");
                           Res.Align    := 8;
                           return Res;
                        end;
                     else
                        Res.Kind     := EK_Scalar;
                        Res.Reg      := LV.Reg;
                        Res.Ada_Type := Res_T;
                        Res.Pir_Type := To_Unbounded_String ("ptr");
                        Res.Align    := 8;
                        return Res;
                     end if;
                  end;
               end if;
            end;

         -- ===================================================================
         -- 'Address
         -- ===================================================================
         when An_Address_Attribute =>
            declare
               Subp_Decl : Node_Id;
               RP        : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Ptr_R     : Unbounded_String;
            begin
               if Is_Subp_Prefix (Pfx, Subp_Decl) then
                  if Is_Intrinsic_Generic_Inst (Subp_Decl) then
                     declare
                        Mng  : constant String := Mangle_Name (Ctx, Subp_Decl, "istub");
                        Sym  : constant String := (if Mng'Length > 0 and then Mng (Mng'First) = '@' then Mng else "@" & Mng);
                        A    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fa");
                     begin
                        if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
                           Pir_Emit.Add_Data_Decl (Ctx.E, Sym, Sym & " = data align 8 { i64 0 }");
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, A & " = addr " & Sym);
                        Ptr_R := To_Unbounded_String (A);
                     end;
                  else
                     declare
                        Info : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Subp_Decl);
                        A    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fa");
                     begin
                        Ensure_Extern_Subp (Ctx, Info);
                        Pir_Emit.Emit_Inst (Ctx.E, A & " = addr " & To_String (Info.Pir_Name));
                        Ptr_R := To_Unbounded_String (A);
                     end;
                  end if;
               else
                  Ptr_R := Emit_LValue (Ctx, Pfx).Reg;
                  if Length (Ptr_R) = 0 then
                     declare
                        Def  : constant Node_Id := Prefix_Def_Node (Pfx);
                        SymN : constant Node_Id := (if Node_Valid (Def) then Def else Node);
                        Mng  : constant String := Mangle_Name (Ctx, SymN, "astub");
                        Sym  : constant String := (if Mng'Length > 0 and then Mng (Mng'First) = '@' then Mng else "@" & Mng);
                        A    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fa");
                     begin
                        if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
                           Pir_Emit.Add_Data_Decl (Ctx.E, Sym, Sym & " = data align 8 { i64 0 }");
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, A & " = addr " & Sym);
                        Ptr_R := To_Unbounded_String (A);
                     end;
                  end if;
               end if;

               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Res_T;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := 8;
               if RP = "ptr" then
                  Res.Reg := Ptr_R;
               else
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Ptr_R), "ptr", RP, True));
               end if;
               return Res;
            end;

         -- ===================================================================
         -- 'Size, 'Alignment, 'Component_Size, 'Position, 'First_Bit, 'Last_Bit
         -- ===================================================================
         when A_Size_Attribute | An_Alignment_Attribute | A_Component_Size_Attribute
            | A_Max_Size_In_Storage_Elements_Attribute | A_Storage_Size_Attribute =>
            declare
               Target_N : constant Node_Id := (if Is_Ty then Pfx_T else Get_Node (Pfx).Sem_Type);
               TI       : constant Type_Info := Get_Type_Info (Ctx, Target_N);
               Val      : Integer_64 := 0;
               RP       : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               SI       : Sem_Info_Rec;
               Obj_SI   : Sem_Info_Rec;
            begin
               if Ctx.Sem /= null then
                  if not Is_Ty then
                     declare
                        Def  : constant Node_Id := Prefix_Def_Node (Pfx);
                        Decl : constant Node_Id := (if Node_Valid (Def) then Decl_Of_Def_Name (Def) else Nil_Node_Id);
                     begin
                        if Node_Valid (Def) and then Has_Sem (Def) then
                           Obj_SI := Get_Sem (Ctx.Sem.all, Def);
                        end if;
                        if Node_Valid (Decl) and then Has_Sem (Decl) then
                           declare
                              DSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Decl);
                           begin
                              if not Obj_SI.Has_Size and then DSI.Has_Size then
                                 Obj_SI.Has_Size  := True;
                                 Obj_SI.Size_Bits := DSI.Size_Bits;
                              end if;
                              if not Obj_SI.Has_Align and then DSI.Has_Align then
                                 Obj_SI.Has_Align   := True;
                                 Obj_SI.Align_Bytes := DSI.Align_Bytes;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
                  if Node_Valid (Target_N) and then Has_Sem (Target_N) then
                     SI := Get_Sem (Ctx.Sem.all, Target_N);
                  elsif Node_Valid (Target_N) and then Has_Sem (Full_Type_Decl (Target_N)) then
                     SI := Get_Sem (Ctx.Sem.all, Full_Type_Decl (Target_N));
                  end if;
               end if;

               case AK is
                  when A_Size_Attribute =>
                     declare
                        Has_Bf_Size : Boolean := False;
                        Bf_Bits     : Integer_64 := 0;
                     begin
                        if not Is_Ty and then not Obj_SI.Has_Size then
                           declare
                              Cur   : Node_Id := Pfx;
                              Depth : Natural := 0;
                           begin
                              while Node_Valid (Cur) and then Depth < 16 loop
                                 if Get_Node (Cur).Expr_Kind = A_Parenthesized_Expression
                                   and then Node_Valid (Get_Node (Cur).C1)
                                 then
                                    Cur := Get_Node (Cur).C1;
                                    Depth := Depth + 1;
                                 elsif Get_Node (Cur).Expr_Kind = A_Selected_Component
                                   and then Node_Valid (Get_Node (Cur).C1)
                                   and then Node_Valid (Get_Node (Cur).C2)
                                 then
                                    declare
                                       Rec_Raw : constant Node_Id := Get_Node (Get_Node (Cur).C1).Sem_Type;
                                       Rec_T   : constant Node_Id :=
                                         (if Node_Valid (Rec_Raw) then Full_Type_Decl (Rec_Raw) else Nil_Node_Id);
                                       FDef    : constant Node_Id := Get_Node (Get_Node (Cur).C2).Sem_Def;
                                    begin
                                       if Node_Valid (Rec_T) and then Node_Valid (FDef) then
                                          declare
                                             Dummy : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
                                             Key   : constant Unsigned_64 := Make_Pair_Key (Rec_T, FDef);
                                             FE    : Field_Entry;
                                          begin
                                             pragma Unreferenced (Dummy);
                                             if Ctx.Fields.Contains (Key) then
                                                FE := Ctx.Fields.Element (Key);
                                                if FE.Has_Explicit_Offset and then FE.Bit_Size > 0 then
                                                   Has_Bf_Size := True;
                                                   Bf_Bits     := Integer_64 (FE.Bit_Size);
                                                end if;
                                                exit;
                                             end if;
                                          end;
                                       end if;
                                       -- Could be Pkg.Renamed_Obj; unwrap if renaming
                                       declare
                                          CD  : constant Node_Id := Prefix_Def_Node (Cur);
                                          CDL : constant Node_Id := (if Node_Valid (CD) then Decl_Of_Def_Name (CD) else Nil_Node_Id);
                                       begin
                                          if Node_Valid (CDL)
                                            and then Get_Node (CDL).Decl_Kind = An_Object_Renaming_Declaration
                                            and then Node_Valid (Get_Node (CDL).C2)
                                          then
                                             Cur := Get_Node (CDL).C2;
                                             Depth := Depth + 1;
                                          else
                                             exit;
                                          end if;
                                       end;
                                    end;
                                 else
                                    declare
                                       CD  : constant Node_Id := Prefix_Def_Node (Cur);
                                       CDL : constant Node_Id := (if Node_Valid (CD) then Decl_Of_Def_Name (CD) else Nil_Node_Id);
                                    begin
                                       if Node_Valid (CDL)
                                         and then Get_Node (CDL).Decl_Kind = An_Object_Renaming_Declaration
                                         and then Node_Valid (Get_Node (CDL).C2)
                                       then
                                          Cur := Get_Node (CDL).C2;
                                          Depth := Depth + 1;
                                       else
                                          exit;
                                       end if;
                                    end;
                                 end if;
                              end loop;
                           end;
                        end if;

                        if Obj_SI.Has_Size then
                           Val := Obj_SI.Size_Bits;
                        elsif Has_Bf_Size then
                           Val := Bf_Bits;
                        elsif not Is_Ty
                          and then (TI.Kind = TK_Unconstrained_Array
                                    or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic))
                        then
                           -- Constrained array object of unconstrained type (e.g. S : String (1 .. 10))
                           declare
                              Arr    : constant Expr_Val := Eval_Array_Pfx (Ctx, Pfx);
                              ND     : constant Positive := Positive'Max (1, (if Arr.NDims > 0 then Arr.NDims else TI.NDims));
                              Elem_T : constant Node_Id := Array_Component_Type (Target_N);
                              Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                              Elem_Bits : constant Integer_64 :=
                                (if TI.Is_Bit_Packed then 1
                                 elsif SI.Has_Comp_Size and then SI.Comp_Size_Bits > 0 then SI.Comp_Size_Bits
                                 elsif TI.Comp_Stride > 0 then Integer_64 (TI.Comp_Stride) * 8
                                 else Integer_64 (Elem_Storage_Size (Elem_TI)) * 8);
                              Firsts : Str_Array;
                              Lasts  : Str_Array;
                              Tot_E  : Unbounded_String;
                              Tot_B  : Unbounded_String;
                              Bits64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "asz");
                           begin
                              for D in 1 .. ND loop
                                 A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Arr, D, Firsts (D), Lasts (D));
                              end loop;
                              A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, 1, Tot_E, Tot_B);
                              Pir_Emit.Emit_Inst (Ctx.E, Bits64 & " = mul.i64 " & To_String (Tot_E) & ", " & Pir_Emit.Img (Long_Long_Integer (Elem_Bits)));
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                              Res.Pir_Type := To_Unbounded_String (RP);
                              Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                              Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Bits64, "i64", RP, False));
                              return Res;
                           end;
                        elsif SI.Has_Size then
                           Val := SI.Size_Bits;
                        elsif TI.Kind = TK_Constrained_Array and then TI.Is_Bit_Packed and then TI.NDims > 0 then
                           declare
                              Total_Elems : Integer_64 := 1;
                              All_Static  : Boolean := True;
                           begin
                              for D in 1 .. TI.NDims loop
                                 if TI.Dims (D).Is_Static then
                                    if TI.Dims (D).Last >= TI.Dims (D).First then
                                       Total_Elems := Total_Elems * (TI.Dims (D).Last - TI.Dims (D).First + 1);
                                    else
                                       Total_Elems := 0;
                                    end if;
                                 else
                                    All_Static := False;
                                 end if;
                              end loop;
                              if All_Static then
                                 Val := Total_Elems;
                              else
                                 Val := Integer_64 (Elem_Storage_Size (TI)) * 8;
                              end if;
                           end;
                        else
                           Val := Integer_64 (Elem_Storage_Size (TI)) * 8;
                        end if;
                     end;
                  when An_Alignment_Attribute =>
                     if Obj_SI.Has_Align then
                        Val := Obj_SI.Align_Bytes;
                     elsif SI.Has_Align then
                        Val := SI.Align_Bytes;
                     else
                        Val := Integer_64 (Elem_Storage_Align (TI));
                     end if;
                  when A_Component_Size_Attribute =>
                     if SI.Has_Comp_Size then
                        Val := SI.Comp_Size_Bits;
                     elsif TI.Is_Bit_Packed then
                        Val := 1;
                     elsif TI.Comp_Stride > 0 then
                        Val := Integer_64 (TI.Comp_Stride) * 8;
                     elsif Node_Valid (TI.Elem_Type) then
                        Val := Integer_64 (Elem_Storage_Size (Get_Type_Info (Ctx, TI.Elem_Type))) * 8;
                     else
                        Val := 8;
                     end if;
                  when A_Max_Size_In_Storage_Elements_Attribute =>
                     Val := Integer_64 (Natural'Max (1, Elem_Storage_Size (TI)));
                  when A_Storage_Size_Attribute =>
                     if SI.Has_Storage_Sz and then Node_Valid (SI.Storage_Sz_Expr) then
                        declare
                           SSI : constant A95_Sem.Sem_Info_Rec := A95_Sem.Get_Sem (Ctx.Sem.all, SI.Storage_Sz_Expr);
                        begin
                           if SSI.Has_Static_Val and then SSI.Static_Val.Kind = A95_Univ.SV_Int
                             and then A95_Univ.Fits_I64 (SSI.Static_Val.Int_Val)
                           then
                              Val := A95_Univ.To_I64 (SSI.Static_Val.Int_Val);
                           else
                              declare
                                 SV : constant Expr_Val := Emit_Expr (Ctx, SI.Storage_Sz_Expr);
                              begin
                                 Res.Kind     := EK_Scalar;
                                 Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                                 Res.Pir_Type := To_Unbounded_String (RP);
                                 Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                                 Res.Reg      := To_Unbounded_String
                                   (Emit_Int_Convert (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), RP, False));
                                 return Res;
                              end;
                           end if;
                        end;
                     else
                        Val := 65536;
                     end if;
                  when others =>
                     null;
               end case;

               Res.Kind     := EK_Scalar;
               Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "sz"));
               return Res;
            end;

         when A_Position_Attribute | A_First_Bit_Attribute | A_Last_Bit_Attribute =>
            declare
               RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Val : Integer_64 := 0;
            begin
               if Get_Node (Pfx).Expr_Kind = A_Selected_Component then
                  declare
                     Rec_T : constant Node_Id := Full_Type_Decl (Get_Node (Get_Node (Pfx).C1).Sem_Type);
                     FDef  : constant Node_Id := Get_Node (Get_Node (Pfx).C2).Sem_Def;
                     Dummy : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
                     Key   : constant Unsigned_64 := Make_Pair_Key (Rec_T, FDef);
                     FE    : Field_Entry;
                  begin
                     pragma Unreferenced (Dummy);
                     if Ctx.Fields.Contains (Key) then
                        FE := Ctx.Fields.Element (Key);
                        case AK is
                           when A_Position_Attribute =>
                              Val := Integer_64 (FE.Byte_Offset);
                           when A_First_Bit_Attribute =>
                              Val := Integer_64 (FE.Bit_Offset);
                           when A_Last_Bit_Attribute =>
                              Val := Integer_64 (FE.Bit_Offset + Natural'Max (1, FE.Bit_Size) - 1);
                           when others =>
                              null;
                        end case;
                     end if;
                  end;
               end if;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "bp"));
               return Res;
            end;

         -- ===================================================================
         -- Floating-Point Rounding & IEEE Attributes
         -- ===================================================================
         when A_Floor_Attribute | A_Ceiling_Attribute | A_Truncation_Attribute
            | A_Rounding_Attribute | An_Unbiased_Rounding_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := (if DTI.Is_Float then To_String (DTI.Pir_Type) else "f64");
               AV  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               F64 : Unbounded_String := AV.Reg;
               Fn  : constant String :=
                 (case AK is
                     when A_Floor_Attribute              => "@__ada_f64_floor",
                     when A_Ceiling_Attribute            => "@__ada_f64_ceil",
                     when A_Truncation_Attribute         => "@__ada_f64_trunc",
                     when An_Unbiased_Rounding_Attribute => "@__ada_f64_rint",
                     when others                         => "@__ada_f64_round");
               Out64 : Unbounded_String;
            begin
               if To_String (AV.Pir_Type) = "f32" then
                  declare
                     E64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fe");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, E64 & " = fpext.f64 " & To_String (AV.Reg));
                     F64 := To_Unbounded_String (E64);
                  end;
               end if;
               Emit_Call_Or_Invoke (Ctx, Fn, To_String (F64), "f64", Out64, Nounwind => True);
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := (if PT = "f32" then 4 else 8);
               if PT = "f32" then
                  declare
                     F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (Out64));
                     Res.Reg := To_Unbounded_String (F32);
                  end;
               else
                  Res.Reg := Out64;
               end if;
               return Res;
            end;

         when A_Round_Attribute =>
            -- Decimal fixed-point S'Round(X): round away from zero to nearest multiple of S'Delta
            declare
               DT    : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI   : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT    : constant String := To_String (DTI.Pir_Type);
               AV    : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1));
               X64   : constant String := Emit_Typed_Scalar_Convert
                 (Ctx, To_String (AV.Reg), AV.Ada_Type, To_String (AV.Pir_Type),
                  (if Ctx.Sem /= null then Ctx.Sem.Std.Long_Float_Decl else Nil_Node_Id), "f64", False);
               Inv_C : constant String := Emit_Float_Const (Ctx, 1.0 / Attr_Fixed_Small_F64 (Ctx, DT), "f64", "rism");
               Sc    : constant String := Pir_Emit.Next_Reg (Ctx.E, "rsc");
               LoC   : constant String := Emit_Int_Const (Ctx, Integer_64'First, "i64", "rlo");
               HiC   : constant String := Emit_Int_Const (Ctx, Integer_64'Last, "i64", "rhi");
               Chk   : constant String := Emit_Int_Const (Ctx, (if Ctx.Enable_Checks then 1 else 0), "i32", "rck");
               R64   : Unbounded_String;
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & X64 & ", " & Inv_C);
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round", Sc & ", " & LoC & ", " & HiC & ", " & Chk, "i64", R64);
               declare
                  Narrow : constant String := Emit_Int_Convert (Ctx, To_String (R64), "i64", PT, False);
               begin
                  Emit_Range_Check (Ctx, Narrow, PT, DT);
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := DT;
                  Res.Pir_Type := To_Unbounded_String (PT);
                  Res.Align    := DTI.Align;
                  Res.Reg      := To_Unbounded_String (Narrow);
                  return Res;
               end;
            end;

         when A_Remainder_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := (if DTI.Is_Float then To_String (DTI.Pir_Type) else "f64");
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               VY  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2), DT);
               X64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), Nil_Node_Id, "f64", False);
               Y64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VY.Reg), VY.Ada_Type, To_String (VY.Pir_Type), Nil_Node_Id, "f64", False);
               Out64 : Unbounded_String;
            begin
               if Ctx.Enable_Checks then
                  declare
                     Z   : constant String := Emit_Float_Const (Ctx, 0.0, "f64", "rz");
                     IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "rdz");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = fcmp_oeq.f64 " & Y64 & ", " & Z);
                     Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                  end;
               end if;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_remainder", X64 & ", " & Y64, "f64", Out64, Nounwind => True);
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := (if PT = "f32" then 4 else 8);
               if PT = "f32" then
                  declare
                     F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (Out64));
                     Res.Reg := To_Unbounded_String (F32);
                  end;
               else
                  Res.Reg := Out64;
               end if;
               return Res;
            end;

         when A_Copy_Sign_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := (if DTI.Is_Float then To_String (DTI.Pir_Type) else "f64");
               VV  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               VS  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2), DT);
               X64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VV.Reg), VV.Ada_Type, To_String (VV.Pir_Type), Nil_Node_Id, "f64", False);
               Y64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VS.Reg), VS.Ada_Type, To_String (VS.Pir_Type), Nil_Node_Id, "f64", False);
               Out64 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_copysign", X64 & ", " & Y64, "f64", Out64, Nounwind => True);
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := (if PT = "f32" then 4 else 8);
               if PT = "f32" then
                  declare
                     F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (Out64));
                     Res.Reg := To_Unbounded_String (F32);
                  end;
               else
                  Res.Reg := Out64;
               end if;
               return Res;
            end;

         when An_Exponent_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               X64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), Nil_Node_Id, "f64", False);
               RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
               R32 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_frexp_exp", X64, "i32", R32, Nounwind => True);
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R32), "i32", RP, False));
               return Res;
            end;

         when A_Fraction_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := (if DTI.Is_Float then To_String (DTI.Pir_Type) else "f64");
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               X64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), Nil_Node_Id, "f64", False);
               Out64 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_frexp_frac", X64, "f64", Out64, Nounwind => True);
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := (if PT = "f32" then 4 else 8);
               if PT = "f32" then
                  declare
                     F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (Out64));
                     Res.Reg := To_Unbounded_String (F32);
                  end;
               else
                  Res.Reg := Out64;
               end if;
               return Res;
            end;

         when A_Scaling_Attribute | A_Leading_Part_Attribute | A_Compose_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := (if DTI.Is_Float then To_String (DTI.Pir_Type) else "f64");
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               VN  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2));
               X64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), Nil_Node_Id, "f64", False);
               N32 : constant String := Emit_Int_Convert (Ctx, To_String (VN.Reg), To_String (VN.Pir_Type), "i32", False);
               Out64 : Unbounded_String;
            begin
               if AK = A_Scaling_Attribute then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_ldexp", X64 & ", " & N32, "f64", Out64, Nounwind => True);
               elsif AK = A_Leading_Part_Attribute then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_leading_part", X64 & ", " & N32, "f64", Out64, Nounwind => True);
               else
                  -- Compose(F, E) = ldexp(frexp_frac(F), E)
                  declare
                     Frac : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_f64_frexp_frac", X64, "f64", Frac, Nounwind => True);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_f64_ldexp", To_String (Frac) & ", " & N32, "f64", Out64, Nounwind => True);
                  end;
               end if;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := (if PT = "f32" then 4 else 8);
               if PT = "f32" then
                  declare
                     F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (Out64));
                     Res.Reg := To_Unbounded_String (F32);
                  end;
               else
                  Res.Reg := Out64;
               end if;
               return Res;
            end;

         when An_Adjacent_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := (if DTI.Is_Float then To_String (DTI.Pir_Type) else "f64");
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               VT  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2), DT);
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := (if PT = "f32" then 4 else 8);
               if PT = "f32" then
                  -- Exact IEEE-754 f32 Adjacent(X, Towards) at bit level
                  declare
                     XF     : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), DT, "f32", False);
                     TF     : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VT.Reg), VT.Ada_Type, To_String (VT.Pir_Type), DT, "f32", False);
                     ZeroF  : constant String := Emit_Float_Const (Ctx, 0.0, "f32", "az");
                     IsEq   : constant String := Pir_Emit.Next_Reg (Ctx.E, "aeq");
                     IsZ    : constant String := Pir_Emit.Next_Reg (Ctx.E, "aisz");
                     TPos   : constant String := Pir_Emit.Next_Reg (Ctx.E, "atpos");
                     ZPos   : constant String := Emit_Int_Const (Ctx, 1, "i32", "azp");
                     ZNeg   : constant String := Emit_Int_Const (Ctx, -2_147_483_647, "i32", "azn");
                     ZSub   : constant String := Pir_Emit.Next_Reg (Ctx.E, "azsub");
                     B      : constant String := Pir_Emit.Next_Reg (Ctx.E, "ab");
                     IsNeg  : constant String := Pir_Emit.Next_Reg (Ctx.E, "aneg");
                     LtT    : constant String := Pir_Emit.Next_Reg (Ctx.E, "altt");
                     DoInc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ainc");
                     B_Inc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "abi");
                     B_Dec  : constant String := Pir_Emit.Next_Reg (Ctx.E, "abd");
                     Step   : constant String := Pir_Emit.Next_Reg (Ctx.E, "abst");
                     NonEqI : constant String := Pir_Emit.Next_Reg (Ctx.E, "anei");
                     FinI   : constant String := Pir_Emit.Next_Reg (Ctx.E, "afi");
                     FinF   : constant String := Pir_Emit.Next_Reg (Ctx.E, "af");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, IsEq   & " = fcmp_oeq.f32 " & XF & ", " & TF);
                     Pir_Emit.Emit_Inst (Ctx.E, IsZ    & " = fcmp_oeq.f32 " & XF & ", " & ZeroF);
                     Pir_Emit.Emit_Inst (Ctx.E, TPos   & " = fcmp_ogt.f32 " & TF & ", " & ZeroF);
                     Pir_Emit.Emit_Inst (Ctx.E, ZSub   & " = select.i32 " & TPos & ", " & ZPos & ", " & ZNeg);
                     Pir_Emit.Emit_Inst (Ctx.E, B      & " = bitcast.i32 " & XF);
                     Pir_Emit.Emit_Inst (Ctx.E, IsNeg  & " = cmp_lt_s.i32 " & B & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, LtT    & " = fcmp_olt.f32 " & XF & ", " & TF);
                     Pir_Emit.Emit_Inst (Ctx.E, DoInc  & " = xor.i8 " & LtT & ", " & IsNeg);
                     Pir_Emit.Emit_Inst (Ctx.E, B_Inc  & " = add.i32 " & B & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, B_Dec  & " = sub.i32 " & B & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Step   & " = select.i32 " & DoInc & ", " & B_Inc & ", " & B_Dec);
                     Pir_Emit.Emit_Inst (Ctx.E, NonEqI & " = select.i32 " & IsZ & ", " & ZSub & ", " & Step);
                     Pir_Emit.Emit_Inst (Ctx.E, FinI   & " = select.i32 " & IsEq & ", " & B & ", " & NonEqI);
                     Pir_Emit.Emit_Inst (Ctx.E, FinF   & " = bitcast.f32 " & FinI);
                     Res.Reg := To_Unbounded_String (FinF);
                  end;
               else
                  declare
                     X64   : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), Nil_Node_Id, "f64", False);
                     T64   : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VT.Reg), VT.Ada_Type, To_String (VT.Pir_Type), Nil_Node_Id, "f64", False);
                     Out64 : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_f64_nextafter", X64 & ", " & T64, "f64", Out64, Nounwind => True);
                     Res.Reg := Out64;
                  end;
               end if;
               return Res;
            end;

         when A_Machine_Attribute | A_Model_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := (if DTI.Is_Float then To_String (DTI.Pir_Type) else "f64");
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               CV  : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), DT, PT, False);
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := (if PT = "f32" then 4 else 8);
               Res.Reg      := To_Unbounded_String (CV);
               return Res;
            end;

         when A_Digits_Attribute | A_Scale_Attribute | A_Fore_Attribute | An_Aft_Attribute
            | A_Machine_Radix_Attribute | A_Machine_Mantissa_Attribute
            | A_Machine_Emin_Attribute | A_Machine_Emax_Attribute
            | A_Model_Mantissa_Attribute | A_Model_Emin_Attribute =>
            declare
               DT  : constant Node_Id := (if Is_Ty then Pfx_T else Get_Node (Pfx).Sem_Type);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               Is_F32 : constant Boolean := To_String (DTI.Pir_Type) = "f32";
               SI     : Sem_Info_Rec;
               Sub_SI : Sem_Info_Rec;
               Val    : Integer_64 := 0;
               RP     : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
            begin
               if Ctx.Sem /= null and then Node_Valid (DT) then
                  SI := Find_Real_Sem (Ctx, DT);
                  if Has_Sem (DT) then
                     Sub_SI := Get_Sem (Ctx.Sem.all, DT);
                  end if;
               end if;
               case AK is
                  when A_Digits_Attribute =>
                     if Is_Base_Pfx and then Node_Valid (DT) then
                        declare
                           Root_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (DT));
                           Root_SI : constant Sem_Info_Rec :=
                             (if Ctx.Sem /= null and then Node_Valid (Root_T) and then Has_Sem (Root_T)
                              then Get_Sem (Ctx.Sem.all, Root_T)
                              else (others => <>));
                        begin
                           if Root_SI.Digits_Val > 0 then
                              Val := Integer_64 (Root_SI.Digits_Val);
                           elsif SI.Digits_Val > 0 then
                              Val := Integer_64 (SI.Digits_Val);
                           else
                              Val := (if Is_F32 then 6 else 15);
                           end if;
                        end;
                     elsif Sub_SI.Digits_Val > 0 then
                        Val := Integer_64 (Sub_SI.Digits_Val);
                     elsif SI.Digits_Val > 0 then
                        Val := Integer_64 (SI.Digits_Val);
                     else
                        Val := (if Is_F32 then 6 else 15);
                     end if;
                  when A_Scale_Attribute =>
                     Val := Integer_64 (if Sub_SI.Scale_Val /= 0 then Sub_SI.Scale_Val else SI.Scale_Val);
                  when A_Fore_Attribute =>
                     Val := 2;
                  when An_Aft_Attribute =>
                     Val := Integer_64 (Attr_Fixed_Aft (Ctx, DT));
                  when A_Machine_Radix_Attribute =>
                     Val := 2;
                  when A_Machine_Mantissa_Attribute | A_Model_Mantissa_Attribute =>
                     Val := (if Is_F32 then 24 else 53);
                  when A_Machine_Emin_Attribute | A_Model_Emin_Attribute =>
                     Val := (if Is_F32 then -125 else -1021);
                  when A_Machine_Emax_Attribute =>
                     Val := (if Is_F32 then 128 else 1024);
                  when others =>
                     null;
               end case;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "ma"));
               return Res;
            end;

         when A_Delta_Attribute | A_Small_Attribute | A_Model_Small_Attribute | A_Model_Epsilon_Attribute =>
            declare
               DT     : constant Node_Id := (if Is_Ty then Pfx_T else Get_Node (Pfx).Sem_Type);
               Def_UR : constant A95_Univ.Univ_Real :=
                 A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
            begin
               if Ctx.Sem /= null and then Node_Valid (DT) then
                  declare
                     SI     : Sem_Info_Rec;
                     Sub_SI : Sem_Info_Rec;
                  begin
                     SI := Find_Real_Sem (Ctx, DT);
                     if Has_Sem (DT) then
                        Sub_SI := Get_Sem (Ctx.Sem.all, DT);
                     end if;
                     if AK = A_Delta_Attribute then
                        if Sub_SI.Has_Delta then
                           return Emit_Real_Attr_Val (Ctx, Sub_SI.Delta_Val, Res_T, Target_Type, "rf");
                        elsif SI.Has_Delta then
                           return Emit_Real_Attr_Val (Ctx, SI.Delta_Val, Res_T, Target_Type, "rf");
                        end if;
                     elsif AK = A_Small_Attribute then
                        if Is_Floating_Point (DT) then
                           declare
                              use A95_Univ;
                              Is_F32 : constant Boolean := (To_String (Get_Type_Info (Ctx, DT).Pir_Type) = "f32");
                              Digs   : constant Positive :=
                                (if Sub_SI.Digits_Val > 0 then Sub_SI.Digits_Val
                                 elsif SI.Digits_Val > 0 then SI.Digits_Val
                                 elsif Is_F32 then 6
                                 else 15);
                              Ten_D  : constant Big_Int := From_I64 (10) ** Digs;
                              M_Bits : Positive := 1;
                              B_Mant : Positive;
                           begin
                              while (From_I64 (2) ** M_Bits) <= Ten_D loop
                                 M_Bits := M_Bits + 1;
                              end loop;
                              B_Mant := M_Bits + 1;
                              return Emit_Real_Attr_Val
                                (Ctx, Make_Real (One, From_I64 (2) ** (4 * B_Mant + 1)),
                                 Res_T, Target_Type, "rf");
                           end;
                        elsif Sub_SI.Has_Small then
                           return Emit_Real_Attr_Val (Ctx, Sub_SI.Small_Val, Res_T, Target_Type, "rf");
                        elsif SI.Has_Small then
                           return Emit_Real_Attr_Val (Ctx, SI.Small_Val, Res_T, Target_Type, "rf");
                        elsif SI.Has_Delta then
                           return Emit_Real_Attr_Val (Ctx, SI.Delta_Val, Res_T, Target_Type, "rf");
                        end if;
                     elsif AK = A_Model_Epsilon_Attribute then
                        return Emit_F64_Attr_Val
                          (Ctx,
                           (if To_String (Get_Type_Info (Ctx, DT).Pir_Type) = "f32"
                            then 1.1920928955078125E-07
                            else 2.2204460492503131E-16),
                           Res_T, Target_Type, "rf");
                     elsif AK = A_Model_Small_Attribute then
                        return Emit_F64_Attr_Val
                          (Ctx,
                           (if To_String (Get_Type_Info (Ctx, DT).Pir_Type) = "f32"
                            then 1.1754943508222875E-38
                            else 2.2250738585072014E-308),
                           Res_T, Target_Type, "rf");
                     end if;
                  end;
               end if;
               return Emit_Real_Attr_Val (Ctx, Def_UR, Res_T, Target_Type, "rf");
            end;

         when A_Machine_Rounds_Attribute | A_Machine_Overflows_Attribute
            | A_Signed_Zeros_Attribute | A_Denorm_Attribute | A_Definite_Attribute =>
            declare
               Eff_T : constant Node_Id := (if Is_Ty then Pfx_T else Get_Node (Pfx).Sem_Type);
               BVal  : constant Integer_64 :=
                 (case AK is
                     when A_Machine_Overflows_Attribute => 0,
                     when A_Machine_Rounds_Attribute =>
                        (if Node_Valid (Eff_T) and then Is_Fixed_Point (Eff_T) then 0 else 1),
                     when A_Definite_Attribute =>
                        (if Is_Ty and then Is_Indefinite (Pfx_T) then 0 else 1),
                     when others => 1);
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Bool_T;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Align    := 1;
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, BVal, "i8", "mb"));
               return Res;
            end;

         when A_Valid_Attribute =>
            declare
               XV  : constant Expr_Val := Emit_Expr (Ctx, Pfx);
               XTI : constant Type_Info := Get_Type_Info (Ctx, XV.Ada_Type);
               BTy : Unbounded_String;
               Lo  : Unbounded_String;
               Hi  : Unbounded_String;
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Bool_T;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Align    := 1;
               if XTI.Kind /= TK_Scalar or else To_String (XV.Pir_Type) = "ptr" then
                  Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "v1"));
                  return Res;
               end if;
               Emit_Type_Bounds (Ctx, XV.Ada_Type, BTy, Lo, Hi);
               if Length (Lo) = 0 or else Length (Hi) = 0 then
                  Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "v1"));
                  return Res;
               end if;
               declare
                  PT : constant String := To_String (BTy);
                  C1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "vl");
                  C2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "vh");
                  Ok : constant String := Pir_Emit.Next_Reg (Ctx.E, "vo");
               begin
                  if XTI.Is_Float then
                     Pir_Emit.Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PT & " " & To_String (XV.Reg) & ", " & To_String (Lo));
                     Pir_Emit.Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PT & " " & To_String (XV.Reg) & ", " & To_String (Hi));
                  else
                     declare
                        Sfx : constant String := (if XTI.Is_Unsigned then "_u." else "_s.");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_ge" & Sfx & PT & " " & To_String (XV.Reg) & ", " & To_String (Lo));
                        Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_le" & Sfx & PT & " " & To_String (XV.Reg) & ", " & To_String (Hi));
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, Ok & " = and.i8 " & C1 & ", " & C2);
                  Res.Reg := To_Unbounded_String (Ok);
                  return Res;
               end;
            end;

         -- ===================================================================
         -- Concurrency, Exception, and Record Attributes
         -- ===================================================================
         when A_Callable_Attribute | A_Terminated_Attribute =>
            declare
               TV     : constant Expr_Val := Emit_Expr (Ctx, Pfx);
               Task_R : Unbounded_String  := TV.Reg;
               Fn     : constant String   :=
                 (if AK = A_Callable_Attribute then "@__ada_task_callable" else "@__ada_task_terminated");
               R32    : Unbounded_String;
               B      : constant String   := Pir_Emit.Next_Reg (Ctx.E, "tb");
            begin
               -- Implicit dereference for access-to-task prefixes (RM 4.1(9))
               if Length (Task_R) > 0
                 and then Node_Valid (TV.Ada_Type)
                 and then Is_Access (TV.Ada_Type)
               then
                  Emit_Null_Check (Ctx, To_String (Task_R));
                  declare
                     LD : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcb");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, LD & " = load.ptr " & To_String (Task_R) & ", align 8");
                     Task_R := To_Unbounded_String (LD);
                  end;
               end if;
               -- Current task instance fallback (e.g. private/derived task type T'Callable inside task body T)
               if Length (Task_R) = 0 then
                  if Length (Ctx.Cur_Task_Reg) > 0 then
                     Task_R := Ctx.Cur_Task_Reg;
                  else
                     Task_R := To_Unbounded_String ("null");
                  end if;
               end if;
               Emit_Call_Or_Invoke (Ctx, Fn, To_String (Task_R), "i32", R32, Nounwind => True);
               Pir_Emit.Emit_Inst (Ctx.E, B & " = cmp_ne.i32 " & To_String (R32) & ", 0");
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Bool_T;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Align    := 1;
               Res.Reg      := To_Unbounded_String (B);
               return Res;
            end;

         when A_Count_Attribute =>
            declare
               RP   : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
               EDef : Node_Id := Prefix_Def_Node (Pfx);
               Idx_Reg : Unbounded_String := To_Unbounded_String ("0");
               Call_R  : Unbounded_String;
            begin
               -- Handle entry family E(I)'Count
               if Get_Node (Pfx).Expr_Kind = An_Indexed_Component then
                  EDef := Prefix_Def_Node (Get_Node (Pfx).C1);
                  if List_Length (Get_Node (Pfx).L1) >= 1 then
                     declare
                        IV : constant Expr_Val := Emit_Expr (Ctx, List_Item (Get_Node (Pfx).L1, 1));
                     begin
                        Idx_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), "i32", False));
                     end;
                  end if;
               end if;

               declare
                  EDecl : constant Node_Id := (if Node_Valid (EDef) then Decl_Of_Def_Name (EDef) else Nil_Node_Id);
               begin
                  if Node_Valid (EDecl) and then Ctx.Entries.Contains (EDecl) then
                     declare
                        EI : constant Entry_CG_Info := Ctx.Entries.Element (EDecl);
                        Final_Idx : Unbounded_String;
                     begin
                        if EI.Is_Family then
                           declare
                              Base_C : constant String := Emit_Int_Const (Ctx, Integer_64 (EI.Base_Idx) - EI.Fam_Lo, "i32", "eb");
                              Sum    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ei");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Sum & " = add.i32 " & To_String (Idx_Reg) & ", " & Base_C);
                              Final_Idx := To_Unbounded_String (Sum);
                           end;
                        else
                           Final_Idx := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (EI.Base_Idx), "i32", "ei"));
                        end if;

                        if EI.Is_Protected and then Length (Ctx.Cur_Prot_Reg) > 0 then
                           declare
                              Hdr : constant String := Pir_Emit.Next_Reg (Ctx.E, "ph");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Hdr & " = load.ptr " & To_String (Ctx.Cur_Prot_Reg) & ", align 8");
                              Emit_Call_Or_Invoke (Ctx, "@__ada_prot_entry_count", Hdr & ", " & To_String (Final_Idx), "i32", Call_R, Nounwind => True);
                           end;
                        elsif Length (Ctx.Cur_Task_Reg) > 0 then
                           Emit_Call_Or_Invoke (Ctx, "@__ada_entry_count", To_String (Ctx.Cur_Task_Reg) & ", " & To_String (Final_Idx), "i32", Call_R, Nounwind => True);
                        else
                           Call_R := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i32", "z"));
                        end if;
                     end;
                  else
                     Call_R := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i32", "z"));
                  end if;
               end;

               Res.Kind     := EK_Scalar;
               Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Call_R), "i32", RP, False));
               return Res;
            end;

         when An_Identity_Attribute =>
            declare
               RP       : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Exc_Decl : Node_Id;
               Ptr_R    : Unbounded_String;
            begin
               if Is_Exception_Prefix (Pfx, Exc_Decl) then
                  declare
                     TSym : constant String := Get_Exc_Tag (Ctx, Exc_Decl);
                     A    : constant String := Pir_Emit.Next_Reg (Ctx.E, "eid");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, A & " = addr " & TSym);
                     Ptr_R := To_Unbounded_String (A);
                  end;
               else
                  -- Task'Identity
                  Ptr_R := Emit_Expr (Ctx, Pfx).Reg;
               end if;

               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Res_T;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := 8;
               if RP = "ptr" then
                  Res.Reg := Ptr_R;
               else
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Ptr_R), "ptr", RP, True));
               end if;
               return Res;
            end;

         when A_Constrained_Attribute =>
            declare
               Cur          : Node_Id := Pfx;
               Via_Renaming : Boolean := False;
               Depth        : Natural := 0;
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Bool_T;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Align    := 1;

               -- Unwrap parentheses, object renamings, and unconstrained view conversions
               while Node_Valid (Cur) and then Depth < 16 loop
                  declare
                     CR : constant Node_Rec := Get_Node (Cur);
                  begin
                     if CR.Expr_Kind = A_Parenthesized_Expression and then Node_Valid (CR.C1) then
                        Cur := CR.C1;
                        Depth := Depth + 1;
                     elsif CR.Expr_Kind = An_Explicit_Dereference then
                        -- Designated object of access value is always constrained (RM 3.7.2(3));
                        -- if directly evaluated (not via an already-elaborated renaming), check null.
                        if not Via_Renaming and then Node_Valid (CR.C1) then
                           declare
                              Acc_V : constant Expr_Val := Emit_Expr (Ctx, CR.C1);
                           begin
                              Emit_Null_Check (Ctx, To_String (Acc_V.Reg));
                           end;
                        end if;
                        Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "cn"));
                        return Res;
                     elsif CR.Expr_Kind in A_Function_Call | A_Qualified_Expression
                       | A_Record_Aggregate | An_Extension_Aggregate
                     then
                        if not Via_Renaming then
                           declare
                              Dummy_V : constant Expr_Val := Emit_Expr (Ctx, Cur);
                           begin
                              pragma Unreferenced (Dummy_V);
                           end;
                        end if;
                        Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "cn"));
                        return Res;
                     elsif CR.Expr_Kind = A_Type_Conversion then
                        declare
                           Conv_T : constant Node_Id := CR.Sem_Type;
                        begin
                           if Node_Valid (Conv_T) and then not Is_Unconstrained (Conv_T) then
                              Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "cn"));
                              return Res;
                           elsif Node_Valid (CR.C2) then
                              Cur := CR.C2;
                              Depth := Depth + 1;
                           else
                              exit;
                           end if;
                        end;
                     else
                        declare
                           CD  : constant Node_Id := Prefix_Def_Node (Cur);
                           CDL : constant Node_Id := (if Node_Valid (CD) then Decl_Of_Def_Name (CD) else Nil_Node_Id);
                        begin
                           if Node_Valid (CDL) then
                              declare
                                 DR : constant Node_Rec := Get_Node (CDL);
                              begin
                                 if DR.Decl_Kind = An_Object_Renaming_Declaration
                                   and then Node_Valid (DR.C2)
                                 then
                                    -- Object renaming inherits constrainedness of renamed object (RM 3.7.2(3), 8.5.1)
                                    Cur := DR.C2;
                                    Via_Renaming := True;
                                    Depth := Depth + 1;
                                 elsif DR.Decl_Kind in A_Function_Declaration
                                                     | A_Function_Body_Declaration
                                                     | A_Function_Renaming_Declaration
                                                     | A_Function_Instantiation
                                                     | A_Function_Body_Stub
                                                     | A_Formal_Function_Declaration
                                 then
                                    if not Via_Renaming then
                                       declare
                                          Dummy_V : constant Expr_Val := Emit_Expr (Ctx, Cur);
                                       begin
                                          pragma Unreferenced (Dummy_V);
                                       end;
                                    end if;
                                    Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "cn"));
                                    return Res;
                                 else
                                    exit;
                                 end if;
                              end;
                           else
                              exit;
                           end if;
                        end;
                     end if;
                  end;
               end loop;

               declare
                  Def  : constant Node_Id := Prefix_Def_Node (Cur);
                  Decl : constant Node_Id := (if Node_Valid (Def) then Decl_Of_Def_Name (Def) else Nil_Node_Id);
               begin
                  if Node_Valid (Def) and then Ctx.Vars.Contains (Def)
                    and then Length (Ctx.Vars.Element (Def).Constrained_Reg) > 0
                  then
                     Res.Reg := Ctx.Vars.Element (Def).Constrained_Reg;
                  elsif Node_Valid (Decl) and then Ctx.Vars.Contains (Decl)
                    and then Length (Ctx.Vars.Element (Decl).Constrained_Reg) > 0
                  then
                     Res.Reg := Ctx.Vars.Element (Decl).Constrained_Reg;
                  elsif (Node_Valid (Def) and then Ctx.Vars.Contains (Def) and then Ctx.Vars.Element (Def).Is_Constrained)
                    or else (Node_Valid (Decl) and then Ctx.Vars.Contains (Decl) and then Ctx.Vars.Element (Decl).Is_Constrained)
                  then
                     Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "cn"));
                  else
                     declare
                        Is_C : Boolean := False;
                        OT   : constant Node_Id := Get_Node (Cur).Sem_Type;
                     begin
                        if Node_Valid (Decl) then
                           declare
                              DR : constant Node_Rec := Get_Node (Decl);
                           begin
                              if DR.Is_Constant
                                or else DR.Is_Constrained_Obj
                                or else DR.Decl_Kind in A_Constant_Declaration | A_Deferred_Constant_Declaration
                                or else (DR.Decl_Kind = A_Parameter_Specification
                                         and then DR.Mode_Kind in An_In_Mode | A_Default_In_Mode)
                              then
                                 Is_C := True;
                              elsif Node_Valid (DR.C1)
                                and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (DR.C1).C2)
                              then
                                 Is_C := True;
                              elsif DR.Decl_Kind = A_Component_Declaration
                                and then Node_Valid (DR.C1)
                                and then Get_Node (DR.C1).Def_Kind = A_Component_Definition
                                and then Node_Valid (Get_Node (DR.C1).C1)
                                and then Get_Node (Get_Node (DR.C1).C1).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (Get_Node (DR.C1).C1).C2)
                              then
                                 Is_C := True;
                              end if;
                           end;
                        end if;
                        if not Is_C and then ((not Node_Valid (OT)) or else not Is_Unconstrained (OT)) then
                           Is_C := True;
                        end if;
                        Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, (if Is_C then 1 else 0), "i8", "cn"));
                     end;
                  end if;
               end;
               return Res;
            end;

         -- ===================================================================
         -- T'Input (Stream)
         -- ===================================================================
         when An_Input_Attribute =>
            declare
               DT         : constant Node_Id := (if Is_Ty then Pfx_T else Res_T);
               DTI        : constant Type_Info := Get_Type_Info (Ctx, DT);
               Stream_Arg : constant Node_Id := Attr_Arg_Expr (Args, 1);
            begin
               -- Check user stream override first
               if Ctx.Sem /= null and then Node_Valid (DT) and then Has_Sem (Full_Type_Decl (DT)) then
                  declare
                     SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Full_Type_Decl (DT));
                  begin
                     if Node_Valid (SI.Stream_Input) then
                        declare
                           Info   : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, SI.Stream_Input);
                           SV     : constant Expr_Val := Emit_Expr (Ctx, Stream_Arg);
                           Call_R : Unbounded_String;
                        begin
                           Ensure_Extern_Subp (Ctx, Info);
                           if Info.Ret_Composite then
                              declare
                                 Buf : constant String := Pir_Emit.Next_Reg (Ctx.E, "sin");
                              begin
                                 Pir_Emit.Emit_Entry_Alloca
                                   (Ctx.E, Buf & " = alloca " & Elem_Storage_Pir_Type (Ctx, DTI)
                                    & ", align " & Pir_Emit.Img (Elem_Storage_Align (DTI)));
                                 Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), Buf & ", " & To_String (SV.Reg), "void", Call_R);
                                 Res.Kind     := EK_Addr;
                                 Res.Reg      := To_Unbounded_String (Buf);
                                 Res.Ada_Type := DT;
                                 Res.Pir_Type := DTI.Pir_Type;
                                 Res.Align    := Elem_Storage_Align (DTI);
                                 return Res;
                              end;
                           else
                              Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), To_String (SV.Reg), To_String (DTI.Pir_Type), Call_R);
                              Res.Kind     := EK_Scalar;
                              Res.Reg      := Call_R;
                              Res.Ada_Type := DT;
                              Res.Pir_Type := DTI.Pir_Type;
                              Res.Align    := DTI.Align;
                              return Res;
                           end if;
                        end;
                     end if;
                  end;
               end if;

               -- Default T'Input (RM 13.13.2(22-27))
               declare
                  SV    : constant Expr_Val := Emit_Expr (Ctx, Stream_Arg);
                  S_Ptr : constant String   := To_String (SV.Reg);
               begin
                  Emit_Null_Check (Ctx, S_Ptr);

                  if DTI.Kind = TK_Unconstrained_Array then
                     -- Read (First, Last) i64 bounds per dimension, then allocate & read elements
                     declare
                        ND      : constant Positive := Positive'Max (1, DTI.NDims);
                        Elem_T  : constant Node_Id  := Array_Component_Type (DT);
                        Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                        Elem_Sz : constant Natural  := Elem_Storage_Size (Elem_TI);
                        Elem_Al : constant Positive := Natural'Max (1, Elem_Storage_Align (Elem_TI));
                        Firsts  : Str_Array;
                        Lasts   : Str_Array;
                        Tot_E   : Unbounded_String;
                        Tot_B   : Unbounded_String;
                        Alloc_S : constant String := Pir_Emit.Next_Reg (Ctx.E, "siasz");
                        Buf     : Unbounded_String;
                        Eight   : constant String := Emit_Int_Const (Ctx, 8, "i64", "e8");
                     begin
                        for D in 1 .. ND loop
                           declare
                              FA : constant String := Pir_Emit.Next_Reg (Ctx.E, "sifa");
                              LA : constant String := Pir_Emit.Next_Reg (Ctx.E, "sila");
                              FV : constant String := Pir_Emit.Next_Reg (Ctx.E, "sif");
                              LV : constant String := Pir_Emit.Next_Reg (Ctx.E, "sil");
                           begin
                              Pir_Emit.Emit_Entry_Alloca (Ctx.E, FA & " = alloca i64, align 8");
                              Pir_Emit.Emit_Entry_Alloca (Ctx.E, LA & " = alloca i64, align 8");
                              Emit_Stream_Read_Raw (Ctx, S_Ptr, FA, Eight);
                              Emit_Stream_Read_Raw (Ctx, S_Ptr, LA, Eight);
                              Pir_Emit.Emit_Inst (Ctx.E, FV & " = load.i64 " & FA & ", align 8");
                              Pir_Emit.Emit_Inst (Ctx.E, LV & " = load.i64 " & LA & ", align 8");
                              Firsts (D) := To_Unbounded_String (FV);
                              Lasts (D)  := To_Unbounded_String (LV);
                           end;
                        end loop;

                        A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
                        Pir_Emit.Emit_Inst (Ctx.E, Alloc_S & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_S & ", " & Pir_Emit.Img (Elem_Al), "ptr", Buf, Nounwind => True);

                        -- Guarded read of element bytes
                        declare
                           Has_B : constant String := Pir_Emit.Next_Reg (Ctx.E, "sihb");
                           Do_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "sir_do");
                           Dn_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "sir_dn");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & To_String (Tot_B) & ", 0");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Has_B & ", " & Do_L & ", " & Dn_L);
                           Pir_Emit.Emit_Label (Ctx.E, Do_L);
                           Emit_Stream_Read_Raw (Ctx, S_Ptr, To_String (Buf), To_String (Tot_B));
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Dn_L);
                           Pir_Emit.Emit_Label (Ctx.E, Dn_L);
                        end;

                        Res.Kind       := EK_Slice;
                        Res.Reg        := Buf;
                        Res.Ada_Type   := DT;
                        Res.Pir_Type   := To_Unbounded_String ("ptr");
                        Res.Align      := Elem_Al;
                        Res.NDims      := ND;
                        Res.First_Regs := Firsts;
                        Res.Last_Regs  := Lasts;
                        return Res;
                     end;
                  else
                     declare
                        Tmp : constant String := Pir_Emit.Next_Reg (Ctx.E, "sin");
                        PTy : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
                        Aln : constant Natural := Elem_Storage_Align (DTI);
                     begin
                        Pir_Emit.Emit_Entry_Alloca
                          (Ctx.E, Tmp & " = alloca " & PTy & ", align " & Pir_Emit.Img (Aln));
                        Pir_Emit.Emit_Inst
                          (Ctx.E, "memset " & Tmp & ", 0, " & Pir_Emit.Img (Elem_Storage_Size (DTI))
                           & ", align " & Pir_Emit.Img (Aln));
                        Emit_Stream_Read_Type (Ctx, S_Ptr, Tmp, DT);
                        if DTI.Kind = TK_Scalar then
                           declare
                              LV : constant String := Pir_Emit.Next_Reg (Ctx.E, "siv");
                           begin
                              Pir_Emit.Emit_Inst
                                (Ctx.E, LV & " = load." & To_String (DTI.Pir_Type) & " " & Tmp
                                 & ", align " & Pir_Emit.Img (Aln));
                              Res.Kind     := EK_Scalar;
                              Res.Reg      := To_Unbounded_String (LV);
                              Res.Ada_Type := DT;
                              Res.Pir_Type := DTI.Pir_Type;
                              Res.Align    := Aln;
                              return Res;
                           end;
                        else
                           Res.Kind     := EK_Addr;
                           Res.Reg      := To_Unbounded_String (Tmp);
                           Res.Ada_Type := DT;
                           Res.Pir_Type := DTI.Pir_Type;
                           Res.Align    := Aln;
                           return Res;
                        end if;
                     end;
                  end if;
               end;
            end;

         when others =>
            -- Fallback for Ada 83 IEEE-754 / fixed-point implementation-defined real attributes
            -- ('Mantissa, 'Emax, 'Epsilon, 'Large, 'Safe_Emax, 'Safe_Large, 'Safe_Small)
            -- and any static attributes with Sem_Info static values.
            declare
               DT : constant Node_Id := (if Is_Ty then Pfx_T else Get_Node (Pfx).Sem_Type);
               Is_Fix_Safe_Large : constant Boolean :=
                 Attr_Low = "safe_large" and then Node_Valid (DT) and then Is_Fixed_Point (DT);
               Is_Flt_Model_Attr : constant Boolean :=
                 (Attr_Low = "mantissa" or else Attr_Low = "emax" or else Attr_Low = "epsilon"
                  or else Attr_Low = "small" or else Attr_Low = "large")
                 and then Node_Valid (DT) and then Is_Floating_Point (DT);
            begin
               if not Is_Fix_Safe_Large and then not Is_Flt_Model_Attr
                 and then Ctx.Sem /= null and then Has_Sem (Node)
               then
                  declare
                     SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Node);
                     RP : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
                  begin
                     if SI.Has_Static_Val then
                        if SI.Static_Val.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val) then
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := Res_T;
                           Res.Pir_Type := To_Unbounded_String (RP);
                           Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (SI.Static_Val.Int_Val), RP, "sa"));
                           return Res;
                        elsif SI.Static_Val.Kind = A95_Univ.SV_Enum then
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := Res_T;
                           Res.Pir_Type := To_Unbounded_String ("i8");
                           Res.Align    := 1;
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, SI.Static_Val.Enum_Pos, "i8", "se"));
                           return Res;
                        elsif SI.Static_Val.Kind = A95_Univ.SV_Real then
                           return Emit_Real_Attr_Val (Ctx, SI.Static_Val.Real_Val, Res_T, Target_Type, "sr");
                        end if;
                     end if;
                  end;
               end if;

               -- Direct computation for Ada 83 obsolescent real attributes (RM 3.5.7 / 3.5.8)
               if Node_Valid (DT) and then Attr_Low'Length > 0 then
                  if Is_Floating_Point (DT) then
                     declare
                        use A95_Univ;
                        Is_F32 : constant Boolean := (To_String (Get_Type_Info (Ctx, DT).Pir_Type) = "f32");
                        RP_I   : constant String  := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
                        Sub_SI : constant Sem_Info_Rec :=
                          (if Ctx.Sem /= null and then Has_Sem (DT) then Get_Sem (Ctx.Sem.all, DT) else (others => <>));
                        Real_SI : constant Sem_Info_Rec :=
                          (if Ctx.Sem /= null then Find_Real_Sem (Ctx, DT) else (others => <>));
                        Digs   : constant Positive :=
                          (if Sub_SI.Digits_Val > 0 then Sub_SI.Digits_Val
                           elsif Real_SI.Digits_Val > 0 then Real_SI.Digits_Val
                           elsif Is_F32 then 6
                           else 15);
                        Ten_D  : constant Big_Int := From_I64 (10) ** Digs;
                        M_Bits : Positive := 1;
                        B_Mant : Positive;
                     begin
                        while (From_I64 (2) ** M_Bits) <= Ten_D loop
                           M_Bits := M_Bits + 1;
                        end loop;
                        B_Mant := M_Bits + 1;

                        if Attr_Low = "mantissa" then
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                           Res.Pir_Type := To_Unbounded_String (RP_I);
                           Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP_I) / 8);
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (B_Mant), RP_I, "om"));
                           return Res;
                        elsif Attr_Low = "emax" then
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                           Res.Pir_Type := To_Unbounded_String (RP_I);
                           Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP_I) / 8);
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (4 * B_Mant), RP_I, "oe"));
                           return Res;
                        elsif Attr_Low = "safe_emax" then
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                           Res.Pir_Type := To_Unbounded_String (RP_I);
                           Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP_I) / 8);
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, (if Is_F32 then 128 else 1024), RP_I, "oe"));
                           return Res;
                        elsif Attr_Low = "epsilon" then
                           return Emit_Real_Attr_Val
                             (Ctx, Make_Real (One, From_I64 (2) ** (B_Mant - 1)),
                              Res_T, Target_Type, "oep");
                        elsif Attr_Low = "small" then
                           return Emit_Real_Attr_Val
                             (Ctx, Make_Real (One, From_I64 (2) ** (4 * B_Mant + 1)),
                              Res_T, Target_Type, "osm");
                        elsif Attr_Low = "safe_small" then
                           return Emit_F64_Attr_Val
                             (Ctx, (if Is_F32 then 1.1754943508222875E-38 else 2.2250738585072014E-308),
                              Res_T, Target_Type, "osm");
                        elsif Attr_Low = "large" then
                           return Emit_Real_Attr_Val
                             (Ctx,
                              From_Big_Int (((From_I64 (2) ** B_Mant) - One) * (From_I64 (2) ** (3 * B_Mant))),
                              Res_T, Target_Type, "olg");
                        elsif Attr_Low = "safe_large" then
                           return Emit_F64_Attr_Val
                             (Ctx, (if Is_F32 then 3.4028234663852886E+38 else 1.7976931348623157E+308),
                              Res_T, Target_Type, "olg");
                        end if;
                     end;
                  elsif Is_Fixed_Point (DT) then
                     declare
                        use A95_Univ;
                        DTI      : constant Type_Info := Get_Type_Info (Ctx, DT);
                        Sub_SI   : constant Sem_Info_Rec :=
                          (if Ctx.Sem /= null and then Has_Sem (DT) then Get_Sem (Ctx.Sem.all, DT) else (others => <>));
                        Base_T   : constant Node_Id := Base_Type_Decl (DT);
                        Base_SI  : constant Sem_Info_Rec :=
                          (if Ctx.Sem /= null and then Node_Valid (Base_T) and then Has_Sem (Base_T)
                           then Get_Sem (Ctx.Sem.all, Base_T)
                           elsif Ctx.Sem /= null and then Node_Valid (Full_Type_Decl (DT))
                             and then Has_Sem (Full_Type_Decl (DT))
                           then Get_Sem (Ctx.Sem.all, Full_Type_Decl (DT))
                           else Sub_SI);
                        FT_SI    : constant Sem_Info_Rec := Find_Real_Sem (Ctx, DT);
                        Def_Sm   : constant Univ_Real := Make_Real (One, From_I64 (1_000_000_000));
                        Base_Sm  : constant Univ_Real :=
                          (if FT_SI.Has_Small then FT_SI.Small_Val
                           elsif FT_SI.Has_Delta then FT_SI.Delta_Val
                           else Def_Sm);
                        Sub_Sm   : constant Univ_Real :=
                          (if Sub_SI.Has_Small then Sub_SI.Small_Val
                           elsif Sub_SI.Has_Delta then Sub_SI.Delta_Val
                           else Base_Sm);
                        Sz_Bits  : constant Natural :=
                          Natural'Min (64, Natural'Max (8, Elem_Storage_Size (DTI) * 8));
                        Safe_M   : constant Natural := Sz_Bits - 1;
                        RP_I     : constant String  := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
                     begin
                        if Attr_Low = "small" then
                           return Emit_Real_Attr_Val (Ctx, Sub_Sm, Res_T, Target_Type, "osm");
                        elsif Attr_Low = "safe_small" then
                           return Emit_Real_Attr_Val (Ctx, Base_Sm, Res_T, Target_Type, "oss");
                        elsif Attr_Low = "safe_large" then
                           declare
                              SL   : Univ_Real :=
                                From_Big_Int ((From_I64 (2) ** Safe_M) - One) * Base_Sm;
                              Cand : Univ_Real;
                           begin
                              -- Ensure T'Safe_Large <= T'Base'Last and -T'Safe_Large >= T'Base'First
                              if Base_SI.Has_Static_Lo and then Base_SI.Has_Static_Hi
                                and then Base_SI.Static_Lo.Kind = SV_Real
                                and then Base_SI.Static_Hi.Kind = SV_Real
                                and then Base_Sm > Real_Zero
                              then
                                 declare
                                    Abs_Lo : constant Univ_Real := abs Base_SI.Static_Lo.Real_Val;
                                    Abs_Hi : constant Univ_Real := abs Base_SI.Static_Hi.Real_Val;
                                    Lim_B  : constant Univ_Real := (if Abs_Lo <= Abs_Hi then Abs_Lo else Abs_Hi);
                                 begin
                                    if SL > Lim_B then
                                       SL := Real_Zero;
                                       for K in reverse 1 .. Safe_M loop
                                          Cand := From_Big_Int ((From_I64 (2) ** K) - One) * Base_Sm;
                                          if Cand <= Lim_B then
                                             SL := Cand;
                                             exit;
                                          end if;
                                       end loop;
                                    end if;
                                 end;
                              end if;
                              return Emit_Real_Attr_Val (Ctx, SL, Res_T, Target_Type, "osl");
                           end;
                        elsif Attr_Low = "mantissa" or else Attr_Low = "large" then
                           declare
                              B_Info : constant Sem_Info_Rec :=
                                (if Sub_SI.Has_Static_Lo and then Sub_SI.Has_Static_Hi then Sub_SI else Base_SI);
                              M      : Natural := Safe_M;
                              Large  : Univ_Real := From_Big_Int ((From_I64 (2) ** Safe_M) - One) * Sub_Sm;
                           begin
                              if B_Info.Has_Static_Lo and then B_Info.Has_Static_Hi
                                and then B_Info.Static_Lo.Kind = SV_Real
                                and then B_Info.Static_Hi.Kind = SV_Real
                                and then Sub_Sm > Real_Zero
                              then
                                 declare
                                    Abs_Lo : constant Univ_Real := abs B_Info.Static_Lo.Real_Val;
                                    Abs_Hi : constant Univ_Real := abs B_Info.Static_Hi.Real_Val;
                                    Max_B  : constant Univ_Real := (if Abs_Lo >= Abs_Hi then Abs_Lo else Abs_Hi);
                                 begin
                                    for K in 1 .. 63 loop
                                       Large := From_Big_Int ((From_I64 (2) ** K) - One) * Sub_Sm;
                                       if Large >= Max_B then
                                          M := K;
                                          exit;
                                       end if;
                                    end loop;
                                 end;
                              end if;
                              if Attr_Low = "mantissa" then
                                 Res.Kind     := EK_Scalar;
                                 Res.Ada_Type := (if Node_Valid (Res_T) then Res_T else Int_T);
                                 Res.Pir_Type := To_Unbounded_String (RP_I);
                                 Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP_I) / 8);
                                 Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (M), RP_I, "ofm"));
                                 return Res;
                              else
                                 return Emit_Real_Attr_Val (Ctx, Large, Res_T, Target_Type, "ofl");
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end if;
            end;
            return Res;
      end case;
   end Emit_Attribute;

   -- =========================================================================
   -- Stream Attribute Helpers & Call Statements: T'Write, T'Read, T'Output
   -- =========================================================================

   procedure Emit_Stream_Write_Raw
     (Ctx      : in out Context;
      S_Ptr    : String;
      Data_Ptr : String;
      Len_I64  : String)
   is
      Desc_T : constant String := Get_Arr_Desc_Type (Ctx, 1);
      Desc   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sdesc");
      Firsts : Str_Array;
      Lasts  : Str_Array;
      Tag_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "stag");
      VT_R   : Unbounded_String;
      FP_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfp");
      Fn_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfn");
      Dummy  : Unbounded_String;
   begin
      Pir_Emit.Emit_Entry_Alloca (Ctx.E, Desc & " = alloca " & Desc_T & ", align 8");
      Firsts (1) := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "sf"));
      Lasts (1)  := To_Unbounded_String (Len_I64);
      A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, Desc, Data_Ptr, Firsts, Lasts, 1);
      Pir_Emit.Add_Sig_Decl (Ctx.E, "@AdaStreamWriteSig", "sig @AdaStreamWriteSig = (ptr, ptr) -> void cc ""c""");
      Pir_Emit.Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & S_Ptr & ", align 8");
      Emit_Call_Or_Invoke (Ctx, "@__ada_tag_vtable", Tag_R, "ptr", VT_R, Nounwind => True);
      Pir_Emit.Emit_Inst (Ctx.E, FP_P & " = elem_ptr ptr, " & To_String (VT_R) & ", 1");
      Pir_Emit.Emit_Inst (Ctx.E, Fn_R & " = load.ptr " & FP_P & ", align 8");
      Emit_Indirect_Call_Or_Invoke (Ctx, "@AdaStreamWriteSig", Fn_R, S_Ptr & ", " & Desc, "void", Dummy);
   end Emit_Stream_Write_Raw;

   procedure Emit_Stream_Read_Raw
     (Ctx     : in out Context;
      S_Ptr   : String;
      Dst_Ptr : String;
      Len_I64 : String)
   is
      Desc_T : constant String := Get_Arr_Desc_Type (Ctx, 1);
      Desc   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sdesc");
      Last_A : constant String := Pir_Emit.Next_Reg (Ctx.E, "slast");
      Firsts : Str_Array;
      Lasts  : Str_Array;
      Tag_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "stag");
      VT_R   : Unbounded_String;
      FP_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfp");
      Fn_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfn");
      Dummy  : Unbounded_String;
   begin
      Pir_Emit.Emit_Entry_Alloca (Ctx.E, Desc & " = alloca " & Desc_T & ", align 8");
      Pir_Emit.Emit_Entry_Alloca (Ctx.E, Last_A & " = alloca i64, align 8");
      Firsts (1) := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "sf"));
      Lasts (1)  := To_Unbounded_String (Len_I64);
      A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, Desc, Dst_Ptr, Firsts, Lasts, 1);
      Pir_Emit.Add_Sig_Decl (Ctx.E, "@AdaStreamReadSig", "sig @AdaStreamReadSig = (ptr, ptr, ptr) -> void cc ""c""");
      Pir_Emit.Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & S_Ptr & ", align 8");
      Emit_Call_Or_Invoke (Ctx, "@__ada_tag_vtable", Tag_R, "ptr", VT_R, Nounwind => True);
      Pir_Emit.Emit_Inst (Ctx.E, FP_P & " = elem_ptr ptr, " & To_String (VT_R) & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, Fn_R & " = load.ptr " & FP_P & ", align 8");
      Emit_Indirect_Call_Or_Invoke (Ctx, "@AdaStreamReadSig", Fn_R, S_Ptr & ", " & Desc & ", " & Last_A, "void", Dummy);
   end Emit_Stream_Read_Raw;

   procedure Emit_Stream_Rec_Fields
     (Ctx      : in out Context;
      S_Ptr    : String;
      Rec_Ptr  : String;
      Rec_T    : Node_Id;
      Is_Write : Boolean)
   is
      Full_T : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Rec_T));
      TR     : constant Node_Rec := (if Node_Valid (Full_T) then Get_Node (Full_T) else (others => <>));
      TDef   : constant Node_Id := TR.C2;
      Dummy_TI : constant Type_Info := Get_Type_Info (Ctx, Full_T);
      pragma Unreferenced (Dummy_TI);

      procedure Handle_Field (Def_N : Node_Id; Comp_T : Node_Id) is
         Key : constant Unsigned_64 := Make_Pair_Key (Full_T, Def_N);
      begin
         if not Ctx.Fields.Contains (Key) or else not Node_Valid (Comp_T) then
            return;
         end if;
         declare
            FE  : constant Field_Entry := Ctx.Fields.Element (Key);
            FP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfp");
            CTI : constant Type_Info := Get_Type_Info (Ctx, Comp_T);
         begin
            Pir_Emit.Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Rec_Ptr & ", " & Pir_Emit.Img (FE.Byte_Offset));
            if Is_Write then
               declare
                  CV : Expr_Val;
               begin
                  if CTI.Kind = TK_Scalar then
                     declare
                        SP  : constant String := Elem_Storage_Pir_Type (Ctx, CTI);
                        Aln : constant Positive := Natural'Max (1, Elem_Storage_Align (CTI));
                        LD  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfv");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, LD & " = load." & SP & " " & FP & ", align " & Pir_Emit.Img (Aln));
                        CV.Kind     := EK_Scalar;
                        CV.Reg      := To_Unbounded_String (LD);
                        CV.Pir_Type := To_Unbounded_String (SP);
                        CV.Ada_Type := Comp_T;
                        CV.Align    := Aln;
                     end;
                  else
                     CV.Kind     := EK_Addr;
                     CV.Reg      := To_Unbounded_String (FP);
                     CV.Pir_Type := To_Unbounded_String ("ptr");
                     CV.Ada_Type := Comp_T;
                     CV.Align    := Natural'Max (1, Elem_Storage_Align (CTI));
                     CV.NDims    := CTI.NDims;
                  end if;
                  Emit_Stream_Write_Type (Ctx, S_Ptr, CV, Comp_T, Is_Output => False);
               end;
            else
               Emit_Stream_Read_Type (Ctx, S_Ptr, FP, Comp_T);
            end if;
         end;
      end Handle_Field;

      function Resolve_Comp_Type (Comp_Decl : Node_Id) return Node_Id is
         CR : constant Node_Rec := Get_Node (Comp_Decl);
      begin
         if Node_Valid (CR.Sem_Type) then
            return CR.Sem_Type;
         end if;
         if Node_Valid (CR.C1) then
            declare
               C1R : constant Node_Rec := Get_Node (CR.C1);
               Sub : Node_Id := CR.C1;
            begin
               if Node_Valid (C1R.Sem_Type) then
                  return C1R.Sem_Type;
               end if;
               if C1R.Def_Kind = A_Component_Definition and then Node_Valid (C1R.C1) then
                  Sub := C1R.C1;
               end if;
               if Node_Valid (Sub) then
                  declare
                     SR : constant Node_Rec := Get_Node (Sub);
                  begin
                     if Node_Valid (SR.Sem_Type) then
                        return SR.Sem_Type;
                     elsif SR.Def_Kind = A_Subtype_Indication and then Node_Valid (SR.C1) then
                        if Node_Valid (Get_Node (SR.C1).Sem_Type) then
                           return Get_Node (SR.C1).Sem_Type;
                        elsif Node_Valid (Get_Node (SR.C1).Sem_Def) then
                           return Decl_Of_Def_Name (Get_Node (SR.C1).Sem_Def);
                        end if;
                     elsif Node_Valid (SR.Sem_Def) then
                        return Decl_Of_Def_Name (SR.Sem_Def);
                     end if;
                  end;
               end if;
            end;
         end if;
         return Nil_Node_Id;
      end Resolve_Comp_Type;
   begin
      if not Node_Valid (Full_T) then
         return;
      end if;

      -- Ancestor fields for record extension
      if Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition
        and then Get_Node (TDef).Type_Kind = A_Derived_Record_Extension_Definition
        and then Node_Valid (Get_Node (TDef).C1)
      then
         declare
            P_Node : constant Node_Id := Get_Node (TDef).C1;
            PT     : Node_Id := Get_Node (P_Node).Sem_Type;
         begin
            if not Node_Valid (PT) and then Get_Node (P_Node).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (P_Node).C1)
            then
               PT := Get_Node (Get_Node (P_Node).C1).Sem_Type;
               if not Node_Valid (PT) and then Node_Valid (Get_Node (Get_Node (P_Node).C1).Sem_Def) then
                  PT := Decl_Of_Def_Name (Get_Node (Get_Node (P_Node).C1).Sem_Def);
               end if;
            end if;
            if Node_Valid (PT) and then Full_Type_Decl (PT) /= Full_T then
               Emit_Stream_Rec_Fields (Ctx, S_Ptr, Rec_Ptr, PT, Is_Write);
            end if;
         end;
      end if;

      -- Known discriminants (when writing/reading whole record)
      if Node_Valid (TR.C1) and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part then
         for I in 1 .. List_Length (Get_Node (TR.C1).L1) loop
            declare
               DS  : constant Node_Id  := List_Item (Get_Node (TR.C1).L1, I);
               DSR : constant Node_Rec := Get_Node (DS);
               DT  : constant Node_Id  := Resolve_Comp_Type (DS);
            begin
               for J in 1 .. List_Length (DSR.L1) loop
                  Handle_Field (List_Item (DSR.L1, J), DT);
               end loop;
            end;
         end loop;
      end if;

      -- Own record components
      declare
         RD : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition then
            case Get_Node (TDef).Type_Kind is
               when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                  RD := Get_Node (TDef).C1;
               when A_Derived_Record_Extension_Definition =>
                  RD := Get_Node (TDef).C2;
               when others =>
                  null;
            end case;
         end if;
         if Node_Valid (RD) and then Get_Node (RD).Def_Kind = A_Record_Definition then
            for I in 1 .. List_Length (Get_Node (RD).L1) loop
               declare
                  It : constant Node_Id  := List_Item (Get_Node (RD).L1, I);
                  IR : constant Node_Rec := Get_Node (It);
               begin
                  if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                     declare
                        CT : constant Node_Id := Resolve_Comp_Type (It);
                     begin
                        for J in 1 .. List_Length (IR.L1) loop
                           Handle_Field (List_Item (IR.L1, J), CT);
                        end loop;
                     end;
                  end if;
               end;
            end loop;
         end if;
      end;
   end Emit_Stream_Rec_Fields;

   procedure Emit_Stream_Write_Type
     (Ctx       : in out Context;
      S_Ptr     : String;
      Item_Val  : Expr_Val;
      T         : Node_Id;
      Is_Output : Boolean)
   is
      TI : constant Type_Info := Get_Type_Info (Ctx, T);
   begin
      -- 1. Check user stream override on T
      if Ctx.Sem /= null and then Node_Valid (T) and then Has_Sem (Full_Type_Decl (T)) then
         declare
            SI       : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Full_Type_Decl (T));
            Override : constant Node_Id := (if Is_Output then SI.Stream_Output else SI.Stream_Write);
         begin
            if Node_Valid (Override) then
               declare
                  Info     : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Override);
                  S_Args   : constant String :=
                    (if List_Length (Get_Node (Info.Decl_Node).L2) >= 1
                        and then Asis."="
                          (Get_Node (List_Item (Get_Node (Info.Decl_Node).L2, 1)).Trait_Kind,
                           Asis.An_Access_Definition_Trait)
                     then S_Ptr & ", 0"
                     else S_Ptr);
                  Dummy    : Unbounded_String;
               begin
                  Ensure_Extern_Subp (Ctx, Info);
                  Emit_Call_Or_Invoke
                    (Ctx, To_String (Info.Pir_Name),
                     S_Args & ", " & To_String (Item_Val.Reg),
                     "void", Dummy);
                  return;
               end;
            end if;
         end;
      end if;

      -- 2. Unconstrained array (e.g. String): write bounds on 'Output, then element bytes
      if TI.Kind = TK_Unconstrained_Array then
         declare
            ND      : constant Positive := Positive'Max (1, (if Item_Val.NDims > 0 then Item_Val.NDims else TI.NDims));
            Elem_T  : constant Node_Id  := Array_Component_Type (T);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
            Elem_Sz : constant Natural  := Elem_Storage_Size (Elem_TI);
            Firsts  : Str_Array;
            Lasts   : Str_Array;
            Tot_E   : Unbounded_String;
            Tot_B   : Unbounded_String;
            Eight   : constant String := Emit_Int_Const (Ctx, 8, "i64", "e8");
         begin
            for D in 1 .. ND loop
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Item_Val, D, Firsts (D), Lasts (D));
               if Is_Output then
                  declare
                     FA : constant String := Pir_Emit.Next_Reg (Ctx.E, "sofa");
                     LA : constant String := Pir_Emit.Next_Reg (Ctx.E, "sola");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, FA & " = alloca i64, align 8");
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, LA & " = alloca i64, align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (Firsts (D)) & ", " & FA & ", align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (Lasts (D)) & ", " & LA & ", align 8");
                     Emit_Stream_Write_Raw (Ctx, S_Ptr, FA, Eight);
                     Emit_Stream_Write_Raw (Ctx, S_Ptr, LA, Eight);
                  end;
               end if;
            end loop;

            A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
            declare
               Has_B : constant String := Pir_Emit.Next_Reg (Ctx.E, "sohb");
               Do_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "sow_do");
               Dn_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "sow_dn");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & To_String (Tot_B) & ", 0");
               Pir_Emit.Emit_Term (Ctx.E, "br " & Has_B & ", " & Do_L & ", " & Dn_L);
               Pir_Emit.Emit_Label (Ctx.E, Do_L);
               Emit_Stream_Write_Raw (Ctx, S_Ptr, To_String (Item_Val.Reg), To_String (Tot_B));
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Dn_L);
               Pir_Emit.Emit_Label (Ctx.E, Dn_L);
            end;
            return;
         end;
      end if;

      -- 3. Record: recurse per component (honors component type 'Write overrides!)
      if TI.Kind = TK_Record then
         Emit_Stream_Rec_Fields (Ctx, S_Ptr, To_String (Item_Val.Reg), T, Is_Write => True);
         return;
      end if;

      -- 4. Scalar / constrained array raw write
      declare
         Sz     : constant Natural := Natural'Max (1, Elem_Storage_Size (TI));
         Data_P : Unbounded_String;
      begin
         if Item_Val.Kind = EK_Scalar then
            declare
               Tmp : constant String := Pir_Emit.Next_Reg (Ctx.E, "sw");
               PT  : constant String := To_String (Item_Val.Pir_Type);
               Aln : constant Natural := Natural'Max (1, Item_Val.Align);
            begin
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & PT & ", align " & Pir_Emit.Img (Aln));
               Pir_Emit.Emit_Inst (Ctx.E, "store." & PT & " " & To_String (Item_Val.Reg) & ", " & Tmp & ", align " & Pir_Emit.Img (Aln));
               Data_P := To_Unbounded_String (Tmp);
            end;
         else
            Data_P := Item_Val.Reg;
         end if;
         Emit_Stream_Write_Raw (Ctx, S_Ptr, To_String (Data_P), Emit_Int_Const (Ctx, Integer_64 (Sz), "i64", "sl"));
      end;
   end Emit_Stream_Write_Type;

   procedure Emit_Stream_Read_Type
     (Ctx     : in out Context;
      S_Ptr   : String;
      Dst_Ptr : String;
      T       : Node_Id)
   is
      TI : constant Type_Info := Get_Type_Info (Ctx, T);
   begin
      -- 1. Check user stream override on T
      if Ctx.Sem /= null and then Node_Valid (T) and then Has_Sem (Full_Type_Decl (T)) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Full_Type_Decl (T));
         begin
            if Node_Valid (SI.Stream_Read) then
               declare
                  Info     : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, SI.Stream_Read);
                  S_Args   : constant String :=
                    (if List_Length (Get_Node (Info.Decl_Node).L2) >= 1
                        and then Asis."="
                          (Get_Node (List_Item (Get_Node (Info.Decl_Node).L2, 1)).Trait_Kind,
                           Asis.An_Access_Definition_Trait)
                     then S_Ptr & ", 0"
                     else S_Ptr);
                  Dummy    : Unbounded_String;
               begin
                  Ensure_Extern_Subp (Ctx, Info);
                  Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), S_Args & ", " & Dst_Ptr, "void", Dummy);
                  return;
               end;
            end if;
         end;
      end if;

      -- 2. Record: recurse per component (honors component type 'Read overrides!)
      if TI.Kind = TK_Record then
         Emit_Stream_Rec_Fields (Ctx, S_Ptr, Dst_Ptr, T, Is_Write => False);
         return;
      end if;

      -- 3. Scalar / constrained array raw read
      declare
         Sz : constant Natural := Natural'Max (1, Elem_Storage_Size (TI));
      begin
         Emit_Stream_Read_Raw (Ctx, S_Ptr, Dst_Ptr, Emit_Int_Const (Ctx, Integer_64 (Sz), "i64", "sl"));
      end;
   end Emit_Stream_Read_Type;

   procedure Emit_Attribute_Call_Stmt
     (Ctx       : in out Context;
      Attr_Node : Node_Id;
      Args      : List_Slice)
   is
      AR       : constant Node_Rec := Get_Node (Attr_Node);
      AK       : constant Asis.Attribute_Kinds := AR.Attr_Kind;
      Pfx_T    : Node_Id;
      Is_Ty    : constant Boolean := Is_Type_Prefix (AR.C1, Pfx_T);
      Eff_T    : constant Node_Id := (if Is_Ty then Pfx_T else Get_Node (AR.C1).Sem_Type);
      Stream_E : constant Node_Id := Attr_Arg_Expr (Args, 1);
      Item_E   : constant Node_Id := Attr_Arg_Expr (Args, 2);
   begin
      if not Node_Valid (Stream_E) or else not Node_Valid (Item_E) then
         return;
      end if;

      declare
         SV    : constant Expr_Val := Emit_Expr (Ctx, Stream_E);
         S_Ptr : constant String   := To_String (SV.Reg);
      begin
         Emit_Null_Check (Ctx, S_Ptr);
         if AK in A_Write_Attribute | An_Output_Attribute then
            declare
               IV : constant Expr_Val := Emit_Expr (Ctx, Item_E, Eff_T);
            begin
               Emit_Stream_Write_Type (Ctx, S_Ptr, IV, Eff_T, Is_Output => (AK = An_Output_Attribute));
            end;
         elsif AK = A_Read_Attribute then
            declare
               LV : constant Expr_Val := Emit_LValue (Ctx, Item_E);
            begin
               if LV.Kind = EK_Slice and then Get_Type_Info (Ctx, Eff_T).Kind = TK_Unconstrained_Array then
                  declare
                     ND      : constant Positive := Positive'Max (1, LV.NDims);
                     Elem_T  : constant Node_Id  := Array_Component_Type (Eff_T);
                     Elem_Sz : constant Natural  := Elem_Storage_Size (Get_Type_Info (Ctx, Elem_T));
                     Tot_E   : Unbounded_String;
                     Tot_B   : Unbounded_String;
                  begin
                     A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, LV.First_Regs, LV.Last_Regs, ND, Elem_Sz, Tot_E, Tot_B);
                     Emit_Stream_Read_Raw (Ctx, S_Ptr, To_String (LV.Reg), To_String (Tot_B));
                  end;
               else
                  Emit_Stream_Read_Type (Ctx, S_Ptr, To_String (LV.Reg), Eff_T);
               end if;
            end;
         end if;
      end;
   end Emit_Attribute_Call_Stmt;

end A95_CG_Expr.Attrs;
