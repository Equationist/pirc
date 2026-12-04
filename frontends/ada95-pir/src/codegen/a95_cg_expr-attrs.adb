-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Annex K attribute reference code generation ('First, 'Last, 'Length,
-- 'Pos, 'Val, 'Image, 'Value, 'Width, 'Pred, 'Succ, 'Min, 'Max, 'Mod, 'Tag,
-- 'Access, 'Unchecked_Access, 'Address, 'Size, 'Alignment, 'Bit_Position,
-- 'Rounding, 'Floor, 'Ceiling, 'Truncation, 'Remainder, 'Callable, 'Terminated,
-- 'Count, 'Identity, 'Read, 'Write, 'Input, 'Output, etc.).

with Ada.Unchecked_Conversion;
with A95_CG_Expr.Arrays;
with A95_CG_Expr.Call;
with A95_CG_Expr.Composite;
with A95_Lib;
with A95_Sem;
with A95_Sem.Types;
with A95_Univ;
with Asis;
with Asis.Store; use Asis.Store;
with Pir_Emit;

with A95_Containers; use A95_Containers;

package body A95_CG_Expr.Attrs is

   use A95_Sem;
   use A95_Sem.Types;
   use Asis;
   use type A95_Univ.Static_Val_Kind;

   function U64_To_I64 is new Ada.Unchecked_Conversion (Unsigned_64, Integer_64);

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Sel_Attr (Cond : Boolean; T, F : Asis.Attribute_Kinds) return Asis.Attribute_Kinds is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Attr;

   function Safe_Get_Node (N : Node_Id) return Node_Rec is
      Empty : Node_Rec;
   begin
      if Node_Valid (N) then
         return Get_Node (N);
      else
         return Empty;
      end if;
   end Safe_Get_Node;

   function Safe_Get_Type_Info (Ctx : A95_CG_State.Context; T : Node_Id) return Type_Info is
      Empty : Type_Info;
   begin
      if Node_Valid (T) then
         return Get_Type_Info (Ctx, T);
      else
         return Empty;
      end if;
   end Safe_Get_Type_Info;

   function Safe_Is_Unsigned (Ctx : A95_CG_State.Context; T : Node_Id) return Boolean is
   begin
      if Node_Valid (T) then
         return Get_Type_Info (Ctx, T).Is_Unsigned;
      else
         return False;
      end if;
   end Safe_Is_Unsigned;

   function Ensure_At_Prefix (Mng : String) return String is
   begin
      if Mng'Length > 0 and then Mng (Mng'First) = '@' then
         return Mng;
      else
         return "@" & Mng;
      end if;
   end Ensure_At_Prefix;

   function Safe_Type_Or_Expr_Type (Is_Ty : Boolean; Pfx_T, Pfx : Node_Id) return Node_Id is
   begin
      if Is_Ty then
         return Pfx_T;
      else
         return Get_Node (Pfx).Sem_Type;
      end if;
   end Safe_Type_Or_Expr_Type;

   function Safe_Name_Low (N : Node_Id) return String is
   begin
      if Node_Valid (N) then
         return To_Lower (Name_Text (Get_Node (N).Name));
      else
         return "";
      end if;
   end Safe_Name_Low;

   function Safe_Name_Text (N : Node_Id; Fallback : String) return String is
   begin
      if Node_Valid (N) then
         return Name_Text (Get_Node (N).Name);
      else
         return Fallback;
      end if;
   end Safe_Name_Text;

   function Safe_Name_Len (N : Node_Id) return Natural is
   begin
      if Node_Valid (N) then
         return Name_Text (Get_Node (N).Name)'Length;
      else
         return 0;
      end if;
   end Safe_Name_Len;

   function Strip_Lead_Space (S : String) return String is
   begin
      if S'Length > 0 and then S (S'First) = ' ' then
         return S (S'First + 1 .. S'Last);
      else
         return S;
      end if;
   end Strip_Lead_Space;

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

   procedure Check_Type_Prefix (Pfx : Node_Id; Found : out Boolean; Out_Type : out Node_Id) is
      R   : Node_Rec;
      Def : Node_Id;
   begin
      Found := False;
      Out_Type := Nil_Node_Id;
      if not Node_Valid (Pfx) then
         return;
      end if;
      R := Get_Node (Pfx);
      if R.Elem_Kind = An_Expression and then R.Expr_Kind = An_Attribute_Reference
        and then (R.Attr_Kind = A_Base_Attribute or else R.Attr_Kind = A_Class_Attribute)
      then
         Out_Type := R.Sem_Type;
         Found := Node_Valid (R.Sem_Type);
         return;
      end if;
      Def := Prefix_Def_Node (Pfx);
      if Node_Valid (Def) then
         declare
            Decl : constant Node_Id := Decl_Of_Def_Name (Def);
         begin
            if Node_Valid (Decl)
              and then (Get_Node (Decl).Decl_Kind in Asis.A_Type_Declaration or else Get_Node (Decl).Decl_Kind = A_Subtype_Declaration or else Get_Node (Decl).Decl_Kind = A_Formal_Type_Declaration)
            then
               Out_Type := Decl;
               Found := True;
               return;
            end if;
         end;
      end if;
   end Check_Type_Prefix;

   procedure Check_Subp_Prefix (Pfx : Node_Id; Found : out Boolean; Out_Decl : out Node_Id) is
      Def : constant Node_Id := Prefix_Def_Node (Pfx);
   begin
      Found := False;
      Out_Decl := Nil_Node_Id;
      if not Node_Valid (Def) then
         return;
      end if;
      declare
         Decl : constant Node_Id := Decl_Of_Def_Name (Def);
      begin
         if Node_Valid (Decl)
           and then (Get_Node (Decl).Decl_Kind = A_Procedure_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Declaration or else Get_Node (Decl).Decl_Kind = A_Procedure_Body_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Body_Declaration or else Get_Node (Decl).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Renaming_Declaration or else Get_Node (Decl).Decl_Kind = A_Formal_Procedure_Declaration or else Get_Node (Decl).Decl_Kind = A_Formal_Function_Declaration or else Get_Node (Decl).Decl_Kind = A_Procedure_Body_Stub or else Get_Node (Decl).Decl_Kind = A_Function_Body_Stub or else Get_Node (Decl).Decl_Kind = A_Procedure_Instantiation or else Get_Node (Decl).Decl_Kind = A_Function_Instantiation)
         then
            Out_Decl := Decl;
            Found := True;
            return;
         end if;
      end;
   end Check_Subp_Prefix;

   function Is_Intrinsic_Generic_Inst (Decl : Node_Id) return Boolean is
      DR : Node_Rec;
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      DR := Get_Node (Decl);
      if (DR.Decl_Kind /= A_Procedure_Instantiation and then DR.Decl_Kind /= A_Function_Instantiation) then
         return False;
      end if;
      if Node_Valid (DR.C1) then
         declare
            GR  : constant Node_Rec := Get_Node (DR.C1);
            Nm  : Unbounded_String;
         begin
            if GR.Expr_Kind = A_Selected_Component and then Node_Valid (GR.C2) then
               Nm := To_Unbounded_String (To_Lower (Name_Text (Get_Node (GR.C2).Name)));
            elsif GR.Name /= Nil_Name_Id then
               Nm := To_Unbounded_String (To_Lower (Name_Text (GR.Name)));
            end if;
            if To_String (Nm) = "unchecked_conversion" or else To_String (Nm) = "unchecked_deallocation" then
               return True;
            end if;
         end;
      end if;
      return False;
   end Is_Intrinsic_Generic_Inst;

   procedure Check_Exception_Prefix (Pfx : Node_Id; Found : out Boolean; Out_Decl : out Node_Id) is
      Def : Node_Id := Prefix_Def_Node (Pfx);
   begin
      Found := False;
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
         return;
      end if;
      declare
         Decl : Node_Id;
      begin
         if Get_Node (Def).Elem_Kind = A_Defining_Name then
            Decl := Decl_Of_Def_Name (Def);
         else
            Decl := Def;
         end if;
         if Node_Valid (Decl)
           and then (Get_Node (Decl).Decl_Kind = An_Exception_Declaration or else Get_Node (Decl).Decl_Kind = An_Exception_Renaming_Declaration)
         then
            if Get_Node (Def).Elem_Kind = A_Defining_Name then
               Out_Decl := Def;
            else
               Out_Decl := Decl;
            end if;
            Found := True;
            return;
         end if;
      end;
   end Check_Exception_Prefix;

   function Attr_Dim_Index (Ctx : A95_CG_State.Context; Args : List_Slice) return Positive is
      function Eval_Dim_Node (E : Node_Id; Depth : Natural := 0) return Natural is
      begin
         if not Node_Valid (E) or else Depth > 16 then
            return 0;
         end if;
         if Ctx.Sem /= null and then Has_Sem (E) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, E);
            begin
               if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Int
                 and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val)
               then
                  return Natural (Integer_64'Max (1, A95_Univ.To_I64 (SI.Static_Val.Int_Val)));
               end if;
            end;
         end if;
         declare
            ER : constant Node_Rec := Get_Node (E);
            BI : A95_Univ.Big_Int;
            Ok : Boolean;
         begin
            if ER.Elem_Kind = An_Expression then
               if ER.Expr_Kind = A_Parenthesized_Expression then
                  return Eval_Dim_Node (ER.C1, Depth + 1);
               elsif ER.Expr_Kind = An_Identifier and then Node_Valid (ER.Sem_Def) then
                  declare
                     Decl : constant Node_Id := Decl_Of_Def_Name (ER.Sem_Def);
                  begin
                     if Node_Valid (Decl) then
                        if Ctx.Sem /= null and then Has_Sem (Decl) then
                           declare
                              DSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Decl);
                           begin
                              if DSI.Has_Static_Val and then DSI.Static_Val.Kind = A95_Univ.SV_Int
                                and then A95_Univ.Fits_I64 (DSI.Static_Val.Int_Val)
                              then
                                 return Natural (Integer_64'Max (1, A95_Univ.To_I64 (DSI.Static_Val.Int_Val)));
                              end if;
                           end;
                        end if;
                        if (Get_Node (Decl).Decl_Kind = An_Integer_Number_Declaration or else Get_Node (Decl).Decl_Kind = A_Constant_Declaration)
                          and then Node_Valid (Get_Node (Decl).C2)
                        then
                           return Eval_Dim_Node (Get_Node (Decl).C2, Depth + 1);
                        end if;
                     end if;
                  end;
               end if;
            end if;
            A95_Univ.Parse_Ada_Int (Name_Text (ER.Name), BI, Ok);
            if Ok and then A95_Univ.Fits_I64 (BI) then
               return Natural (Integer_64'Max (1, A95_Univ.To_I64 (BI)));
            end if;
         end;
         return 0;
      end Eval_Dim_Node;

      DExpr : constant Node_Id := Attr_Arg_Expr (Args, 1);
      Res_D : constant Natural := Eval_Dim_Node (DExpr);
   begin
      if Res_D >= 1 then
         return Positive (Res_D);
      end if;
      return 1;
   end Attr_Dim_Index;

   procedure Ensure_Enum_Image_Table
     (Ctx     : A95_CG_State.Context;
      Enum_T  : Node_Id;
      Out_Cnt : out Natural;
      Sym_Out : out Unbounded_String)
   is
      Full_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Enum_T));
      TDef   : constant Node_Id := Safe_C2 (Full_T);
      Sym    : constant String := "@__ada_etbl_" & Mangle_Name (Ctx, Full_T, "e") (2 .. Mangle_Name (Ctx, Full_T, "e")'Last);
      Buf    : Unbounded_String;
      Cnt    : Natural := 0;
   begin
      Out_Cnt := 0;
      Sym_Out := Null_Unbounded_String;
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
               Sym_Out := To_Unbounded_String ("@__ada_etbl_boolean");
               return;
            end;
         end if;
         return;
      end if;

      declare
         Lits : constant List_Slice := Get_Node (TDef).L1;
      begin
         Cnt := List_Length (Lits);
         Out_Cnt := Cnt;
         if Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            Sym_Out := To_Unbounded_String (Sym);
            return;
         end if;

         Buf := To_Unbounded_String (Sym & " = data align 8 { ");
         for I in 1 .. Cnt loop
            if I > 1 then
               Append (Buf, ", ");
            end if;
            declare
               Lit : constant Node_Id := List_Item (Lits, I);
               DN  : constant Node_Id := First_Def_Name (Lit);
               Raw : constant String := Safe_Name_Text (DN, "LIT");
               Img : Unbounded_String;
            begin
               if Raw'Length >= 2 and then Raw (Raw'First) = ''' then
                  Img := To_Unbounded_String (Raw);
               else
                  Img := To_Unbounded_String (To_Upper (Raw));
               end if;
               declare
                  CS : constant String := Intern_C_String (Ctx, To_String (Img));
               begin
                  Append (Buf, "ptr " & CS);
               end;
            end;
         end loop;
         if Cnt = 0 then
            Append (Buf, "ptr null");
         end if;
         Append (Buf, " }");
         Pir_Emit.Add_Data_Decl (Ctx.E, Sym, To_String (Buf));
         Sym_Out := To_Unbounded_String (Sym);
      end;
   end Ensure_Enum_Image_Table;

   function Make_String_Slice_From_Buf
     (Ctx     : A95_CG_State.Context;
      Buf_Ptr : String;
      Len_I32 : String) return Expr_Val
   is
      Str_T : Node_Id := Nil_Node_Id;
      Len64 : constant String := Emit_Widen_To_I64 (Ctx, Len_I32, "i32", False);
      One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "s1");
      Res   : Expr_Val;
   begin
      if Ctx.Sem /= null then
         Str_T := Ctx.Sem.Std.String_Decl;
      end if;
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
     (Ctx     : A95_CG_State.Context;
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

   function Pick_Res_Pir_Type (Ctx : A95_CG_State.Context; Node, Target_Type : Node_Id; Default_Pir : String) return String is
      ST  : constant Node_Id   := Get_Node (Node).Sem_Type;
      RT  : constant Node_Id   := Sel_Node (Node_Valid (ST), ST, Target_Type);
      RTI : constant Type_Info := Get_Type_Info (Ctx, RT);
   begin
      if RTI.Kind = TK_Scalar and then Length (RTI.Pir_Type) > 0 then
         return To_String (RTI.Pir_Type);
      end if;
      return Default_Pir;
   end Pick_Res_Pir_Type;

   function Stream_SL_Prefix (Ctx : A95_CG_State.Context; Info : Subp_Info) return String is
   begin
      if Info.Needs_SL and then not Info.Is_C_Import then
         return Emit_Static_Link_To (Ctx, Info.Parent_Subp) & ", ";
      end if;
      return "";
   end Stream_SL_Prefix;

   function Stream_Access_Param_Args (Info : Subp_Info; S_Ptr : String) return String is
   begin
      if not Info.Is_C_Import
        and then Node_Valid (Info.Decl_Node)
        and then List_Length (Get_Node (Info.Decl_Node).L2) >= 1
        and then Asis."="
          (Get_Node (List_Item (Get_Node (Info.Decl_Node).L2, 1)).Trait_Kind,
           Asis.An_Access_Definition_Trait)
      then
         return S_Ptr & ", 0";
      end if;
      return S_Ptr;
   end Stream_Access_Param_Args;

   function Stream_Read_Item_Suffix (Ctx : A95_CG_State.Context; Info : Subp_Info) return String is
   begin
      if not Info.Is_C_Import
        and then Node_Valid (Info.Decl_Node)
        and then List_Length (Get_Node (Info.Decl_Node).L2) >= 2
      then
         declare
            PS  : constant Node_Id  := List_Item (Get_Node (Info.Decl_Node).L2, 2);
            PSR : constant Node_Rec := Get_Node (PS);
            PT  : constant Node_Id  := Resolve_Type_Mark (PSR.C1);
            PTI : constant Type_Info := Get_Type_Info (Ctx, PT);
         begin
            if Asis."/=" (PSR.Trait_Kind, Asis.An_Access_Definition_Trait)
              and then (PSR.Mode_Kind = Asis.An_Out_Mode or else PSR.Mode_Kind = Asis.An_In_Out_Mode)
              and then PTI.Kind = TK_Record
              and then Has_Defaulted_Discriminants (PT)
            then
               return ", 0";
            end if;
         end;
      end if;
      return "";
   end Stream_Read_Item_Suffix;

   -- RM 13.13.2(36-38): Find a user-defined class-wide stream attribute override
   -- (T'Class'Read/Write/Input/Output), distinct from specific T'Read/Write/Input/Output.
   function Find_CW_Stream_Override
     (Ctx     : A95_CG_State.Context;
      CW_Type : Node_Id;
      AK      : Asis.Attribute_Kinds) return Node_Id
   is
      Spec_T : constant Node_Id := Specific_Type_Of (CW_Type);
      Full_T : constant Node_Id := Safe_Full_Base (Spec_T);

      function Query (N : Node_Id) return Node_Id is
      begin
         if Node_Valid (N) and then Has_Sem (N) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, N);
            begin
               case AK is
                  when An_Input_Attribute  => return SI.CW_Stream_Input;
                  when An_Output_Attribute => return SI.CW_Stream_Output;
                  when A_Read_Attribute    => return SI.CW_Stream_Read;
                  when A_Write_Attribute   => return SI.CW_Stream_Write;
                  when others              => return Nil_Node_Id;
               end case;
            end;
         end if;
         return Nil_Node_Id;
      end Query;

      Cur : Node_Id := Full_T;
      Sub : Node_Id;
   begin
      if Ctx.Sem = null then
         return Nil_Node_Id;
      end if;
      Sub := Query (Spec_T);
      if Node_Valid (Sub) then
         return Sub;
      end if;
      Sub := Query (Base_Type_Decl (Spec_T));
      if Node_Valid (Sub) then
         return Sub;
      end if;
      -- RM 13.13.2(36-38): Walk Parent_Tagged ancestor chain so descendants inherit Anc'Class'Op
      for Step in 1 .. 32 loop
         exit when not Node_Valid (Cur);
         Sub := Query (Cur);
         if Node_Valid (Sub) then
            return Sub;
         end if;
         declare
            Par : Node_Id := Nil_Node_Id;
         begin
            if Has_Sem (Cur) then
               Par := Get_Sem (Ctx.Sem, Cur).Parent_Tagged;
            end if;
            if not Node_Valid (Par) then
               declare
                  TDef : constant Node_Id := Get_Node (Cur).C2;
               begin
                  if Node_Valid (TDef)
                    and then Get_Node (TDef).Def_Kind = A_Type_Definition
                    and then Get_Node (TDef).Type_Kind = A_Derived_Record_Extension_Definition
                    and then Node_Valid (Get_Node (TDef).C1)
                  then
                     Par := Resolve_Type_Mark (Get_Node (TDef).C1);
                  end if;
               end;
            end if;
            if Node_Valid (Par) then
               Par := Full_Type_Decl (Base_Type_Decl (Par));
            end if;
            exit when not Node_Valid (Par) or else Par = Cur;
            Cur := Par;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_CW_Stream_Override;

   -- RM 13.13.2(9)/(22): Find a user-defined stream attribute override on T,
   -- walking untagged derived-type parents (A_Derived_Type_Definition) for inheritance.
   function Find_Stream_Override
     (Ctx : A95_CG_State.Context;
      T   : Node_Id;
      AK  : Asis.Attribute_Kinds) return Node_Id
   is
      Cur : Node_Id := Safe_Full_Base (T);
   begin
      if Ctx.Sem = null then
         return Nil_Node_Id;
      end if;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         if Has_Sem (Cur) then
            declare
               SI  : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Cur);
               Sub : Node_Id := Nil_Node_Id;
            begin
               case AK is
                  when An_Input_Attribute  => Sub := SI.Stream_Input;
                  when An_Output_Attribute => Sub := SI.Stream_Output;
                  when A_Read_Attribute    => Sub := SI.Stream_Read;
                  when A_Write_Attribute   => Sub := SI.Stream_Write;
                  when others              => Sub := Nil_Node_Id;
               end case;
               if Node_Valid (Sub) then
                  return Sub;
               end if;
            end;
         end if;
         -- Walk untagged derived type parent only (tagged record extensions do not inherit stream ops)
         declare
            CR   : constant Node_Rec := Get_Node (Cur);
            TDef : constant Node_Id  := CR.C2;
         begin
            if Node_Valid (TDef)
              and then Get_Node (TDef).Def_Kind = A_Type_Definition
              and then Get_Node (TDef).Type_Kind = A_Derived_Type_Definition
              and then Node_Valid (Get_Node (TDef).C1)
            then
               declare
                  P_Sub : constant Node_Id := Get_Node (TDef).C1;
                  PT    : Node_Id := Get_Node (P_Sub).Sem_Type;
                  NF    : Node_Id;
               begin
                  if not Node_Valid (PT) and then Get_Node (P_Sub).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (P_Sub).C1)
                  then
                     PT := Resolve_Type_Mark (Get_Node (P_Sub).C1);
                  elsif not Node_Valid (PT) then
                     PT := Resolve_Type_Mark (P_Sub);
                  end if;
                  if Node_Valid (PT) then
                     NF := Full_Type_Decl (Base_Type_Decl (PT));
                  else
                     NF := Nil_Node_Id;
                  end if;
                  if Node_Valid (NF) and then NF /= Cur then
                     Cur := NF;
                  else
                     exit;
                  end if;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Stream_Override;

   -- RM 13.13.2(9)/(25), RM 3.4(27): When an untagged derived record type with a new
   -- discriminant part (e.g. `type Derived2 (D : Int) is new Parent (D1 => D, D2 => D, B => False)`)
   -- inherits `Parent'Input`, the inherited function populates `Parent`'s discriminants at their
   -- prefix offsets but leaves `Derived2`'s own discriminant field(s) uninitialized. Propagate
   -- parent discriminant values into derived discriminant fields and check fixed/shared constraints.
   procedure Sync_Derived_Discs_From_Parent
     (Ctx     : A95_CG_State.Context;
      Buf_Ptr : String;
      Rec_T   : Node_Id)
   is
      Full_Rec : constant Node_Id := Safe_Full_Base (Rec_T);
      type Node_Buf is array (1 .. 16) of Node_Id;
      Chain     : Node_Buf := (others => Nil_Node_Id);
      Par_Chain : Node_Buf := (others => Nil_Node_Id);
      Chain_Len : Natural := 0;

      function Resolve_Derived_Parent (T : Node_Id) return Node_Id is
         TR   : constant Node_Rec := Get_Node (T);
         TDef : constant Node_Id  := TR.C2;
      begin
         if Node_Valid (TDef)
           and then Get_Node (TDef).Def_Kind = A_Type_Definition
           and then Get_Node (TDef).Type_Kind = A_Derived_Type_Definition
           and then Node_Valid (Get_Node (TDef).C1)
         then
            declare
               P_Sub : constant Node_Id := Get_Node (TDef).C1;
               PT    : Node_Id := Get_Node (P_Sub).Sem_Type;
               NF    : Node_Id;
            begin
               if not Node_Valid (PT) and then Get_Node (P_Sub).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (P_Sub).C1)
               then
                  PT := Resolve_Type_Mark (Get_Node (P_Sub).C1);
               elsif not Node_Valid (PT) then
                  PT := Resolve_Type_Mark (P_Sub);
               end if;
               if Node_Valid (PT) then
                  NF := Full_Type_Decl (Base_Type_Decl (PT));
               else
                  NF := Nil_Node_Id;
               end if;
               if Node_Valid (NF) and then NF /= T then
                  return NF;
               end if;
            end;
         end if;
         return Nil_Node_Id;
      end Resolve_Derived_Parent;

      procedure Collect_Visible_Discs
        (T      : Node_Id;
         Defs   : out Node_Buf;
         Types  : out Node_Buf;
         Count  : out Natural)
      is
         Cur : Node_Id := T;
      begin
         Defs  := (others => Nil_Node_Id);
         Types := (others => Nil_Node_Id);
         Count := 0;
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if Node_Valid (CR.C1) and then Get_Node (CR.C1).Def_Kind = A_Known_Discriminant_Part then
                  declare
                     DL : constant List_Slice := Get_Node (CR.C1).L1;
                  begin
                     for I in 1 .. List_Length (DL) loop
                        declare
                           DS  : constant Node_Id  := List_Item (DL, I);
                           DSR : constant Node_Rec := Get_Node (DS);
                           DT  : Node_Id           := DSR.Sem_Type;
                        begin
                           if not Node_Valid (DT) and then Node_Valid (DSR.C1) then
                              DT := Resolve_Type_Mark (DSR.C1);
                           end if;
                           for K in 1 .. List_Length (DSR.L1) loop
                              if Count < Defs'Last then
                                 Count := Count + 1;
                                 Defs (Count)  := List_Item (DSR.L1, K);
                                 if Node_Valid (Get_Node (Defs (Count)).Sem_Type) then
                                    Types (Count) := Get_Node (Defs (Count)).Sem_Type;
                                 else
                                    Types (Count) := DT;
                                 end if;
                              end if;
                           end loop;
                        end;
                     end loop;
                  end;
                  return;
               end if;
               Cur := Resolve_Derived_Parent (Cur);
            end;
         end loop;
      end Collect_Visible_Discs;

      procedure Find_Field (T1, T2, Def_N : Node_Id; Found : out Boolean; FE : out Field_Entry) is
         Empty_FE : Field_Entry;
         K1 : Unsigned_64;
         K2 : Unsigned_64;
         K3 : Unsigned_64;
      begin
         Found := False;
         FE := Empty_FE;
         if not Node_Valid (Def_N) then
            return;
         end if;
         if Node_Valid (Full_Rec) then
            K1 := Make_Pair_Key (Full_Rec, Def_N);
            if Field_Maps.Contains (Ctx.Fields, K1) then
               FE := Field_Maps.Element (Ctx.Fields, K1);
               Found := True;
               return;
            end if;
         end if;
         if Node_Valid (T1) then
            K2 := Make_Pair_Key (T1, Def_N);
            if Field_Maps.Contains (Ctx.Fields, K2) then
               FE := Field_Maps.Element (Ctx.Fields, K2);
               Found := True;
               return;
            end if;
         end if;
         if Node_Valid (T2) then
            K3 := Make_Pair_Key (T2, Def_N);
            if Field_Maps.Contains (Ctx.Fields, K3) then
               FE := Field_Maps.Element (Ctx.Fields, K3);
               Found := True;
               return;
            end if;
         end if;
      end Find_Field;

      function Field_Ptr (Off : Natural) return String is
      begin
         if Off = 0 then
            return Buf_Ptr;
         else
            declare
               R : constant String := Pir_Emit.Next_Reg (Ctx.E, "sdfp");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, R & " = ptr_add.i64 " & Buf_Ptr & ", " & Pir_Emit.Img (Off));
               return R;
            end;
         end if;
      end Field_Ptr;

      Cur : Node_Id := Full_Rec;
   begin
      if Ctx.Sem = null or else not Node_Valid (Full_Rec) then
         return;
      end if;
      -- Collect untagged derivation chain up to the ancestor declaring Stream_Input
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         if Has_Sem (Cur) and then Node_Valid (Get_Sem (Ctx.Sem, Cur).Stream_Input) then
            exit;
         end if;
         declare
            PT : constant Node_Id := Resolve_Derived_Parent (Cur);
         begin
            exit when not Node_Valid (PT);
            Chain_Len := Chain_Len + 1;
            Chain (Chain_Len)     := Cur;
            Par_Chain (Chain_Len) := PT;
            Cur := PT;
         end;
      end loop;

      -- Walk parent-to-child so each derived level sees its parent's populated discriminants
      for Step in reverse 1 .. Chain_Len loop
         declare
            D_Rec : constant Node_Id  := Chain (Step);
            P_Rec : constant Node_Id  := Par_Chain (Step);
            DR    : constant Node_Rec := Get_Node (D_Rec);
            TDef  : constant Node_Id  := DR.C2;
            P_Sub : constant Node_Id  := Safe_C1 (TDef);
         begin
            if Node_Valid (DR.C1) and then Get_Node (DR.C1).Def_Kind = A_Known_Discriminant_Part
              and then Node_Valid (P_Sub) and then Get_Node (P_Sub).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (P_Sub).C2)
              and then Asis."=" (Get_Node (Get_Node (P_Sub).C2).Constraint_Kind, Asis.A_Discriminant_Constraint)
            then
               declare
                  Dummy_TI  : constant Type_Info := Get_Type_Info (Ctx, D_Rec);
                  pragma Unreferenced (Dummy_TI);
                  Own_Defs  : Node_Buf;
                  Own_Types : Node_Buf;
                  Own_Cnt   : Natural := 0;
                  Par_Defs  : Node_Buf;
                  Par_Types : Node_Buf;
                  Par_Cnt   : Natural := 0;
                  Written   : array (1 .. 16) of Boolean := (others => False);
                  Own_I64   : array (1 .. 16) of Unbounded_String;
                  Assocs    : constant List_Slice := Get_Node (Get_Node (P_Sub).C2).L1;
                  Pos_K     : Natural := 0;

                  procedure Sync_One (PD_Idx : Positive; Expr_N : Node_Id) is
                     P_Def : constant Node_Id := Par_Defs (PD_Idx);
                     P_T   : constant Node_Id := Par_Types (PD_Idx);
                     P_TI  : constant Type_Info := Get_Type_Info (Ctx, P_T);
                     P_FE  : Field_Entry;
                     P_Ok  : Boolean := False;
                  begin
                     if not Node_Valid (P_Def) or else not Node_Valid (Expr_N) then
                        return;
                     end if;
                     Find_Field (D_Rec, P_Rec, P_Def, P_Ok, P_FE);
                     if not P_Ok then
                        return;
                     end if;
                     declare
                        SP     : constant String  := Elem_Storage_Pir_Type (Ctx, P_TI);
                        P_Al   : constant Positive := Natural'Max (1, Elem_Storage_Align (P_TI));
                        Raw    : constant String  := Pir_Emit.Next_Reg (Ctx.E, "sdpv");
                        Val_R  : Unbounded_String;
                        Val64  : Unbounded_String;
                        ER     : constant Node_Rec := Get_Node (Expr_N);
                        Own_I  : Natural := 0;
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Raw & " = load." & SP & " " & Field_Ptr (P_FE.Byte_Offset) & ", align " & Pir_Emit.Img (P_Al));
                        if SP /= To_String (P_TI.Pir_Type) then
                           Val_R := To_Unbounded_String (Emit_Int_Convert (Ctx, Raw, SP, To_String (P_TI.Pir_Type), P_TI.Is_Unsigned));
                        else
                           Val_R := To_Unbounded_String (Raw);
                        end if;
                        Val64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Val_R), To_String (P_TI.Pir_Type), P_TI.Is_Unsigned));

                        if ER.Elem_Kind = An_Expression and then ER.Expr_Kind = An_Identifier then
                           declare
                              Nm : constant String := To_Lower (Name_Text (ER.Name));
                           begin
                              for OI in 1 .. Own_Cnt loop
                                 if (Node_Valid (ER.Sem_Def) and then ER.Sem_Def = Own_Defs (OI))
                                   or else To_Lower (Name_Text (Get_Node (Own_Defs (OI)).Name)) = Nm
                                 then
                                    Own_I := OI;
                                    exit;
                                 end if;
                              end loop;
                           end;
                        end if;

                        if Own_I > 0 then
                           if not Written (Own_I) then
                              declare
                                 O_T  : constant Node_Id   := Own_Types (Own_I);
                                 O_TI : constant Type_Info := Get_Type_Info (Ctx, O_T);
                                 O_FE : Field_Entry;
                                 O_Ok : Boolean := False;
                              begin
                                 Find_Field (D_Rec, P_Rec, Own_Defs (Own_I), O_Ok, O_FE);
                                 if O_Ok then
                                    declare
                                       Conv  : constant String :=
                                         Emit_Typed_Scalar_Convert
                                           (Ctx, To_String (Val_R), P_T, To_String (P_TI.Pir_Type),
                                            O_T, To_String (O_TI.Pir_Type), Check_Range => Ctx.Enable_Checks);
                                       O_SP  : constant String   := Elem_Storage_Pir_Type (Ctx, O_TI);
                                       O_Al  : constant Positive := Natural'Max (1, Elem_Storage_Align (O_TI));
                                       St_V  : Unbounded_String;
                                    begin
                                       if O_SP /= To_String (O_TI.Pir_Type) then
                                          St_V := To_Unbounded_String
                                            (Emit_Int_Convert (Ctx, Conv, To_String (O_TI.Pir_Type), O_SP, O_TI.Is_Unsigned));
                                       else
                                          St_V := To_Unbounded_String (Conv);
                                       end if;
                                       Pir_Emit.Emit_Inst
                                         (Ctx.E, "store." & O_SP & " " & To_String (St_V) & ", "
                                          & Field_Ptr (O_FE.Byte_Offset) & ", align " & Pir_Emit.Img (O_Al));
                                       Written (Own_I) := True;
                                       Own_I64 (Own_I) :=
                                         To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Conv, To_String (O_TI.Pir_Type), O_TI.Is_Unsigned));
                                    end;
                                 end if;
                              end;
                           elsif Ctx.Enable_Checks then
                              declare
                                 Neq : constant String := Pir_Emit.Next_Reg (Ctx.E, "sdne");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (Val64) & ", " & To_String (Own_I64 (Own_I)));
                                 Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                              end;
                           end if;
                        elsif Ctx.Enable_Checks then
                           declare
                              EV    : constant Expr_Val := Emit_Expr (Ctx, Expr_N, P_T);
                              Exp64 : constant String   :=
                                Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), P_TI.Is_Unsigned);
                              Neq   : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sdne");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (Val64) & ", " & Exp64);
                              Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                           end;
                        end if;
                     end;
                  end Sync_One;
               begin
                  Collect_Visible_Discs (D_Rec, Own_Defs, Own_Types, Own_Cnt);
                  Collect_Visible_Discs (P_Rec, Par_Defs, Par_Types, Par_Cnt);
                  for I in 1 .. List_Length (Assocs) loop
                     declare
                        A_N    : constant Node_Id  := List_Item (Assocs, I);
                        A_R    : constant Node_Rec := Get_Node (A_N);
                        Expr_N : constant Node_Id  := Sel_Node (A_R.Elem_Kind = An_Association, A_R.C2, A_N);
                     begin
                        if A_R.Elem_Kind = An_Association and then List_Length (A_R.L1) > 0 then
                           for S in 1 .. List_Length (A_R.L1) loop
                              declare
                                 Want : constant String := To_Lower (Name_Text (Get_Node (List_Item (A_R.L1, S)).Name));
                              begin
                                 for PI in 1 .. Par_Cnt loop
                                    if To_Lower (Name_Text (Get_Node (Par_Defs (PI)).Name)) = Want then
                                       Sync_One (PI, Expr_N);
                                       exit;
                                    end if;
                                 end loop;
                              end;
                           end loop;
                        else
                           Pos_K := Pos_K + 1;
                           if Pos_K <= Par_Cnt then
                              Sync_One (Pos_K, Expr_N);
                           end if;
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;
   end Sync_Derived_Discs_From_Parent;

   -- Resolve a stream attribute subprogram, following renaming-as-body inside generic
   -- instantiations (where Emit_Decl_Item aliases the renaming node in Ctx.Subps) and
   -- unwrapping subprogram renamings.
   function Resolve_Stream_Subp (Ctx : A95_CG_State.Context; Subp_D : Node_Id) return Subp_Info is
      Cur : Node_Id := Subp_D;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Elem_Kind = A_Declaration
              and then (CR.Decl_Kind = A_Procedure_Declaration or else CR.Decl_Kind = A_Function_Declaration)
              and then Node_Valid (CR.Sem_Body)
              and then Get_Node (CR.Sem_Body).Elem_Kind = A_Declaration
              and then (Get_Node (CR.Sem_Body).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (CR.Sem_Body).Decl_Kind = A_Function_Renaming_Declaration)
              and then Get_Node (CR.Sem_Body).Is_Part_Of_Instance
            then
               Cur := CR.Sem_Body;
            elsif CR.Elem_Kind = A_Declaration
              and then (CR.Decl_Kind = A_Procedure_Renaming_Declaration or else CR.Decl_Kind = A_Function_Renaming_Declaration)
              and then not Subp_Maps.Contains (Ctx.Subps, Cur)
              and then Node_Valid (CR.C2)
            then
               declare
                  T  : Node_Id := CR.C2;
                  TR : constant Node_Rec := Get_Node (T);
               begin
                  if Node_Valid (TR.Sem_Decl) then
                     T := TR.Sem_Decl;
                  elsif Node_Valid (TR.Sem_Def) then
                     T := Decl_Of_Def_Name (TR.Sem_Def);
                  elsif TR.Expr_Kind = A_Selected_Component and then Node_Valid (TR.C2) then
                     if Node_Valid (Get_Node (TR.C2).Sem_Decl) then
                        T := Get_Node (TR.C2).Sem_Decl;
                     elsif Node_Valid (Get_Node (TR.C2).Sem_Def) then
                        T := Decl_Of_Def_Name (Get_Node (TR.C2).Sem_Def);
                     end if;
                  end if;
                  if Node_Valid (T) and then T /= Cur then
                     Cur := T;
                  else
                     exit;
                  end if;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return Resolve_Or_Register_Subp (Ctx, Cur);
   end Resolve_Stream_Subp;

   -- RM 3.5(28): Widen an 8-bit String slice to a 16-bit Wide_String slice on
   -- secondary stack for T'Wide_Image.
   procedure Widen_String_Slice_To_Wide
     (Ctx : A95_CG_State.Context;
      Res : in out Expr_Val)
   is
   begin
      if Res.Kind /= EK_Slice
        or else Ctx.Sem = null
        or else not Node_Valid (Ctx.Sem.Std.Wide_String_Decl)
      then
         return;
      end if;
      declare
         Comp_T : Node_Id := Nil_Node_Id;
         Comp_S : Natural := 1;
      begin
         if Node_Valid (Res.Ada_Type) then
            Comp_T := Array_Component_Type (Res.Ada_Type);
         end if;
         if Node_Valid (Comp_T) then
            Comp_S := Get_Type_Info (Ctx, Comp_T).Byte_Size;
         end if;
         if Comp_S = 1 then
            declare
               F64     : Unbounded_String;
               L64     : Unbounded_String;
               Len64   : Unbounded_String;
               Bytes64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wib");
               Alloc_S : constant String := Pir_Emit.Next_Reg (Ctx.E, "wisz");
               WBuf    : Unbounded_String;
               IV_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "wiiv");
               Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wi_h");
               Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wi_b");
               End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wi_e");
               Cur_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wii");
               Cond    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wic");
               Src_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wisp");
               B8      : constant String := Pir_Emit.Next_Reg (Ctx.E, "wi8");
               C16     : constant String := Pir_Emit.Next_Reg (Ctx.E, "wi16");
               Dst_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "widp");
               Nxt_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "win");
            begin
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Res, 1, F64, L64);
               Len64 := To_Unbounded_String
                 (A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64)));
               Pir_Emit.Emit_Inst (Ctx.E, Bytes64 & " = shl.i64 " & To_String (Len64) & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, Alloc_S & " = max_s.i64 " & Bytes64 & ", 2");
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_S & ", 2", "ptr", WBuf, Nounwind => True);
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca i64, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
               Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
               Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
               Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Len64));
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
               Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
               Pir_Emit.Emit_Inst (Ctx.E, Src_P & " = ptr_add.i64 " & To_String (Res.Reg) & ", " & Cur_I);
               Pir_Emit.Emit_Inst (Ctx.E, B8 & " = load.i8 " & Src_P & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, C16 & " = zext.i16 " & B8);
               Pir_Emit.Emit_Inst (Ctx.E, Dst_P & " = elem_ptr i16, " & To_String (WBuf) & ", " & Cur_I);
               Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & C16 & ", " & Dst_P & ", align 2");
               Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
               Pir_Emit.Emit_Label (Ctx.E, End_L);
               Res.Reg            := WBuf;
               Res.Ada_Type       := Ctx.Sem.Std.Wide_String_Decl;
               Res.Align          := 2;
               Res.NDims          := 1;
               Res.First_Regs (1) := F64;
               Res.Last_Regs (1)  := L64;
            end;
         end if;
      end;
   end Widen_String_Slice_To_Wide;

   function Is_Std_Character_Type (Ctx : A95_CG_State.Context; T : Node_Id) return Boolean is
      FT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (T));
   begin
      if Ctx.Sem = null or else not Node_Valid (FT) then
         return False;
      end if;
      return FT = Ctx.Sem.Std.Character_Decl or else FT = Ctx.Sem.Std.Wide_Char_Decl;
   end Is_Std_Character_Type;

   function Eval_Array_Pfx (Ctx : A95_CG_State.Context; Pfx_Node : Node_Id) return Expr_Val is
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

   function Find_Real_Sem (Ctx : A95_CG_State.Context; T : Node_Id) return Sem_Info_Rec is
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
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, N);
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
               FR  : Node_Rec := CR;
               Nxt : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (FT) then
                  FR := Get_Node (FT);
               end if;
               if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication then
                  Nxt := Resolve_Type_Mark (CR.C1);
               elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                 and then Node_Valid (CR.C2)
               then
                  Nxt := Resolve_Type_Mark (CR.C2);
               elsif Node_Valid (FR.C2)
                 and then Get_Node (FR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (FR.C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (FR.C2).C1)
               then
                  Nxt := Resolve_Type_Mark (Get_Node (FR.C2).C1);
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

   function Pick_Real_Attr_Type (Ctx : A95_CG_State.Context; Res_T, Target_Type : Node_Id) return Node_Id is
   begin
      if Node_Valid (Res_T) and then (Ctx.Sem = null or else not Is_Universal (Ctx.Sem, Res_T)) then
         return Res_T;
      elsif Node_Valid (Target_Type) and then (Ctx.Sem = null or else not Is_Universal (Ctx.Sem, Target_Type)) then
         return Target_Type;
      elsif Node_Valid (Res_T) then
         return Res_T;
      else
         return Target_Type;
      end if;
   end Pick_Real_Attr_Type;

   function Emit_Real_Attr_Val
     (Ctx         : A95_CG_State.Context;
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
            PT   : constant String := Opt_Pir_Type (ETI.Pir_Type, "i64");
            Bits : constant Natural := Int_Bits_Of_Pir (PT);
            Sm   : constant Univ_Real := Get_Fixed_Small_UR (Ctx, ET);
            Min  : Integer_64;
            Max  : Integer_64;
            Sc   : Integer_64 := 0;
            Fits : Boolean    := False;
         begin
            case Bits is
               when 8 =>
                  Min := -128;
                  Max := 127;
               when 16 =>
                  Min := -32768;
                  Max := 32767;
               when 32 =>
                  Min := -2_147_483_648;
                  Max := 2_147_483_647;
               when others =>
                  Min := Integer_64'First;
                  Max := Integer_64'Last;
            end case;
            if Sm > Real_Zero then
               begin
                  declare
                     -- RM 4.9(38)/A.5.4(3): consistent with S'Machine_Rounds = False for fixed-point
                     BI : constant Big_Int := Trunc_To_Int (UR / Sm);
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
            PT : constant String := A95_Containers.Sel_Str (ETI.Is_Float and then Length (ETI.Pir_Type) > 0, To_String (ETI.Pir_Type), "f64");
         begin
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := ET;
            Res.Pir_Type := To_Unbounded_String (PT);
            if PT = "f32" then
               Res.Align := 4;
            else
               Res.Align := 8;
            end if;
            Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, A95_Univ.To_F64 (UR), PT, Prefix));
            return Res;
         end;
      end if;
   end Emit_Real_Attr_Val;

   function Emit_F64_Attr_Val
     (Ctx         : A95_CG_State.Context;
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
            PT : constant String := A95_Containers.Sel_Str (ETI.Is_Float and then Length (ETI.Pir_Type) > 0, To_String (ETI.Pir_Type), "f64");
         begin
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := ET;
            Res.Pir_Type := To_Unbounded_String (PT);
            if PT = "f32" then
               Res.Align := 4;
            else
               Res.Align := 8;
            end if;
            Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, FV, PT, Prefix));
            return Res;
         end;
      end if;
   end Emit_F64_Attr_Val;

   function Attr_Fixed_Aft (Ctx : A95_CG_State.Context; T : Node_Id) return Natural is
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
     (Ctx       : A95_CG_State.Context;
      S_Ptr     : String;
      Item_Val  : Expr_Val;
      T         : Node_Id;
      Is_Output : Boolean);

   procedure Emit_Stream_Read_Type
     (Ctx           : A95_CG_State.Context;
      S_Ptr         : String;
      Dst_Ptr       : String;
      T             : Node_Id;
      Include_Discs : Boolean := False);

   procedure Emit_Stream_Read_Raw
     (Ctx     : A95_CG_State.Context;
      S_Ptr   : String;
      Dst_Ptr : String;
      Len_I64 : String);

   function Emit_Class_Wide_Stream_Input
     (Ctx     : A95_CG_State.Context;
      S_Ptr   : String;
      CW_Type : Node_Id) return Expr_Val;

   -- =========================================================================
   -- Main Attribute Evaluator
   -- =========================================================================

   function Emit_Attribute
     (Ctx         : A95_CG_State.Context;
      Node        : Node_Id;
      Target_Type : Node_Id := Nil_Node_Id) return Expr_Val
   is
      Raw      : constant Node_Rec := Get_Node (Node);
      Is_FCall : constant Boolean :=
        Raw.Elem_Kind = An_Expression and then Raw.Expr_Kind = A_Function_Call
        and then Node_Valid (Raw.C1) and then Get_Node (Raw.C1).Expr_Kind = An_Attribute_Reference;
      function Resolve_Attr_Rec return Node_Rec is
      begin
         if Is_FCall then
            return Get_Node (Raw.C1);
         else
            return Raw;
         end if;
      end Resolve_Attr_Rec;

      function Resolve_Args_Slice (Attr_R : Node_Rec) return List_Slice is
      begin
         if Is_FCall then
            return Raw.L1;
         else
            return Attr_R.L1;
         end if;
      end Resolve_Args_Slice;

      R        : constant Node_Rec := Resolve_Attr_Rec;
      Pfx      : constant Node_Id := R.C1;
      Args     : constant List_Slice := Resolve_Args_Slice (R);
      AK       : constant Asis.Attribute_Kinds := R.Attr_Kind;
      Attr_Low : constant String := Safe_Name_Low (R.C2);
      Res_T    : constant Node_Id :=
        Sel_Node (Node_Valid (Raw.Sem_Type), Raw.Sem_Type,
                  Sel_Node (Node_Valid (R.Sem_Type), R.Sem_Type, Target_Type));
      Bool_T   : Node_Id := Nil_Node_Id;
      Int_T    : Node_Id := Nil_Node_Id;
      Res      : Expr_Val;
      Pfx_T    : Node_Id := Nil_Node_Id;
      Is_Ty    : Boolean := False;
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
         PT : constant String    := Opt_Pir_Type (TI.Pir_Type, "i32");
         function Emit_U64_Local (Val : Unsigned_64; P : String; Pfx_S : String) return String is
            R : constant String := Pir_Emit.Next_Reg (Ctx.E, Pfx_S);
            S : constant String := Unsigned_64'Image (Val);
            T : constant String := Strip_Lead_Space (S);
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
               RT_Use : constant Node_Id := Sel_Node (Node_Valid (Root_T), Root_T, T);
            begin
               if TI.Has_Enum_Rep then
                  declare
                     RTDef : constant Node_Id := Safe_C2 (RT_Use);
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
            elsif not TI.Is_Unsigned and then Src_Uns and then Val_Pir = "i64" then
               -- Unsigned 64-bit source to signed base: >= 2**63 (bit 63 set) is out of range
               declare
                  Ov : constant String := Pir_Emit.Next_Reg (Ctx.E, "brco");
                  B1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "brc1");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Ov  & " = cmp_lt_s.i64 " & V64 & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, BL  & " = cmp_lt_s.i64 " & V64 & ", " & L64);
                  Pir_Emit.Emit_Inst (Ctx.E, BH  & " = cmp_gt_s.i64 " & V64 & ", " & H64);
                  Pir_Emit.Emit_Inst (Ctx.E, B1  & " = or.i8 " & Ov & ", " & BL);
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

      function Box_Float_Attr_Result (DT : Node_Id; PT : String; Out64 : String) return Expr_Val is
         R : Expr_Val;
      begin
         R.Kind     := EK_Scalar;
         R.Ada_Type := DT;
         R.Pir_Type := To_Unbounded_String (PT);
         if PT = "f32" then
            R.Align := 4;
         else
            R.Align := 8;
         end if;
         if PT = "f32" then
            declare
               F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & Out64);
               R.Reg := To_Unbounded_String (F32);
            end;
         else
            R.Reg := To_Unbounded_String (Out64);
         end if;
         return R;
      end Box_Float_Attr_Result;

      procedure Emit_Attr_Scalar_Image (Handled : out Boolean; Res_Out : out Expr_Val) is
         function Inner return Expr_Val is
            Res : Expr_Val;
         begin
            Handled := True;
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
                           if AK = A_First_Attribute then
                              Raw := Lo;
                           else
                              Raw := Hi;
                           end if;
                           Res.Kind     := EK_Scalar;
                           if Node_Valid (Res_T) then
                              Res.Ada_Type := Res_T;
                           else
                              Res.Ada_Type := Pfx_T;
                           end if;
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
                              Len_V : Integer_64 := 0;
                              Val   : Integer_64 := 0;
                              Idx_T : Node_Id := TI.Dims (Dim).Idx_Type;
                              RP    : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
                              C_R   : Unbounded_String;
                              Out_R : Unbounded_String;
                           begin
                              if Hi_V >= Lo_V then
                                 Len_V := Hi_V - Lo_V + 1;
                              end if;
                              if AK = A_First_Attribute then
                                 Val := Lo_V;
                              elsif AK = A_Last_Attribute then
                                 Val := Hi_V;
                              else
                                 Val := Len_V;
                              end if;
                              if not Node_Valid (Idx_T) then
                                 Idx_T := Array_Index_Type (Pfx_T, Dim);
                              end if;
                              C_R := To_Unbounded_String (Emit_Int_Const (Ctx, Val, "i64", "ab"));
                              if (AK = A_First_Attribute or else AK = A_Last_Attribute)
                                and then Node_Valid (Idx_T)
                                and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep
                              then
                                 declare
                                    Rep_R : constant String := Emit_Enum_Pos_To_Rep (Ctx, To_String (C_R), "i64", Idx_T);
                                    EPir  : constant String := To_String (Get_Type_Info (Ctx, Idx_T).Pir_Type);
                                 begin
                                    Out_R := To_Unbounded_String (Emit_Int_Convert (Ctx, Rep_R, EPir, RP, False));
                                 end;
                              else
                                 Out_R := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "ab"));
                              end if;
                              Res.Kind     := EK_Scalar;
                              if Node_Valid (Res_T) then
                                 Res.Ada_Type := Res_T;
                              else
                                 Res.Ada_Type := Int_T;
                              end if;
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
                                 V64 := To_Unbounded_String
                                   (A95_CG_Expr.Arrays.Emit_Dim_Len_I64
                                      (Ctx, To_String (F64), To_String (L64),
                                       A95_CG_Expr.Arrays.Is_Dim_Unsigned_64 (Ctx, Pfx_T, Dim)));
                              end if;
                              Res.Kind     := EK_Scalar;
                              if Node_Valid (Res_T) then
                                 Res.Ada_Type := Res_T;
                              else
                                 Res.Ada_Type := Int_T;
                              end if;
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
                  Idx_T : Node_Id := Nil_Node_Id;
                  V64   : Unbounded_String;
               begin
                  if Node_Valid (Arr.Ada_Type) then
                     Idx_T := Array_Index_Type (Arr.Ada_Type, Dim);
                  end if;
                  A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Arr, Dim, F64, L64);
                  if AK = A_First_Attribute then
                     V64 := F64;
                  elsif AK = A_Last_Attribute then
                     V64 := L64;
                  else
                     V64 := To_Unbounded_String
                       (A95_CG_Expr.Arrays.Emit_Dim_Len_I64
                          (Ctx, To_String (F64), To_String (L64),
                           A95_CG_Expr.Arrays.Is_Dim_Unsigned_64 (Ctx, Arr.Ada_Type, Dim)));
                  end if;
                  Res.Kind     := EK_Scalar;
                  if Node_Valid (Res_T) then
                     Res.Ada_Type := Res_T;
                  else
                     Res.Ada_Type := Int_T;
                  end if;
                  Res.Pir_Type := To_Unbounded_String (RP);
                  Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                  if (AK = A_First_Attribute or else AK = A_Last_Attribute)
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
               AV    : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), Pfx_T);
               ET    : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, AV.Ada_Type);
               ATI   : constant Type_Info := Get_Type_Info (Ctx, ET);
               RP    : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Pos_R : Unbounded_String;
            begin
               if ATI.Has_Enum_Rep then
                  Pos_R := To_Unbounded_String
                    (Emit_Enum_Rep_To_Pos (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), ET));
               else
                  Pos_R := AV.Reg;
               end if;
               Res.Kind     := EK_Scalar;
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Int_T;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String
                 (Emit_Int_Convert (Ctx, To_String (Pos_R), To_String (AV.Pir_Type), RP,
                  A95_Containers.Sel_Bool (ATI.Has_Enum_Rep, False, ATI.Is_Unsigned)));
               return Res;
            end;

         when A_Val_Attribute =>
            declare
               AV     : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1));
               DT     : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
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
               DT      : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               Base_T  : constant Node_Id := Base_Type_Decl (DT);
               DTI     : constant Type_Info := Get_Type_Info (Ctx, Base_T);
               AV      : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               PT      : constant String := To_String (DTI.Pir_Type);
               VR_U    : Unbounded_String;
            begin
               if To_String (AV.Pir_Type) = PT then
                  VR_U := AV.Reg;
               elsif DTI.Is_Float then
                  VR_U := To_Unbounded_String
                    (Emit_Typed_Scalar_Convert (Ctx, To_String (AV.Reg), AV.Ada_Type, To_String (AV.Pir_Type), Base_T, PT, False));
               else
                  VR_U := To_Unbounded_String
                    (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), PT, DTI.Is_Unsigned));
               end if;
               declare
                  VR : constant String := To_String (VR_U);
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
                     Pir_Emit.Emit_Inst (Ctx.E, Next64 & " = " & A95_Containers.Sel_Str (Is_Succ, "add.i64 ", "sub.i64 ") & Pos64 & ", 1");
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
                          Sel_I64 (Is_Succ, 16#7FF0_0000_0000_0000#, -16#0010_0000_0000_0000#);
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
                        ZSub  : constant String := Emit_Int_Const (Ctx, Sel_I64 (Is_Succ, 1, -2_147_483_647), "i32", "zsub");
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
                           Op  : constant String := A95_Containers.Sel_Str (Is_Succ, "add_ovf_s.", "sub_ovf_s.");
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
                        Pir_Emit.Emit_Inst (Ctx.E, R2 & " = " & A95_Containers.Sel_Str (Is_Succ, "add.", "sub.") & PT & " " & VR & ", " & One);
                     end if;
                     Res.Reg := To_Unbounded_String (R2);
                  end;
               end if;
               return Res;
               end;
            end;

         -- ===================================================================
         -- 'Min, 'Max
         -- ===================================================================
         when A_Min_Attribute | A_Max_Attribute =>
            declare
               Is_Min : constant Boolean := (AK = A_Min_Attribute);
               DT     : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI    : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT     : constant String := To_String (DTI.Pir_Type);
               V1     : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               V2     : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2), DT);
               R1_U   : Unbounded_String;
               R2_U   : Unbounded_String;
               Out_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mm");
            begin
               if To_String (V1.Pir_Type) = PT then
                  R1_U := V1.Reg;
               elsif DTI.Is_Float then
                  R1_U := To_Unbounded_String
                    (Emit_Typed_Scalar_Convert (Ctx, To_String (V1.Reg), V1.Ada_Type, To_String (V1.Pir_Type), DT, PT, False));
               else
                  R1_U := To_Unbounded_String
                    (Emit_Int_Convert (Ctx, To_String (V1.Reg), To_String (V1.Pir_Type), PT, DTI.Is_Unsigned));
               end if;
               if To_String (V2.Pir_Type) = PT then
                  R2_U := V2.Reg;
               elsif DTI.Is_Float then
                  R2_U := To_Unbounded_String
                    (Emit_Typed_Scalar_Convert (Ctx, To_String (V2.Reg), V2.Ada_Type, To_String (V2.Pir_Type), DT, PT, False));
               else
                  R2_U := To_Unbounded_String
                    (Emit_Int_Convert (Ctx, To_String (V2.Reg), To_String (V2.Pir_Type), PT, DTI.Is_Unsigned));
               end if;
               if DTI.Is_Float then
                  Pir_Emit.Emit_Inst
                    (Ctx.E, Out_R & " = " & A95_Containers.Sel_Str (Is_Min, "fmin.", "fmax.") & PT & " " & To_String (R1_U) & ", " & To_String (R2_U));
               elsif DTI.Is_Unsigned then
                  Pir_Emit.Emit_Inst
                    (Ctx.E, Out_R & " = " & A95_Containers.Sel_Str (Is_Min, "min_u.", "max_u.") & PT & " " & To_String (R1_U) & ", " & To_String (R2_U));
               else
                  Pir_Emit.Emit_Inst
                    (Ctx.E, Out_R & " = " & A95_Containers.Sel_Str (Is_Min, "min_s.", "max_s.") & PT & " " & To_String (R1_U) & ", " & To_String (R2_U));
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
               MT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               MTI : constant Type_Info := Get_Type_Info (Ctx, MT);
               RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
            begin
               Res.Kind     := EK_Scalar;
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Int_T;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (MTI.Modulus_U64), RP, "mod"));
               return Res;
            end;

         -- ===================================================================
         -- 'Image / 'Wide_Image
         -- ===================================================================
         when An_Image_Attribute | A_Wide_Image_Attribute =>
            declare
               DT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Nil_Node_Id);
               AV  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               ET  : constant Node_Id := Sel_Node (Node_Valid (DT), DT, AV.Ada_Type);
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
                     Res := Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               elsif Is_Enumeration (ET) then
                  declare
                     Cnt   : Natural := 0;
                     Tbl_U : Unbounded_String;
                     TP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "et");
                     Pos_R : Unbounded_String;
                     Idx   : Unbounded_String;
                     EP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ep");
                     SP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "es");
                  begin
                     Ensure_Enum_Image_Table (Ctx, ET, Cnt, Tbl_U);
                     if ETI.Has_Enum_Rep then
                        Pos_R := To_Unbounded_String
                          (Emit_Enum_Rep_To_Pos (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), ET));
                     else
                        Pos_R := AV.Reg;
                     end if;
                     Idx := To_Unbounded_String
                       (Emit_Widen_To_I64
                          (Ctx, To_String (Pos_R), To_String (AV.Pir_Type),
                           A95_Containers.Sel_Bool (ETI.Has_Enum_Rep, False, ETI.Is_Unsigned)));
                     if Ctx.Enable_Checks and then Cnt > 0 then
                        declare
                           Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "eb");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Bad & " = cmp_ge_u.i64 " & To_String (Idx) & ", " & Pir_Emit.Img (Cnt));
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     end if;
                     Pir_Emit.Emit_Inst (Ctx.E, TP & " = addr " & To_String (Tbl_U));
                     Pir_Emit.Emit_Inst (Ctx.E, EP & " = elem_ptr ptr, " & TP & ", " & To_String (Idx));
                     Pir_Emit.Emit_Inst (Ctx.E, SP & " = load.ptr " & EP & ", align 8");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", SP, "i32", Len, Nounwind => True);
                     Res := Make_String_Slice_From_Buf (Ctx, SP, To_String (Len));
                  end;
               elsif ETI.Is_Float then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "64, 8", "ptr", Buf, Nounwind => True);
                  declare
                     F64  : Unbounded_String := AV.Reg;
                     Digs : Natural := Sel_Nat (To_String (ETI.Pir_Type) = "f32", 6, 15);
                  begin
                     if Ctx.Sem /= null and then Node_Valid (ET) then
                        if Has_Sem (ET) and then Get_Sem (Ctx.Sem, ET).Digits_Val > 0 then
                           Digs := Get_Sem (Ctx.Sem, ET).Digits_Val;
                        elsif Has_Sem (Full_Type_Decl (ET)) and then Get_Sem (Ctx.Sem, Full_Type_Decl (ET)).Digits_Val > 0 then
                           Digs := Get_Sem (Ctx.Sem, Full_Type_Decl (ET)).Digits_Val;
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
                     Res := Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               elsif ETI.Is_Fixed then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "64, 8", "ptr", Buf, Nounwind => True);
                  declare
                     LF_Decl : Node_Id := Nil_Node_Id;
                     Aft     : constant Natural := Attr_Fixed_Aft (Ctx, ET);
                     F64     : Unbounded_String;
                  begin
                     if Ctx.Sem /= null then
                        LF_Decl := Ctx.Sem.Std.Long_Float_Decl;
                     end if;
                     F64 := To_Unbounded_String
                       (Emit_Typed_Scalar_Convert
                          (Ctx, To_String (AV.Reg), ET, To_String (AV.Pir_Type), LF_Decl, "f64", False));
                     Emit_Call_Or_Invoke
                       (Ctx, "@__ada_img_fixed",
                        To_String (F64) & ", " & Pir_Emit.Img (Aft) & ", " & To_String (Buf),
                        "i32", Len);
                     Res := Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               elsif ETI.Is_Modular then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "64, 8", "ptr", Buf, Nounwind => True);
                  declare
                     U64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), True);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_img_u64", U64 & ", " & To_String (Buf), "i32", Len);
                     Res := Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               else
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "64, 8", "ptr", Buf, Nounwind => True);
                  declare
                     I64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_img_i64", I64 & ", " & To_String (Buf), "i32", Len);
                     Res := Make_String_Slice_From_Buf (Ctx, To_String (Buf), To_String (Len));
                  end;
               end if;

               if AK = A_Wide_Image_Attribute then
                  Widen_String_Slice_To_Wide (Ctx, Res);
                  -- RM 3.5(28): For graphic Wide_Character values in 16#0100# .. 16#FFFD#,
                  -- preserve the full 16-bit codepoint in the widened 3-character "'X'" image.
                  if Is_Std_Character_Type (Ctx, ET) and then ETI.Byte_Size = 2 then
                     declare
                        C16    : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i16", True);
                        Ge256  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wcge");
                        LeFFFD : constant String := Pir_Emit.Next_Reg (Ctx.E, "wcle");
                        Is_Bmp : constant String := Pir_Emit.Next_Reg (Ctx.E, "wcbmp");
                        PatchL : constant String := Pir_Emit.Next_Label (Ctx.E, "wc_pat");
                        DoneL  : constant String := Pir_Emit.Next_Label (Ctx.E, "wc_dn");
                        MidP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wcmid");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Ge256 & " = cmp_ge_u.i16 " & C16 & ", 256");
                        Pir_Emit.Emit_Inst (Ctx.E, LeFFFD & " = cmp_le_u.i16 " & C16 & ", 65533");
                        Pir_Emit.Emit_Inst (Ctx.E, Is_Bmp & " = and.i8 " & Ge256 & ", " & LeFFFD);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Bmp & ", " & PatchL & ", " & DoneL);
                        Pir_Emit.Emit_Label (Ctx.E, PatchL);
                        Pir_Emit.Emit_Inst (Ctx.E, MidP & " = elem_ptr i16, " & To_String (Res.Reg) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & C16 & ", " & MidP & ", align 2");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & DoneL);
                        Pir_Emit.Emit_Label (Ctx.E, DoneL);
                     end;
                  end if;
               end if;
               return Res;
            end;

         -- ===================================================================
         -- 'Value / 'Wide_Value
         -- ===================================================================
         when A_Value_Attribute | A_Wide_Value_Attribute =>
            declare
               DT     : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               Base_T : constant Node_Id := Base_Type_Decl (DT);
               DTI    : constant Type_Info := Get_Type_Info (Ctx, Base_T);
               Arg_TT : Node_Id := Nil_Node_Id;
               SV     : Expr_Val;
               SP     : Unbounded_String;
               SL     : Unbounded_String;
               PT     : constant String := To_String (DTI.Pir_Type);
            begin
               if AK = A_Wide_Value_Attribute and then Ctx.Sem /= null then
                  Arg_TT := Ctx.Sem.Std.Wide_String_Decl;
               end if;
               SV := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), Arg_TT);
               Extract_String_Ptr_Len (Ctx, SV, SP, SL);
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Base_T;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := DTI.Align;

               -- RM 3.5(40-55): 'Wide_Value receives a Wide_String (16-bit elements).
               -- For Wide_Character'Wide_Value, handle graphic wide character literals
               -- 'X' (including codepoints > 255) directly; otherwise narrow Wide_String
               -- to 8-bit String on secondary stack (raising Constraint_Error if > 255).
               if AK = A_Wide_Value_Attribute then
                  declare
                     SL64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (SL), "i32", False);
                     Is_WC : constant Boolean := Is_Std_Character_Type (Ctx, DT) and then DTI.Byte_Size = 2;
                     WC_Ok : constant String := Pir_Emit.Next_Label (Ctx.E, "wv_wcg");
                     WC_NR : constant String := Pir_Emit.Next_Label (Ctx.E, "wv_nrw");
                     WC_Dn : constant String := Pir_Emit.Next_Label (Ctx.E, "wv_dn");
                     WC_Av : constant String := Pir_Emit.Next_Reg (Ctx.E, "wv_res");
                  begin
                     if Is_WC then
                        declare
                           Lo_V   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvl");
                           Hi_V   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvh");
                           L1_H   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvlh");
                           L1_B   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvlb");
                           L1_E   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvle");
                           L2_H   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvhh");
                           L2_B   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvhb");
                           L2_E   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvhe");
                           Cur_L  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvcl");
                           Cur_H  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvch");
                           Cnd1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvc1");
                           P1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvp1");
                           Ch1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvch1");
                           Sp1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvsp1");
                           Nx1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvn1");
                           L1_N   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvln");
                           Cnd2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvc2");
                           HSub   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvhs");
                           P2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvp2");
                           Ch2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvch2");
                           Sp2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvsp2");
                           L2_N   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvhn");
                           TLen   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvtl");
                           Is3    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvis3");
                           QChk   : constant String := Pir_Emit.Next_Label (Ctx.E, "wvqc");
                           QP1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvqp1");
                           QP2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvqp2");
                           QC1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvqc1");
                           QC2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvqc2");
                           Q1Ok   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvq1");
                           Q2Ok   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvq2");
                           QBoth  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvqb");
                           LoP1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvlp1");
                           LoP2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvlp2");
                           MP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvmp");
                           Mid    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvmid");
                           B_Lt32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvlt");
                           B_Ge7F : constant String := Pir_Emit.Next_Reg (Ctx.E, "wv7f");
                           B_Le9F : constant String := Pir_Emit.Next_Reg (Ctx.E, "wv9f");
                           B_C1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvc1r");
                           B_FFFE : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvfe");
                           B_Bad1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvb1");
                           B_Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvbd");
                        begin
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, Lo_V & " = alloca i64, align 8");
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, Hi_V & " = alloca i64, align 8");
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, WC_Av & " = alloca i16, align 2");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & Lo_V & ", align 8");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & SL64 & ", " & Hi_V & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L1_H);
                           Pir_Emit.Emit_Label (Ctx.E, L1_H);
                           Pir_Emit.Emit_Inst (Ctx.E, Cur_L & " = load.i64 " & Lo_V & ", align 8");
                           Pir_Emit.Emit_Inst (Ctx.E, Cnd1 & " = cmp_lt_s.i64 " & Cur_L & ", " & SL64);
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd1 & ", " & L1_B & ", " & L1_E);
                           Pir_Emit.Emit_Label (Ctx.E, L1_B);
                           Pir_Emit.Emit_Inst (Ctx.E, P1 & " = elem_ptr i16, " & To_String (SP) & ", " & Cur_L);
                           Pir_Emit.Emit_Inst (Ctx.E, Ch1 & " = load.i16 " & P1 & ", align 2");
                           Pir_Emit.Emit_Inst (Ctx.E, Sp1 & " = cmp_eq.i16 " & Ch1 & ", 32");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Sp1 & ", " & L1_N & ", " & L1_E);
                           Pir_Emit.Emit_Label (Ctx.E, L1_N);
                           Pir_Emit.Emit_Inst (Ctx.E, Nx1 & " = add.i64 " & Cur_L & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nx1 & ", " & Lo_V & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L1_H);
                           Pir_Emit.Emit_Label (Ctx.E, L1_E);
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L2_H);
                           Pir_Emit.Emit_Label (Ctx.E, L2_H);
                           Pir_Emit.Emit_Inst (Ctx.E, Cur_H & " = load.i64 " & Hi_V & ", align 8");
                           Pir_Emit.Emit_Inst (Ctx.E, Cnd2 & " = cmp_gt_s.i64 " & Cur_H & ", " & Cur_L);
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd2 & ", " & L2_B & ", " & L2_E);
                           Pir_Emit.Emit_Label (Ctx.E, L2_B);
                           Pir_Emit.Emit_Inst (Ctx.E, HSub & " = sub.i64 " & Cur_H & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, P2 & " = elem_ptr i16, " & To_String (SP) & ", " & HSub);
                           Pir_Emit.Emit_Inst (Ctx.E, Ch2 & " = load.i16 " & P2 & ", align 2");
                           Pir_Emit.Emit_Inst (Ctx.E, Sp2 & " = cmp_eq.i16 " & Ch2 & ", 32");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Sp2 & ", " & L2_N & ", " & L2_E);
                           Pir_Emit.Emit_Label (Ctx.E, L2_N);
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & HSub & ", " & Hi_V & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L2_H);
                           Pir_Emit.Emit_Label (Ctx.E, L2_E);
                           Pir_Emit.Emit_Inst (Ctx.E, TLen & " = sub.i64 " & Cur_H & ", " & Cur_L);
                           Pir_Emit.Emit_Inst (Ctx.E, Is3 & " = cmp_eq.i64 " & TLen & ", 3");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Is3 & ", " & QChk & ", " & WC_NR);
                           Pir_Emit.Emit_Label (Ctx.E, QChk);
                           Pir_Emit.Emit_Inst (Ctx.E, LoP1 & " = add.i64 " & Cur_L & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, LoP2 & " = add.i64 " & Cur_L & ", 2");
                           Pir_Emit.Emit_Inst (Ctx.E, QP1 & " = elem_ptr i16, " & To_String (SP) & ", " & Cur_L);
                           Pir_Emit.Emit_Inst (Ctx.E, QP2 & " = elem_ptr i16, " & To_String (SP) & ", " & LoP2);
                           Pir_Emit.Emit_Inst (Ctx.E, QC1 & " = load.i16 " & QP1 & ", align 2");
                           Pir_Emit.Emit_Inst (Ctx.E, QC2 & " = load.i16 " & QP2 & ", align 2");
                           Pir_Emit.Emit_Inst (Ctx.E, Q1Ok & " = cmp_eq.i16 " & QC1 & ", 39");
                           Pir_Emit.Emit_Inst (Ctx.E, Q2Ok & " = cmp_eq.i16 " & QC2 & ", 39");
                           Pir_Emit.Emit_Inst (Ctx.E, QBoth & " = and.i8 " & Q1Ok & ", " & Q2Ok);
                           Pir_Emit.Emit_Term (Ctx.E, "br " & QBoth & ", " & WC_Ok & ", " & WC_NR);
                           Pir_Emit.Emit_Label (Ctx.E, WC_Ok);
                           Pir_Emit.Emit_Inst (Ctx.E, MP & " = elem_ptr i16, " & To_String (SP) & ", " & LoP1);
                           Pir_Emit.Emit_Inst (Ctx.E, Mid & " = load.i16 " & MP & ", align 2");
                           Pir_Emit.Emit_Inst (Ctx.E, B_Lt32 & " = cmp_lt_u.i16 " & Mid & ", 32");
                           Pir_Emit.Emit_Inst (Ctx.E, B_Ge7F & " = cmp_ge_u.i16 " & Mid & ", 127");
                           Pir_Emit.Emit_Inst (Ctx.E, B_Le9F & " = cmp_le_u.i16 " & Mid & ", 159");
                           Pir_Emit.Emit_Inst (Ctx.E, B_C1 & " = and.i8 " & B_Ge7F & ", " & B_Le9F);
                           Pir_Emit.Emit_Inst (Ctx.E, B_FFFE & " = cmp_ge_u.i16 " & Mid & ", 65534");
                           Pir_Emit.Emit_Inst (Ctx.E, B_Bad1 & " = or.i8 " & B_Lt32 & ", " & B_C1);
                           Pir_Emit.Emit_Inst (Ctx.E, B_Bad & " = or.i8 " & B_Bad1 & ", " & B_FFFE);
                           Emit_Check_Fail_If (Ctx, B_Bad, Constraint_Error_Tag (Ctx));
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & Mid & ", " & WC_Av & ", align 2");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & WC_Dn);
                           Pir_Emit.Emit_Label (Ctx.E, WC_NR);
                        end;
                     end if;

                     -- Narrow Wide_String (i16 elements) -> 8-bit String buffer
                     declare
                        NSz  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wnsz");
                        NBuf : Unbounded_String;
                        IV   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wniv");
                        LH   : constant String := Pir_Emit.Next_Label (Ctx.E, "wn_h");
                        LB   : constant String := Pir_Emit.Next_Label (Ctx.E, "wn_b");
                        LE   : constant String := Pir_Emit.Next_Label (Ctx.E, "wn_e");
                        Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wni");
                        Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wnc");
                        WP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wnwp");
                        W16  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wn16");
                        HiB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wnhi");
                        B8   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wn8");
                        DP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wndp");
                        Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wnnx");
                     begin
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV & " = alloca i64, align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, NSz & " = max_s.i64 " & SL64 & ", 1");
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", NSz & ", 1", "ptr", NBuf, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV & ", align 8");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & LH);
                        Pir_Emit.Emit_Label (Ctx.E, LH);
                        Pir_Emit.Emit_Inst (Ctx.E, Idx & " = load.i64 " & IV & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & SL64);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & LB & ", " & LE);
                        Pir_Emit.Emit_Label (Ctx.E, LB);
                        Pir_Emit.Emit_Inst (Ctx.E, WP & " = elem_ptr i16, " & To_String (SP) & ", " & Idx);
                        Pir_Emit.Emit_Inst (Ctx.E, W16 & " = load.i16 " & WP & ", align 2");
                        Pir_Emit.Emit_Inst (Ctx.E, HiB & " = cmp_gt_u.i16 " & W16 & ", 255");
                        Emit_Check_Fail_If (Ctx, HiB, Constraint_Error_Tag (Ctx));
                        Pir_Emit.Emit_Inst (Ctx.E, B8 & " = trunc.i8 " & W16);
                        Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & To_String (NBuf) & ", " & Idx);
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & B8 & ", " & DP & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt & ", " & IV & ", align 8");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & LH);
                        Pir_Emit.Emit_Label (Ctx.E, LE);
                        SP := NBuf;
                     end;

                     if Is_WC then
                        declare
                           R32 : Unbounded_String;
                           R16 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvr16");
                           Fin : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvfin");
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_val_char", To_String (SP) & ", " & To_String (SL), "i32", R32);
                           Pir_Emit.Emit_Inst (Ctx.E, R16 & " = trunc.i16 " & To_String (R32));
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & R16 & ", " & WC_Av & ", align 2");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & WC_Dn);
                           Pir_Emit.Emit_Label (Ctx.E, WC_Dn);
                           Pir_Emit.Emit_Inst (Ctx.E, Fin & " = load.i16 " & WC_Av & ", align 2");
                           Res.Reg := To_Unbounded_String (Fin);
                           return Res;
                        end;
                     end if;
                  end;
               end if;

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
                     Cnt   : Natural := 0;
                     Tbl_U : Unbounded_String;
                     TP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "et");
                     R32   : Unbounded_String;
                  begin
                     Ensure_Enum_Image_Table (Ctx, DT, Cnt, Tbl_U);
                     Pir_Emit.Emit_Inst (Ctx.E, TP & " = addr " & To_String (Tbl_U));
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
                     LF_Decl : Node_Id := Nil_Node_Id;
                     RF      : Unbounded_String;
                     CV      : Unbounded_String;
                  begin
                     if Ctx.Sem /= null then
                        LF_Decl := Ctx.Sem.Std.Long_Float_Decl;
                     end if;
                     Emit_Call_Or_Invoke (Ctx, "@__ada_val_f64", To_String (SP) & ", " & To_String (SL), "f64", RF);
                     CV := To_Unbounded_String
                       (Emit_Typed_Scalar_Convert
                          (Ctx, To_String (RF), LF_Decl, "f64", Base_T, PT, Check_Range => True));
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
               DT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Nil_Node_Id);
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
                           SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, DT);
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
                                       -- Exact RM A.1(35) Character'Image lengths for Lo_P .. Hi_P
                                       declare
                                          function Char_Img_Width (P : Integer_64) return Integer_64 is
                                          begin
                                             case P is
                                                when 0 .. 7 | 16 .. 24 | 26 .. 27 | 127 =>
                                                   return 3; -- NUL..BEL, DLE..CAN, SUB, ESC, DEL
                                                when 8 .. 15 | 25 | 28 .. 31 =>
                                                   return 2; -- BS..SI, EM, FS..US
                                                when 128 | 129 | 132 | 153 =>
                                                   return 12; -- RESERVED_128, RESERVED_129, RESERVED_132, RESERVED_153
                                                when 141 | 149 | 156 | 158 =>
                                                   return 2; -- RI, MW, ST, PM
                                                when 130 .. 131 | 133 .. 140 | 142 .. 148 | 150 .. 152
                                                   | 154 .. 155 | 157 | 159 =>
                                                   return 3; -- BPH, NBH, NEL, ..., APC
                                                when others =>
                                                   return 3; -- graphic character 'c'
                                             end case;
                                          end Char_Img_Width;
                                          Max_W : Integer_64 := 0;
                                          CW    : Integer_64;
                                       begin
                                          for P in Integer_64'Max (0, Lo_P) .. Integer_64'Min (255, Hi_P) loop
                                             CW := Char_Img_Width (P);
                                             if CW > Max_W then
                                                Max_W := CW;
                                             end if;
                                          end loop;
                                          W := Max_W;
                                       end;
                                    else
                                       declare
                                          Full_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (DT));
                                          TDef   : constant Node_Id := Safe_C2 (Full_T);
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
                                                      L  : constant Integer_64 := Integer_64 (Safe_Name_Len (DN));
                                                   begin
                                                      if L > W then
                                                         W := L;
                                                      end if;
                                                   end;
                                                end loop;
                                             end;
                                          elsif Full_T = Ctx.Sem.Std.Boolean_Decl then
                                             -- FALSE (5) if 0 in range, else TRUE (4)
                                             if Lo_P = 0 then
                                                W := 5;
                                             else
                                                W := 4;
                                             end if;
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
                                    if Node_Valid (Res_T) then
                                       Res.Ada_Type := Res_T;
                                    else
                                       Res.Ada_Type := Int_T;
                                    end if;
                                    Res.Pir_Type := To_Unbounded_String (RP);
                                    Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                                    Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Fin_W, "i64", RP, False));
                                    return Res;
                                 end;
                              end if;
                           end;
                        elsif Is_Enumeration (DT) and then not Is_Base_Pfx then
                           -- RM 3.5(39): Dynamic enumeration subtype 'Width (evaluated from subtype bounds!)
                           declare
                              BTy, Lo_R, Hi_R : Unbounded_String;
                              Full_T          : constant Node_Id := Full_Type_Decl (Root_Type_Decl (DT));
                              TDef            : constant Node_Id := Safe_C2 (Full_T);
                           begin
                              Emit_Type_Bounds (Ctx, DT, BTy, Lo_R, Hi_R);
                              if Length (Lo_R) > 0 and then Length (Hi_R) > 0 then
                                 declare
                                    Lo64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (BTy), DTI.Is_Unsigned);
                                    Hi64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (BTy), DTI.Is_Unsigned);
                                    Is_Null : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewnl");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_gt_s.i64 " & Lo64 & ", " & Hi64);
                                    if Full_T = Ctx.Sem.Std.Boolean_Decl then
                                       declare
                                          Has_F : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewbf");
                                          BW    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewbw");
                                          Fin_W : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewfn");
                                       begin
                                          Pir_Emit.Emit_Inst (Ctx.E, Has_F & " = cmp_eq.i64 " & Lo64 & ", 0");
                                          Pir_Emit.Emit_Inst (Ctx.E, BW & " = select.i64 " & Has_F & ", 5, 4");
                                          Pir_Emit.Emit_Inst (Ctx.E, Fin_W & " = select.i64 " & Is_Null & ", 0, " & BW);
                                          Res.Kind     := EK_Scalar;
                                          if Node_Valid (Res_T) then
                                             Res.Ada_Type := Res_T;
                                          else
                                             Res.Ada_Type := Int_T;
                                          end if;
                                          Res.Pir_Type := To_Unbounded_String (RP);
                                          Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                                          Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Fin_W, "i64", RP, False));
                                          return Res;
                                       end;
                                    elsif Node_Valid (TDef) and then Get_Node (TDef).Type_Kind = An_Enumeration_Type_Definition then
                                       declare
                                          Lits : constant List_Slice := Get_Node (TDef).L1;
                                          Cnt  : constant Natural := List_Length (Lits);
                                       begin
                                          if Cnt > 0 then
                                             declare
                                                Tbl_Sym : constant String := "@__ada_ew_" & Pir_Emit.Img (Pir_Emit.Next_Sym_Id (Ctx.E));
                                                Tbl_Def : Unbounded_String :=
                                                  To_Unbounded_String (Tbl_Sym & " = data [" & Pir_Emit.Img (Cnt) & " x i32] = { ");
                                                Tbl_A   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewta");
                                                IV_P    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewiv");
                                                Mx_P    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewmp");
                                                Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ew_h");
                                                Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ew_b");
                                                End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ew_e");
                                                Cur_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewi");
                                                Cond    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewc");
                                                EP      : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewep");
                                                EL      : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewel");
                                                EL64    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewl6");
                                                Cur_M   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewcm");
                                                Nxt_M   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewnm");
                                                Nxt_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewni");
                                                Out_M   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewom");
                                                Fin_W   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ewfn");
                                             begin
                                                for I in 1 .. Cnt loop
                                                   declare
                                                      DN : constant Node_Id := First_Def_Name (List_Item (Lits, I));
                                                      L  : constant Natural := Safe_Name_Len (DN);
                                                   begin
                                                      if I > 1 then
                                                         Append (Tbl_Def, ", ");
                                                      end if;
                                                      Append (Tbl_Def, "i32 " & Pir_Emit.Img (L));
                                                   end;
                                                end loop;
                                                Append (Tbl_Def, " }, align 4");
                                                Pir_Emit.Add_Global_Decl (Ctx.E, Tbl_Sym, To_String (Tbl_Def));
                                                Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_P & " = alloca.ptr 8, align 8");
                                                Pir_Emit.Emit_Entry_Alloca (Ctx.E, Mx_P & " = alloca.ptr 8, align 8");
                                                Pir_Emit.Emit_Inst (Ctx.E, Tbl_A & " = addr " & Tbl_Sym);
                                                Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Lo64 & ", " & IV_P & ", align 8");
                                                Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & Mx_P & ", align 8");
                                                Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                                                Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                                                Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_P & ", align 8");
                                                Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_le_s.i64 " & Cur_I & ", " & Hi64);
                                                Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                                                Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                                                Pir_Emit.Emit_Inst (Ctx.E, EP & " = elem_ptr i32, " & Tbl_A & ", " & Cur_I);
                                                Pir_Emit.Emit_Inst (Ctx.E, EL & " = load.i32 " & EP & ", align 4");
                                                Pir_Emit.Emit_Inst (Ctx.E, EL64 & " = sext.i64 " & EL);
                                                Pir_Emit.Emit_Inst (Ctx.E, Cur_M & " = load.i64 " & Mx_P & ", align 8");
                                                Pir_Emit.Emit_Inst (Ctx.E, Nxt_M & " = max_s.i64 " & Cur_M & ", " & EL64);
                                                Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_M & ", " & Mx_P & ", align 8");
                                                Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                                                Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_P & ", align 8");
                                                Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                                                Pir_Emit.Emit_Label (Ctx.E, End_L);
                                                Pir_Emit.Emit_Inst (Ctx.E, Out_M & " = load.i64 " & Mx_P & ", align 8");
                                                Pir_Emit.Emit_Inst (Ctx.E, Fin_W & " = select.i64 " & Is_Null & ", 0, " & Out_M);
                                                Res.Kind     := EK_Scalar;
                                                if Node_Valid (Res_T) then
                                                   Res.Ada_Type := Res_T;
                                                else
                                                   Res.Ada_Type := Int_T;
                                                end if;
                                                Res.Pir_Type := To_Unbounded_String (RP);
                                                Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                                                Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Fin_W, "i64", RP, False));
                                                return Res;
                                             end;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;

                        if Is_Std_Character_Type (Ctx, DT) then
                           W := 3;
                        elsif Is_Enumeration (DT) then
                           declare
                              Full_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (DT));
                              TDef   : constant Node_Id := Safe_C2 (Full_T);
                           begin
                              W := 5;
                              if Node_Valid (TDef) and then Get_Node (TDef).Type_Kind = An_Enumeration_Type_Definition then
                                 W := 0;
                                 for I in 1 .. List_Length (Get_Node (TDef).L1) loop
                                    declare
                                       DN : constant Node_Id := First_Def_Name (List_Item (Get_Node (TDef).L1, I));
                                       L  : constant Integer_64 := Integer_64 (Safe_Name_Len (DN));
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
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Int_T;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, W, RP, "wd"));
               return Res;
            end;

            when others =>
               Handled := False;
               return Res;
            end case;
         end Inner;
      begin
         Res_Out := Inner;
      end Emit_Attr_Scalar_Image;

      procedure Emit_Attr_Tag_Rep (Handled : out Boolean; Res_Out : out Expr_Val) is
         function Inner return Expr_Val is
            Res : Expr_Val;
         begin
            Handled := True;
            case AK is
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
               TSym : constant String := Ensure_Tag_Descriptor (Ctx, Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, Pfx));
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

               -- RM 3.10.2(29),(32): Single-owner dynamic / generic-instance accessibility check
               -- for X'Access targeting a named access type Tgt_T (NOT anonymous access parameters,
               -- access discriminants, universal_access, or 'Unchecked_Access).
               procedure Emit_Access_Attr_Check (Is_Subp : Boolean; S_Decl : Node_Id) is
                  function Is_Anon_Or_Univ_Acc (T : Node_Id) return Boolean is
                     B : Node_Id;
                  begin
                     if not Node_Valid (T) then
                        return True;
                     end if;
                     if Asis."=" (Get_Node (T).Trait_Kind, Asis.An_Access_Definition_Trait)
                       or else (Get_Node (T).Elem_Kind = A_Declaration
                                and then (Get_Node (T).Decl_Kind = A_Parameter_Specification or else Get_Node (T).Decl_Kind = A_Discriminant_Specification))
                     then
                        return True;
                     end if;
                     B := Base_Type_Decl (T);
                     if not Node_Valid (B) then
                        return True;
                     end if;
                     if Ctx.Sem /= null and then Is_Universal_Access (Ctx.Sem, B) then
                        return True;
                     end if;
                     return Is_Access_To_Object (B)
                       and then Get_Node (B).Is_Part_Of_Implicit
                       and then List_Length (Get_Node (B).L1) = 0;
                  end Is_Anon_Or_Univ_Acc;

                  Tgt_T          : Node_Id := Nil_Node_Id;
                  Tgt_Base       : Node_Id;
                  Check_Obj_Node : Node_Id := Pfx;
               begin
                  if Node_Valid (Target_Type) and then Is_Access (Target_Type) then
                     Tgt_T := Target_Type;
                  elsif Node_Valid (Res_T) and then Is_Access (Res_T) then
                     Tgt_T := Res_T;
                  end if;
                  if AK /= An_Access_Attribute
                    or else not Ctx.Enable_Checks
                    or else Pir_Emit.Is_Terminated (Ctx.E)
                    or else not Node_Valid (Tgt_T)
                  then
                     return;
                  end if;
                  -- Skip anonymous access types (access parameters / access discriminants) and universal_access
                  if Is_Anon_Or_Univ_Acc (Tgt_T) then
                     return;
                  end if;
                  Tgt_Base := Full_Type_Decl (Base_Type_Decl (Tgt_T));
                  if not Node_Valid (Tgt_Base)
                    or else Get_Node (Tgt_Base).Elem_Kind /= A_Declaration
                    or else (Get_Node (Tgt_Base).Decl_Kind /= An_Ordinary_Type_Declaration and then Get_Node (Tgt_Base).Decl_Kind /= A_Formal_Type_Declaration)
                  then
                     return;
                  end if;

                  if Is_Subp then
                     -- RM 3.10.2(18): Protected subprogram P.Op'Access has the accessibility level of P
                     if Get_Node (Pfx).Expr_Kind = A_Selected_Component
                       and then Node_Valid (Get_Node (Pfx).C1)
                       and then Node_Valid (Get_Node (Get_Node (Pfx).C1).Sem_Type)
                       and then Get_Type_Info (Ctx, Get_Node (Get_Node (Pfx).C1).Sem_Type).Kind = TK_Protected
                     then
                        Check_Obj_Node := Get_Node (Pfx).C1;
                     else
                        -- RM 3.10.2(18),(32): Unwrap subprogram renamings (and generic renaming-as-body)
                        -- to determine the accessibility level of the renamed subprogram view.
                        declare
                           Eff_Subp : Node_Id := S_Decl;
                           Subp_Lvl : Natural := 0;
                           Attr_Hit : Boolean := False;
                        begin
                           for Hop in 1 .. 16 loop
                              exit when not Node_Valid (Eff_Subp);
                              declare
                                 ER : constant Node_Rec := Get_Node (Eff_Subp);
                              begin
                                 if ER.Elem_Kind = A_Declaration
                                   and then (ER.Decl_Kind = A_Procedure_Renaming_Declaration or else ER.Decl_Kind = A_Function_Renaming_Declaration)
                                 then
                                    if Node_Valid (ER.Sem_Extra) and then ER.Sem_Extra /= Eff_Subp then
                                       Eff_Subp := ER.Sem_Extra;
                                    elsif Node_Valid (ER.C2) then
                                       declare
                                          T  : Node_Id := ER.C2;
                                          TR : constant Node_Rec := Get_Node (T);
                                          AT_Node : Node_Id;
                                          AT_Ok   : Boolean := False;
                                       begin
                                          if TR.Elem_Kind = An_Expression
                                            and then TR.Expr_Kind = An_Attribute_Reference
                                          then
                                             Check_Type_Prefix (TR.C1, AT_Ok, AT_Node);
                                             if AT_Ok then
                                                Subp_Lvl := Accessibility_Level (AT_Node);
                                             else
                                                Subp_Lvl := 0;
                                             end if;
                                             Attr_Hit := True;
                                             exit;
                                          end if;
                                          if Node_Valid (TR.Sem_Decl) then
                                             T := TR.Sem_Decl;
                                          elsif Node_Valid (TR.Sem_Def) then
                                             T := Decl_Of_Def_Name (TR.Sem_Def);
                                          elsif TR.Expr_Kind = A_Selected_Component and then Node_Valid (TR.C2) then
                                             if Node_Valid (Get_Node (TR.C2).Sem_Decl) then
                                                T := Get_Node (TR.C2).Sem_Decl;
                                             elsif Node_Valid (Get_Node (TR.C2).Sem_Def) then
                                                T := Decl_Of_Def_Name (Get_Node (TR.C2).Sem_Def);
                                             end if;
                                          end if;
                                          if Node_Valid (T) and then T /= Eff_Subp then
                                             Eff_Subp := T;
                                          else
                                             exit;
                                          end if;
                                       end;
                                    else
                                       exit;
                                    end if;
                                 elsif ER.Elem_Kind = A_Declaration
                                   and then (ER.Decl_Kind = A_Procedure_Declaration or else ER.Decl_Kind = A_Function_Declaration)
                                   and then Node_Valid (ER.Sem_Body)
                                   and then Get_Node (ER.Sem_Body).Elem_Kind = A_Declaration
                                   and then (Get_Node (ER.Sem_Body).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (ER.Sem_Body).Decl_Kind = A_Function_Renaming_Declaration)
                                   and then Get_Node (ER.Sem_Body).Is_Part_Of_Instance
                                   and then ER.Sem_Body /= Eff_Subp
                                 then
                                    Eff_Subp := ER.Sem_Body;
                                 else
                                    exit;
                                 end if;
                              end;
                           end loop;

                           if not Attr_Hit and then Node_Valid (Eff_Subp) then
                              Subp_Lvl := Accessibility_Level (Eff_Subp);
                           end if;
                           if Subp_Lvl > Accessibility_Level (Tgt_Base) then
                              Emit_Check_Fail_If (Ctx, Emit_Int_Const (Ctx, 1, "i8", "sacc"), Program_Error_Tag (Ctx));
                           end if;
                        end;
                        return;
                     end if;
                  end if;

                  -- Check if Check_Obj_Node is a dereference (or renaming/component/element of a dereference)
                  -- of a named access type (RM 3.10.2(9)) OR an anonymous access parameter carrying
                  -- a dynamic accessibility level register (RM 3.10.2(13)).
                  declare
                     Cur               : Node_Id := Check_Obj_Node;
                     Dyn_Reg           : Unbounded_String;
                     Found_Dyn         : Boolean := False;
                     Found_Named_Deref : Boolean := False;
                     Named_Deref_Lvl   : Natural := 0;
                     Used_Deref        : Boolean := False;
                  begin
                     for Ren_Step in 1 .. 8 loop
                        while Node_Valid (Cur) and then Get_Node (Cur).Elem_Kind = An_Expression loop
                           declare
                              CR : constant Node_Rec := Get_Node (Cur);
                           begin
                              if CR.Expr_Kind = A_Parenthesized_Expression and then Node_Valid (CR.C1) then
                                 Cur := CR.C1;
                              elsif CR.Expr_Kind = A_Type_Conversion and then Node_Valid (CR.C2) then
                                 Cur := CR.C2;
                              elsif (CR.Expr_Kind = An_Indexed_Component or else CR.Expr_Kind = A_Slice) and then Node_Valid (CR.C1) then
                                 declare
                                    PT : constant Node_Id := Get_Node (CR.C1).Sem_Type;
                                 begin
                                    if Node_Valid (PT) and then Is_Access (PT) then
                                       if not Is_Anon_Or_Univ_Acc (PT) then
                                          Found_Named_Deref := True;
                                          Named_Deref_Lvl   := Accessibility_Level (Base_Type_Decl (PT));
                                          exit;
                                       end if;
                                       Used_Deref := True;
                                    end if;
                                    Cur := CR.C1;
                                 end;
                              elsif CR.Expr_Kind = A_Selected_Component and then Node_Valid (CR.C1) then
                                 declare
                                    P1_Def : constant Node_Id := Prefix_Def_Node (CR.C1);
                                    PD     : Node_Id := Nil_Node_Id;
                                    PT     : constant Node_Id := Get_Node (CR.C1).Sem_Type;
                                 begin
                                    if Node_Valid (Get_Node (CR.C1).Sem_Decl) then
                                       PD := Get_Node (CR.C1).Sem_Decl;
                                    elsif Node_Valid (P1_Def) then
                                       PD := Decl_Of_Def_Name (P1_Def);
                                    end if;
                                    exit when Node_Valid (PD)
                                      and then (Get_Node (PD).Decl_Kind = A_Package_Declaration or else Get_Node (PD).Decl_Kind = A_Package_Renaming_Declaration or else Get_Node (PD).Decl_Kind = A_Package_Instantiation);
                                    if Node_Valid (PT) and then Is_Access (PT) then
                                       if not Is_Anon_Or_Univ_Acc (PT) then
                                          Found_Named_Deref := True;
                                          Named_Deref_Lvl   := Accessibility_Level (Base_Type_Decl (PT));
                                          exit;
                                       end if;
                                       Used_Deref := True;
                                    end if;
                                    Cur := CR.C1;
                                 end;
                              elsif CR.Expr_Kind = An_Explicit_Dereference and then Node_Valid (CR.C1) then
                                 declare
                                    PT : constant Node_Id := Get_Node (CR.C1).Sem_Type;
                                 begin
                                    if Node_Valid (PT) and then Is_Access (PT) and then not Is_Anon_Or_Univ_Acc (PT) then
                                       Found_Named_Deref := True;
                                       Named_Deref_Lvl   := Accessibility_Level (Base_Type_Decl (PT));
                                       exit;
                                    end if;
                                    Used_Deref := True;
                                    Cur := CR.C1;
                                 end;
                              else
                                 exit;
                              end if;
                           end;
                        end loop;

                        exit when Found_Named_Deref;

                        declare
                           Def : constant Node_Id := Prefix_Def_Node (Cur);
                        begin
                           if Used_Deref and then Node_Valid (Def) and then Var_Maps.Contains (Ctx.Vars, Def) then
                              declare
                                 SVI : constant Var_Info := Var_Maps.Element (Ctx.Vars, Def);
                              begin
                                 if Length (SVI.Acc_Level_Reg) > 0 then
                                    Dyn_Reg   := SVI.Acc_Level_Reg;
                                    Found_Dyn := True;
                                    exit;
                                 end if;
                              end;
                           end if;
                           if Node_Valid (Def) then
                              declare
                                 Decl_N : constant Node_Id := Decl_Of_Def_Name (Def);
                              begin
                                 if Node_Valid (Decl_N)
                                   and then Get_Node (Decl_N).Elem_Kind = A_Declaration
                                   and then Get_Node (Decl_N).Decl_Kind = An_Object_Renaming_Declaration
                                   and then Node_Valid (Get_Node (Decl_N).C2)
                                 then
                                    Cur := Get_Node (Decl_N).C2;
                                 else
                                    exit;
                                 end if;
                              end;
                           else
                              exit;
                           end if;
                        end;
                     end loop;

                     if Found_Named_Deref then
                        if Named_Deref_Lvl > Accessibility_Level (Tgt_Base) then
                           Emit_Check_Fail_If (Ctx, Emit_Int_Const (Ctx, 1, "i8", "accf"), Program_Error_Tag (Ctx));
                        end if;
                     elsif Found_Dyn then
                        -- RM 3.10.2(29): A named access type declared locally inside the
                        -- current subprogram always has dynamic level >= any access parameter.
                        declare
                           Is_Local_To_Cur : Boolean := False;
                           Walk : Node_Id := Get_Node (Tgt_Base).Parent;
                        begin
                           if Node_Valid (Ctx.Cur_Subp_Node) then
                              for Step in 1 .. 32 loop
                                 exit when not Node_Valid (Walk);
                                 if Walk = Ctx.Cur_Subp_Node then
                                    Is_Local_To_Cur := True;
                                    exit;
                                 end if;
                                 declare
                                    WR : constant Node_Rec := Get_Node (Walk);
                                 begin
                                    if WR.Elem_Kind = A_Declaration
                                      and then (WR.Decl_Kind = A_Procedure_Body_Declaration or else WR.Decl_Kind = A_Function_Body_Declaration or else WR.Decl_Kind = A_Task_Body_Declaration or else WR.Decl_Kind = A_Protected_Body_Declaration)
                                    then
                                       exit;
                                    end if;
                                    Walk := WR.Parent;
                                 end;
                              end loop;
                           end if;
                           if not Is_Local_To_Cur then
                              declare
                                 Tgt_Lvl  : constant Natural := Accessibility_Level (Tgt_Base);
                                 Tgt_C    : constant String  := Emit_Int_Const (Ctx, Integer_64 (Tgt_Lvl), "i32", "tlvl");
                                 Too_Deep : constant String  := Pir_Emit.Next_Reg (Ctx.E, "adep");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, Too_Deep & " = cmp_gt_s.i32 " & To_String (Dyn_Reg) & ", " & Tgt_C);
                                 Emit_Check_Fail_If (Ctx, Too_Deep, Program_Error_Tag (Ctx));
                              end;
                           end if;
                        end;
                     else
                        -- Static accessibility check (required at run time in generic instance bodies, RM 3.10.2(29))
                        declare
                           Cur_Def  : constant Node_Id := Prefix_Def_Node (Cur);
                           Obj_Lvl  : Natural := 0;
                        begin
                           if Node_Valid (Cur_Def) then
                              Obj_Lvl := Accessibility_Level (Cur_Def);
                           else
                              Obj_Lvl := Accessibility_Level (Check_Obj_Node);
                           end if;
                           if Obj_Lvl > Accessibility_Level (Tgt_Base) then
                              Emit_Check_Fail_If (Ctx, Emit_Int_Const (Ctx, 1, "i8", "accf"), Program_Error_Tag (Ctx));
                           end if;
                        end;
                     end if;
                  end;
               end Emit_Access_Attr_Check;
               Is_Subp_Pfx : Boolean := False;
            begin
               Check_Subp_Prefix (Pfx, Is_Subp_Pfx, Subp_Decl);
               if Is_Subp_Pfx then
                  Emit_Access_Attr_Check (Is_Subp => True, S_Decl => Subp_Decl);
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
                        SL_Reg := To_Unbounded_String (Emit_Static_Link_To (Ctx, Info.Parent_Subp));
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
                  Emit_Access_Attr_Check (Is_Subp => False, S_Decl => Nil_Node_Id);
                  -- Access-to-object: return address of aliased object (or heap descriptor for unconstrained array)
                  declare
                     LV    : constant Expr_Val := Emit_LValue (Ctx, Pfx);
                     Des_T : Node_Id := Nil_Node_Id;
                     DTI   : Type_Info;
                  begin
                     if Node_Valid (Res_T) then
                        Des_T := Designated_Type (Res_T);
                     end if;
                     DTI := Get_Type_Info (Ctx, Des_T);
                     if LV.Kind = EK_Slice and then DTI.Kind = TK_Unconstrained_Array then
                        declare
                           ND      : constant Natural := Positive'Max (1, LV.NDims);
                           Desc_Sz : constant Natural := 8 + 16 * ND;
                           Desc    : Unbounded_String;
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Pir_Emit.Img (Desc_Sz) & ", 8", "ptr", Desc);
                           A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                             (Ctx, To_String (Desc), To_String (LV.Reg), LV.First_Regs, LV.Last_Regs, ND);
                           Res.Kind     := EK_Scalar;
                           Res.Reg      := Desc;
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
               Subp_Decl   : Node_Id;
               Is_Subp_Pfx : Boolean := False;
               RP          : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Ptr_R       : Unbounded_String;
            begin
               Check_Subp_Prefix (Pfx, Is_Subp_Pfx, Subp_Decl);
               if Is_Subp_Pfx then
                  -- RM 13.3(12): If the subprogram has an explicit `for S'Address use Expr;`,
                  -- evaluate and return Expr directly.
                  if Ctx.Sem /= null then
                     declare
                        Addr_E : Node_Id := Nil_Node_Id;
                        Def_N  : constant Node_Id := Prefix_Def_Node (Pfx);
                     begin
                        if Has_Sem (Subp_Decl) and then Get_Sem (Ctx.Sem, Subp_Decl).Has_Address then
                           Addr_E := Get_Sem (Ctx.Sem, Subp_Decl).Address_Expr;
                        elsif Node_Valid (Def_N) and then Has_Sem (Def_N)
                          and then Get_Sem (Ctx.Sem, Def_N).Has_Address
                        then
                           Addr_E := Get_Sem (Ctx.Sem, Def_N).Address_Expr;
                        end if;
                        if Node_Valid (Addr_E) then
                           declare
                              AV : constant Expr_Val := Emit_Expr (Ctx, Addr_E, Res_T);
                           begin
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := Res_T;
                              Res.Pir_Type := To_Unbounded_String (RP);
                              Res.Align    := 8;
                              Res.Reg      := To_Unbounded_String
                                (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), RP, True));
                              return Res;
                           end;
                        end if;
                     end;
                  end if;
                  if Is_Intrinsic_Generic_Inst (Subp_Decl) then
                     declare
                        Mng  : constant String := Mangle_Name (Ctx, Subp_Decl, "istub");
                        Sym  : constant String := Ensure_At_Prefix (Mng);
                        A    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fa");
                     begin
                        if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
                           Pir_Emit.Add_Global_Decl (Ctx.E, Sym, Sym & " = global [4096 x i8] = zeroinit, align 16");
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
                        SymN : constant Node_Id := Sel_Node (Node_Valid (Def), Def, Node);
                        Mng  : constant String := Mangle_Name (Ctx, SymN, "astub");
                        Sym  : constant String := Ensure_At_Prefix (Mng);
                        A    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fa");
                     begin
                        if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
                           Pir_Emit.Add_Global_Decl (Ctx.E, Sym, Sym & " = global [4096 x i8] = zeroinit, align 16");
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
               Target_N : constant Node_Id := Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, Pfx);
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
                        Decl : constant Node_Id := Safe_Decl_Of_Def (Def);
                     begin
                        if Node_Valid (Def) and then Has_Sem (Def) then
                           Obj_SI := Get_Sem (Ctx.Sem, Def);
                        end if;
                        if Node_Valid (Decl) and then Has_Sem (Decl) then
                           declare
                              DSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Decl);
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
                  -- Walk subtype & derived-type chains to inherit 'Size, 'Alignment,
                  -- 'Component_Size, 'Storage_Size, and pragma Pack (RM 13.1(15), 13.3(55)).
                  declare
                     Is_Packed_Flag : Boolean := False;

                     procedure Merge_Rep_Sem (Dst : in out Sem_Info_Rec; N : Node_Id) is
                        Cand : Sem_Info_Rec;
                     begin
                        if not Node_Valid (N) then
                           return;
                        end if;
                        if Get_Node (N).Is_Packed then
                           Is_Packed_Flag := True;
                        end if;
                        if not Has_Sem (N) then
                           return;
                        end if;
                        Cand := Get_Sem (Ctx.Sem, N);
                        if not Dst.Has_Size and then Cand.Has_Size then
                           Dst.Has_Size  := True;
                           Dst.Size_Bits := Cand.Size_Bits;
                        end if;
                        if not Dst.Has_Align and then Cand.Has_Align then
                           Dst.Has_Align   := True;
                           Dst.Align_Bytes := Cand.Align_Bytes;
                        end if;
                        if not Dst.Has_Comp_Size and then Cand.Has_Comp_Size then
                           Dst.Has_Comp_Size  := True;
                           Dst.Comp_Size_Bits := Cand.Comp_Size_Bits;
                        end if;
                        if not Dst.Has_Storage_Sz and then Cand.Has_Storage_Sz then
                           Dst.Has_Storage_Sz  := True;
                           Dst.Storage_Sz_Expr := Cand.Storage_Sz_Expr;
                        end if;
                     end Merge_Rep_Sem;

                     Probe : Node_Id := Target_N;
                  begin
                     for Step in 1 .. 16 loop
                        exit when not Node_Valid (Probe);
                        Merge_Rep_Sem (SI, Probe);
                        declare
                           FT : constant Node_Id := Full_Type_Decl (Probe);
                        begin
                           if Node_Valid (FT) and then FT /= Probe then
                              Merge_Rep_Sem (SI, FT);
                           end if;
                           declare
                              Cur_N  : constant Node_Id := Sel_Node (Node_Valid (FT), FT, Probe);
                              CR     : constant Node_Rec := Get_Node (Cur_N);
                              Next_N : Node_Id := Nil_Node_Id;
                           begin
                              if CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                                and then Node_Valid (CR.C2)
                                and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (CR.C2).C1)
                              then
                                 Next_N := Resolve_Type_Mark (Get_Node (CR.C2).C1);
                              elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication
                                and then Node_Valid (CR.C1)
                              then
                                 Next_N := Resolve_Type_Mark (CR.C1);
                              elsif CR.Elem_Kind = A_Declaration and then Node_Valid (CR.C2)
                                and then Get_Node (CR.C2).Def_Kind = A_Type_Definition
                                and then (Get_Node (CR.C2).Type_Kind = A_Derived_Type_Definition or else Get_Node (CR.C2).Type_Kind = A_Derived_Record_Extension_Definition)
                                and then Node_Valid (Get_Node (CR.C2).C1)
                              then
                                 declare
                                    PSub : constant Node_Id := Get_Node (CR.C2).C1;
                                    Mark : Node_Id := PSub;
                                 begin
                                    if Get_Node (PSub).Def_Kind = A_Subtype_Indication then
                                       Mark := Get_Node (PSub).C1;
                                    end if;
                                    Next_N := Resolve_Type_Mark (Mark);
                                 end;
                              end if;
                              exit when not Node_Valid (Next_N) or else Next_N = Probe or else Next_N = Cur_N;
                              Probe := Next_N;
                           end;
                        end;
                     end loop;
                     if Is_Packed_Flag and then not SI.Has_Comp_Size and then not TI.Is_Bit_Packed
                       and then AK = A_Component_Size_Attribute and then Node_Valid (TI.Elem_Type)
                     then
                        -- RM 13.2 / C.2: Packed array honors component explicit 'Size when narrower than stride
                        declare
                           EP    : Node_Id := TI.Elem_Type;
                           E_Sz  : Integer_64 := 0;
                           Str_B : Integer_64 := 0;
                        begin
                           if TI.Comp_Stride > 0 then
                              Str_B := Integer_64 (TI.Comp_Stride) * 8;
                           else
                              Str_B := Integer_64 (Elem_Storage_Size (Get_Type_Info (Ctx, TI.Elem_Type))) * 8;
                           end if;
                           for Step in 1 .. 8 loop
                              exit when not Node_Valid (EP);
                              if Has_Sem (EP) and then Get_Sem (Ctx.Sem, EP).Has_Size then
                                 E_Sz := Get_Sem (Ctx.Sem, EP).Size_Bits;
                                 exit;
                              end if;
                              declare
                                 EFT : constant Node_Id := Full_Type_Decl (EP);
                              begin
                                 if Node_Valid (EFT) and then Has_Sem (EFT) and then Get_Sem (Ctx.Sem, EFT).Has_Size then
                                    E_Sz := Get_Sem (Ctx.Sem, EFT).Size_Bits;
                                    exit;
                                 end if;
                                 exit when not Node_Valid (EFT) or else EFT = EP;
                                 EP := EFT;
                              end;
                           end loop;
                           if E_Sz > 0 and then E_Sz < Str_B then
                              SI.Has_Comp_Size  := True;
                              SI.Comp_Size_Bits := E_Sz;
                           end if;
                        end;
                     end if;
                  end;
               end if;

               case AK is
                  when A_Size_Attribute =>
                     declare
                        Has_Bf_Size : Boolean := False;
                        Bf_Bits     : Integer_64 := 0;

                        -- RM 4.1.4(11): Evaluating X'Size must evaluate the prefix X when
                        -- X is a function call, 'Input attribute call, allocator, or name
                        -- built on one (e.g. `Deriv.Nt8'Input (S'Access)'Size`).
                        function Prefix_Needs_Eval (N : Node_Id; Depth : Natural := 0) return Boolean is
                           NR : Node_Rec;
                        begin
                           if not Node_Valid (N) or else Depth > 24 then
                              return False;
                           end if;
                           NR := Get_Node (N);
                           if NR.Elem_Kind /= An_Expression then
                              return False;
                           end if;
                           case NR.Expr_Kind is
                              when A_Function_Call | An_Allocation_From_Subtype | An_Allocation_From_Qualified_Expression =>
                                 return True;
                              when An_Attribute_Reference =>
                                 return NR.Attr_Kind = An_Input_Attribute
                                   or else Prefix_Needs_Eval (NR.C1, Depth + 1);
                              when A_Parenthesized_Expression | A_Selected_Component | An_Indexed_Component
                                 | A_Slice | An_Explicit_Dereference | A_Type_Conversion | A_Qualified_Expression =>
                                 return Prefix_Needs_Eval (NR.C1, Depth + 1);
                              when others =>
                                 return False;
                           end case;
                        end Prefix_Needs_Eval;
                     begin
                        if not Is_Ty and then Prefix_Needs_Eval (Pfx)
                          and then not (TI.Kind = TK_Unconstrained_Array
                                        or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic))
                        then
                           declare
                              Ignored_Pfx : constant Expr_Val := Emit_Expr (Ctx, Pfx);
                              pragma Unreferenced (Ignored_Pfx);
                           begin
                              null;
                           end;
                        end if;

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
                                 elsif Get_Node (Cur).Expr_Kind = An_Indexed_Component
                                   and then Node_Valid (Get_Node (Cur).C1)
                                 then
                                    -- RM 13.3(42): Array component A(I)'Size reflects explicit
                                    -- Component_Size (or bit-packing / Comp_Stride) of the array type!
                                    declare
                                       Arr_Raw : Node_Id := Get_Node (Get_Node (Cur).C1).Sem_Type;
                                       Arr_TI  : constant Type_Info := Safe_Get_Type_Info (Ctx, Arr_Raw);
                                    begin
                                       if Ctx.Sem /= null and then Node_Valid (Arr_Raw) then
                                          for AStep in 1 .. 8 loop
                                             exit when not Node_Valid (Arr_Raw);
                                             if Has_Sem (Arr_Raw) and then Get_Sem (Ctx.Sem, Arr_Raw).Has_Comp_Size then
                                                Has_Bf_Size := True;
                                                Bf_Bits     := Get_Sem (Ctx.Sem, Arr_Raw).Comp_Size_Bits;
                                                exit;
                                             end if;
                                             declare
                                                ANxt : constant Node_Id := Base_Type_Decl (Arr_Raw);
                                                AFT  : constant Node_Id := Full_Type_Decl (Arr_Raw);
                                             begin
                                                if Node_Valid (AFT) and then AFT /= Arr_Raw then
                                                   Arr_Raw := AFT;
                                                elsif Node_Valid (ANxt) and then ANxt /= Arr_Raw then
                                                   Arr_Raw := ANxt;
                                                else
                                                   exit;
                                                end if;
                                             end;
                                          end loop;
                                       end if;
                                       if not Has_Bf_Size then
                                          if Arr_TI.Is_Bit_Packed then
                                             Has_Bf_Size := True;
                                             Bf_Bits     := 1;
                                          elsif Arr_TI.Comp_Stride > 0 then
                                             Has_Bf_Size := True;
                                             Bf_Bits     := Integer_64 (Arr_TI.Comp_Stride) * 8;
                                          end if;
                                       end if;
                                    end;
                                    exit;
                                 elsif Get_Node (Cur).Expr_Kind = A_Selected_Component
                                   and then Node_Valid (Get_Node (Cur).C1)
                                   and then Node_Valid (Get_Node (Cur).C2)
                                 then
                                    declare
                                       Rec_Raw_0 : constant Node_Id := Get_Node (Get_Node (Cur).C1).Sem_Type;
                                       Rec_Raw   : Node_Id := Rec_Raw_0;
                                       Rec_T     : Node_Id := Nil_Node_Id;
                                       FDef      : constant Node_Id := Get_Node (Get_Node (Cur).C2).Sem_Def;
                                    begin
                                       if Node_Valid (Rec_Raw_0) and then Is_Access (Rec_Raw_0) then
                                          Rec_Raw := Designated_Type (Rec_Raw_0);
                                       end if;
                                       if Node_Valid (Rec_Raw) then
                                          Rec_T := Full_Type_Decl (Rec_Raw);
                                       end if;
                                       if Node_Valid (Rec_T) and then Node_Valid (FDef) then
                                          declare
                                             Dummy : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
                                             Key   : constant Unsigned_64 := Make_Pair_Key (Rec_T, FDef);
                                             FE    : Field_Entry;
                                          begin
                                             pragma Unreferenced (Dummy);
                                             if Field_Maps.Contains (Ctx.Fields, Key) then
                                                FE := Field_Maps.Element (Ctx.Fields, Key);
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
                                          CDL : constant Node_Id := Safe_Decl_Of_Def (CD);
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
                                       CDL : constant Node_Id := Safe_Decl_Of_Def (CD);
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
                              Arr       : constant Expr_Val := Eval_Array_Pfx (Ctx, Pfx);
                              ND        : constant Positive := Positive'Max (1, Sel_Nat (Arr.NDims > 0, Arr.NDims, TI.NDims));
                              Elem_T    : constant Node_Id := Array_Component_Type (Target_N);
                              Elem_TI   : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                              Elem_Bits : Integer_64 := 0;
                              Firsts    : Str_Array;
                              Lasts     : Str_Array;
                              Tot_E     : Unbounded_String;
                              Tot_B     : Unbounded_String;
                              Bits64    : constant String := Pir_Emit.Next_Reg (Ctx.E, "asz");
                           begin
                              if TI.Is_Bit_Packed then
                                 Elem_Bits := 1;
                              elsif SI.Has_Comp_Size and then SI.Comp_Size_Bits > 0 then
                                 Elem_Bits := SI.Comp_Size_Bits;
                              elsif TI.Comp_Stride > 0 then
                                 Elem_Bits := Integer_64 (TI.Comp_Stride) * 8;
                              else
                                 Elem_Bits := Integer_64 (Elem_Storage_Size (Elem_TI)) * 8;
                              end if;
                              for D in 1 .. ND loop
                                 A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Arr, D, Firsts (D), Lasts (D));
                              end loop;
                              A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, 1, Tot_E, Tot_B);
                              Pir_Emit.Emit_Inst (Ctx.E, Bits64 & " = mul.i64 " & To_String (Tot_E) & ", " & Pir_Emit.Img (Long_Long_Integer (Elem_Bits)));
                              Res.Kind     := EK_Scalar;
                              if Node_Valid (Res_T) then
                                 Res.Ada_Type := Res_T;
                              else
                                 Res.Ada_Type := Int_T;
                              end if;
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
                           -- RM 13.3(55): For a subtype prefix T'Size of an enumeration type with
                           -- an enumeration representation clause (or >256 literals) and no explicit
                           -- 'Size clause, match Default_Type_Size_Bits in a95_sem!
                           Val := Integer_64 (Elem_Storage_Size (TI)) * 8;
                           if Is_Ty and then Ctx.Sem /= null and then Node_Valid (Target_N)
                             and then Is_Enumeration (Target_N)
                           then
                              declare
                                 BT     : constant Node_Id := Base_Type_Decl (Target_N);
                                 Root_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (BT));
                                 BT_F   : constant Node_Id := Full_Type_Decl (BT);
                                 Has_TV : constant Boolean :=
                                   Node_Valid (BT_F) and then Has_Sem (BT_F)
                                   and then not I64_Vecs.Is_Empty (Get_Sem (Ctx.Sem, BT_F).Enum_Rep_Vals);
                              begin
                                 if Node_Valid (Root_T) and then Node_Valid (Get_Node (Root_T).C2)
                                   and then Get_Node (Get_Node (Root_T).C2).Def_Kind = A_Type_Definition
                                   and then Get_Node (Get_Node (Root_T).C2).Type_Kind = An_Enumeration_Type_Definition
                                 then
                                    declare
                                       Lits   : constant List_Slice := Get_Node (Get_Node (Root_T).C2).L1;
                                       Count  : constant Natural := List_Length (Lits);
                                       Min_C  : Integer_64 := 0;
                                       Max_C  : Integer_64 := 0;
                                       First  : Boolean := True;
                                       Has_Rp : Boolean := False;
                                    begin
                                       for K in 1 .. Count loop
                                          declare
                                             LD : constant Node_Id := First_Def_Name (List_Item (Lits, K));
                                             V  : Integer_64 := Integer_64 (K - 1);
                                          begin
                                             if Has_TV
                                               and then K <= Natural (I64_Vecs.Length (Get_Sem (Ctx.Sem, BT_F).Enum_Rep_Vals))
                                             then
                                                V := I64_Vecs.Element (Get_Sem (Ctx.Sem, BT_F).Enum_Rep_Vals, K);
                                                Has_Rp := True;
                                             elsif Node_Valid (LD) and then Has_Sem (LD)
                                               and then Get_Sem (Ctx.Sem, LD).Has_Enum_Rep
                                             then
                                                V := Get_Sem (Ctx.Sem, LD).Enum_Rep_Val;
                                                Has_Rp := True;
                                             end if;
                                             if First then
                                                Min_C := V;
                                                Max_C := V;
                                                First := False;
                                             else
                                                if V < Min_C then
                                                   Min_C := V;
                                                end if;
                                                if V > Max_C then
                                                   Max_C := V;
                                                end if;
                                             end if;
                                          end;
                                       end loop;
                                       if Has_Rp or else Count > 256 then
                                          declare
                                             Bits : Integer_64 := 1;
                                          begin
                                             if Min_C >= 0 then
                                                while Bits < 63 and then (Integer_64 (2) ** Natural (Bits)) <= Max_C loop
                                                   Bits := Bits + 1;
                                                end loop;
                                             else
                                                while Bits < 63 loop
                                                   declare
                                                      Half : constant Integer_64 := Integer_64 (2) ** Natural (Bits - 1);
                                                   begin
                                                      exit when Min_C >= -Half and then Max_C < Half;
                                                   end;
                                                   Bits := Bits + 1;
                                                end loop;
                                             end if;
                                             Val := Bits;
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;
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
                           SSI : constant A95_Sem.Sem_Info_Rec := A95_Sem.Get_Sem (Ctx.Sem, SI.Storage_Sz_Expr);
                        begin
                           if SSI.Has_Static_Val and then SSI.Static_Val.Kind = A95_Univ.SV_Int
                             and then A95_Univ.Fits_I64 (SSI.Static_Val.Int_Val)
                           then
                              Val := A95_Univ.To_I64 (SSI.Static_Val.Int_Val);
                           else
                              -- RM 13.1(15): Evaluate non-static 'Storage_Size expression at most once
                              -- (shared by a parent type and any derived types inheriting the clause!).
                              declare
                                 Tag    : constant String := Pir_Emit.Img (Natural (SI.Storage_Sz_Expr));
                                 Flg_S  : constant String := "@__ada_ssz_f_" & Tag;
                                 Val_S  : constant String := "@__ada_ssz_v_" & Tag;
                                 FA     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ssfa");
                                 FV     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ssfv");
                                 VA     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ssva");
                                 L_Eval : constant String := Pir_Emit.Next_Label (Ctx.E, "ss_ev");
                                 L_Done : constant String := Pir_Emit.Next_Label (Ctx.E, "ss_dn");
                                 V64    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ssv");
                              begin
                                 Pir_Emit.Add_Global_Decl (Ctx.E, Flg_S, Flg_S & " = global i8 = 0, align 1");
                                 Pir_Emit.Add_Global_Decl (Ctx.E, Val_S, Val_S & " = global i64 = 0, align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, FA & " = addr " & Flg_S);
                                 Pir_Emit.Emit_Inst (Ctx.E, FV & " = load.i8 " & FA & ", align 1");
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & FV & ", " & L_Done & ", " & L_Eval);
                                 Pir_Emit.Emit_Label (Ctx.E, L_Eval);
                                 declare
                                    SV : constant Expr_Val := Emit_Expr (Ctx, SI.Storage_Sz_Expr);
                                    W64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), False);
                                    VA2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ssva2");
                                    FA2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ssfa2");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, VA2 & " = addr " & Val_S);
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & W64 & ", " & VA2 & ", align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, FA2 & " = addr " & Flg_S);
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & FA2 & ", align 1");
                                 end;
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                                 Pir_Emit.Emit_Label (Ctx.E, L_Done);
                                 Pir_Emit.Emit_Inst (Ctx.E, VA & " = addr " & Val_S);
                                 Pir_Emit.Emit_Inst (Ctx.E, V64 & " = load.i64 " & VA & ", align 8");
                                 Res.Kind     := EK_Scalar;
                                 if Node_Valid (Res_T) then
                                    Res.Ada_Type := Res_T;
                                 else
                                    Res.Ada_Type := Int_T;
                                 end if;
                                 Res.Pir_Type := To_Unbounded_String (RP);
                                 Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                                 Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, V64, "i64", RP, False));
                                 return Res;
                              end;
                           end if;
                        end;
                     else
                        -- RM 13.11(15): If a user-defined 'Storage_Pool is associated with the access type,
                        -- T'Storage_Size calls Storage_Size (T'Storage_Pool).
                        declare
                           Pool_E : constant Node_Id := Find_Storage_Pool_Expr (Target_N);
                        begin
                           if Node_Valid (Pool_E) then
                              declare
                                 PV     : constant Expr_Val := Emit_LValue (Ctx, Pool_E);
                                 SS_Sub : Node_Id := Nil_Node_Id;
                              begin
                                 if Node_Valid (PV.Ada_Type) then
                                    SS_Sub := Find_Pool_Subp (Ctx, PV.Ada_Type, "storage_size");
                                 end if;
                                 if Node_Valid (SS_Sub) and then Length (PV.Reg) > 0 then
                                    declare
                                       SInfo  : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, SS_Sub);
                                       SL_Pfx : constant String    := Stream_SL_Prefix (Ctx, SInfo);
                                       Ret_R  : Unbounded_String;
                                    begin
                                       Ensure_Extern_Subp (Ctx, SInfo);
                                       Emit_Call_Or_Invoke (Ctx, To_String (SInfo.Pir_Name), SL_Pfx & To_String (PV.Reg), "i64", Ret_R);
                                       Res.Kind     := EK_Scalar;
                                       if Node_Valid (Res_T) then
                                          Res.Ada_Type := Res_T;
                                       else
                                          Res.Ada_Type := Int_T;
                                       end if;
                                       Res.Pir_Type := To_Unbounded_String (RP);
                                       Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                                       Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Ret_R), "i64", RP, False));
                                       return Res;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                        Val := 65536;
                     end if;
                  when others =>
                     null;
               end case;

               Res.Kind     := EK_Scalar;
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Int_T;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "sz"));
               return Res;
            end;

         when A_Storage_Pool_Attribute =>
            declare
               Acc_T     : constant Node_Id := Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, Pfx);
               Pool_Expr : constant Node_Id := Find_Storage_Pool_Expr (Acc_T);
            begin
               if Node_Valid (Pool_Expr) then
                  declare
                     PV : constant Expr_Val := Emit_LValue (Ctx, Pool_Expr);
                  begin
                     Res.Kind     := EK_Addr;
                     Res.Reg      := PV.Reg;
                     Res.Ada_Type := Res_T;
                     Res.Pir_Type := To_Unbounded_String ("ptr");
                     Res.Align    := 8;
                     return Res;
                  end;
               else
                  declare
                     Base_T : constant Node_Id := Safe_Full_Base (Acc_T);
                     Sym    : constant String :=
                       "@__ada_defpool_" & Pir_Emit.Img (Natural (Base_T));
                     Addr_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "sp");
                  begin
                     Pir_Emit.Add_Global_Decl (Ctx.E, Sym, Sym & " = global i64 = 0, align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, Addr_R & " = addr " & Sym);
                     Res.Kind     := EK_Addr;
                     Res.Reg      := To_Unbounded_String (Addr_R);
                     Res.Ada_Type := Res_T;
                     Res.Pir_Type := To_Unbounded_String ("ptr");
                     Res.Align    := 8;
                     return Res;
                  end;
               end if;
            end;

         -- RM 13.5.3(3): R'Bit_Order returns System.Bit_Order (0 = High_Order_First, 1 = Low_Order_First)
         when A_Bit_Order_Attribute =>
            declare
               Target_N : constant Node_Id := Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, Pfx);
               RP       : constant String  := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i8");
               Val      : Integer_64       := 1; -- System.Default_Bit_Order = Low_Order_First
               Probe    : Node_Id          := Target_N;
            begin
               if Ctx.Sem /= null then
                  for Step in 1 .. 16 loop
                     exit when not Node_Valid (Probe);
                     if Has_Sem (Probe) and then Get_Sem (Ctx.Sem, Probe).Has_Bit_Order then
                        Val := Get_Sem (Ctx.Sem, Probe).Bit_Order_Val;
                        exit;
                     end if;
                     declare
                        FT : constant Node_Id := Full_Type_Decl (Probe);
                     begin
                        if Node_Valid (FT) and then FT /= Probe
                          and then Has_Sem (FT) and then Get_Sem (Ctx.Sem, FT).Has_Bit_Order
                        then
                           Val := Get_Sem (Ctx.Sem, FT).Bit_Order_Val;
                           exit;
                        end if;
                        declare
                           Cur_N  : constant Node_Id := Sel_Node (Node_Valid (FT), FT, Probe);
                           CR     : constant Node_Rec := Get_Node (Cur_N);
                           Next_N : Node_Id := Nil_Node_Id;
                        begin
                           if CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                             and then Node_Valid (CR.C2)
                             and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (CR.C2).C1)
                           then
                              Next_N := Resolve_Type_Mark (Get_Node (CR.C2).C1);
                           elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication
                             and then Node_Valid (CR.C1)
                           then
                              Next_N := Resolve_Type_Mark (CR.C1);
                           elsif CR.Elem_Kind = A_Declaration and then Node_Valid (CR.C2)
                             and then Get_Node (CR.C2).Def_Kind = A_Type_Definition
                             and then (Get_Node (CR.C2).Type_Kind = A_Derived_Type_Definition or else Get_Node (CR.C2).Type_Kind = A_Derived_Record_Extension_Definition)
                             and then Node_Valid (Get_Node (CR.C2).C1)
                           then
                              Next_N := Resolve_Type_Mark (Get_Node (CR.C2).C1);
                           end if;
                           exit when not Node_Valid (Next_N) or else Next_N = Probe or else Next_N = Cur_N;
                           Probe := Next_N;
                        end;
                     end;
                  end loop;
               end if;
               Res.Kind     := EK_Scalar;
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Target_Type;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "bo"));
               return Res;
            end;

         when A_Position_Attribute | A_First_Bit_Attribute | A_Last_Bit_Attribute =>
            declare
               RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Val : Integer_64 := 0;
            begin
               if Get_Node (Pfx).Expr_Kind = A_Selected_Component then
                  declare
                     Rec_Raw_0 : constant Node_Id := Get_Node (Get_Node (Pfx).C1).Sem_Type;
                     Rec_Raw   : Node_Id := Rec_Raw_0;
                     Rec_T     : Node_Id := Nil_Node_Id;
                     FDef      : constant Node_Id := Get_Node (Get_Node (Pfx).C2).Sem_Def;
                  begin
                     if Node_Valid (Rec_Raw_0) and then Is_Access (Rec_Raw_0) then
                        Rec_Raw := Designated_Type (Rec_Raw_0);
                     end if;
                     if Node_Valid (Rec_Raw) then
                        Rec_T := Full_Type_Decl (Rec_Raw);
                     end if;
                     if Node_Valid (Rec_T) and then Node_Valid (FDef) then
                        declare
                           Dummy : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
                           Key   : constant Unsigned_64 := Make_Pair_Key (Rec_T, FDef);
                           FE    : Field_Entry;
                        begin
                           pragma Unreferenced (Dummy);
                           if Field_Maps.Contains (Ctx.Fields, Key) then
                              FE := Field_Maps.Element (Ctx.Fields, Key);
                              case AK is
                                 when A_Position_Attribute =>
                                    Val := Integer_64 (FE.Byte_Offset);
                                 when A_First_Bit_Attribute =>
                                    Val := Integer_64 (FE.Bit_Offset);
                                 when A_Last_Bit_Attribute =>
                                    Val := Integer_64 (FE.Bit_Offset) + Integer_64 (FE.Bit_Size) - 1;
                                 when others =>
                                    null;
                              end case;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               Res.Kind     := EK_Scalar;
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Int_T;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "bp"));
               return Res;
            end;

            when others =>
               Handled := False;
               return Res;
            end case;
         end Inner;
      begin
         Res_Out := Inner;
      end Emit_Attr_Tag_Rep;

      procedure Emit_Attr_Float_Fixed (Handled : out Boolean; Res_Out : out Expr_Val) is
         function Inner return Expr_Val is
            Res : Expr_Val;
         begin
            Handled := True;
            case AK is
         -- ===================================================================
         -- Floating-Point Rounding & IEEE Attributes
         -- ===================================================================
         when A_Floor_Attribute | A_Ceiling_Attribute | A_Truncation_Attribute
            | A_Rounding_Attribute | An_Unbiased_Rounding_Attribute =>
            declare
               DT    : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI   : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT    : constant String := A95_Containers.Sel_Str (DTI.Is_Float, To_String (DTI.Pir_Type), "f64");
               AV    : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               F64   : Unbounded_String := AV.Reg;
               Fn    : Unbounded_String;
               Out64 : Unbounded_String;
            begin
               case AK is
                  when A_Floor_Attribute              => Fn := To_Unbounded_String ("@__ada_f64_floor");
                  when A_Ceiling_Attribute            => Fn := To_Unbounded_String ("@__ada_f64_ceil");
                  when A_Truncation_Attribute         => Fn := To_Unbounded_String ("@__ada_f64_trunc");
                  when An_Unbiased_Rounding_Attribute => Fn := To_Unbounded_String ("@__ada_f64_rint");
                  when others                         => Fn := To_Unbounded_String ("@__ada_f64_round");
               end case;
               if To_String (AV.Pir_Type) = "f32" then
                  declare
                     E64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fe");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, E64 & " = fpext.f64 " & To_String (AV.Reg));
                     F64 := To_Unbounded_String (E64);
                  end;
               end if;
               Emit_Call_Or_Invoke (Ctx, To_String (Fn), To_String (F64), "f64", Out64, Nounwind => True);
               return Box_Float_Attr_Result (DT, PT, To_String (Out64));
            end;

         when A_Round_Attribute =>
            -- Decimal fixed-point S'Round(X): round away from zero to nearest multiple of S'Delta
            -- RM 3.5.10(12-15): result subtype is S'Base, checked against S'Base before narrowing.
            declare
               DT    : constant Node_Id   := Sel_Node (Is_Ty, Pfx_T, Res_T);
               Base_DT : constant Node_Id := Base_Type_Decl (DT);
               DTI   : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT    : constant String    := To_String (DTI.Pir_Type);
               AV    : constant Expr_Val  := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1));
               ATI   : constant Type_Info := Get_Type_Info (Ctx, AV.Ada_Type);
               R64   : Unbounded_String;
            begin
               if ATI.Is_Fixed then
                  declare
                     Sm_SU : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, AV.Ada_Type);
                     Sm_DU : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, DT);
                     Rat_U : constant A95_Univ.Univ_Real := A95_Univ."/" (Sm_SU, Sm_DU);
                     I64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False);
                  begin
                     if A95_Univ.Fits_I64 (Rat_U.Num) and then A95_Univ.Fits_I64 (Rat_U.Den)
                       and then A95_Univ.To_I64 (Rat_U.Num) > 0 and then A95_Univ.To_I64 (Rat_U.Den) > 0
                     then
                        declare
                           V128 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rnd128");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, V128 & " = sext.i128 " & I64);
                           R64 := To_Unbounded_String
                             (Emit_Scale_I128_To_I64
                                (Ctx             => Ctx,
                                 Val128          => V128,
                                 Num             => A95_Univ.To_I64 (Rat_U.Num),
                                 Den             => A95_Univ.To_I64 (Rat_U.Den),
                                 Round_Half_Away => True,
                                 Check_Overflow  => True));
                        end;
                     else
                        declare
                           F64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rfx");
                           Rat : constant String := Emit_Float_Const (Ctx, A95_Univ.To_F64 (Sm_SU) / A95_Univ.To_F64 (Sm_DU), "f64", "rfr");
                           Sc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rsc");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, F64 & " = sitofp.f64 " & I64);
                           Pir_Emit.Emit_Inst (Ctx.E, Sc  & " = fmul.f64 " & F64 & ", " & Rat);
                           R64 := To_Unbounded_String (Emit_F64_To_I64_Round_Away (Ctx, Sc, Check_Overflow => True));
                        end;
                     end if;
                  end;
               else
                  declare
                     LF_Decl : Node_Id := Nil_Node_Id;
                     X64     : Unbounded_String;
                     Inv_C   : constant String := Emit_Float_Const (Ctx, Get_Fixed_Inv_Small_F64 (Ctx, DT), "f64", "rism");
                     Sc      : constant String := Pir_Emit.Next_Reg (Ctx.E, "rsc");
                  begin
                     if Ctx.Sem /= null then
                        LF_Decl := Ctx.Sem.Std.Long_Float_Decl;
                     end if;
                     X64 := To_Unbounded_String
                       (Emit_Typed_Scalar_Convert
                          (Ctx, To_String (AV.Reg), AV.Ada_Type, To_String (AV.Pir_Type), LF_Decl, "f64", False));
                     Pir_Emit.Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & To_String (X64) & ", " & Inv_C);
                     R64 := To_Unbounded_String (Emit_F64_To_I64_Round_Away (Ctx, Sc, Check_Overflow => True));
                  end;
               end if;
               Emit_Range_Check (Ctx, To_String (R64), "i64", Base_DT);
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Base_DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := DTI.Align;
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R64), "i64", PT, False));
               return Res;
            end;

         when A_Remainder_Attribute =>
            declare
               DT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := A95_Containers.Sel_Str (DTI.Is_Float, To_String (DTI.Pir_Type), "f64");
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
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_remainder", X64 & ", " & Y64, "f64", Out64, Nounwind => False);
               return Box_Float_Attr_Result (DT, PT, To_String (Out64));
            end;

         when A_Copy_Sign_Attribute =>
            declare
               DT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := A95_Containers.Sel_Str (DTI.Is_Float, To_String (DTI.Pir_Type), "f64");
               VV  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               VS  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2), DT);
               X64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VV.Reg), VV.Ada_Type, To_String (VV.Pir_Type), Nil_Node_Id, "f64", False);
               Y64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VS.Reg), VS.Ada_Type, To_String (VS.Pir_Type), Nil_Node_Id, "f64", False);
               Out64 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_copysign", X64 & ", " & Y64, "f64", Out64, Nounwind => True);
               return Box_Float_Attr_Result (DT, PT, To_String (Out64));
            end;

         when An_Exponent_Attribute =>
            declare
               DT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               X64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), Nil_Node_Id, "f64", False);
               RP  : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
               R32 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_frexp_exp", X64, "i32", R32, Nounwind => True);
               Res.Kind     := EK_Scalar;
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Int_T;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R32), "i32", RP, False));
               return Res;
            end;

         when A_Fraction_Attribute =>
            declare
               DT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := A95_Containers.Sel_Str (DTI.Is_Float, To_String (DTI.Pir_Type), "f64");
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               X64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), Nil_Node_Id, "f64", False);
               Out64 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_frexp_frac", X64, "f64", Out64, Nounwind => True);
               return Box_Float_Attr_Result (DT, PT, To_String (Out64));
            end;

         when A_Scaling_Attribute | A_Leading_Part_Attribute | A_Compose_Attribute =>
            declare
               DT     : constant Node_Id   := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI    : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT     : constant String    := A95_Containers.Sel_Str (DTI.Is_Float, To_String (DTI.Pir_Type), "f64");
               VX     : constant Expr_Val  := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               VN     : constant Expr_Val  := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2));
               X64    : constant String    := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), Nil_Node_Id, "f64", False);
               VN_Uns : constant Boolean   := Get_Type_Info (Ctx, VN.Ada_Type).Is_Unsigned;
               VN_Pir : constant String    := To_String (VN.Pir_Type);
               N64    : constant String    := Emit_Widen_To_I64 (Ctx, To_String (VN.Reg), VN_Pir, VN_Uns);
               N32    : Unbounded_String;
               Out64  : Unbounded_String;
            begin
               -- RM A.5.3(56): Leading_Part raises Constraint_Error when Radix_Digits <= 0 (check before clamping!)
               if AK = A_Leading_Part_Attribute and then Ctx.Enable_Checks then
                  declare
                     Bad_D : constant String := Pir_Emit.Next_Reg (Ctx.E, "lpd");
                  begin
                     if VN_Uns then
                        Pir_Emit.Emit_Inst (Ctx.E, Bad_D & " = cmp_eq.i64 " & N64 & ", 0");
                     else
                        Pir_Emit.Emit_Inst (Ctx.E, Bad_D & " = cmp_le_s.i64 " & N64 & ", 0");
                     end if;
                     Emit_Check_Fail_If (Ctx, Bad_D, Constraint_Error_Tag (Ctx));
                  end;
               end if;
               -- Clamp i64/u32/u64 exponent/digits to i32'First .. i32'Last before trunc.i32
               if Int_Bits_Of_Pir (VN_Pir) < 32 or else (Int_Bits_Of_Pir (VN_Pir) = 32 and then not VN_Uns) then
                  N32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (VN.Reg), VN_Pir, "i32", VN_Uns));
               else
                  declare
                     Max32 : constant String := Emit_Int_Const (Ctx, 2_147_483_647, "i64", "imxh");
                     Clmp  : Unbounded_String;
                     Tr32  : constant String := Pir_Emit.Next_Reg (Ctx.E, "n32");
                  begin
                     if VN_Uns then
                        declare
                           Gt : constant String := Pir_Emit.Next_Reg (Ctx.E, "ugt");
                           S  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucl");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Gt & " = cmp_gt_u.i64 " & N64 & ", " & Max32);
                           Pir_Emit.Emit_Inst (Ctx.E, S  & " = select.i64 " & Gt & ", " & Max32 & ", " & N64);
                           Clmp := To_Unbounded_String (S);
                        end;
                     else
                        declare
                           Min32 : constant String := Emit_Int_Const (Ctx, -2_147_483_648, "i64", "imnl");
                           C1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cl1");
                           C2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cl2");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, C1 & " = max_s.i64 " & N64 & ", " & Min32);
                           Pir_Emit.Emit_Inst (Ctx.E, C2 & " = min_s.i64 " & C1 & ", " & Max32);
                           Clmp := To_Unbounded_String (C2);
                        end;
                     end if;
                     Pir_Emit.Emit_Inst (Ctx.E, Tr32 & " = trunc.i32 " & To_String (Clmp));
                     N32 := To_Unbounded_String (Tr32);
                  end;
               end if;
               if AK = A_Scaling_Attribute then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_ldexp", X64 & ", " & To_String (N32), "f64", Out64, Nounwind => True);
               elsif AK = A_Leading_Part_Attribute then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_leading_part", X64 & ", " & To_String (N32), "f64", Out64, Nounwind => False);
               else
                  -- Compose(F, E) = ldexp(frexp_frac(F), E)
                  declare
                     Frac : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_f64_frexp_frac", X64, "f64", Frac, Nounwind => True);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_f64_ldexp", To_String (Frac) & ", " & To_String (N32), "f64", Out64, Nounwind => True);
                  end;
               end if;
               return Box_Float_Attr_Result (DT, PT, To_String (Out64));
            end;

         when An_Adjacent_Attribute =>
            declare
               DT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := A95_Containers.Sel_Str (DTI.Is_Float, To_String (DTI.Pir_Type), "f64");
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               VT  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 2), DT);
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               if PT = "f32" then
                  Res.Align := 4;
               else
                  Res.Align := 8;
               end if;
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
                     IsEq  : constant String := Pir_Emit.Next_Reg (Ctx.E, "aeq64");
                     Fin64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "af64");
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_f64_nextafter", X64 & ", " & T64, "f64", Out64, Nounwind => True);
                     -- RM A.5.3(49): Adjacent(+0.0, -0.0) returns X (+0.0) when X = Towards
                     Pir_Emit.Emit_Inst (Ctx.E, IsEq  & " = fcmp_oeq.f64 " & X64 & ", " & T64);
                     Pir_Emit.Emit_Inst (Ctx.E, Fin64 & " = select.f64 " & IsEq & ", " & X64 & ", " & To_String (Out64));
                     Res.Reg := To_Unbounded_String (Fin64);
                  end;
               end if;
               return Res;
            end;

         when A_Machine_Attribute | A_Model_Attribute =>
            declare
               DT  : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               PT  : constant String := A95_Containers.Sel_Str (DTI.Is_Float, To_String (DTI.Pir_Type), "f64");
               VX  : constant Expr_Val := Emit_Expr (Ctx, Attr_Arg_Expr (Args, 1), DT);
               CV  : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (VX.Reg), VX.Ada_Type, To_String (VX.Pir_Type), DT, PT, False);
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := DT;
               Res.Pir_Type := To_Unbounded_String (PT);
               if PT = "f32" then
                  Res.Align := 4;
               else
                  Res.Align := 8;
               end if;
               Res.Reg      := To_Unbounded_String (CV);
               return Res;
            end;

         when A_Digits_Attribute | A_Scale_Attribute | A_Fore_Attribute | An_Aft_Attribute
            | A_Machine_Radix_Attribute | A_Machine_Mantissa_Attribute
            | A_Machine_Emin_Attribute | A_Machine_Emax_Attribute
            | A_Model_Mantissa_Attribute | A_Model_Emin_Attribute =>
            declare
               DT  : constant Node_Id := Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, Pfx);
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
                     Sub_SI := Get_Sem (Ctx.Sem, DT);
                  end if;
               end if;
               case AK is
                  when A_Digits_Attribute =>
                     if Is_Base_Pfx and then Node_Valid (DT) then
                        declare
                           Root_T  : constant Node_Id := Full_Type_Decl (Root_Type_Decl (DT));
                           Root_SI : Sem_Info_Rec;
                        begin
                           if Ctx.Sem /= null and then Node_Valid (Root_T) and then Has_Sem (Root_T) then
                              Root_SI := Get_Sem (Ctx.Sem, Root_T);
                           end if;
                           if Root_SI.Digits_Val > 0 then
                              Val := Integer_64 (Root_SI.Digits_Val);
                           elsif SI.Digits_Val > 0 then
                              Val := Integer_64 (SI.Digits_Val);
                           else
                              if Is_F32 then
                                 Val := 6;
                              else
                                 Val := 15;
                              end if;
                           end if;
                        end;
                     elsif Sub_SI.Digits_Val > 0 then
                        Val := Integer_64 (Sub_SI.Digits_Val);
                     elsif SI.Digits_Val > 0 then
                        Val := Integer_64 (SI.Digits_Val);
                     else
                        if Is_F32 then
                           Val := 6;
                        else
                           Val := 15;
                        end if;
                     end if;
                  when A_Scale_Attribute =>
                     if Sub_SI.Scale_Val /= 0 then
                        Val := Integer_64 (Sub_SI.Scale_Val);
                     else
                        Val := Integer_64 (SI.Scale_Val);
                     end if;
                  when A_Fore_Attribute =>
                     -- RM 3.5.10(4): Minimum characters before decimal point (sign/space + integer digits, >= 2).
                     -- Handles both static and dynamic fixed-point subtype bounds and T'Base'Fore!
                     declare
                        Eff_DT  : Node_Id := DT;
                        BTy     : Unbounded_String;
                        Lo, Hi  : Unbounded_String;
                     begin
                        if Is_Base_Pfx and then Node_Valid (DT) then
                           Eff_DT := Root_Type_Decl (DT);
                        end if;
                        if Node_Valid (Eff_DT) and then Get_Type_Info (Ctx, Eff_DT).Is_Fixed then
                           Emit_Type_Bounds (Ctx, Eff_DT, BTy, Lo, Hi);
                           if Length (Lo) > 0 and then Length (Hi) > 0 then
                              declare
                                 Sm_F   : constant IEEE_Float_64 := Get_Fixed_Small_F64 (Ctx, Eff_DT);
                                 Lo_F   : constant String := Pir_Emit.Next_Reg (Ctx.E, "flo");
                                 Hi_F   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fhi");
                                 Z_F    : constant String := Emit_Float_Const (Ctx, 0.0, "f64", "fz");
                                 Lo_Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "fln");
                                 Hi_Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "fhn");
                                 Lo_N   : constant String := Pir_Emit.Next_Reg (Ctx.E, "flm");
                                 Hi_N   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fhm");
                                 A_Lo   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fal");
                                 A_Hi   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fah");
                                 Gt_Lh  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fgt");
                                 M_Raw  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fmr");
                                 Is_Nul : constant String := Pir_Emit.Next_Reg (Ctx.E, "fnl");
                                 M_Val  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fmv");
                                 Sm_R   : constant String := Emit_Float_Const (Ctx, Sm_F, "f64", "fsm");
                                 M_Real : constant String := Pir_Emit.Next_Reg (Ctx.E, "fmr2");
                                 Ten_R  : constant String := Emit_Float_Const (Ctx, 10.0, "f64", "f10");
                                 F_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "fres");
                                 T_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "fthr");
                                 Hdr_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "fore_h");
                                 Bdy_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "fore_b");
                                 End_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "fore_e");
                                 Cur_F  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fcf");
                                 Cur_T  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fct");
                                 Ge_T   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fge");
                                 Lt_M   : constant String := Pir_Emit.Next_Reg (Ctx.E, "flm2");
                                 Go     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fgo");
                                 Nxt_F  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fnf");
                                 Nxt_T  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fnt");
                                 Out_64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fout");
                              begin
                                 Pir_Emit.Emit_Entry_Alloca (Ctx.E, F_Slot & " = alloca i64, align 8");
                                 Pir_Emit.Emit_Entry_Alloca (Ctx.E, T_Slot & " = alloca f64, align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, Lo_F & " = sitofp.f64 " & To_String (Lo));
                                 Pir_Emit.Emit_Inst (Ctx.E, Hi_F & " = sitofp.f64 " & To_String (Hi));
                                 Pir_Emit.Emit_Inst (Ctx.E, Lo_Neg & " = fcmp_olt.f64 " & Lo_F & ", " & Z_F);
                                 Pir_Emit.Emit_Inst (Ctx.E, Lo_N & " = fneg.f64 " & Lo_F);
                                 Pir_Emit.Emit_Inst (Ctx.E, A_Lo & " = select.f64 " & Lo_Neg & ", " & Lo_N & ", " & Lo_F);
                                 Pir_Emit.Emit_Inst (Ctx.E, Hi_Neg & " = fcmp_olt.f64 " & Hi_F & ", " & Z_F);
                                 Pir_Emit.Emit_Inst (Ctx.E, Hi_N & " = fneg.f64 " & Hi_F);
                                 Pir_Emit.Emit_Inst (Ctx.E, A_Hi & " = select.f64 " & Hi_Neg & ", " & Hi_N & ", " & Hi_F);
                                 Pir_Emit.Emit_Inst (Ctx.E, Gt_Lh & " = fcmp_ogt.f64 " & A_Lo & ", " & A_Hi);
                                 Pir_Emit.Emit_Inst (Ctx.E, M_Raw & " = select.f64 " & Gt_Lh & ", " & A_Lo & ", " & A_Hi);
                                 Pir_Emit.Emit_Inst (Ctx.E, Is_Nul & " = cmp_gt_s." & To_String (BTy) & " " & To_String (Lo) & ", " & To_String (Hi));
                                 Pir_Emit.Emit_Inst (Ctx.E, M_Val & " = select.f64 " & Is_Nul & ", " & Z_F & ", " & M_Raw);
                                 Pir_Emit.Emit_Inst (Ctx.E, M_Real & " = fmul.f64 " & M_Val & ", " & Sm_R);
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i64 2, " & F_Slot & ", align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & Ten_R & ", " & T_Slot & ", align 8");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);

                                 Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                                 Pir_Emit.Emit_Inst (Ctx.E, Cur_F & " = load.i64 " & F_Slot & ", align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, Cur_T & " = load.f64 " & T_Slot & ", align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, Ge_T & " = fcmp_oge.f64 " & M_Real & ", " & Cur_T);
                                 Pir_Emit.Emit_Inst (Ctx.E, Lt_M & " = cmp_lt_s.i64 " & Cur_F & ", 25");
                                 Pir_Emit.Emit_Inst (Ctx.E, Go & " = and.i8 " & Ge_T & ", " & Lt_M);
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & Go & ", " & Bdy_L & ", " & End_L);

                                 Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                                 Pir_Emit.Emit_Inst (Ctx.E, Nxt_F & " = add.i64 " & Cur_F & ", 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, Nxt_T & " = fmul.f64 " & Cur_T & ", " & Ten_R);
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_F & ", " & F_Slot & ", align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & Nxt_T & ", " & T_Slot & ", align 8");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);

                                 Pir_Emit.Emit_Label (Ctx.E, End_L);
                                 Pir_Emit.Emit_Inst (Ctx.E, Out_64 & " = load.i64 " & F_Slot & ", align 8");
                                 Res.Kind     := EK_Scalar;
                                 if Node_Valid (Res_T) then
                                    Res.Ada_Type := Res_T;
                                 else
                                    Res.Ada_Type := Int_T;
                                 end if;
                                 Res.Pir_Type := To_Unbounded_String (RP);
                                 Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
                                 Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Out_64, "i64", RP, False));
                                 return Res;
                              end;
                           end if;
                        end if;
                        Val := 2;
                     end;
                  when An_Aft_Attribute =>
                     if Is_Base_Pfx and then Node_Valid (DT) then
                        Val := Integer_64 (Attr_Fixed_Aft (Ctx, Root_Type_Decl (DT)));
                     else
                        Val := Integer_64 (Attr_Fixed_Aft (Ctx, DT));
                     end if;
                  when A_Machine_Radix_Attribute =>
                     Val := 2;
                  when A_Machine_Mantissa_Attribute | A_Model_Mantissa_Attribute =>
                     if Is_F32 then
                        Val := 24;
                     else
                        Val := 53;
                     end if;
                  when A_Machine_Emin_Attribute | A_Model_Emin_Attribute =>
                     if Is_F32 then
                        Val := -125;
                     else
                        Val := -1021;
                     end if;
                  when A_Machine_Emax_Attribute =>
                     if Is_F32 then
                        Val := 128;
                     else
                        Val := 1024;
                     end if;
                  when others =>
                     null;
               end case;
               Res.Kind     := EK_Scalar;
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Int_T;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, RP, "ma"));
               return Res;
            end;

         when A_Delta_Attribute | A_Small_Attribute | A_Model_Small_Attribute | A_Model_Epsilon_Attribute
            | A_Safe_First_Attribute | A_Safe_Last_Attribute =>
            declare
               DT     : constant Node_Id := Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, Pfx);
               Def_UR : constant A95_Univ.Univ_Real :=
                 A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
            begin
               if AK = A_Safe_First_Attribute or else AK = A_Safe_Last_Attribute then
                  declare
                     Is_F32 : constant Boolean :=
                       Node_Valid (DT) and then To_String (Get_Type_Info (Ctx, DT).Pir_Type) = "f32";
                     Mag    : IEEE_Float_64;
                     FV     : IEEE_Float_64;
                  begin
                     if Is_F32 then
                        Mag := 3.4028234663852886E+38;
                     else
                        Mag := 1.7976931348623157E+308;
                     end if;
                     if AK = A_Safe_First_Attribute then
                        FV := -Mag;
                     else
                        FV := Mag;
                     end if;
                     return Emit_F64_Attr_Val (Ctx, FV, Res_T, Target_Type, "sf");
                  end;
               end if;
               if Ctx.Sem /= null and then Node_Valid (DT) then
                  declare
                     SI     : Sem_Info_Rec;
                     Sub_SI : Sem_Info_Rec;
                  begin
                     SI := Find_Real_Sem (Ctx, DT);
                     if Has_Sem (DT) then
                        Sub_SI := Get_Sem (Ctx.Sem, DT);
                     end if;
                     if AK = A_Delta_Attribute then
                        if Is_Base_Pfx then
                           declare
                              Base_SI : constant Sem_Info_Rec := Find_Real_Sem (Ctx, Root_Type_Decl (DT));
                           begin
                              if Base_SI.Has_Delta then
                                 return Emit_Real_Attr_Val (Ctx, Base_SI.Delta_Val, Res_T, Target_Type, "rf");
                              end if;
                           end;
                        end if;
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
                              Digs   : Positive := 15;
                              Ten_D  : Big_Int;
                              M_Bits : Positive := 1;
                              B_Mant : Positive;
                           begin
                              if Sub_SI.Digits_Val > 0 then
                                 Digs := Sub_SI.Digits_Val;
                              elsif SI.Digits_Val > 0 then
                                 Digs := SI.Digits_Val;
                              elsif Is_F32 then
                                 Digs := 6;
                              else
                                 Digs := 15;
                              end if;
                              Ten_D := From_I64 (10) ** Digs;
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
                        if To_String (Get_Type_Info (Ctx, DT).Pir_Type) = "f32" then
                           return Emit_F64_Attr_Val (Ctx, 1.1920928955078125E-07, Res_T, Target_Type, "rf");
                        else
                           return Emit_F64_Attr_Val (Ctx, 2.2204460492503131E-16, Res_T, Target_Type, "rf");
                        end if;
                     elsif AK = A_Model_Small_Attribute then
                        if To_String (Get_Type_Info (Ctx, DT).Pir_Type) = "f32" then
                           return Emit_F64_Attr_Val (Ctx, 1.1754943508222875E-38, Res_T, Target_Type, "rf");
                        else
                           return Emit_F64_Attr_Val (Ctx, 2.2250738585072014E-308, Res_T, Target_Type, "rf");
                        end if;
                     end if;
                  end;
               end if;
               return Emit_Real_Attr_Val (Ctx, Def_UR, Res_T, Target_Type, "rf");
            end;

         when A_Machine_Rounds_Attribute | A_Machine_Overflows_Attribute
            | A_Signed_Zeros_Attribute | A_Denorm_Attribute | A_Definite_Attribute =>
            declare
               Eff_T : constant Node_Id := Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, Pfx);
               BVal  : Integer_64 := 1;
            begin
               case AK is
                  when A_Machine_Overflows_Attribute =>
                     BVal := 0;
                  when A_Machine_Rounds_Attribute =>
                     if Node_Valid (Eff_T) and then Is_Fixed_Point (Eff_T) then
                        BVal := 0;
                     else
                        BVal := 1;
                     end if;
                  when A_Definite_Attribute =>
                     if Is_Ty and then Is_Indefinite (Pfx_T) then
                        BVal := 0;
                     else
                        BVal := 1;
                     end if;
                  when others =>
                     BVal := 1;
               end case;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Bool_T;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Align    := 1;
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, BVal, "i8", "mb"));
               return Res;
            end;

            when others =>
               Handled := False;
               return Res;
            end case;
         end Inner;
      begin
         Res_Out := Inner;
      end Emit_Attr_Float_Fixed;

      procedure Emit_Attr_Task_Stream_Misc (Handled : out Boolean; Res_Out : out Expr_Val) is
         function Inner return Expr_Val is
            Res : Expr_Val;
         begin
            Handled := True;
            case AK is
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
                        Sfx : constant String := A95_Containers.Sel_Str (XTI.Is_Unsigned, "_u.", "_s.");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_ge" & Sfx & PT & " " & To_String (XV.Reg) & ", " & To_String (Lo));
                        Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_le" & Sfx & PT & " " & To_String (XV.Reg) & ", " & To_String (Hi));
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, Ok & " = and.i8 " & C1 & ", " & C2);
                  -- RM 13.9.2(3): For enumeration types with non-contiguous representation clauses
                  -- (Has_Enum_Rep), X'Valid is True iff X is in range AND matches an actual rep code!
                  if XTI.Has_Enum_Rep and then Ctx.Sem /= null and then Node_Valid (XV.Ada_Type) then
                     declare
                        BT     : constant Node_Id := Base_Type_Decl (XV.Ada_Type);
                        Root_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (BT));
                        BT_F   : constant Node_Id := Full_Type_Decl (BT);
                        Has_TV : constant Boolean :=
                          Node_Valid (BT_F) and then Has_Sem (BT_F)
                          and then not I64_Vecs.Is_Empty (Get_Sem (Ctx.Sem, BT_F).Enum_Rep_Vals);
                     begin
                        if Node_Valid (Root_T) and then Node_Valid (Get_Node (Root_T).C2)
                          and then Get_Node (Get_Node (Root_T).C2).Def_Kind = A_Type_Definition
                          and then Get_Node (Get_Node (Root_T).C2).Type_Kind = An_Enumeration_Type_Definition
                        then
                           declare
                              Lits   : constant List_Slice := Get_Node (Get_Node (Root_T).C2).L1;
                              Count  : constant Natural := List_Length (Lits);
                              Hit    : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i8", "vh0"));
                              Fin    : constant String := Pir_Emit.Next_Reg (Ctx.E, "vok");
                           begin
                              for K in 1 .. Count loop
                                 declare
                                    LD : constant Node_Id := First_Def_Name (List_Item (Lits, K));
                                    V  : Integer_64 := Integer_64 (K - 1);
                                 begin
                                    if Has_TV
                                      and then K <= Natural (I64_Vecs.Length (Get_Sem (Ctx.Sem, BT_F).Enum_Rep_Vals))
                                    then
                                       V := I64_Vecs.Element (Get_Sem (Ctx.Sem, BT_F).Enum_Rep_Vals, K);
                                    elsif Node_Valid (LD) and then Has_Sem (LD)
                                      and then Get_Sem (Ctx.Sem, LD).Has_Enum_Rep
                                    then
                                       V := Get_Sem (Ctx.Sem, LD).Enum_Rep_Val;
                                    end if;
                                    declare
                                       RC : constant String := Emit_Int_Const (Ctx, V, PT, "vrc");
                                       Eq : constant String := Pir_Emit.Next_Reg (Ctx.E, "veq");
                                       NH : constant String := Pir_Emit.Next_Reg (Ctx.E, "vh");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq." & PT & " " & To_String (XV.Reg) & ", " & RC);
                                       Pir_Emit.Emit_Inst (Ctx.E, NH & " = or.i8 " & To_String (Hit) & ", " & Eq);
                                       Hit := To_Unbounded_String (NH);
                                    end;
                                 end;
                              end loop;
                              Pir_Emit.Emit_Inst (Ctx.E, Fin & " = and.i8 " & Ok & ", " & To_String (Hit));
                              Res.Reg := To_Unbounded_String (Fin);
                              return Res;
                           end;
                        end if;
                     end;
                  end if;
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
                 A95_Containers.Sel_Str (AK = A_Callable_Attribute, "@__ada_task_callable", "@__ada_task_terminated");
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
               RP       : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
               Pfx_Rec  : constant Node_Rec := Get_Node (Pfx);
               Ent_Pfx  : Node_Id := Pfx;
               Idx_Node : Node_Id := Nil_Node_Id;
               EDef     : Node_Id;
               EDecl    : Node_Id := Nil_Node_Id;
               Call_R   : Unbounded_String;

               function Load_I64_Sym (Sym : String; Pfx_Tag : String) return String is
                  Addr_R : constant String := Pir_Emit.Next_Reg (Ctx.E, Pfx_Tag & "a");
                  Val_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, Pfx_Tag);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Addr_R & " = addr " & Sym);
                  Pir_Emit.Emit_Inst (Ctx.E, Val_R & " = load.i64 " & Addr_R & ", align 8");
                  return Val_R;
               end Load_I64_Sym;

               function Is_Disc_Expr (E : Node_Id) return Boolean is
                  ER : Node_Rec;
                  D  : Node_Id;
               begin
                  if not Node_Valid (E) then
                     return False;
                  end if;
                  ER := Get_Node (E);
                  if ER.Elem_Kind = An_Expression and then ER.Expr_Kind = An_Identifier
                    and then Node_Valid (ER.Sem_Def)
                  then
                     D := Decl_Of_Def_Name (ER.Sem_Def);
                     return Node_Valid (D) and then Get_Node (D).Decl_Kind = A_Discriminant_Specification;
                  end if;
                  return False;
               end Is_Disc_Expr;
            begin
               -- Handle entry family E(I)'Count (parsed as An_Indexed_Component OR A_Function_Call!)
               if (Pfx_Rec.Expr_Kind = An_Indexed_Component or else Pfx_Rec.Expr_Kind = A_Function_Call)
                 and then Node_Valid (Pfx_Rec.C1)
               then
                  Ent_Pfx := Pfx_Rec.C1;
                  if List_Length (Pfx_Rec.L1) >= 1 then
                     declare
                        Arg : constant Node_Id := List_Item (Pfx_Rec.L1, 1);
                     begin
                        if Get_Node (Arg).Elem_Kind = An_Association and then Node_Valid (Get_Node (Arg).C2) then
                           Idx_Node := Get_Node (Arg).C2;
                        else
                           Idx_Node := Arg;
                        end if;
                     end;
                  end if;
               end if;

               EDef := Prefix_Def_Node (Ent_Pfx);
               if Node_Valid (EDef) then
                  declare
                     D1 : constant Node_Id := Decl_Of_Def_Name (EDef);
                  begin
                     if Node_Valid (D1) and then Entry_CG_Maps.Contains (Ctx.Entries, D1) then
                        EDecl := D1;
                     elsif Entry_CG_Maps.Contains (Ctx.Entries, EDef) then
                        EDecl := EDef;
                     end if;
                  end;
               end if;
               if not Node_Valid (EDecl) and then Node_Valid (Get_Node (Ent_Pfx).Sem_Decl)
                 and then Entry_CG_Maps.Contains (Ctx.Entries, Get_Node (Ent_Pfx).Sem_Decl)
               then
                  EDecl := Get_Node (Ent_Pfx).Sem_Decl;
               end if;

               if Node_Valid (EDecl) and then Entry_CG_Maps.Contains (Ctx.Entries, EDecl) then
                  declare
                     EI        : constant Entry_CG_Info := Entry_CG_Maps.Element (Ctx.Entries, EDecl);
                     Base_Sym  : constant String := Mangle_Name (Ctx, EDecl, "ada_efbs");
                     Has_DBase : constant Boolean := Pir_Emit.Has_Symbol (Ctx.E, Base_Sym);
                     Final_Idx : Unbounded_String;
                  begin
                     if EI.Is_Family and then Node_Valid (Idx_Node) then
                        declare
                           IV      : constant Expr_Val := Emit_Expr (Ctx, Idx_Node);
                           Idx_Uns : constant Boolean := Safe_Is_Unsigned (Ctx, IV.Ada_Type);
                           I64     : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), Idx_Uns);
                           Lo_Sym  : constant String := Mangle_Name (Ctx, EDecl, "ada_eflo");
                           Hi_Sym  : constant String := Mangle_Name (Ctx, EDecl, "ada_efhi");
                           Fam_N   : constant Node_Id := Get_Node (EDecl).C1;
                           Lo_Expr : Node_Id := Nil_Node_Id;
                           Hi_Expr : Node_Id := Nil_Node_Id;
                           LoR     : Unbounded_String;
                           HiR     : Unbounded_String;
                           Off     : constant String := Pir_Emit.Next_Reg (Ctx.E, "efof");
                           Sum     : constant String := Pir_Emit.Next_Reg (Ctx.E, "efsm");
                           R32     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ef32");
                        begin
                           if Node_Valid (Fam_N)
                             and then Get_Node (Fam_N).Elem_Kind = A_Definition
                             and then Get_Node (Fam_N).Def_Kind = A_Discrete_Subtype_Definition
                             and then Asis."=" (Get_Node (Fam_N).Disc_Range_Kind, Asis.A_Discrete_Simple_Expression_Range)
                           then
                              Lo_Expr := Get_Node (Fam_N).C1;
                              Hi_Expr := Get_Node (Fam_N).C2;
                           end if;
                           if Is_Disc_Expr (Lo_Expr) then
                              declare
                                 LV : constant Expr_Val := Emit_Expr (Ctx, Lo_Expr);
                              begin
                                 LoR := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), False));
                              end;
                           elsif Pir_Emit.Has_Symbol (Ctx.E, Lo_Sym) then
                              LoR := To_Unbounded_String (Load_I64_Sym (Lo_Sym, "eflo"));
                           else
                              LoR := To_Unbounded_String (Emit_Int_Const (Ctx, EI.Fam_Lo, "i64", "eflo"));
                           end if;

                           if Is_Disc_Expr (Hi_Expr) then
                              declare
                                 HV : constant Expr_Val := Emit_Expr (Ctx, Hi_Expr);
                              begin
                                 HiR := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (HV.Reg), To_String (HV.Pir_Type), False));
                              end;
                           elsif Pir_Emit.Has_Symbol (Ctx.E, Hi_Sym) then
                              HiR := To_Unbounded_String (Load_I64_Sym (Hi_Sym, "efhi"));
                           else
                              HiR := To_Unbounded_String (Emit_Int_Const (Ctx, EI.Fam_Hi, "i64", "efhi"));
                           end if;

                           -- RM 9.9 / 9.5.2: Entry family index out of bounds raises Constraint_Error!
                           if Ctx.Enable_Checks then
                              declare
                                 BLo : constant String := Pir_Emit.Next_Reg (Ctx.E, "efbl");
                                 BHi : constant String := Pir_Emit.Next_Reg (Ctx.E, "efbh");
                                 Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "efbd");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, BLo & " = cmp_lt_s.i64 " & I64 & ", " & To_String (LoR));
                                 Pir_Emit.Emit_Inst (Ctx.E, BHi & " = cmp_gt_s.i64 " & I64 & ", " & To_String (HiR));
                                 Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
                                 Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                              end;
                           end if;

                           Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & I64 & ", " & To_String (LoR));
                           if Has_DBase then
                              declare
                                 B64 : constant String := Load_I64_Sym (Base_Sym, "efbs");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, Sum & " = add.i64 " & Off & ", " & B64);
                              end;
                           else
                              Pir_Emit.Emit_Inst (Ctx.E, Sum & " = add.i64 " & Off & ", " & Pir_Emit.Img (EI.Base_Idx));
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, R32 & " = trunc.i32 " & Sum);
                           Final_Idx := To_Unbounded_String (R32);
                        end;
                     elsif Has_DBase then
                        declare
                           B64 : constant String := Load_I64_Sym (Base_Sym, "efbs");
                           R32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ef32");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, R32 & " = trunc.i32 " & B64);
                           Final_Idx := To_Unbounded_String (R32);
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

               Res.Kind     := EK_Scalar;
               if Node_Valid (Res_T) then
                  Res.Ada_Type := Res_T;
               else
                  Res.Ada_Type := Int_T;
               end if;
               Res.Pir_Type := To_Unbounded_String (RP);
               Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP) / 8);
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Call_R), "i32", RP, False));
               return Res;
            end;

         when An_Identity_Attribute =>
            declare
               RP         : constant String := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i64");
               Exc_Decl   : Node_Id;
               Is_Exc_Pfx : Boolean := False;
               Ptr_R      : Unbounded_String;
            begin
               Check_Exception_Prefix (Pfx, Is_Exc_Pfx, Exc_Decl);
               if Is_Exc_Pfx then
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
                     elsif (CR.Expr_Kind = A_Function_Call or else CR.Expr_Kind = A_Qualified_Expression or else CR.Expr_Kind = A_Record_Aggregate or else CR.Expr_Kind = An_Extension_Aggregate)
                     then
                        if not Via_Renaming then
                           declare
                              Dummy_V : constant Expr_Val := Emit_Expr (Ctx, Cur);
                              pragma Unreferenced (Dummy_V);
                           begin
                              null;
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
                           CDL : constant Node_Id := Safe_Decl_Of_Def (CD);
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
                                 elsif (DR.Decl_Kind = A_Function_Declaration or else DR.Decl_Kind = A_Function_Body_Declaration or else DR.Decl_Kind = A_Function_Renaming_Declaration or else DR.Decl_Kind = A_Function_Instantiation or else DR.Decl_Kind = A_Function_Body_Stub or else DR.Decl_Kind = A_Formal_Function_Declaration)
                                 then
                                    if not Via_Renaming then
                                       declare
                                          Dummy_V : constant Expr_Val := Emit_Expr (Ctx, Cur);
                                          pragma Unreferenced (Dummy_V);
                                       begin
                                          null;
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
                  Decl : constant Node_Id := Safe_Decl_Of_Def (Def);
               begin
                  if Node_Valid (Def) and then Var_Maps.Contains (Ctx.Vars, Def)
                    and then Length (Var_Maps.Element (Ctx.Vars, Def).Constrained_Reg) > 0
                  then
                     Res.Reg := Var_Maps.Element (Ctx.Vars, Def).Constrained_Reg;
                  elsif Node_Valid (Decl) and then Var_Maps.Contains (Ctx.Vars, Decl)
                    and then Length (Var_Maps.Element (Ctx.Vars, Decl).Constrained_Reg) > 0
                  then
                     Res.Reg := Var_Maps.Element (Ctx.Vars, Decl).Constrained_Reg;
                  elsif (Node_Valid (Def) and then Var_Maps.Contains (Ctx.Vars, Def) and then Var_Maps.Element (Ctx.Vars, Def).Is_Constrained)
                    or else (Node_Valid (Decl) and then Var_Maps.Contains (Ctx.Vars, Decl) and then Var_Maps.Element (Ctx.Vars, Decl).Is_Constrained)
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
                                or else (DR.Decl_Kind = A_Constant_Declaration or else DR.Decl_Kind = A_Deferred_Constant_Declaration)
                                or else (DR.Decl_Kind = A_Parameter_Specification
                                         and then (DR.Mode_Kind = An_In_Mode or else DR.Mode_Kind = A_Default_In_Mode))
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
                        Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Sel_I64 (Is_C, 1, 0), "i8", "cn"));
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
               DT         : constant Node_Id := Sel_Node (Is_Ty, Pfx_T, Res_T);
               DTI        : constant Type_Info := Get_Type_Info (Ctx, DT);
               Stream_Arg : constant Node_Id := Attr_Arg_Expr (Args, 1);
            begin
               -- Class-wide T'Class'Input (RM 13.13.2(34))
               if DTI.Kind = TK_Class_Wide or else (Node_Valid (DT) and then Is_Class_Wide (DT)) then
                  declare
                     SV    : constant Expr_Val := Emit_Expr (Ctx, Stream_Arg);
                     S_Ptr : constant String   := To_String (SV.Reg);
                  begin
                     Emit_Null_Check (Ctx, S_Ptr);
                     return Emit_Class_Wide_Stream_Input (Ctx, S_Ptr, DT);
                  end;
               end if;

               -- Check user stream override first (including inherited overrides on untagged derived types)
               declare
                  In_Sub : constant Node_Id := Find_Stream_Override (Ctx, DT, An_Input_Attribute);
               begin
                  if Node_Valid (In_Sub) then
                     declare
                        Info   : constant Subp_Info := Resolve_Stream_Subp (Ctx, In_Sub);
                        SV     : constant Expr_Val := Emit_Expr (Ctx, Stream_Arg);
                        SL_Pfx : constant String := Stream_SL_Prefix (Ctx, Info);
                        S_Args : constant String := Stream_Access_Param_Args (Info, To_String (SV.Reg));
                        Call_R : Unbounded_String;
                     begin
                        Ensure_Extern_Subp (Ctx, Info);
                        if Info.Ret_Uncon_Arr or else DTI.Kind = TK_Unconstrained_Array then
                           declare
                              ND   : constant Positive := Positive'Max (1, DTI.NDims);
                              DTy  : constant String   := Get_Arr_Desc_Type (Ctx, ND);
                              Buf  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sin");
                           begin
                              Pir_Emit.Emit_Entry_Alloca (Ctx.E, Buf & " = alloca " & DTy & ", align 8");
                              Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & Buf & ", " & S_Args);
                              A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Buf, DT, Res);
                              return Res;
                           end;
                        elsif Info.Ret_Composite then
                           declare
                              Buf : constant String := Pir_Emit.Next_Reg (Ctx.E, "sin");
                           begin
                              Pir_Emit.Emit_Entry_Alloca
                                (Ctx.E, Buf & " = alloca " & Elem_Storage_Pir_Type (Ctx, DTI)
                                 & ", align " & Pir_Emit.Img (Elem_Storage_Align (DTI)));
                              Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & Buf & ", " & S_Args);
                              if DTI.Kind = TK_Record then
                                 Sync_Derived_Discs_From_Parent (Ctx, Buf, DT);
                              end if;
                              Res.Kind     := EK_Addr;
                              Res.Reg      := To_Unbounded_String (Buf);
                              Res.Ada_Type := DT;
                              Res.Pir_Type := DTI.Pir_Type;
                              Res.Align    := Elem_Storage_Align (DTI);
                              return Res;
                           end;
                        elsif Info.Ret_By_Ref then
                           Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & S_Args, "ptr", Call_R);
                           if DTI.Kind = TK_Record then
                              Sync_Derived_Discs_From_Parent (Ctx, To_String (Call_R), DT);
                           end if;
                           Res.Kind     := EK_Addr;
                           Res.Reg      := Call_R;
                           Res.Ada_Type := DT;
                           Res.Pir_Type := DTI.Pir_Type;
                           Res.Align    := Elem_Storage_Align (DTI);
                           return Res;
                        else
                           Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & S_Args, To_String (DTI.Pir_Type), Call_R);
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
                        Need_Lp : constant Boolean :=
                          (Elem_TI.Kind = TK_Record or else Elem_TI.Kind = TK_Constrained_Array or else Elem_TI.Kind = TK_Unconstrained_Array)
                          or else Node_Valid (Find_Stream_Override (Ctx, Elem_T, A_Read_Attribute));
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

                        if Need_Lp then
                           declare
                              Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "siu_lp");
                              Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "siu_bd");
                              Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "siu_dn");
                              Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "siui");
                              Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "siuc");
                              Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "siuo");
                              EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "siup");
                              Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "siun");
                           begin
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                              Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                              Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (Tot_E));
                              Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                              Pir_Emit.Emit_Label (Ctx.E, Bd);
                              Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & Pir_Emit.Img (Natural'Max (1, Elem_Sz)));
                              Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & To_String (Buf) & ", " & Off);
                              Emit_Stream_Read_Type (Ctx, S_Ptr, EP, Elem_T);
                              Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                              Pir_Emit.Emit_Label (Ctx.E, Dn);
                           end;
                        else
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
                        end if;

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
                        if DTI.Is_Tagged or else (Node_Valid (DT) and then Is_Tagged (DT)) then
                           declare
                              TSym : constant String := Ensure_Tag_Descriptor (Ctx, Full_Type_Decl (Base_Type_Decl (DT)));
                              TReg : constant String := Pir_Emit.Next_Reg (Ctx.E, "sitg");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, TReg & " = addr " & TSym);
                              Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & TReg & ", " & Tmp & ", align 8");
                           end;
                        end if;
                        Emit_Stream_Read_Type (Ctx, S_Ptr, Tmp, DT, Include_Discs => True);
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
               DT : constant Node_Id := Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, Pfx);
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
                     SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Node);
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
                        Is_F32  : constant Boolean := (To_String (Get_Type_Info (Ctx, DT).Pir_Type) = "f32");
                        RP_I    : constant String  := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
                        Sub_SI  : Sem_Info_Rec;
                        Real_SI : Sem_Info_Rec;
                        Digs    : Positive := 15;
                        Ten_D   : Big_Int;
                        M_Bits  : Positive := 1;
                        B_Mant  : Positive;
                     begin
                        if Ctx.Sem /= null and then Has_Sem (DT) then
                           Sub_SI := Get_Sem (Ctx.Sem, DT);
                        end if;
                        if Ctx.Sem /= null then
                           Real_SI := Find_Real_Sem (Ctx, DT);
                        end if;
                        if Sub_SI.Digits_Val > 0 then
                           Digs := Sub_SI.Digits_Val;
                        elsif Real_SI.Digits_Val > 0 then
                           Digs := Real_SI.Digits_Val;
                        elsif Is_F32 then
                           Digs := 6;
                        else
                           Digs := 15;
                        end if;
                        Ten_D := From_I64 (10) ** Digs;
                        while (From_I64 (2) ** M_Bits) <= Ten_D loop
                           M_Bits := M_Bits + 1;
                        end loop;
                        B_Mant := M_Bits + 1;

                        if Attr_Low = "mantissa" then
                           Res.Kind     := EK_Scalar;
                           if Node_Valid (Res_T) then
                              Res.Ada_Type := Res_T;
                           else
                              Res.Ada_Type := Int_T;
                           end if;
                           Res.Pir_Type := To_Unbounded_String (RP_I);
                           Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP_I) / 8);
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (B_Mant), RP_I, "om"));
                           return Res;
                        elsif Attr_Low = "emax" then
                           Res.Kind     := EK_Scalar;
                           if Node_Valid (Res_T) then
                              Res.Ada_Type := Res_T;
                           else
                              Res.Ada_Type := Int_T;
                           end if;
                           Res.Pir_Type := To_Unbounded_String (RP_I);
                           Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP_I) / 8);
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (4 * B_Mant), RP_I, "oe"));
                           return Res;
                        elsif Attr_Low = "safe_emax" then
                           Res.Kind     := EK_Scalar;
                           if Node_Valid (Res_T) then
                              Res.Ada_Type := Res_T;
                           else
                              Res.Ada_Type := Int_T;
                           end if;
                           Res.Pir_Type := To_Unbounded_String (RP_I);
                           Res.Align    := Natural'Max (1, Int_Bits_Of_Pir (RP_I) / 8);
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Sel_I64 (Is_F32, 128, 1024), RP_I, "oe"));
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
                           if Is_F32 then
                              return Emit_F64_Attr_Val (Ctx, 1.1754943508222875E-38, Res_T, Target_Type, "osm");
                           else
                              return Emit_F64_Attr_Val (Ctx, 2.2250738585072014E-308, Res_T, Target_Type, "osm");
                           end if;
                        elsif Attr_Low = "large" then
                           return Emit_Real_Attr_Val
                             (Ctx,
                              From_Big_Int (((From_I64 (2) ** B_Mant) - One) * (From_I64 (2) ** (3 * B_Mant))),
                              Res_T, Target_Type, "olg");
                        elsif Attr_Low = "safe_large" then
                           if Is_F32 then
                              return Emit_F64_Attr_Val (Ctx, 3.4028234663852886E+38, Res_T, Target_Type, "olg");
                           else
                              return Emit_F64_Attr_Val (Ctx, 1.7976931348623157E+308, Res_T, Target_Type, "olg");
                           end if;
                        end if;
                     end;
                  elsif Is_Fixed_Point (DT) then
                     declare
                        use A95_Univ;
                        DTI      : constant Type_Info := Get_Type_Info (Ctx, DT);
                        Sub_SI   : Sem_Info_Rec;
                        Base_T   : constant Node_Id := Base_Type_Decl (DT);
                        Base_SI  : Sem_Info_Rec;
                        FT_SI    : constant Sem_Info_Rec := Find_Real_Sem (Ctx, DT);
                        Def_Sm   : constant Univ_Real := Make_Real (One, From_I64 (1_000_000_000));
                        Base_Sm  : Univ_Real := Def_Sm;
                        Sub_Sm   : Univ_Real := Def_Sm;
                        Sz_Bits  : constant Natural :=
                          Natural'Min (64, Natural'Max (8, Elem_Storage_Size (DTI) * 8));
                        Safe_M   : constant Natural := Sz_Bits - 1;
                        RP_I     : constant String  := Pick_Res_Pir_Type (Ctx, Node, Target_Type, "i32");
                     begin
                        if Ctx.Sem /= null and then Has_Sem (DT) then
                           Sub_SI := Get_Sem (Ctx.Sem, DT);
                        end if;
                        if Ctx.Sem /= null and then Node_Valid (Base_T) and then Has_Sem (Base_T) then
                           Base_SI := Get_Sem (Ctx.Sem, Base_T);
                        elsif Ctx.Sem /= null and then Node_Valid (Full_Type_Decl (DT))
                          and then Has_Sem (Full_Type_Decl (DT))
                        then
                           Base_SI := Get_Sem (Ctx.Sem, Full_Type_Decl (DT));
                        else
                           Base_SI := Sub_SI;
                        end if;
                        if FT_SI.Has_Small then
                           Base_Sm := FT_SI.Small_Val;
                        elsif FT_SI.Has_Delta then
                           Base_Sm := FT_SI.Delta_Val;
                        else
                           Base_Sm := Def_Sm;
                        end if;
                        if Sub_SI.Has_Small then
                           Sub_Sm := Sub_SI.Small_Val;
                        elsif Sub_SI.Has_Delta then
                           Sub_Sm := Sub_SI.Delta_Val;
                        else
                           Sub_Sm := Base_Sm;
                        end if;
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
                                    Lim_B  : Univ_Real;
                                 begin
                                    if Abs_Lo <= Abs_Hi then
                                       Lim_B := Abs_Lo;
                                    else
                                       Lim_B := Abs_Hi;
                                    end if;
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
                              B_Info : Sem_Info_Rec;
                              M      : Natural := Safe_M;
                              Large  : Univ_Real := From_Big_Int ((From_I64 (2) ** Safe_M) - One) * Sub_Sm;
                           begin
                              if Sub_SI.Has_Static_Lo and then Sub_SI.Has_Static_Hi then
                                 B_Info := Sub_SI;
                              else
                                 B_Info := Base_SI;
                              end if;
                              if B_Info.Has_Static_Lo and then B_Info.Has_Static_Hi
                                and then B_Info.Static_Lo.Kind = SV_Real
                                and then B_Info.Static_Hi.Kind = SV_Real
                                and then Sub_Sm > Real_Zero
                              then
                                 declare
                                    Abs_Lo : constant Univ_Real := abs B_Info.Static_Lo.Real_Val;
                                    Abs_Hi : constant Univ_Real := abs B_Info.Static_Hi.Real_Val;
                                    Max_B  : Univ_Real;
                                 begin
                                    if Abs_Lo >= Abs_Hi then
                                       Max_B := Abs_Lo;
                                    else
                                       Max_B := Abs_Hi;
                                    end if;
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
                                 if Node_Valid (Res_T) then
                                    Res.Ada_Type := Res_T;
                                 else
                                    Res.Ada_Type := Int_T;
                                 end if;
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
         end Inner;
      begin
         Res_Out := Inner;
      end Emit_Attr_Task_Stream_Misc;

   begin
      if Ctx.Sem /= null then
         Bool_T := Ctx.Sem.Std.Boolean_Decl;
         Int_T  := Ctx.Sem.Std.Integer_Decl;
      end if;
      Check_Type_Prefix (Pfx, Is_Ty, Pfx_T);

      -- Handle 'Mod (Ada 2005 / modular attribute) by name check too
      if Attr_Low = "mod" then
         declare
            Arg_E   : constant Node_Id     := Attr_Arg_Expr (Args, 1);
            AV      : constant Expr_Val    := Emit_Expr (Ctx, Arg_E);
            MT      : constant Node_Id     := Sel_Node (Is_Ty, Pfx_T, Res_T);
            MTI     : constant Type_Info   := Get_Type_Info (Ctx, MT);
            PT      : constant String      := To_String (MTI.Pir_Type);
            M       : constant Unsigned_64 := MTI.Modulus_U64;
            Src_Uns : constant Boolean     := Get_Type_Info (Ctx, AV.Ada_Type).Is_Unsigned;
            A64     : constant String      := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), Src_Uns);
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
            elsif Src_Uns then
               -- Non-negative source (including u64 >= 2**63) and any M in 3 .. 2**64-1: rem_u.i64
               declare
                  MC   : constant String := Emit_Int_Const (Ctx, U64_To_I64 (M), "i64", "mc");
                  Rem1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "mr");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Rem1 & " = rem_u.i64 " & A64 & ", " & MC);
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, Rem1, "i64", PT, True));
               end;
            elsif M > Unsigned_64 (Integer_64'Last) then
               -- Signed i64 source with M > 2**63: A >= 0 => A, A < 0 => A + M (exact in u64)
               declare
                  MC  : constant String := Emit_Int_Const (Ctx, U64_To_I64 (M), "i64", "mc");
                  Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "mn");
                  Fix : constant String := Pir_Emit.Next_Reg (Ctx.E, "mf");
                  Sel : constant String := Pir_Emit.Next_Reg (Ctx.E, "ms");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Neg & " = cmp_lt_s.i64 " & A64 & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, Fix & " = add.i64 " & A64 & ", " & MC);
                  Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i64 " & Neg & ", " & Fix & ", " & A64);
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, Sel, "i64", PT, True));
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

      declare
         Handled : Boolean := False;
      begin
         Emit_Attr_Scalar_Image (Handled, Res);     if Handled then return Res; end if;
         Emit_Attr_Tag_Rep (Handled, Res);          if Handled then return Res; end if;
         Emit_Attr_Float_Fixed (Handled, Res);      if Handled then return Res; end if;
         Emit_Attr_Task_Stream_Misc (Handled, Res); return Res;
      end;
   end Emit_Attribute;

   -- =========================================================================
   -- Stream Attribute Helpers & Call Statements: T'Write, T'Read, T'Output
   -- =========================================================================

   procedure Emit_Stream_Write_Raw
     (Ctx      : A95_CG_State.Context;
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
     (Ctx     : A95_CG_State.Context;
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
      Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Len_I64 & ", " & Last_A & ", align 8");
      Firsts (1) := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "sf"));
      Lasts (1)  := To_Unbounded_String (Len_I64);
      A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, Desc, Dst_Ptr, Firsts, Lasts, 1);
      Pir_Emit.Add_Sig_Decl (Ctx.E, "@AdaStreamReadSig", "sig @AdaStreamReadSig = (ptr, ptr, ptr) -> void cc ""c""");
      Pir_Emit.Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & S_Ptr & ", align 8");
      Emit_Call_Or_Invoke (Ctx, "@__ada_tag_vtable", Tag_R, "ptr", VT_R, Nounwind => True);
      Pir_Emit.Emit_Inst (Ctx.E, FP_P & " = elem_ptr ptr, " & To_String (VT_R) & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, Fn_R & " = load.ptr " & FP_P & ", align 8");
      Emit_Indirect_Call_Or_Invoke (Ctx, "@AdaStreamReadSig", Fn_R, S_Ptr & ", " & Desc & ", " & Last_A, "void", Dummy);
      -- RM 13.13.2(36): raise End_Error if fewer than Len_I64 stream elements were read
      declare
         Got_L : constant String := Pir_Emit.Next_Reg (Ctx.E, "srl");
         Short : constant String := Pir_Emit.Next_Reg (Ctx.E, "srs");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Got_L & " = load.i64 " & Last_A & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, Short & " = cmp_lt_s.i64 " & Got_L & ", " & Len_I64);
         Emit_Check_Fail_If (Ctx, Short, "@__ada_exc_end_error");
      end;
   end Emit_Stream_Read_Raw;

   -- Bitfield extraction helper for streaming records with record rep clauses (RM 13.5.1)
   function Is_Stream_Bitfield (FE : Field_Entry; CTI : Type_Info) return Boolean is
   begin
      return FE.Bit_Size > 0
        and then (FE.Bit_Offset > 0 or else FE.Bit_Size < Elem_Storage_Size (CTI) * 8);
   end Is_Stream_Bitfield;

   -- Collect concrete tagged descendants of Root_T in the current unit whose stream
   -- attribute AK has a nested static-link override (so its @AdaTagRec slot is null).
   procedure Collect_Nested_SL_Tagged_Descendants
     (Ctx      : A95_CG_State.Context;
      Root_T   : Node_Id;
      AK       : Asis.Attribute_Kinds;
      Out_List : in out Node_Vecs.Vector)
   is
      function Resolve_Root_Full return Node_Id is
      begin
         if Node_Valid (Root_T) then
            return Full_Type_Decl (Base_Type_Decl (Specific_Type_Of (Root_T)));
         else
            return Nil_Node_Id;
         end if;
      end Resolve_Root_Full;

      Root_Full : constant Node_Id := Resolve_Root_Full;

      function Has_SL_Op_For (Cand : Node_Id) return Boolean is
         Cur : Node_Id := Cand;

         function Sub_Has_SL (Sub : Node_Id) return Boolean is
         begin
            return Node_Valid (Sub) and then Resolve_Or_Register_Subp (Ctx, Sub).Needs_SL;
         end Sub_Has_SL;
      begin
         if Ctx.Sem = null then
            return False;
         end if;
         for Step in 1 .. 32 loop
            exit when not Node_Valid (Cur);
            if Has_Sem (Cur) then
               declare
                  ASI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Cur);
               begin
                  case AK is
                     when A_Write_Attribute =>
                        if Sub_Has_SL (ASI.Stream_Write) then
                           return True;
                        end if;
                     when A_Read_Attribute =>
                        if Sub_Has_SL (ASI.Stream_Read) then
                           return True;
                        end if;
                     when An_Output_Attribute =>
                        if Sub_Has_SL (ASI.Stream_Output) or else Sub_Has_SL (ASI.Stream_Write) then
                           return True;
                        end if;
                     when An_Input_Attribute =>
                        if Sub_Has_SL (ASI.Stream_Input)
                          or else (not Node_Valid (ASI.Stream_Input) and then Sub_Has_SL (ASI.Stream_Read))
                        then
                           return True;
                        end if;
                     when others =>
                        null;
                  end case;
               end;
            end if;
            declare
               Par : Node_Id := Nil_Node_Id;
               TD  : constant Node_Id := Get_Node (Cur).C2;
            begin
               if Has_Sem (Cur) then
                  Par := Get_Sem (Ctx.Sem, Cur).Parent_Tagged;
               end if;
               if not Node_Valid (Par) and then Node_Valid (TD)
                 and then Get_Node (TD).Def_Kind = A_Type_Definition
                 and then Get_Node (TD).Type_Kind = A_Derived_Record_Extension_Definition
                 and then Node_Valid (Get_Node (TD).C1)
               then
                  Par := Resolve_Type_Mark (Get_Node (TD).C1);
               end if;
               if Node_Valid (Par) then
                  Par := Full_Type_Decl (Base_Type_Decl (Par));
               end if;
               exit when not Node_Valid (Par) or else Par = Cur;
               Cur := Par;
            end;
         end loop;
         return False;
      end Has_SL_Op_For;
   begin
      if not Node_Valid (Root_Full) or else not Node_Valid (Ctx.Cur_Subp_Node) then
         return;
      end if;
      for I in 1 .. Node_Count loop
         declare
            N  : constant Node_Id  := Node_Id (I);
            NR : constant Node_Rec := Get_Node (N);
         begin
            if NR.Unit = Ctx.Cur_Unit
              and then NR.Elem_Kind = A_Declaration
              and then NR.Decl_Kind = An_Ordinary_Type_Declaration
              and then not NR.Is_Abstract
              and then Node_Valid (NR.C2)
              and then Get_Node (NR.C2).Def_Kind = A_Type_Definition
              and then (Get_Node (NR.C2).Type_Kind = A_Tagged_Record_Type_Definition or else Get_Node (NR.C2).Type_Kind = A_Derived_Record_Extension_Definition)
              and then Is_Ancestor_Of (Root_Full, N)
              and then Has_SL_Op_For (N)
            then
               Node_Vecs.Append (Out_List, N);
            end if;
         end;
      end loop;
   end Collect_Nested_SL_Tagged_Descendants;

   -- RM 13.13.2(31)/(12)/(36-38): T'Class'Output (with External_Tag) and T'Class'Write
   -- Dispatches O(1) across compilation units via @AdaTagRec slot 8 (write) or 10 (output).
   procedure Emit_Class_Wide_Stream_Write
     (Ctx       : A95_CG_State.Context;
      S_Ptr     : String;
      Item_Val  : Expr_Val;
      CW_Type   : Node_Id;
      Is_Output : Boolean)
   is
      AK    : constant Asis.Attribute_Kinds := Sel_Attr (Is_Output, An_Output_Attribute, A_Write_Attribute);
      CW_Ov : constant Node_Id := Find_CW_Stream_Override (Ctx, CW_Type, AK);
   begin
      if Node_Valid (CW_Ov) then
         declare
            Info   : constant Subp_Info := Resolve_Stream_Subp (Ctx, CW_Ov);
            SL_Pfx : constant String := Stream_SL_Prefix (Ctx, Info);
            S_Args : constant String := Stream_Access_Param_Args (Info, S_Ptr);
         begin
            Ensure_Extern_Subp (Ctx, Info);
            Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & S_Args & ", " & To_String (Item_Val.Reg));
            return;
         end;
      end if;

      declare
         Obj_Tag  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwot");
         Slot_Idx : constant Natural := Sel_Nat (Is_Output, 10, 8);
         FP_Addr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwfp");
         Fn_Ptr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwfn");
         Is_Null  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwnl");
         Dummy_R  : Unbounded_String;
         pragma Warnings (Off, Dummy_R);
         Nested   : Node_Vecs.Vector;
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Obj_Tag & " = load.ptr " & To_String (Item_Val.Reg) & ", align 8");

         if Is_Output then
            -- RM 13.13.2(31): String'Output (Stream, External_Tag (Item'Tag))
            declare
               Ext_CS : Unbounded_String;
               Len32  : Unbounded_String;
               Len64  : Unbounded_String;
               One64  : constant String := Emit_Int_Const (Ctx, 1, "i64", "cwf");
               Eight  : constant String := Emit_Int_Const (Ctx, 8, "i64", "cwe8");
               FA     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwfa");
               LA     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwla");
               Has_B  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwhb");
               Do_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "cwst_do");
               End_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "cwst_dn");
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_tag_external_tag", Obj_Tag, "ptr", Ext_CS, Nounwind => False);
               Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", To_String (Ext_CS), "i32", Len32, Nounwind => True);
               Len64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Len32), "i32", False));
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, FA & " = alloca i64, align 8");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, LA & " = alloca i64, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & One64 & ", " & FA & ", align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (Len64) & ", " & LA & ", align 8");
               Emit_Stream_Write_Raw (Ctx, S_Ptr, FA, Eight);
               Emit_Stream_Write_Raw (Ctx, S_Ptr, LA, Eight);
               Pir_Emit.Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & To_String (Len64) & ", 0");
               Pir_Emit.Emit_Term (Ctx.E, "br " & Has_B & ", " & Do_L & ", " & End_L);
               Pir_Emit.Emit_Label (Ctx.E, Do_L);
               Emit_Stream_Write_Raw (Ctx, S_Ptr, To_String (Ext_CS), To_String (Len64));
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & End_L);
               Pir_Emit.Emit_Label (Ctx.E, End_L);
            end;
         end if;

         Pir_Emit.Add_Sig_Decl
           (Ctx.E, "@__ada_cw_stw_sig",
            "sig @__ada_cw_stw_sig = (%s: ptr, %item: ptr) -> void cc ""c""");
         Pir_Emit.Emit_Inst
           (Ctx.E, FP_Addr & " = field_ptr @AdaTagRec, " & Obj_Tag & ", " & Pir_Emit.Img (Slot_Idx));
         Pir_Emit.Emit_Inst (Ctx.E, Fn_Ptr & " = load.ptr " & FP_Addr & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & Fn_Ptr & ", null");

         Collect_Nested_SL_Tagged_Descendants (Ctx, CW_Type, AK, Nested);
         if Node_Vecs.Is_Empty (Nested) then
            Emit_Check_Fail_If (Ctx, Is_Null, Program_Error_Tag (Ctx));
            Emit_Indirect_Call_Or_Invoke
              (Ctx, "@__ada_cw_stw_sig", Fn_Ptr, S_Ptr & ", " & To_String (Item_Val.Reg), "void", Dummy_R);
         else
            declare
               Call_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsw_c");
               Null_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsw_n");
               Done_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsw_d");
            begin
               Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Null & ", " & Null_L & ", " & Call_L);
               Pir_Emit.Emit_Label (Ctx.E, Call_L);
               Emit_Indirect_Call_Or_Invoke
                 (Ctx, "@__ada_cw_stw_sig", Fn_Ptr, S_Ptr & ", " & To_String (Item_Val.Reg), "void", Dummy_R);
               if not Pir_Emit.Is_Terminated (Ctx.E) then
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
               end if;
               Pir_Emit.Emit_Label (Ctx.E, Null_L);
               for N_Idx in Node_Vecs.First_Index (Nested) .. Node_Vecs.Last_Index (Nested) loop
                  declare
                     D_T   : constant Node_Id := Node_Vecs.Element (Nested, N_Idx);
                     TSym  : constant String := Ensure_Tag_Descriptor (Ctx, D_T);
                     TAddr : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwta");
                     Eq    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cweq");
                     Hit_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwo_h");
                     Nxt_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwo_n");
                     DV    : Expr_Val        := Item_Val;
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, TAddr & " = addr " & TSym);
                     Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq.ptr " & Obj_Tag & ", " & TAddr);
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Eq & ", " & Hit_L & ", " & Nxt_L);
                     Pir_Emit.Emit_Label (Ctx.E, Hit_L);
                     DV.Kind     := EK_Addr;
                     DV.Ada_Type := D_T;
                     DV.Pir_Type := To_Unbounded_String ("ptr");
                     Emit_Stream_Write_Type (Ctx, S_Ptr, DV, D_T, Is_Output => Is_Output);
                     if not Pir_Emit.Is_Terminated (Ctx.E) then
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
                     end if;
                     Pir_Emit.Emit_Label (Ctx.E, Nxt_L);
                  end;
               end loop;
               Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
               Pir_Emit.Emit_Label (Ctx.E, Done_L);
            end;
         end if;
      end;
   end Emit_Class_Wide_Stream_Write;

   -- RM 13.13.2(34)/(36-38): T'Class'Input (class-wide override or read External_Tag & O(1) slot 11 dispatch)
   function Emit_Class_Wide_Stream_Input
     (Ctx     : A95_CG_State.Context;
      S_Ptr   : String;
      CW_Type : Node_Id) return Expr_Val
   is
      Res   : Expr_Val;
      CW_Ov : constant Node_Id := Find_CW_Stream_Override (Ctx, CW_Type, An_Input_Attribute);
   begin
      if Node_Valid (CW_Ov) then
         declare
            Info   : constant Subp_Info := Resolve_Stream_Subp (Ctx, CW_Ov);
            SL_Pfx : constant String := Stream_SL_Prefix (Ctx, Info);
            S_Args : constant String := Stream_Access_Param_Args (Info, S_Ptr);
         begin
            Ensure_Extern_Subp (Ctx, Info);
            if Info.Ret_ClassWide and then Info.Ret_Composite then
               declare
                  Buf   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwsin");
                  Obj_P : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwso");
               begin
                  Pir_Emit.Emit_Entry_Alloca (Ctx.E, Buf & " = alloca ptr, align 8");
                  Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & Buf & ", " & S_Args);
                  Pir_Emit.Emit_Inst (Ctx.E, Obj_P & " = load.ptr " & Buf & ", align 8");
                  Res.Kind     := EK_Addr;
                  Res.Reg      := To_Unbounded_String (Obj_P);
                  Res.Ada_Type := CW_Type;
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Align    := 8;
                  return Res;
               end;
            elsif Info.Ret_Composite then
               declare
                  Spec_TI : constant Type_Info := Get_Type_Info (Ctx, Specific_Type_Of (CW_Type));
                  Buf     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwsin");
               begin
                  Pir_Emit.Emit_Entry_Alloca
                    (Ctx.E, Buf & " = alloca " & Elem_Storage_Pir_Type (Ctx, Spec_TI)
                     & ", align " & Pir_Emit.Img (Elem_Storage_Align (Spec_TI)));
                  Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & Buf & ", " & S_Args);
                  Res.Kind     := EK_Addr;
                  Res.Reg      := To_Unbounded_String (Buf);
                  Res.Ada_Type := CW_Type;
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Align    := 8;
                  return Res;
               end;
            else
               declare
                  Call_R : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & S_Args, "ptr", Call_R);
                  Res.Kind     := EK_Addr;
                  Res.Reg      := Call_R;
                  Res.Ada_Type := CW_Type;
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Align    := 8;
                  return Res;
               end;
            end if;
         end;
      end if;

      declare
         Eight     : constant String := Emit_Int_Const (Ctx, 8, "i64", "cwi8");
         FA        : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwifa");
         LA        : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwila");
         FV        : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwif");
         LV        : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwil");
         Diff      : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwidf");
         Raw_L     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwirl");
         Len64     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwiln");
         Alloc_S   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwias");
         Str_Buf   : Unbounded_String;
         Has_B     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwihb");
         Rd_L      : constant String := Pir_Emit.Next_Label (Ctx.E, "cwir_do");
         Rd_Dn     : constant String := Pir_Emit.Next_Label (Ctx.E, "cwir_dn");
         Len32     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwil32");
         Obj_Tag   : Unbounded_String;
         Is_Null   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwinl");
         Root_Sym  : constant String := Ensure_Tag_Descriptor (Ctx, Full_Type_Decl (Base_Type_Decl (Specific_Type_Of (CW_Type))));
         Root_Tag  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwirt");
         Is_Desc   : Unbounded_String;
         Not_Desc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwind");
         FP_Addr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwifp");
         Fn_Ptr    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwifn");
         Fn_Null   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwifz");
         Obj_Buf   : Unbounded_String;
         Nested    : Node_Vecs.Vector;
      begin
         -- 1. Read External_Tag string in String'Output format (First: i64, Last: i64, bytes)
         Pir_Emit.Emit_Entry_Alloca (Ctx.E, FA & " = alloca i64, align 8");
         Pir_Emit.Emit_Entry_Alloca (Ctx.E, LA & " = alloca i64, align 8");
         Emit_Stream_Read_Raw (Ctx, S_Ptr, FA, Eight);
         Emit_Stream_Read_Raw (Ctx, S_Ptr, LA, Eight);
         Pir_Emit.Emit_Inst (Ctx.E, FV & " = load.i64 " & FA & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, LV & " = load.i64 " & LA & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, Diff & " = sub.i64 " & LV & ", " & FV);
         Pir_Emit.Emit_Inst (Ctx.E, Raw_L & " = add.i64 " & Diff & ", 1");
         Pir_Emit.Emit_Inst (Ctx.E, Len64 & " = max_s.i64 " & Raw_L & ", 0");
         Pir_Emit.Emit_Inst (Ctx.E, Alloc_S & " = max_s.i64 " & Len64 & ", 1");
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_S & ", 1", "ptr", Str_Buf, Nounwind => True);
         Pir_Emit.Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & Len64 & ", 0");
         Pir_Emit.Emit_Term (Ctx.E, "br " & Has_B & ", " & Rd_L & ", " & Rd_Dn);
         Pir_Emit.Emit_Label (Ctx.E, Rd_L);
         Emit_Stream_Read_Raw (Ctx, S_Ptr, To_String (Str_Buf), Len64);
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Rd_Dn);
         Pir_Emit.Emit_Label (Ctx.E, Rd_Dn);

         -- 2. Resolve tag via @__ada_tag_lookup_external & check descendant of CW_Type
         Pir_Emit.Emit_Inst (Ctx.E, Len32 & " = trunc.i32 " & Len64);
         Emit_Call_Or_Invoke (Ctx, "@__ada_tag_lookup_external", To_String (Str_Buf) & ", " & Len32, "ptr", Obj_Tag);
         Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & To_String (Obj_Tag) & ", null");
         Emit_Check_Fail_If (Ctx, Is_Null, "@__ada_exc_tag_error");
         Pir_Emit.Emit_Inst (Ctx.E, Root_Tag & " = addr " & Root_Sym);
         Emit_Call_Or_Invoke (Ctx, "@__ada_tag_is_descendant", To_String (Obj_Tag) & ", " & Root_Tag, "i8", Is_Desc, Nounwind => True);
         Pir_Emit.Emit_Inst (Ctx.E, Not_Desc & " = cmp_eq.i8 " & To_String (Is_Desc) & ", 0");
         Emit_Check_Fail_If (Ctx, Not_Desc, "@__ada_exc_tag_error");

         -- 3. O(1) cross-unit dispatch via @AdaTagRec slot 11 (stream_input thunk)
         Pir_Emit.Add_Sig_Decl
           (Ctx.E, "@__ada_cw_sti_sig",
            "sig @__ada_cw_sti_sig = (%s: ptr) -> ptr cc ""c""");
         Pir_Emit.Emit_Inst (Ctx.E, FP_Addr & " = field_ptr @AdaTagRec, " & To_String (Obj_Tag) & ", 11");
         Pir_Emit.Emit_Inst (Ctx.E, Fn_Ptr & " = load.ptr " & FP_Addr & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, Fn_Null & " = cmp_eq.ptr " & Fn_Ptr & ", null");

         Collect_Nested_SL_Tagged_Descendants (Ctx, CW_Type, An_Input_Attribute, Nested);
         if Node_Vecs.Is_Empty (Nested) then
            Emit_Check_Fail_If (Ctx, Fn_Null, "@__ada_exc_tag_error");
            Emit_Indirect_Call_Or_Invoke (Ctx, "@__ada_cw_sti_sig", Fn_Ptr, S_Ptr, "ptr", Obj_Buf);
         else
            declare
               Res_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwir");
               Call_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsi_c");
               Null_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsi_n");
               Done_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsi_d");
               Call_R   : Unbounded_String;
               Loaded   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwilr");
            begin
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, Res_Slot & " = alloca ptr, align 8");
               Pir_Emit.Emit_Term (Ctx.E, "br " & Fn_Null & ", " & Null_L & ", " & Call_L);
               Pir_Emit.Emit_Label (Ctx.E, Call_L);
               Emit_Indirect_Call_Or_Invoke (Ctx, "@__ada_cw_sti_sig", Fn_Ptr, S_Ptr, "ptr", Call_R);
               Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & To_String (Call_R) & ", " & Res_Slot & ", align 8");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
               Pir_Emit.Emit_Label (Ctx.E, Null_L);
               for N_Idx in Node_Vecs.First_Index (Nested) .. Node_Vecs.Last_Index (Nested) loop
                  declare
                     D_T   : constant Node_Id := Node_Vecs.Element (Nested, N_Idx);
                     TSym  : constant String := Ensure_Tag_Descriptor (Ctx, D_T);
                     TAddr : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwita");
                     Eq    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwieq");
                     Hit_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwi_h");
                     Nxt_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwi_n");
                     D_TI  : constant Type_Info := Get_Type_Info (Ctx, D_T);
                     Sz    : constant Natural := Natural'Max (8, Elem_Storage_Size (D_TI));
                     Aln   : constant Positive := Positive'Max (8, Safe_Align (Elem_Storage_Align (D_TI)));
                     In_S  : constant Node_Id := Find_Stream_Override (Ctx, D_T, An_Input_Attribute);
                     Loc_B : Unbounded_String;
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, TAddr & " = addr " & TSym);
                     Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq.ptr " & To_String (Obj_Tag) & ", " & TAddr);
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Eq & ", " & Hit_L & ", " & Nxt_L);
                     Pir_Emit.Emit_Label (Ctx.E, Hit_L);
                     if Node_Valid (In_S) and then Resolve_Stream_Subp (Ctx, In_S).Ret_By_Ref then
                        declare
                           Info   : constant Subp_Info := Resolve_Stream_Subp (Ctx, In_S);
                           SL_Pfx : constant String := Stream_SL_Prefix (Ctx, Info);
                           S_Args : constant String := Stream_Access_Param_Args (Info, S_Ptr);
                        begin
                           Ensure_Extern_Subp (Ctx, Info);
                           Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & S_Args, "ptr", Loc_B);
                        end;
                     else
                        Emit_Call_Or_Invoke
                          (Ctx, "@__ada_ss_alloc", Pir_Emit.Img (Sz) & ", " & Pir_Emit.Img (Aln),
                           "ptr", Loc_B, Nounwind => True);
                        Pir_Emit.Emit_Inst
                          (Ctx.E, "memset " & To_String (Loc_B) & ", 0, " & Pir_Emit.Img (Sz)
                           & ", align " & Pir_Emit.Img (Aln));
                        Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & TAddr & ", " & To_String (Loc_B) & ", align 8");
                        if Node_Valid (In_S) then
                           declare
                              Info   : constant Subp_Info := Resolve_Stream_Subp (Ctx, In_S);
                              SL_Pfx : constant String := Stream_SL_Prefix (Ctx, Info);
                              S_Args : constant String := Stream_Access_Param_Args (Info, S_Ptr);
                           begin
                              Ensure_Extern_Subp (Ctx, Info);
                              Emit_Call_Or_Invoke
                                (Ctx, To_String (Info.Pir_Name), SL_Pfx & To_String (Loc_B) & ", " & S_Args);
                           end;
                        else
                           Emit_Stream_Read_Type (Ctx, S_Ptr, To_String (Loc_B), D_T, Include_Discs => True);
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & TAddr & ", " & To_String (Loc_B) & ", align 8");
                     end if;
                     Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & To_String (Loc_B) & ", " & Res_Slot & ", align 8");
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
                     Pir_Emit.Emit_Label (Ctx.E, Nxt_L);
                  end;
               end loop;
               Emit_Raise_Tag (Ctx, "@__ada_exc_tag_error");
               Pir_Emit.Emit_Label (Ctx.E, Done_L);
               Pir_Emit.Emit_Inst (Ctx.E, Loaded & " = load.ptr " & Res_Slot & ", align 8");
               Obj_Buf := To_Unbounded_String (Loaded);
            end;
         end if;

         Res.Kind     := EK_Addr;
         Res.Reg      := Obj_Buf;
         Res.Ada_Type := CW_Type;
         Res.Pir_Type := To_Unbounded_String ("ptr");
         Res.Align    := 8;
         return Res;
      end;
   end Emit_Class_Wide_Stream_Input;

   -- RM 13.13.2(14)/(36-38): T'Class'Read (class-wide override or O(1) slot 9 dispatch)
   procedure Emit_Class_Wide_Stream_Read
     (Ctx     : A95_CG_State.Context;
      S_Ptr   : String;
      Dst_Ptr : String;
      CW_Type : Node_Id)
   is
      CW_Ov : constant Node_Id := Find_CW_Stream_Override (Ctx, CW_Type, A_Read_Attribute);
   begin
      if Node_Valid (CW_Ov) then
         declare
            Info     : constant Subp_Info := Resolve_Stream_Subp (Ctx, CW_Ov);
            SL_Pfx   : constant String := Stream_SL_Prefix (Ctx, Info);
            S_Args   : constant String := Stream_Access_Param_Args (Info, S_Ptr);
            Item_Sfx : constant String := Stream_Read_Item_Suffix (Ctx, Info);
         begin
            Ensure_Extern_Subp (Ctx, Info);
            Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & S_Args & ", " & Dst_Ptr & Item_Sfx);
            return;
         end;
      end if;

      declare
         Obj_Tag : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwrt");
         FP_Addr : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwrfp");
         Fn_Ptr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwrfn");
         Is_Null : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwrnl");
         Dummy_R : Unbounded_String;
         pragma Warnings (Off, Dummy_R);
         Nested  : Node_Vecs.Vector;
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Obj_Tag & " = load.ptr " & Dst_Ptr & ", align 8");
         Pir_Emit.Add_Sig_Decl
           (Ctx.E, "@__ada_cw_str_sig",
            "sig @__ada_cw_str_sig = (%s: ptr, %item: ptr) -> void cc ""c""");
         Pir_Emit.Emit_Inst (Ctx.E, FP_Addr & " = field_ptr @AdaTagRec, " & Obj_Tag & ", 9");
         Pir_Emit.Emit_Inst (Ctx.E, Fn_Ptr & " = load.ptr " & FP_Addr & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & Fn_Ptr & ", null");

         Collect_Nested_SL_Tagged_Descendants (Ctx, CW_Type, A_Read_Attribute, Nested);
         if Node_Vecs.Is_Empty (Nested) then
            Emit_Check_Fail_If (Ctx, Is_Null, Program_Error_Tag (Ctx));
            Emit_Indirect_Call_Or_Invoke
              (Ctx, "@__ada_cw_str_sig", Fn_Ptr, S_Ptr & ", " & Dst_Ptr, "void", Dummy_R);
         else
            declare
               Call_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsr_c");
               Null_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsr_n");
               Done_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwsr_d");
            begin
               Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Null & ", " & Null_L & ", " & Call_L);
               Pir_Emit.Emit_Label (Ctx.E, Call_L);
               Emit_Indirect_Call_Or_Invoke
                 (Ctx, "@__ada_cw_str_sig", Fn_Ptr, S_Ptr & ", " & Dst_Ptr, "void", Dummy_R);
               if not Pir_Emit.Is_Terminated (Ctx.E) then
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
               end if;
               Pir_Emit.Emit_Label (Ctx.E, Null_L);
               for N_Idx in Node_Vecs.First_Index (Nested) .. Node_Vecs.Last_Index (Nested) loop
                  declare
                     D_T   : constant Node_Id := Node_Vecs.Element (Nested, N_Idx);
                     TSym  : constant String := Ensure_Tag_Descriptor (Ctx, D_T);
                     TAddr : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwrta");
                     Eq    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwreq");
                     Hit_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwr_h");
                     Nxt_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cwr_n");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, TAddr & " = addr " & TSym);
                     Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq.ptr " & Obj_Tag & ", " & TAddr);
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Eq & ", " & Hit_L & ", " & Nxt_L);
                     Pir_Emit.Emit_Label (Ctx.E, Hit_L);
                     Emit_Stream_Read_Type (Ctx, S_Ptr, Dst_Ptr, D_T, Include_Discs => False);
                     if not Pir_Emit.Is_Terminated (Ctx.E) then
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
                     end if;
                     Pir_Emit.Emit_Label (Ctx.E, Nxt_L);
                  end;
               end loop;
               Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
               Pir_Emit.Emit_Label (Ctx.E, Done_L);
            end;
         end if;
      end;
   end Emit_Class_Wide_Stream_Read;

   procedure Emit_Stream_Rec_Fields
     (Ctx           : A95_CG_State.Context;
      S_Ptr         : String;
      Rec_Ptr       : String;
      Rec_T         : Node_Id;
      Is_Write      : Boolean;
      Include_Discs : Boolean := False;
      Discs_Only    : Boolean := False)
   is
      Full_T : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Rec_T));
      TR     : constant Node_Rec := Safe_Get_Node (Full_T);
      TDef   : constant Node_Id := TR.C2;
      Dummy_TI : constant Type_Info := Get_Type_Info (Ctx, Full_T);
      pragma Unreferenced (Dummy_TI);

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

      function Comp_Sub_Ind (Comp_Decl : Node_Id) return Node_Id is
         CR : constant Node_Rec := Safe_Get_Node (Comp_Decl);
      begin
         if Node_Valid (CR.C1) then
            declare
               C1R : constant Node_Rec := Get_Node (CR.C1);
            begin
               if C1R.Def_Kind = A_Component_Definition and then Node_Valid (C1R.C1)
                 and then Get_Node (C1R.C1).Def_Kind = A_Subtype_Indication
               then
                  return C1R.C1;
               elsif C1R.Def_Kind = A_Subtype_Indication then
                  return CR.C1;
               end if;
            end;
         end if;
         return Nil_Node_Id;
      end Comp_Sub_Ind;

      function Load_Rec_Scalar_Field
        (Owner_T : Node_Id;
         Def_N   : Node_Id;
         Comp_T  : Node_Id) return String
      is
         Key : constant Unsigned_64 := Make_Pair_Key (Owner_T, Def_N);
         FE  : constant Field_Entry := Field_Maps.Element (Ctx.Fields, Key);
         CTI : constant Type_Info   := Get_Type_Info (Ctx, Comp_T);
         FP  : constant String      := Pir_Emit.Next_Reg (Ctx.E, "srfp");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Rec_Ptr & ", " & Pir_Emit.Img (FE.Byte_Offset));
         if Is_Stream_Bitfield (FE, CTI) then
            return A95_CG_Expr.Composite.Emit_Load_Bitfield (Ctx, FP, FE, CTI, Comp_T);
         else
            declare
               SP  : constant String   := Elem_Storage_Pir_Type (Ctx, CTI);
               Aln : constant Positive :=
                 Sel_Nat (FE.Has_Explicit_Offset, 1, Natural'Max (1, Elem_Storage_Align (CTI)));
               LD  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "srfv");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, LD & " = load." & SP & " " & FP & ", align " & Pir_Emit.Img (Aln));
               return LD;
            end;
         end if;
      end Load_Rec_Scalar_Field;

      procedure Store_Rec_Scalar_Field
        (Owner_T : Node_Id;
         Def_N   : Node_Id;
         Comp_T  : Node_Id;
         Val_Reg : String)
      is
         Key : constant Unsigned_64 := Make_Pair_Key (Owner_T, Def_N);
         FE  : constant Field_Entry := Field_Maps.Element (Ctx.Fields, Key);
         CTI : constant Type_Info   := Get_Type_Info (Ctx, Comp_T);
         FP  : constant String      := Pir_Emit.Next_Reg (Ctx.E, "swfp");
         SP  : constant String      := Elem_Storage_Pir_Type (Ctx, CTI);
      begin
         Pir_Emit.Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Rec_Ptr & ", " & Pir_Emit.Img (FE.Byte_Offset));
         if Is_Stream_Bitfield (FE, CTI) then
            declare
               Span_B : constant Natural :=
                 Sel_Nat (FE.Field_Size > 0, FE.Field_Size, (FE.Bit_Offset + FE.Bit_Size + 7) / 8);
            begin
               A95_CG_Expr.Composite.Emit_Store_Bitfield
                 (Ctx, FP, Val_Reg, SP, Span_B, FE.Bit_Offset, FE.Bit_Size);
            end;
         else
            declare
               Aln : constant Positive :=
                 Sel_Nat (FE.Has_Explicit_Offset, 1, Natural'Max (1, Elem_Storage_Align (CTI)));
            begin
               Pir_Emit.Emit_Inst (Ctx.E, "store." & SP & " " & Val_Reg & ", " & FP & ", align " & Pir_Emit.Img (Aln));
            end;
         end if;
      end Store_Rec_Scalar_Field;

      -- Bind discriminants of Owner_T (loaded from Rec_Ptr) into Ctx.Vars
      procedure Bind_Discs_Of (Owner_T : Node_Id; Added : in out Node_Vecs.Vector) is
         OR_N : constant Node_Rec := Safe_Get_Node (Owner_T);
      begin
         if Node_Valid (OR_N.C1) and then Get_Node (OR_N.C1).Def_Kind = A_Known_Discriminant_Part then
            for I in 1 .. List_Length (Get_Node (OR_N.C1).L1) loop
               declare
                  DS  : constant Node_Id  := List_Item (Get_Node (OR_N.C1).L1, I);
                  DSR : constant Node_Rec := Get_Node (DS);
                  DT  : constant Node_Id  := Resolve_Comp_Type (DS);
                  DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
               begin
                  for J in 1 .. List_Length (DSR.L1) loop
                     declare
                        DDN   : constant Node_Id     := List_Item (DSR.L1, J);
                        DKey  : constant Unsigned_64 := Make_Pair_Key (Full_T, DDN);
                        PKey  : constant Unsigned_64 := Make_Pair_Key (Owner_T, DDN);
                        Use_T : constant Node_Id     := Sel_Node (Field_Maps.Contains (Ctx.Fields, DKey), Full_T, Owner_T);
                     begin
                        if (Field_Maps.Contains (Ctx.Fields, DKey) or else Field_Maps.Contains (Ctx.Fields, PKey))
                          and then not Var_Maps.Contains (Ctx.Vars, DDN)
                        then
                           declare
                              SP  : constant String   := Elem_Storage_Pir_Type (Ctx, DTI);
                              DAl : constant Positive := Natural'Max (1, Elem_Storage_Align (DTI));
                              DV  : constant String   := Load_Rec_Scalar_Field (Use_T, DDN, DT);
                              VI  : Var_Info;
                           begin
                              VI.Kind     := VK_Param_Val;
                              VI.Pir_Name := To_Unbounded_String (DV);
                              VI.Pir_Type := To_Unbounded_String (SP);
                              VI.Ada_Type := DT;
                              VI.Align    := DAl;
                              Var_Maps.Include (Ctx.Vars, DDN, VI);
                              Node_Vecs.Append (Added, DDN);
                           end;
                        end if;
                     end;
                  end loop;
               end;
            end loop;
         end if;
      end Bind_Discs_Of;

      -- For T'Input on a record extension (e.g. Derived1'Input / Derived2'Input):
      -- propagate any parent discriminant constraints from `new Parent (D1 => D, ...)`
      -- into Rec_Ptr, and allocate inline @AdaArrDesc buffers for parent discriminant-dependent
      -- arrays (e.g. `S : Str (D1 .. D2)`) before calling Parent'Read!
      procedure Prepare_Extension_Parent_For_Input (Cur_Ext : Node_Id; Par_T : Node_Id) is
         P_Full : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Par_T));
         Added  : Node_Vecs.Vector;
         P_TD   : constant Node_Id := Get_Node (Cur_Ext).C2;

         procedure Alloc_Dyn_Arr_Comps (Owner_T : Node_Id) is
            OR_N : constant Node_Rec := Safe_Get_Node (Owner_T);
            OTD  : constant Node_Id  := OR_N.C2;
            RD   : Node_Id := Nil_Node_Id;
         begin
            if not Node_Valid (Owner_T) or else not Node_Valid (OTD) then
               return;
            end if;
            if Get_Node (OTD).Def_Kind = A_Type_Definition then
               case Get_Node (OTD).Type_Kind is
                  when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                     RD := Get_Node (OTD).C1;
                  when A_Derived_Record_Extension_Definition =>
                     if Node_Valid (Get_Node (OTD).C1) then
                        declare
                           GP : constant Node_Id := Resolve_Type_Mark (Get_Node (OTD).C1);
                        begin
                           if Node_Valid (GP) and then Full_Type_Decl (Base_Type_Decl (GP)) /= Owner_T then
                              Alloc_Dyn_Arr_Comps (Full_Type_Decl (Base_Type_Decl (GP)));
                           end if;
                        end;
                     end if;
                     RD := Get_Node (OTD).C2;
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
                           CT    : constant Node_Id   := Resolve_Comp_Type (It);
                           CTI   : constant Type_Info := Safe_Get_Type_Info (Ctx, CT);
                           Sub_N : constant Node_Id   := Comp_Sub_Ind (It);
                        begin
                           if Node_Valid (CT)
                             and then (CTI.Kind = TK_Unconstrained_Array
                                       or else (CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic))
                             and then Node_Valid (Sub_N)
                             and then Node_Valid (Get_Node (Sub_N).C2)
                             and then Asis."=" (Get_Node (Get_Node (Sub_N).C2).Constraint_Kind, Asis.An_Index_Constraint)
                           then
                              declare
                                 ND      : constant Positive  := Positive'Max (1, CTI.NDims);
                                 Elem_T  : constant Node_Id   := Array_Component_Type (CT);
                                 Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                                 Elem_Sz : constant Natural   := Elem_Storage_Size (Elem_TI);
                                 Elem_Al : constant Positive  := Natural'Max (1, Elem_Storage_Align (Elem_TI));
                                 IC_L    : constant List_Slice := Get_Node (Get_Node (Sub_N).C2).L1;
                              begin
                                 for J in 1 .. List_Length (IR.L1) loop
                                    declare
                                       CN   : constant Node_Id     := List_Item (IR.L1, J);
                                       Key  : constant Unsigned_64 := Make_Pair_Key (Full_T, CN);
                                       PKey : constant Unsigned_64 := Make_Pair_Key (Owner_T, CN);
                                    begin
                                       if Field_Maps.Contains (Ctx.Fields, Key) or else Field_Maps.Contains (Ctx.Fields, PKey) then
                                          declare
                                             FE     : Field_Entry;
                                             FP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "spfp");
                                             Firsts : Str_Array;
                                             Lasts  : Str_Array;
                                             Tot_E  : Unbounded_String;
                                             Tot_B  : Unbounded_String;
                                             ASz    : constant String := Pir_Emit.Next_Reg (Ctx.E, "spas");
                                             Data_P : Unbounded_String;
                                          begin
                                             if Field_Maps.Contains (Ctx.Fields, Key) then
                                                FE := Field_Maps.Element (Ctx.Fields, Key);
                                             else
                                                FE := Field_Maps.Element (Ctx.Fields, PKey);
                                             end if;
                                             Pir_Emit.Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Rec_Ptr & ", " & Pir_Emit.Img (FE.Byte_Offset));
                                             for D in 1 .. Positive'Min (ND, List_Length (IC_L)) loop
                                                declare
                                                   Rng   : constant Node_Id := List_Item (IC_L, D);
                                                   Idx_T : constant Node_Id := Array_Index_Type (CT, D);
                                                   Is_U  : constant Boolean := Safe_Is_Unsigned (Ctx, Idx_T);
                                                   Pir_T, Lo_R, Hi_R : Unbounded_String;
                                                begin
                                                   Emit_Discrete_Range (Ctx, Rng, Pir_T, Lo_R, Hi_R);
                                                   Firsts (D) := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Is_U));
                                                   Lasts (D)  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Is_U));
                                                end;
                                             end loop;
                                             A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
                                             Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                                             Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", ASz & ", " & Pir_Emit.Img (Elem_Al), "ptr", Data_P);
                                             A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, FP, To_String (Data_P), Firsts, Lasts, ND);
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end if;
         end Alloc_Dyn_Arr_Comps;
      begin
         if not Node_Valid (P_Full) then
            return;
         end if;
         -- 1. Bind Cur_Ext's own discriminants (already read into Rec_Ptr)
         Bind_Discs_Of (Cur_Ext, Added);
         -- 2. Propagate parent discriminant constraints (e.g. `new Parent (D1 => D, D2 => D, B => False)`)
         if Node_Valid (P_TD)
           and then Get_Node (P_TD).Def_Kind = A_Type_Definition
           and then Get_Node (P_TD).Type_Kind = A_Derived_Record_Extension_Definition
           and then Node_Valid (Get_Node (P_TD).C1)
           and then Get_Node (Get_Node (P_TD).C1).Def_Kind = A_Subtype_Indication
           and then Node_Valid (Get_Node (Get_Node (P_TD).C1).C2)
           and then Asis."=" (Get_Node (Get_Node (Get_Node (P_TD).C1).C2).Constraint_Kind, Asis.A_Discriminant_Constraint)
         then
            declare
               P_TR   : constant Node_Rec   := Get_Node (P_Full);
               DC_L   : constant List_Slice := Get_Node (Get_Node (Get_Node (P_TD).C1).C2).L1;
               P_Defs : Node_Vecs.Vector;
               P_Typs : Node_Vecs.Vector;
               Pos_K  : Natural := 0;
            begin
               if Node_Valid (P_TR.C1) and then Get_Node (P_TR.C1).Def_Kind = A_Known_Discriminant_Part then
                  for I in 1 .. List_Length (Get_Node (P_TR.C1).L1) loop
                     declare
                        DS  : constant Node_Id  := List_Item (Get_Node (P_TR.C1).L1, I);
                        DSR : constant Node_Rec := Get_Node (DS);
                        DT  : constant Node_Id  := Resolve_Comp_Type (DS);
                     begin
                        for J in 1 .. List_Length (DSR.L1) loop
                           Node_Vecs.Append (P_Defs, List_Item (DSR.L1, J));
                           Node_Vecs.Append (P_Typs, DT);
                        end loop;
                     end;
                  end loop;
               end if;
               for I in 1 .. List_Length (DC_L) loop
                  declare
                     A_N    : constant Node_Id  := List_Item (DC_L, I);
                     A_R    : constant Node_Rec := Get_Node (A_N);
                     Expr_N : constant Node_Id  := Sel_Node (A_R.Elem_Kind = An_Association, A_R.C2, A_N);
                     procedure Set_Par_Disc (Idx : Positive) is
                        PDN   : constant Node_Id   := Node_Vecs.Element (P_Defs, Idx);
                        PDT   : constant Node_Id   := Node_Vecs.Element (P_Typs, Idx);
                        PDTI  : constant Type_Info := Get_Type_Info (Ctx, PDT);
                        SP    : constant String    := Elem_Storage_Pir_Type (Ctx, PDTI);
                        EV    : constant Expr_Val  := Emit_Expr (Ctx, Expr_N, PDT);
                        Conv  : constant String    :=
                          Emit_Typed_Scalar_Convert
                            (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
                             PDT, SP, Check_Range => Ctx.Enable_Checks);
                        Use_T : constant Node_Id :=
                          Sel_Node (Field_Maps.Contains (Ctx.Fields, Make_Pair_Key (Full_T, PDN)), Full_T, P_Full);
                        VI    : Var_Info;
                     begin
                        if Field_Maps.Contains (Ctx.Fields, Make_Pair_Key (Use_T, PDN)) then
                           Store_Rec_Scalar_Field (Use_T, PDN, PDT, Conv);
                        end if;
                        if not Var_Maps.Contains (Ctx.Vars, PDN) then
                           Node_Vecs.Append (Added, PDN);
                        end if;
                        VI.Kind     := VK_Param_Val;
                        VI.Pir_Name := To_Unbounded_String (Conv);
                        VI.Pir_Type := To_Unbounded_String (SP);
                        VI.Ada_Type := PDT;
                        VI.Align    := Natural'Max (1, Elem_Storage_Align (PDTI));
                        Var_Maps.Include (Ctx.Vars, PDN, VI);
                     end Set_Par_Disc;
                  begin
                     if A_R.Elem_Kind = An_Association and then List_Length (A_R.L1) > 0 then
                        for S in 1 .. List_Length (A_R.L1) loop
                           declare
                              Want : constant String := To_Lower (Name_Text (Get_Node (List_Item (A_R.L1, S)).Name));
                           begin
                              for K in 1 .. Natural (Node_Vecs.Length (P_Defs)) loop
                                 if To_Lower (Name_Text (Get_Node (Node_Vecs.Element (P_Defs, K)).Name)) = Want then
                                    Set_Par_Disc (K);
                                    exit;
                                 end if;
                              end loop;
                           end;
                        end loop;
                     else
                        Pos_K := Pos_K + 1;
                        if Pos_K <= Natural (Node_Vecs.Length (P_Defs)) then
                           Set_Par_Disc (Pos_K);
                        end if;
                     end if;
                  end;
               end loop;
            end;
         else
            -- Inherited discriminants (no constraint on parent): bind P_Full's discriminants from Rec_Ptr
            Bind_Discs_Of (P_Full, Added);
         end if;

         -- 3. Allocate inline @AdaArrDesc backing arrays for P_Full's discriminant-dependent arrays
         Alloc_Dyn_Arr_Comps (P_Full);

         for A_Idx in Node_Vecs.First_Index (Added) .. Node_Vecs.Last_Index (Added) loop
            Var_Maps.Exclude (Ctx.Vars, Node_Vecs.Element (Added, A_Idx));
         end loop;
      end Prepare_Extension_Parent_For_Input;

      procedure Handle_Field (Def_N : Node_Id; Comp_T : Node_Id; Comp_Decl : Node_Id := Nil_Node_Id) is
         Key : constant Unsigned_64 := Make_Pair_Key (Full_T, Def_N);
      begin
         if not Field_Maps.Contains (Ctx.Fields, Key) or else not Node_Valid (Comp_T) then
            return;
         end if;
         declare
            FE  : constant Field_Entry := Field_Maps.Element (Ctx.Fields, Key);
            FP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfp");
            CTI : constant Type_Info := Get_Type_Info (Ctx, Comp_T);
         begin
            Pir_Emit.Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Rec_Ptr & ", " & Pir_Emit.Img (FE.Byte_Offset));
            -- Inline @AdaArrDesc component (e.g. discriminant-dependent `C2 : String (1 .. D)`):
            -- stream ONLY element bytes (no bounds, RM 13.13.2(9))!
            -- If laid out inline by a record rep clause (RM 13.5.1), stream FE.Field_Size
            -- flat bytes directly at FP without any heap descriptor.
            if Field_Is_Inline_Array (FE, CTI) then
               if FE.Field_Size > 0 then
                  declare
                     Sz_R : constant String := Emit_Int_Const (Ctx, Integer_64 (FE.Field_Size), "i64", "sfib");
                  begin
                     if Is_Write then
                        Emit_Stream_Write_Raw (Ctx, S_Ptr, FP, Sz_R);
                     else
                        Emit_Stream_Read_Raw (Ctx, S_Ptr, FP, Sz_R);
                     end if;
                  end;
               end if;
               return;
            end if;

            if CTI.Kind = TK_Unconstrained_Array
              or else (CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic)
            then
               declare
                  ND      : constant Positive := Positive'Max (1, CTI.NDims);
                  Elem_T  : constant Node_Id  := Array_Component_Type (Comp_T);
                  Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  Elem_Sz : constant Natural  := Elem_Storage_Size (Elem_TI);
                  Elem_Al : constant Positive := Natural'Max (1, Elem_Storage_Align (Elem_TI));
                  Unp     : Expr_Val;
                  Firsts  : Str_Array;
                  Lasts   : Str_Array;
                  Data_P  : Unbounded_String;
                  Tot_E   : Unbounded_String;
                  Tot_B   : Unbounded_String;
                  Has_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfb");
                  Do_L    : constant String := Pir_Emit.Next_Label (Ctx.E, "sfa_do");
                  Dn_L    : constant String := Pir_Emit.Next_Label (Ctx.E, "sfa_dn");
               begin
                  if not Is_Write and then Include_Discs then
                     -- T'Input on freshly zeroed record: compute bounds from inline index constraint
                     -- with already-read discriminants bound in Ctx.Vars, allocate buffer & store desc!
                     declare
                        Sub_N : constant Node_Id := Comp_Sub_Ind (Comp_Decl);
                        Added : Node_Vecs.Vector;
                     begin
                        Bind_Discs_Of (Full_T, Added);
                        if Node_Valid (Sub_N) and then Node_Valid (Get_Node (Sub_N).C2)
                          and then Asis."=" (Get_Node (Get_Node (Sub_N).C2).Constraint_Kind, Asis.An_Index_Constraint)
                        then
                           declare
                              IC_L : constant List_Slice := Get_Node (Get_Node (Sub_N).C2).L1;
                           begin
                              for D in 1 .. Positive'Min (ND, List_Length (IC_L)) loop
                                 declare
                                    Rng   : constant Node_Id := List_Item (IC_L, D);
                                    Idx_T : constant Node_Id := Array_Index_Type (Comp_T, D);
                                    Is_U  : constant Boolean := Safe_Is_Unsigned (Ctx, Idx_T);
                                    Pir_T, Lo_R, Hi_R : Unbounded_String;
                                 begin
                                    Emit_Discrete_Range (Ctx, Rng, Pir_T, Lo_R, Hi_R);
                                    Firsts (D) := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Is_U));
                                    Lasts (D)  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Is_U));
                                 end;
                              end loop;
                           end;
                        else
                           for D in 1 .. ND loop
                              Firsts (D) := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "sf1"));
                              Lasts (D)  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "sf0"));
                           end loop;
                        end if;
                        for A_Idx in Node_Vecs.First_Index (Added) .. Node_Vecs.Last_Index (Added) loop
                           Var_Maps.Exclude (Ctx.Vars, Node_Vecs.Element (Added, A_Idx));
                        end loop;
                     end;
                     A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
                     declare
                        ASz : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfas");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", ASz & ", " & Pir_Emit.Img (Elem_Al), "ptr", Data_P);
                        A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, FP, To_String (Data_P), Firsts, Lasts, ND);
                     end;
                  else
                     A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, FP, Comp_T, Unp);
                     Data_P := Unp.Reg;
                     Firsts := Unp.First_Regs;
                     Lasts  := Unp.Last_Regs;
                     A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & To_String (Tot_B) & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Has_B & ", " & Do_L & ", " & Dn_L);
                  Pir_Emit.Emit_Label (Ctx.E, Do_L);
                  if Is_Write then
                     Emit_Stream_Write_Raw (Ctx, S_Ptr, To_String (Data_P), To_String (Tot_B));
                  else
                     Emit_Stream_Read_Raw (Ctx, S_Ptr, To_String (Data_P), To_String (Tot_B));
                  end if;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Dn_L);
                  Pir_Emit.Emit_Label (Ctx.E, Dn_L);
                  return;
               end;
            end if;

            if Is_Write then
               declare
                  CV : Expr_Val;
               begin
                  if CTI.Kind = TK_Scalar then
                     declare
                        SP  : constant String   := Elem_Storage_Pir_Type (Ctx, CTI);
                        Aln : constant Positive := Natural'Max (1, Elem_Storage_Align (CTI));
                        LD  : constant String   := Load_Rec_Scalar_Field (Full_T, Def_N, Comp_T);
                     begin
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
               if CTI.Kind = TK_Scalar and then Is_Stream_Bitfield (FE, CTI) then
                  declare
                     SP  : constant String   := Elem_Storage_Pir_Type (Ctx, CTI);
                     Aln : constant Positive := Natural'Max (1, Elem_Storage_Align (CTI));
                     Tmp : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sbft");
                     Val : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sbfv");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & SP & ", align " & Pir_Emit.Img (Aln));
                     Emit_Stream_Read_Type (Ctx, S_Ptr, Tmp, Comp_T);
                     Pir_Emit.Emit_Inst (Ctx.E, Val & " = load." & SP & " " & Tmp & ", align " & Pir_Emit.Img (Aln));
                     Store_Rec_Scalar_Field (Full_T, Def_N, Comp_T, Val);
                  end;
               else
                  Emit_Stream_Read_Type (Ctx, S_Ptr, FP, Comp_T);
               end if;
            end if;
         end;
      end Handle_Field;

      procedure Stream_Discs_Of (Owner_T : Node_Id; Only_Explicit_Or_All : Boolean) is
         OR_N : constant Node_Rec := Safe_Get_Node (Owner_T);
      begin
         if Node_Valid (OR_N.C1) and then Get_Node (OR_N.C1).Def_Kind = A_Known_Discriminant_Part then
            for I in 1 .. List_Length (Get_Node (OR_N.C1).L1) loop
               declare
                  DS  : constant Node_Id  := List_Item (Get_Node (OR_N.C1).L1, I);
                  DSR : constant Node_Rec := Get_Node (DS);
                  DT  : constant Node_Id  := Resolve_Comp_Type (DS);
               begin
                  for J in 1 .. List_Length (DSR.L1) loop
                     declare
                        DDN : constant Node_Id     := List_Item (DSR.L1, J);
                        Key : constant Unsigned_64 := Make_Pair_Key (Full_T, DDN);
                     begin
                        if not Only_Explicit_Or_All
                          or else (Field_Maps.Contains (Ctx.Fields, Key) and then Field_Maps.Element (Ctx.Fields, Key).Has_Explicit_Offset)
                        then
                           Handle_Field (DDN, DT, Comp_Decl => DS);
                        end if;
                     end;
                  end loop;
               end;
            end loop;
         end if;
      end Stream_Discs_Of;

      procedure Stream_Comp_List (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               It : constant Node_Id  := List_Item (Items, I);
               IR : constant Node_Rec := Get_Node (It);
            begin
               if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                  declare
                     CT : constant Node_Id := Resolve_Comp_Type (It);
                  begin
                     for J in 1 .. List_Length (IR.L1) loop
                        Handle_Field (List_Item (IR.L1, J), CT, Comp_Decl => It);
                     end loop;
                  end;
               elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                  declare
                     D_Name : constant Node_Id := IR.C1;
                     D_Def  : Node_Id := Nil_Node_Id;
                     D_Decl : Node_Id := Nil_Node_Id;
                     D_Type : Node_Id := Nil_Node_Id;
                     D_Key  : Unsigned_64 := 0;
                  begin
                     if Node_Valid (D_Name) then
                        D_Def := Get_Node (D_Name).Sem_Def;
                     end if;
                     if Node_Valid (D_Def) then
                        D_Decl := Decl_Of_Def_Name (D_Def);
                        D_Key  := Make_Pair_Key (Full_T, D_Def);
                     end if;
                     if Node_Valid (D_Decl) then
                        D_Type := Resolve_Comp_Type (D_Decl);
                     end if;
                     if Node_Valid (D_Def) and then Field_Maps.Contains (Ctx.Fields, D_Key) and then Node_Valid (D_Type) then
                        declare
                           DTI    : constant Type_Info := Get_Type_Info (Ctx, D_Type);
                           SP     : constant String    := Elem_Storage_Pir_Type (Ctx, DTI);
                           DVal   : constant String    := Load_Rec_Scalar_Field (Full_T, D_Def, D_Type);
                           D64    : constant String    := Emit_Widen_To_I64 (Ctx, DVal, SP, DTI.Is_Unsigned);
                           End_L  : constant String    := Pir_Emit.Next_Label (Ctx.E, "svp_end");
                        begin
                           for V in 1 .. List_Length (IR.L1) loop
                              declare
                                 Var_N   : constant Node_Id  := List_Item (IR.L1, V);
                                 Var_R   : constant Node_Rec := Get_Node (Var_N);
                                 Hit_L   : constant String   := Pir_Emit.Next_Label (Ctx.E, "sv_hit");
                                 Nxt_L   : constant String   := Pir_Emit.Next_Label (Ctx.E, "sv_nxt");
                                 Is_Oth  : Boolean := False;
                                 Match_R : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i8", "svm"));
                              begin
                                 for K in 1 .. List_Length (Var_R.L1) loop
                                    declare
                                       Ch  : constant Node_Id  := List_Item (Var_R.L1, K);
                                       ChR : constant Node_Rec := Get_Node (Ch);
                                    begin
                                       if ChR.Elem_Kind = A_Definition and then ChR.Def_Kind = An_Others_Choice then
                                          Is_Oth := True;
                                          exit;
                                       elsif ChR.Elem_Kind = A_Definition
                                         and then (ChR.Def_Kind = A_Discrete_Range or else ChR.Def_Kind = A_Discrete_Subtype_Definition)
                                       then
                                          declare
                                             Pir_T, Lo_R, Hi_R : Unbounded_String;
                                             Lo64, Hi64        : Unbounded_String;
                                             Ge_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "svge");
                                             Le_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "svle");
                                             In_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "svin");
                                             Or_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "svor");
                                          begin
                                             Emit_Discrete_Range (Ctx, Ch, Pir_T, Lo_R, Hi_R);
                                             Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), DTI.Is_Unsigned));
                                             Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), DTI.Is_Unsigned));
                                             Pir_Emit.Emit_Inst (Ctx.E, Ge_R & " = cmp_ge_s.i64 " & D64 & ", " & To_String (Lo64));
                                             Pir_Emit.Emit_Inst (Ctx.E, Le_R & " = cmp_le_s.i64 " & D64 & ", " & To_String (Hi64));
                                             Pir_Emit.Emit_Inst (Ctx.E, In_R & " = and.i8 " & Ge_R & ", " & Le_R);
                                             Pir_Emit.Emit_Inst (Ctx.E, Or_R & " = or.i8 " & To_String (Match_R) & ", " & In_R);
                                             Match_R := To_Unbounded_String (Or_R);
                                          end;
                                       else
                                          declare
                                             CV   : constant Expr_Val := Emit_Expr (Ctx, Ch, D_Type);
                                             C64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), DTI.Is_Unsigned);
                                             Eq_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "sveq");
                                             Or_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "svor");
                                          begin
                                             Pir_Emit.Emit_Inst (Ctx.E, Eq_R & " = cmp_eq.i64 " & D64 & ", " & C64);
                                             Pir_Emit.Emit_Inst (Ctx.E, Or_R & " = or.i8 " & To_String (Match_R) & ", " & Eq_R);
                                             Match_R := To_Unbounded_String (Or_R);
                                          end;
                                       end if;
                                    end;
                                 end loop;
                                 if Is_Oth then
                                    Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hit_L);
                                 else
                                    Pir_Emit.Emit_Term (Ctx.E, "br " & To_String (Match_R) & ", " & Hit_L & ", " & Nxt_L);
                                 end if;
                                 Pir_Emit.Emit_Label (Ctx.E, Hit_L);
                                 Stream_Comp_List (Var_R.L2);
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & End_L);
                                 Pir_Emit.Emit_Label (Ctx.E, Nxt_L);
                              end;
                           end loop;
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & End_L);
                           Pir_Emit.Emit_Label (Ctx.E, End_L);
                        end;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Stream_Comp_List;

      Is_Record_Ext : constant Boolean :=
        Node_Valid (TDef)
        and then Get_Node (TDef).Def_Kind = A_Type_Definition
        and then Get_Node (TDef).Type_Kind = A_Derived_Record_Extension_Definition
        and then Node_Valid (Get_Node (TDef).C1);
   begin
      if not Node_Valid (Full_T) then
         return;
      end if;

      if Is_Record_Ext then
         -- RM 13.13.2(9/1), (25/1): For a type extension:
         -- 1. If Include_Discs ('Output/'Input), stream the extension's own discriminants
         --    (or inherited parent discriminants if unconstrained and no own discriminant part) FIRST.
         -- 2. Call Parent'Write / Parent'Read (NOT Parent'Output / Parent'Input!) for the parent part,
         --    so any user-defined Parent'Write / Parent'Read override IS invoked!
         -- 3. Stream the extension's own components.
         declare
            P_Node       : constant Node_Id := Get_Node (TDef).C1;
            PT           : Node_Id          := Get_Node (P_Node).Sem_Type;
            Has_Own_Disc : constant Boolean :=
              Node_Valid (TR.C1) and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part;
            Par_Constrained : constant Boolean :=
              Get_Node (P_Node).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (P_Node).C2)
              and then Asis."=" (Get_Node (Get_Node (P_Node).C2).Constraint_Kind, Asis.A_Discriminant_Constraint);
         begin
            if not Node_Valid (PT) and then Get_Node (P_Node).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (P_Node).C1)
            then
               PT := Resolve_Type_Mark (Get_Node (P_Node).C1);
            elsif not Node_Valid (PT) then
               PT := Resolve_Type_Mark (P_Node);
            end if;

            if Include_Discs then
               if Has_Own_Disc then
                  Stream_Discs_Of (Full_T, Only_Explicit_Or_All => False);
               elsif not Par_Constrained and then Node_Valid (PT) then
                  -- Inherit parent's discriminants: walk up to find the nearest ancestor declaring them
                  declare
                     Anc : Node_Id := Full_Type_Decl (Base_Type_Decl (PT));
                  begin
                     for Step in 1 .. 16 loop
                        exit when not Node_Valid (Anc);
                        if Node_Valid (Get_Node (Anc).C1)
                          and then Get_Node (Get_Node (Anc).C1).Def_Kind = A_Known_Discriminant_Part
                        then
                           Stream_Discs_Of (Anc, Only_Explicit_Or_All => False);
                           exit;
                        end if;
                        declare
                           ATD : constant Node_Id := Get_Node (Anc).C2;
                        begin
                           if Node_Valid (ATD) and then Get_Node (ATD).Def_Kind = A_Type_Definition
                             and then Get_Node (ATD).Type_Kind = A_Derived_Record_Extension_Definition
                             and then Node_Valid (Get_Node (ATD).C1)
                           then
                              declare
                                 NP : constant Node_Id := Resolve_Type_Mark (Get_Node (ATD).C1);
                                 NF : constant Node_Id := Safe_Full_Base (NP);
                              begin
                                 exit when not Node_Valid (NF) or else NF = Anc;
                                 Anc := NF;
                              end;
                           else
                              exit;
                           end if;
                        end;
                     end loop;
                  end;
               end if;
               if not Is_Write and then Node_Valid (PT) then
                  Prepare_Extension_Parent_For_Input (Full_T, PT);
               end if;
               if Discs_Only then
                  return;
               end if;
            elsif Has_Own_Disc and then Has_Defaulted_Discriminants (Full_T) then
               Stream_Discs_Of (Full_T, Only_Explicit_Or_All => False);
            end if;
            if Discs_Only then
               return;
            end if;

            if Node_Valid (PT) and then Full_Type_Decl (Base_Type_Decl (PT)) /= Full_T then
               if Is_Write then
                  declare
                     PV : Expr_Val;
                  begin
                     PV.Kind     := EK_Addr;
                     PV.Reg      := To_Unbounded_String (Rec_Ptr);
                     PV.Pir_Type := To_Unbounded_String ("ptr");
                     PV.Ada_Type := PT;
                     PV.Align    := 8;
                     Emit_Stream_Write_Type (Ctx, S_Ptr, PV, PT, Is_Output => False);
                  end;
               else
                  Emit_Stream_Read_Type (Ctx, S_Ptr, Rec_Ptr, PT, Include_Discs => False);
               end if;
            end if;
         end;
      else
         -- Non-extension record: RM 13.13.2(9)/(22): stream discriminants if Include_Discs
         -- ('Output/'Input), defaulted discriminants, or explicit component rep clause (CXACA01).
         if Include_Discs or else Has_Defaulted_Discriminants (Full_T) then
            Stream_Discs_Of (Full_T, Only_Explicit_Or_All => False);
         else
            Stream_Discs_Of (Full_T, Only_Explicit_Or_All => True);
         end if;
         if Discs_Only then
            return;
         end if;
      end if;

      -- Own record components & variant parts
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
            Stream_Comp_List (Get_Node (RD).L1);
         end if;
      end;
   end Emit_Stream_Rec_Fields;

   procedure Emit_Stream_Write_Type
     (Ctx       : A95_CG_State.Context;
      S_Ptr     : String;
      Item_Val  : Expr_Val;
      T         : Node_Id;
      Is_Output : Boolean)
   is
      TI : constant Type_Info := Get_Type_Info (Ctx, T);
   begin
      -- 0. Class-wide T'Class'Output / T'Class'Write (RM 13.13.2(31)/(12))
      if TI.Kind = TK_Class_Wide or else (Node_Valid (T) and then Is_Class_Wide (T)) then
         Emit_Class_Wide_Stream_Write (Ctx, S_Ptr, Item_Val, T, Is_Output => Is_Output);
         return;
      end if;

      -- 1. Check user stream override on T (including inherited overrides on untagged derived types)
      declare
         Override : constant Node_Id :=
           Find_Stream_Override (Ctx, T, Sel_Attr (Is_Output, An_Output_Attribute, A_Write_Attribute));
      begin
         if Node_Valid (Override) then
            declare
               Info     : constant Subp_Info := Resolve_Stream_Subp (Ctx, Override);
               SL_Pfx   : constant String := Stream_SL_Prefix (Ctx, Info);
               S_Args   : constant String := Stream_Access_Param_Args (Info, S_Ptr);
               Arg_Reg  : Unbounded_String := Item_Val.Reg;
            begin
               Ensure_Extern_Subp (Ctx, Info);
               -- Unconstrained array formal parameter expects an @AdaArrDesc<ND> pointer!
               if TI.Kind = TK_Unconstrained_Array then
                  declare
                     ND     : constant Positive := Positive'Max (1, Sel_Nat (Item_Val.NDims > 0, Item_Val.NDims, TI.NDims));
                     DTy    : constant String   := Get_Arr_Desc_Type (Ctx, ND);
                     Desc   : constant String   := Pir_Emit.Next_Reg (Ctx.E, "swad");
                     Firsts : Str_Array;
                     Lasts  : Str_Array;
                  begin
                     for D in 1 .. ND loop
                        A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Item_Val, D, Firsts (D), Lasts (D));
                     end loop;
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, Desc & " = alloca " & DTy & ", align 8");
                     A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, Desc, To_String (Item_Val.Reg), Firsts, Lasts, ND);
                     Arg_Reg := To_Unbounded_String (Desc);
                  end;
               end if;
               Emit_Call_Or_Invoke
                 (Ctx, To_String (Info.Pir_Name),
                  SL_Pfx & S_Args & ", " & To_String (Arg_Reg));
               return;
            end;
         end if;
         -- RM 13.13.2(21): Default T'Output with user T'Write override writes bounds or
         -- non-defaulted discriminants first, then delegates to T'Write!
         if Is_Output and then Node_Valid (Find_Stream_Override (Ctx, T, A_Write_Attribute)) then
            if TI.Kind = TK_Unconstrained_Array then
               declare
                  ND    : constant Positive := Positive'Max (1, Sel_Nat (Item_Val.NDims > 0, Item_Val.NDims, TI.NDims));
                  Eight : constant String   := Emit_Int_Const (Ctx, 8, "i64", "e8");
                  F_R, L_R : Unbounded_String;
               begin
                  for D in 1 .. ND loop
                     A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Item_Val, D, F_R, L_R);
                     declare
                        FA : constant String := Pir_Emit.Next_Reg (Ctx.E, "sofa");
                        LA : constant String := Pir_Emit.Next_Reg (Ctx.E, "sola");
                     begin
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, FA & " = alloca i64, align 8");
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, LA & " = alloca i64, align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (F_R) & ", " & FA & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (L_R) & ", " & LA & ", align 8");
                        Emit_Stream_Write_Raw (Ctx, S_Ptr, FA, Eight);
                        Emit_Stream_Write_Raw (Ctx, S_Ptr, LA, Eight);
                     end;
                  end loop;
               end;
            elsif TI.Kind = TK_Record then
               declare
                  Full_R : constant Node_Id := Full_Type_Decl (Base_Type_Decl (T));
                  D_Defs, D_Types : Node_Vecs.Vector;
                  pragma Warnings (Off, D_Types);
               begin
                  if Node_Valid (Full_R) and then not Has_Defaulted_Discriminants (Full_R) then
                     Collect_Record_Discs (Full_R, D_Defs, D_Types);
                     if not Node_Vecs.Is_Empty (D_Defs) then
                        Emit_Stream_Rec_Fields
                          (Ctx, S_Ptr, To_String (Item_Val.Reg), T,
                           Is_Write => True, Include_Discs => True, Discs_Only => True);
                     end if;
                  end if;
               end;
            end if;
            Emit_Stream_Write_Type (Ctx, S_Ptr, Item_Val, T, Is_Output => False);
            return;
         end if;
      end;

      -- 2. Unconstrained array (e.g. String): write bounds on 'Output, then elements
      if TI.Kind = TK_Unconstrained_Array then
         declare
            ND      : constant Positive := Positive'Max (1, Sel_Nat (Item_Val.NDims > 0, Item_Val.NDims, TI.NDims));
            Elem_T  : constant Node_Id  := Array_Component_Type (T);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
            Elem_Sz : constant Natural  := Elem_Storage_Size (Elem_TI);
            Firsts  : Str_Array;
            Lasts   : Str_Array;
            Tot_E   : Unbounded_String;
            Tot_B   : Unbounded_String;
            Eight   : constant String := Emit_Int_Const (Ctx, 8, "i64", "e8");
            Need_Lp : constant Boolean :=
              (Elem_TI.Kind = TK_Record or else Elem_TI.Kind = TK_Constrained_Array or else Elem_TI.Kind = TK_Unconstrained_Array)
              or else Node_Valid (Find_Stream_Override (Ctx, Elem_T, A_Write_Attribute));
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
            if Need_Lp then
               declare
                  ESz : constant Natural := Natural'Max (1, Elem_Sz);
                  Lp  : constant String  := Pir_Emit.Next_Label (Ctx.E, "suw_lp");
                  Bd  : constant String  := Pir_Emit.Next_Label (Ctx.E, "suw_bd");
                  Dn  : constant String  := Pir_Emit.Next_Label (Ctx.E, "suw_dn");
                  Idx : constant String  := Pir_Emit.Next_Reg (Ctx.E, "suwi");
                  Cnd : constant String  := Pir_Emit.Next_Reg (Ctx.E, "suwc");
                  Off : constant String  := Pir_Emit.Next_Reg (Ctx.E, "suwo");
                  EP  : constant String  := Pir_Emit.Next_Reg (Ctx.E, "suwp");
                  Nxt : constant String  := Pir_Emit.Next_Reg (Ctx.E, "suwn");
                  EV  : Expr_Val;
               begin
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (Tot_E));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & To_String (Item_Val.Reg) & ", " & Off);
                  if Elem_TI.Kind = TK_Scalar then
                     declare
                        SP  : constant String   := Elem_Storage_Pir_Type (Ctx, Elem_TI);
                        Aln : constant Positive := Natural'Max (1, Elem_Storage_Align (Elem_TI));
                        LD  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "suwv");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, LD & " = load." & SP & " " & EP & ", align " & Pir_Emit.Img (Aln));
                        EV.Kind := EK_Scalar; EV.Ada_Type := Elem_T; EV.Pir_Type := To_Unbounded_String (SP);
                        EV.Align := Aln; EV.Reg := To_Unbounded_String (LD);
                     end;
                  else
                     EV.Kind := EK_Addr; EV.Ada_Type := Elem_T; EV.Pir_Type := To_Unbounded_String ("ptr");
                     EV.Align := Natural'Max (1, Elem_TI.Align); EV.Reg := To_Unbounded_String (EP);
                  end if;
                  Emit_Stream_Write_Type (Ctx, S_Ptr, EV, Elem_T, Is_Output => False);
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn);
               end;
            else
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
            end if;
            return;
         end;
      end if;

      -- 3. Record: check Unbounded_String / Unbounded_Wide_String first, else recurse per component
      if TI.Kind = TK_Record then
         declare
            Is_US : Boolean := False;
            Is_W  : Boolean := False;
         begin
            Is_Unbounded_String_Type (T, Is_US, Is_W);
            if Is_US then
               declare
                  DPA  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usda");
                  LPA  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usla");
                  DP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usd");
                  L32  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usl");
                  Four : constant String := Emit_Int_Const (Ctx, 4, "i64", "e4");
                  HasB : constant String := Pir_Emit.Next_Reg (Ctx.E, "ushb");
                  DoL  : constant String := Pir_Emit.Next_Label (Ctx.E, "usw_do");
                  DnL  : constant String := Pir_Emit.Next_Label (Ctx.E, "usw_dn");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, DPA & " = ptr_add.i64 " & To_String (Item_Val.Reg) & ", 8");
                  Pir_Emit.Emit_Inst (Ctx.E, LPA & " = ptr_add.i64 " & To_String (Item_Val.Reg) & ", 16");
                  Pir_Emit.Emit_Inst (Ctx.E, DP  & " = load.ptr " & DPA & ", align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, L32 & " = load.i32 " & LPA & ", align 4");
                  Emit_Stream_Write_Raw (Ctx, S_Ptr, LPA, Four);
                  declare
                     L64  : constant String := Emit_Widen_To_I64 (Ctx, L32, "i32", False);
                     BLen : Unbounded_String := To_Unbounded_String (L64);
                  begin
                     if Is_W then
                        BLen := To_Unbounded_String (Pir_Emit.Next_Reg (Ctx.E, "uswb"));
                        Pir_Emit.Emit_Inst (Ctx.E, To_String (BLen) & " = shl.i64 " & L64 & ", 1");
                     end if;
                     Pir_Emit.Emit_Inst (Ctx.E, HasB & " = cmp_gt_s.i64 " & To_String (BLen) & ", 0");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & HasB & ", " & DoL & ", " & DnL);
                     Pir_Emit.Emit_Label (Ctx.E, DoL);
                     Emit_Stream_Write_Raw (Ctx, S_Ptr, DP, To_String (BLen));
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnL);
                     Pir_Emit.Emit_Label (Ctx.E, DnL);
                  end;
                  return;
               end;
            end if;
         end;
         Emit_Stream_Rec_Fields (Ctx, S_Ptr, To_String (Item_Val.Reg), T, Is_Write => True, Include_Discs => Is_Output);
         return;
      end if;

      -- 3b. Constrained array of records / nested arrays / overridden elements: loop elements
      if TI.Kind = TK_Constrained_Array and then not TI.Is_Dynamic then
         declare
            Elem_T  : constant Node_Id := Array_Component_Type (T);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
         begin
            if (Elem_TI.Kind = TK_Record or else Elem_TI.Kind = TK_Constrained_Array or else Elem_TI.Kind = TK_Unconstrained_Array)
              or else Node_Valid (Find_Stream_Override (Ctx, Elem_T, A_Write_Attribute))
            then
               declare
                  ESz   : constant Natural := Natural'Max (1, Elem_Storage_Size (Elem_TI));
                  Total : constant Natural := TI.Byte_Size / ESz;
                  Lp    : constant String := Pir_Emit.Next_Label (Ctx.E, "saw_lp");
                  Bd    : constant String := Pir_Emit.Next_Label (Ctx.E, "saw_bd");
                  Dn    : constant String := Pir_Emit.Next_Label (Ctx.E, "saw_dn");
                  Idx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sawi");
                  Cnd   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sawc");
                  Off   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sawo");
                  EP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "sawp");
                  Nxt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sawn");
                  EV    : Expr_Val;
               begin
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Pir_Emit.Img (Total));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & To_String (Item_Val.Reg) & ", " & Off);
                  if Elem_TI.Kind = TK_Scalar then
                     declare
                        SP  : constant String   := Elem_Storage_Pir_Type (Ctx, Elem_TI);
                        Aln : constant Positive := Natural'Max (1, Elem_Storage_Align (Elem_TI));
                        LD  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sawv");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, LD & " = load." & SP & " " & EP & ", align " & Pir_Emit.Img (Aln));
                        EV.Kind := EK_Scalar; EV.Ada_Type := Elem_T; EV.Pir_Type := To_Unbounded_String (SP);
                        EV.Align := Aln; EV.Reg := To_Unbounded_String (LD);
                     end;
                  else
                     EV.Kind := EK_Addr; EV.Ada_Type := Elem_T; EV.Pir_Type := To_Unbounded_String ("ptr");
                     EV.Align := Natural'Max (1, Elem_TI.Align); EV.Reg := To_Unbounded_String (EP);
                  end if;
                  Emit_Stream_Write_Type (Ctx, S_Ptr, EV, Elem_T, Is_Output => False);
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn);
                  return;
               end;
            end if;
         end;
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
     (Ctx           : A95_CG_State.Context;
      S_Ptr         : String;
      Dst_Ptr       : String;
      T             : Node_Id;
      Include_Discs : Boolean := False)
   is
      TI : constant Type_Info := Get_Type_Info (Ctx, T);
   begin
      -- 0. Class-wide T'Class'Read (RM 13.13.2(14))
      if TI.Kind = TK_Class_Wide or else (Node_Valid (T) and then Is_Class_Wide (T)) then
         Emit_Class_Wide_Stream_Read (Ctx, S_Ptr, Dst_Ptr, T);
         return;
      end if;

      -- 1. Check user stream override on T (RM 13.13.2(22, 25): when T'Input reads a record
      -- with non-defaulted discriminants and user overrode T'Read, read discriminants first
      -- into Dst_Ptr and then invoke Read_Sub!).
      declare
         Read_Sub : constant Node_Id := Find_Stream_Override (Ctx, T, A_Read_Attribute);
      begin
         if Node_Valid (Read_Sub) then
            if Include_Discs and then TI.Kind = TK_Record then
               declare
                  Full_R : constant Node_Id := Full_Type_Decl (Base_Type_Decl (T));
                  D_Defs, D_Types : Node_Vecs.Vector;
                  pragma Warnings (Off, D_Types);
               begin
                  if Node_Valid (Full_R) and then not Has_Defaulted_Discriminants (Full_R) then
                     Collect_Record_Discs (Full_R, D_Defs, D_Types);
                     if not Node_Vecs.Is_Empty (D_Defs) then
                        Emit_Stream_Rec_Fields
                          (Ctx, S_Ptr, Dst_Ptr, T,
                           Is_Write => False, Include_Discs => True, Discs_Only => True);
                     end if;
                  end if;
               end;
            end if;
            declare
               Info     : constant Subp_Info := Resolve_Stream_Subp (Ctx, Read_Sub);
               SL_Pfx   : constant String := Stream_SL_Prefix (Ctx, Info);
               S_Args   : constant String := Stream_Access_Param_Args (Info, S_Ptr);
               Item_Sfx : constant String := Stream_Read_Item_Suffix (Ctx, Info);
            begin
               Ensure_Extern_Subp (Ctx, Info);
               Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & S_Args & ", " & Dst_Ptr & Item_Sfx);
               return;
            end;
         end if;
      end;

      -- 2. Record: check Unbounded_String / Unbounded_Wide_String first, else recurse per component
      if TI.Kind = TK_Record then
         declare
            Is_US : Boolean := False;
            Is_W  : Boolean := False;
         begin
            Is_Unbounded_String_Type (T, Is_US, Is_W);
            if Is_US then
               declare
                  DPA  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usrda");
                  LPA  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usrla");
                  CPA  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usrca");
                  L32  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usrl");
                  Four : constant String := Emit_Int_Const (Ctx, 4, "i64", "er4");
                  Mem  : Unbounded_String;
                  HasB : constant String := Pir_Emit.Next_Reg (Ctx.E, "usrhb");
                  DoL  : constant String := Pir_Emit.Next_Label (Ctx.E, "usr_do");
                  DnL  : constant String := Pir_Emit.Next_Label (Ctx.E, "usr_dn");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, DPA & " = ptr_add.i64 " & Dst_Ptr & ", 8");
                  Pir_Emit.Emit_Inst (Ctx.E, LPA & " = ptr_add.i64 " & Dst_Ptr & ", 16");
                  Pir_Emit.Emit_Inst (Ctx.E, CPA & " = ptr_add.i64 " & Dst_Ptr & ", 20");
                  Emit_Stream_Read_Raw (Ctx, S_Ptr, LPA, Four);
                  Pir_Emit.Emit_Inst (Ctx.E, L32 & " = load.i32 " & LPA & ", align 4");
                  declare
                     L64  : constant String := Emit_Widen_To_I64 (Ctx, L32, "i32", False);
                     BLen : Unbounded_String := To_Unbounded_String (L64);
                     ASz  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usras");
                  begin
                     if Is_W then
                        BLen := To_Unbounded_String (Pir_Emit.Next_Reg (Ctx.E, "usrwb"));
                        Pir_Emit.Emit_Inst (Ctx.E, To_String (BLen) & " = shl.i64 " & L64 & ", 1");
                     end if;
                     Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & To_String (BLen) & ", 1");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", ASz, "ptr", Mem, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & To_String (Mem) & ", " & DPA & ", align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i32 " & L32 & ", " & CPA & ", align 4");
                     Pir_Emit.Emit_Inst (Ctx.E, HasB & " = cmp_gt_s.i64 " & To_String (BLen) & ", 0");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & HasB & ", " & DoL & ", " & DnL);
                     Pir_Emit.Emit_Label (Ctx.E, DoL);
                     Emit_Stream_Read_Raw (Ctx, S_Ptr, To_String (Mem), To_String (BLen));
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnL);
                     Pir_Emit.Emit_Label (Ctx.E, DnL);
                  end;
                  return;
               end;
            end if;
         end;
         Emit_Stream_Rec_Fields (Ctx, S_Ptr, Dst_Ptr, T, Is_Write => False, Include_Discs => Include_Discs);
         return;
      end if;

      -- 2b. Constrained array of records / nested arrays / overridden elements: loop elements
      if TI.Kind = TK_Constrained_Array and then not TI.Is_Dynamic then
         declare
            Elem_T  : constant Node_Id := Array_Component_Type (T);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
         begin
            if (Elem_TI.Kind = TK_Record or else Elem_TI.Kind = TK_Constrained_Array or else Elem_TI.Kind = TK_Unconstrained_Array)
              or else Node_Valid (Find_Stream_Override (Ctx, Elem_T, A_Read_Attribute))
            then
               declare
                  ESz   : constant Natural := Natural'Max (1, Elem_Storage_Size (Elem_TI));
                  Total : constant Natural := TI.Byte_Size / ESz;
                  Lp    : constant String := Pir_Emit.Next_Label (Ctx.E, "sar_lp");
                  Bd    : constant String := Pir_Emit.Next_Label (Ctx.E, "sar_bd");
                  Dn    : constant String := Pir_Emit.Next_Label (Ctx.E, "sar_dn");
                  Idx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sari");
                  Cnd   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sarc");
                  Off   : constant String := Pir_Emit.Next_Reg (Ctx.E, "saro");
                  EP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "sarp");
                  Nxt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sarn");
               begin
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Pir_Emit.Img (Total));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & Dst_Ptr & ", " & Off);
                  Emit_Stream_Read_Type (Ctx, S_Ptr, EP, Elem_T);
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn);
                  return;
               end;
            end if;
         end;
      end if;

      -- 3. Scalar / constrained array raw read
      declare
         Sz : constant Natural := Natural'Max (1, Elem_Storage_Size (TI));
      begin
         Emit_Stream_Read_Raw (Ctx, S_Ptr, Dst_Ptr, Emit_Int_Const (Ctx, Integer_64 (Sz), "i64", "sl"));
      end;
   end Emit_Stream_Read_Type;

   procedure Emit_Attribute_Call_Stmt
     (Ctx       : A95_CG_State.Context;
      Attr_Node : Node_Id;
      Args      : List_Slice)
   is
      AR       : constant Node_Rec := Get_Node (Attr_Node);
      AK       : constant Asis.Attribute_Kinds := AR.Attr_Kind;
      Pfx_T    : Node_Id := Nil_Node_Id;
      Is_Ty    : Boolean := False;
      Eff_T    : Node_Id := Nil_Node_Id;
      Stream_E : constant Node_Id := Attr_Arg_Expr (Args, 1);
      Item_E   : constant Node_Id := Attr_Arg_Expr (Args, 2);
   begin
      Check_Type_Prefix (AR.C1, Is_Ty, Pfx_T);
      Eff_T := Safe_Type_Or_Expr_Type (Is_Ty, Pfx_T, AR.C1);
      if not Node_Valid (Stream_E) or else not Node_Valid (Item_E) then
         return;
      end if;

      declare
         SV    : constant Expr_Val := Emit_Expr (Ctx, Stream_E);
         S_Ptr : constant String   := To_String (SV.Reg);
      begin
         Emit_Null_Check (Ctx, S_Ptr);
         if (AK = A_Write_Attribute or else AK = An_Output_Attribute) then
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
                     ND      : constant Positive  := Positive'Max (1, LV.NDims);
                     Elem_T  : constant Node_Id   := Array_Component_Type (Eff_T);
                     Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                     Elem_Sz : constant Natural   := Elem_Storage_Size (Elem_TI);
                     Tot_E   : Unbounded_String;
                     Tot_B   : Unbounded_String;
                     Read_Ov : constant Node_Id   := Find_Stream_Override (Ctx, Eff_T, A_Read_Attribute);
                     Need_Lp : constant Boolean   :=
                       (Elem_TI.Kind = TK_Record or else Elem_TI.Kind = TK_Constrained_Array or else Elem_TI.Kind = TK_Unconstrained_Array)
                       or else Node_Valid (Find_Stream_Override (Ctx, Elem_T, A_Read_Attribute));
                  begin
                     if Node_Valid (Read_Ov) then
                        declare
                           Info     : constant Subp_Info := Resolve_Stream_Subp (Ctx, Read_Ov);
                           SL_Pfx   : constant String    := Stream_SL_Prefix (Ctx, Info);
                           S_Args   : constant String    := Stream_Access_Param_Args (Info, S_Ptr);
                           DTy      : constant String    := Get_Arr_Desc_Type (Ctx, ND);
                           Desc     : constant String    := Pir_Emit.Next_Reg (Ctx.E, "srad");
                        begin
                           Ensure_Extern_Subp (Ctx, Info);
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, Desc & " = alloca " & DTy & ", align 8");
                           A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, Desc, To_String (LV.Reg), LV.First_Regs, LV.Last_Regs, ND);
                           Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), SL_Pfx & S_Args & ", " & Desc);
                        end;
                     else
                        A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, LV.First_Regs, LV.Last_Regs, ND, Elem_Sz, Tot_E, Tot_B);
                        if Need_Lp then
                           declare
                              ESz : constant Natural := Natural'Max (1, Elem_Sz);
                              Lp  : constant String  := Pir_Emit.Next_Label (Ctx.E, "sur_lp");
                              Bd  : constant String  := Pir_Emit.Next_Label (Ctx.E, "sur_bd");
                              Dn  : constant String  := Pir_Emit.Next_Label (Ctx.E, "sur_dn");
                              Idx : constant String  := Pir_Emit.Next_Reg (Ctx.E, "suri");
                              Cnd : constant String  := Pir_Emit.Next_Reg (Ctx.E, "surc");
                              Off : constant String  := Pir_Emit.Next_Reg (Ctx.E, "suro");
                              EP  : constant String  := Pir_Emit.Next_Reg (Ctx.E, "surp");
                              Nxt : constant String  := Pir_Emit.Next_Reg (Ctx.E, "surn");
                           begin
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                              Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                              Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (Tot_E));
                              Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                              Pir_Emit.Emit_Label (Ctx.E, Bd);
                              Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & Pir_Emit.Img (ESz));
                              Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & To_String (LV.Reg) & ", " & Off);
                              Emit_Stream_Read_Type (Ctx, S_Ptr, EP, Elem_T);
                              Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                              Pir_Emit.Emit_Label (Ctx.E, Dn);
                           end;
                        else
                           Emit_Stream_Read_Raw (Ctx, S_Ptr, To_String (LV.Reg), To_String (Tot_B));
                        end if;
                     end if;
                  end;
               else
                  Emit_Stream_Read_Type (Ctx, S_Ptr, To_String (LV.Reg), Eff_T);
               end if;
            end;
         end if;
      end;
   end Emit_Attribute_Call_Stmt;

   -- =========================================================================
   -- Emit_Pending_Stream_Thunks (@AdaTagRec slots 8..11)
   -- =========================================================================

   procedure Emit_Pending_Stream_Thunks (Ctx : A95_CG_State.Context) is
      Snap : constant Subp_State_Snapshot := Save_Subp_State (Ctx);

      procedure Emit_For_Type (Spec_T : Node_Id) is
         TU        : constant Unit_Id := Get_Node (Spec_T).Unit;
         Is_Predef : Boolean := False;
         Is_Abs    : constant Boolean := Is_Abstract_Type (Spec_T);
         Is_Lim    : constant Boolean := Is_Limited (Spec_T);
         Anc_Chain : Node_Vecs.Vector;
         Cur_Anc   : Node_Id := Spec_T;

         function Slot_Enabled (AK : Asis.Attribute_Kinds) return Boolean is
            Has_Ovr   : Boolean := False;
            Has_SL_Op : Boolean := False;

            procedure Check_Op (Sub : Node_Id; Counts_As_Ovr : Boolean := True) is
            begin
               if Node_Valid (Sub) then
                  if Counts_As_Ovr then
                     Has_Ovr := True;
                  end if;
                  if Resolve_Or_Register_Subp (Ctx, Sub).Needs_SL then
                     Has_SL_Op := True;
                  end if;
               end if;
            end Check_Op;
         begin
            if Is_Abs then
               return False;
            end if;
            if Ctx.Sem /= null then
               for A_Idx in Node_Vecs.First_Index (Anc_Chain) .. Node_Vecs.Last_Index (Anc_Chain) loop
                  declare
                     Anc : constant Node_Id := Node_Vecs.Element (Anc_Chain, A_Idx);
                  begin
                     if Has_Sem (Anc) then
                        declare
                           ASI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Anc);
                        begin
                           case AK is
                              when A_Write_Attribute =>
                                 Check_Op (ASI.Stream_Write);
                              when A_Read_Attribute =>
                                 Check_Op (ASI.Stream_Read);
                              when An_Output_Attribute =>
                                 Check_Op (ASI.Stream_Output);
                                 Check_Op (ASI.Stream_Write);
                              when An_Input_Attribute =>
                                 Check_Op (ASI.Stream_Input);
                                 if not Node_Valid (ASI.Stream_Input) then
                                    Check_Op (ASI.Stream_Read, Counts_As_Ovr => False);
                                 end if;
                              when others =>
                                 null;
                           end case;
                        end;
                     end if;
                  end;
               end loop;
            end if;
            if Has_SL_Op then
               return False;
            end if;
            if Is_Lim and then not Has_Ovr then
               return False;
            end if;
            return True;
         end Slot_Enabled;
      begin
         if Unit_Valid (TU) then
            declare
               UR : constant Unit_Rec := Get_Unit (TU);
            begin
               Is_Predef := UR.Origin = A_Predefined_Unit
                 or else A95_Lib.Is_Predefined_Unit (To_Lower (To_String (UR.Full_Name)));
            end;
         end if;

         while Node_Valid (Cur_Anc) loop
            Node_Vecs.Append (Anc_Chain, Cur_Anc);
            declare
               Par : Node_Id := Nil_Node_Id;
            begin
               if Ctx.Sem /= null and then Has_Sem (Cur_Anc) then
                  Par := Get_Sem (Ctx.Sem, Cur_Anc).Parent_Tagged;
               end if;
               if not Node_Valid (Par) then
                  declare
                     TDef : constant Node_Id := Get_Node (Cur_Anc).C2;
                  begin
                     if Node_Valid (TDef)
                       and then Get_Node (TDef).Def_Kind = A_Type_Definition
                       and then Get_Node (TDef).Type_Kind = A_Derived_Record_Extension_Definition
                       and then Node_Valid (Get_Node (TDef).C1)
                     then
                        Par := Resolve_Type_Mark (Get_Node (TDef).C1);
                     end if;
                  end;
               end if;
               if Node_Valid (Par) then
                  Par := Full_Type_Decl (Base_Type_Decl (Par));
               end if;
               exit when not Node_Valid (Par) or else Par = Cur_Anc;
               Cur_Anc := Par;
            end;
         end loop;

         declare
            Linkage : constant String    := A95_Containers.Sel_Str (Is_Predef, "weak ", "export ");
            TI      : constant Type_Info := Get_Type_Info (Ctx, Spec_T);
            Item_EV : Expr_Val;
         begin
            Item_EV.Kind     := EK_Addr;
            Item_EV.Reg      := To_Unbounded_String ("%item");
            Item_EV.Ada_Type := Spec_T;
            Item_EV.Pir_Type := To_Unbounded_String ("ptr");
            Item_EV.Align    := Elem_Storage_Align (TI);

            -- Slot 8: stream_write
            if Slot_Enabled (A_Write_Attribute) then
               declare
                  Sym   : constant String := Tag_Stream_Thunk_Sym (Ctx, Spec_T, "stw");
                  Saved : Pir_Emit.Func_Buffer;
               begin
                  if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
                     Reset_Subp_State (Ctx);
                     Pir_Emit.Begin_Func
                       (Ctx.E, Saved, Linkage & "func " & Sym & "(%s: ptr, %item: ptr) -> void cc ""c""");
                     Emit_Stream_Write_Type (Ctx, "%s", Item_EV, Spec_T, Is_Output => False);
                     if not Pir_Emit.Is_Terminated (Ctx.E) then
                        Pir_Emit.Emit_Term (Ctx.E, "ret");
                     end if;
                     Pir_Emit.End_Func (Ctx.E, Saved);
                  end if;
               end;
            end if;

            -- Slot 9: stream_read
            if Slot_Enabled (A_Read_Attribute) then
               declare
                  Sym   : constant String := Tag_Stream_Thunk_Sym (Ctx, Spec_T, "str");
                  Saved : Pir_Emit.Func_Buffer;
               begin
                  if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
                     Reset_Subp_State (Ctx);
                     Pir_Emit.Begin_Func
                       (Ctx.E, Saved, Linkage & "func " & Sym & "(%s: ptr, %item: ptr) -> void cc ""c""");
                     Emit_Stream_Read_Type (Ctx, "%s", "%item", Spec_T, Include_Discs => False);
                     if not Pir_Emit.Is_Terminated (Ctx.E) then
                        Pir_Emit.Emit_Term (Ctx.E, "ret");
                     end if;
                     Pir_Emit.End_Func (Ctx.E, Saved);
                  end if;
               end;
            end if;

            -- Slot 10: stream_output
            if Slot_Enabled (An_Output_Attribute) then
               declare
                  Sym   : constant String := Tag_Stream_Thunk_Sym (Ctx, Spec_T, "sto");
                  Saved : Pir_Emit.Func_Buffer;
               begin
                  if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
                     Reset_Subp_State (Ctx);
                     Pir_Emit.Begin_Func
                       (Ctx.E, Saved, Linkage & "func " & Sym & "(%s: ptr, %item: ptr) -> void cc ""c""");
                     Emit_Stream_Write_Type (Ctx, "%s", Item_EV, Spec_T, Is_Output => True);
                     if not Pir_Emit.Is_Terminated (Ctx.E) then
                        Pir_Emit.Emit_Term (Ctx.E, "ret");
                     end if;
                     Pir_Emit.End_Func (Ctx.E, Saved);
                  end if;
               end;
            end if;

            -- Slot 11: stream_input
            if Slot_Enabled (An_Input_Attribute) then
               declare
                  Sym   : constant String := Tag_Stream_Thunk_Sym (Ctx, Spec_T, "sti");
                  Saved : Pir_Emit.Func_Buffer;
               begin
                  if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
                     Reset_Subp_State (Ctx);
                     Pir_Emit.Begin_Func
                       (Ctx.E, Saved, Linkage & "func " & Sym & "(%s: ptr) -> ptr cc ""c""");
                     declare
                        In_Sub : constant Node_Id := Find_Stream_Override (Ctx, Spec_T, An_Input_Attribute);
                        TSym   : constant String  := Ensure_Tag_Descriptor (Ctx, Spec_T);
                        TReg   : constant String  := Pir_Emit.Next_Reg (Ctx.E, "stit");
                        Obj    : Unbounded_String;
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, TReg & " = addr " & TSym);
                        if Node_Valid (In_Sub) and then Resolve_Stream_Subp (Ctx, In_Sub).Ret_By_Ref then
                           declare
                              Info   : constant Subp_Info := Resolve_Stream_Subp (Ctx, In_Sub);
                              S_Args : constant String    := Stream_Access_Param_Args (Info, "%s");
                           begin
                              Ensure_Extern_Subp (Ctx, Info);
                              Emit_Call_Or_Invoke (Ctx, To_String (Info.Pir_Name), S_Args, "ptr", Obj);
                           end;
                        else
                           declare
                              Sz  : constant Natural  := Natural'Max (8, Elem_Storage_Size (TI));
                              Aln : constant Positive := Positive'Max (8, Safe_Align (Elem_Storage_Align (TI)));
                           begin
                              Emit_Call_Or_Invoke
                                (Ctx, "@__ada_ss_alloc",
                                 Pir_Emit.Img (Sz) & ", " & Pir_Emit.Img (Aln), "ptr", Obj, Nounwind => True);
                              Pir_Emit.Emit_Inst
                                (Ctx.E, "memset " & To_String (Obj) & ", 0, " & Pir_Emit.Img (Sz)
                                 & ", align " & Pir_Emit.Img (Aln));
                              Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & TReg & ", " & To_String (Obj) & ", align 8");
                              if Node_Valid (In_Sub) then
                                 declare
                                    Info   : constant Subp_Info := Resolve_Stream_Subp (Ctx, In_Sub);
                                    S_Args : constant String    := Stream_Access_Param_Args (Info, "%s");
                                 begin
                                    Ensure_Extern_Subp (Ctx, Info);
                                    Emit_Call_Or_Invoke
                                      (Ctx, To_String (Info.Pir_Name), To_String (Obj) & ", " & S_Args);
                                    Sync_Derived_Discs_From_Parent (Ctx, To_String (Obj), Spec_T);
                                 end;
                              else
                                 Emit_Stream_Read_Type (Ctx, "%s", To_String (Obj), Spec_T, Include_Discs => True);
                              end if;
                           end;
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & TReg & ", " & To_String (Obj) & ", align 8");
                        if not Pir_Emit.Is_Terminated (Ctx.E) then
                           Pir_Emit.Emit_Term (Ctx.E, "ret " & To_String (Obj));
                        end if;
                     end;
                     Pir_Emit.End_Func (Ctx.E, Saved);
                  end if;
               end;
            end if;
         end;
      end Emit_For_Type;
   begin
      while not Asis.Store.Node_Vecs.Is_Empty (Ctx.Pending_Stream_Thunks) loop
         declare
            Batch : constant Node_Vecs.Vector := Ctx.Pending_Stream_Thunks;
         begin
            Asis.Store.Node_Vecs.Clear (Ctx.Pending_Stream_Thunks);
            for B_Idx in Node_Vecs.First_Index (Batch) .. Node_Vecs.Last_Index (Batch) loop
               declare
                  Spec_T : constant Node_Id := Node_Vecs.Element (Batch, B_Idx);
               begin
                  if Node_Valid (Spec_T) and then not A95_CG_State.Node_Sets.Contains (Ctx.Emitted_Stream_Thunks, Spec_T) then
                     A95_CG_State.Node_Sets.Include (Ctx.Emitted_Stream_Thunks, Spec_T);
                     Emit_For_Type (Spec_T);
                  end if;
               end;
            end loop;
         end;
      end loop;
      Restore_Subp_State (Ctx, Snap);
   end Emit_Pending_Stream_Thunks;

end A95_CG_Expr.Attrs;
