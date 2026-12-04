-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Recursive-descent Ada 95 (RM Annex P) parser producing ASIS 2.0
-- Compilation_Unit and Element trees directly in Asis.Store.

with Ada.Calendar;
with A95_Parser.Decls;
with A95_Parser.Exprs;

package body A95_Parser is

   use Asis;
   use Asis.Store;
   use type A95_Diag.Diag_Bag_Access;

   -- =========================================================================
   -- Token Cursor & Diagnostics Helpers
   -- =========================================================================

   function Prev_Span (P : Parse_State) return Source_Span is
      Len : constant Natural := Natural (Token_Vecs.Length (P.TS.Tokens));
   begin
      if P.Pos > 1 and then P.Pos - 1 <= Len then
         return Token_Vecs.Element (P.TS.Tokens, P.Pos - 1).Span;
      elsif Len > 0 then
         return Token_Vecs.Element (P.TS.Tokens, Len).Span;
      else
         return Nil_Source_Span;
      end if;
   end Prev_Span;

   function Cur (P : Parse_State) return Token is
      Len : constant Natural := Natural (Token_Vecs.Length (P.TS.Tokens));
   begin
      if P.Pos <= Len then
         return Token_Vecs.Element (P.TS.Tokens, P.Pos);
      else
         return (Kind => Tok_EOF, Span => Prev_Span (P), Text => Nil_Name_Id);
      end if;
   end Cur;

   function Cur_Kind (P : Parse_State) return Token_Kind is
   begin
      return Cur (P).Kind;
   end Cur_Kind;

   function Peek (P : Parse_State; Offset : Natural := 1) return Token is
      Len : constant Natural := Natural (Token_Vecs.Length (P.TS.Tokens));
      Idx : constant Natural := P.Pos + Offset;
   begin
      if Idx >= 1 and then Idx <= Len then
         return Token_Vecs.Element (P.TS.Tokens, Idx);
      else
         return (Kind => Tok_EOF, Span => Prev_Span (P), Text => Nil_Name_Id);
      end if;
   end Peek;

   function Peek_Kind (P : Parse_State; Offset : Natural := 1) return Token_Kind is
   begin
      return Peek (P, Offset).Kind;
   end Peek_Kind;

   function Span_From (Start_S, End_S : Source_Span) return Source_Span is
   begin
      if Start_S = Nil_Source_Span then
         return End_S;
      elsif End_S = Nil_Source_Span then
         return Start_S;
      else
         return
           (First_Line => Start_S.First_Line,
            First_Col  => Start_S.First_Col,
            Last_Line  => End_S.Last_Line,
            Last_Col   => End_S.Last_Col);
      end if;
   end Span_From;

   procedure Advance (P : Parse_State) is
      Len : constant Natural := Natural (Token_Vecs.Length (P.TS.Tokens));
   begin
      if P.Pos <= Len and then Token_Vecs.Element (P.TS.Tokens, P.Pos).Kind /= Tok_EOF then
         P.Pos := P.Pos + 1;
      end if;
   end Advance;

   function Match (P : Parse_State; K : Token_Kind) return Boolean is
   begin
      if Cur_Kind (P) = K then
         Advance (P);
         return True;
      end if;
      return False;
   end Match;

   procedure Error_Span (P : Parse_State; Sp : Source_Span; Msg : String) is
   begin
      if P.Diags /= null then
         A95_Diag.Error (P.Diags.all, To_String (P.TS.Source_File), Sp, Msg);
      end if;
   end Error_Span;

   procedure Error_Cur (P : Parse_State; Msg : String) is
   begin
      Error_Span (P, Cur (P).Span, Msg);
   end Error_Cur;

   procedure Expect (P : Parse_State; K : Token_Kind; Context_Msg : String := "") is
   begin
      if Cur_Kind (P) = K then
         Advance (P);
         P.Panic_Mode := False;
      else
         if not P.Panic_Mode then
            if Context_Msg'Length > 0 then
               Error_Cur
                 (P,
                  "expected " & Token_Kind_Image (K) & " " & Context_Msg
                  & ", found " & Token_Kind_Image (Cur_Kind (P)));
            else
               Error_Cur
                 (P,
                  "expected " & Token_Kind_Image (K)
                  & ", found " & Token_Kind_Image (Cur_Kind (P)));
            end if;
            P.Panic_Mode := True;
         end if;
      end if;
   end Expect;

   procedure Sync_To_Semicolon (P : Parse_State) is
   begin
      while Cur_Kind (P) /= Tok_EOF and then Cur_Kind (P) /= Tok_Semicolon loop
         Advance (P);
      end loop;
      if Cur_Kind (P) = Tok_Semicolon then
         Advance (P);
      end if;
      P.Panic_Mode := False;
   end Sync_To_Semicolon;

   -- =========================================================================
   -- Operator, Pragma, and Attribute Classification (ISO/IEC 15291 ASIS 2.0)
   -- =========================================================================

   function Strip_Quotes (S : String) return String is
   begin
      if S'Length >= 2 and then S (S'First) = '"' and then S (S'Last) = '"' then
         return S (S'First + 1 .. S'Last - 1);
      end if;
      return S;
   end Strip_Quotes;

   function Classify_Operator (S : String) return Asis.Operator_Kinds is
      L : constant String := To_Lower (Strip_Quotes (S));
   begin
      if L = "and" then
         return An_And_Operator;
      elsif L = "or" then
         return An_Or_Operator;
      elsif L = "xor" then
         return An_Xor_Operator;
      elsif L = "=" then
         return An_Equal_Operator;
      elsif L = "/=" then
         return A_Not_Equal_Operator;
      elsif L = "<" then
         return A_Less_Than_Operator;
      elsif L = "<=" then
         return A_Less_Than_Or_Equal_Operator;
      elsif L = ">" then
         return A_Greater_Than_Operator;
      elsif L = ">=" then
         return A_Greater_Than_Or_Equal_Operator;
      elsif L = "+" then
         return A_Plus_Operator;
      elsif L = "-" then
         return A_Minus_Operator;
      elsif L = "&" then
         return A_Concatenate_Operator;
      elsif L = "*" then
         return A_Multiply_Operator;
      elsif L = "/" then
         return A_Divide_Operator;
      elsif L = "mod" then
         return A_Mod_Operator;
      elsif L = "rem" then
         return A_Rem_Operator;
      elsif L = "**" then
         return An_Exponentiate_Operator;
      elsif L = "abs" then
         return An_Abs_Operator;
      elsif L = "not" then
         return A_Not_Operator;
      else
         return Not_An_Operator;
      end if;
   end Classify_Operator;

   function Is_Operator_Literal (S : String) return Boolean is
   begin
      return Classify_Operator (S) /= Not_An_Operator;
   end Is_Operator_Literal;

   function Classify_Pragma (S : String) return Asis.Pragma_Kinds is
      L : constant String := To_Lower (S);
   begin
      if L = "all_calls_remote" then
         return An_All_Calls_Remote_Pragma;
      elsif L = "asynchronous" then
         return An_Asynchronous_Pragma;
      elsif L = "atomic" then
         return An_Atomic_Pragma;
      elsif L = "atomic_components" then
         return An_Atomic_Components_Pragma;
      elsif L = "attach_handler" then
         return An_Attach_Handler_Pragma;
      elsif L = "controlled" then
         return A_Controlled_Pragma;
      elsif L = "convention" then
         return A_Convention_Pragma;
      elsif L = "discard_names" then
         return A_Discard_Names_Pragma;
      elsif L = "elaborate" then
         return An_Elaborate_Pragma;
      elsif L = "elaborate_all" then
         return An_Elaborate_All_Pragma;
      elsif L = "elaborate_body" then
         return An_Elaborate_Body_Pragma;
      elsif L = "export" then
         return An_Export_Pragma;
      elsif L = "import" then
         return An_Import_Pragma;
      elsif L = "inline" then
         return An_Inline_Pragma;
      elsif L = "inspection_point" then
         return An_Inspection_Point_Pragma;
      elsif L = "interrupt_handler" then
         return An_Interrupt_Handler_Pragma;
      elsif L = "interrupt_priority" then
         return An_Interrupt_Priority_Pragma;
      elsif L = "linker_options" then
         return A_Linker_Options_Pragma;
      elsif L = "list" then
         return A_List_Pragma;
      elsif L = "locking_policy" then
         return A_Locking_Policy_Pragma;
      elsif L = "normalize_scalars" then
         return A_Normalize_Scalars_Pragma;
      elsif L = "optimize" then
         return An_Optimize_Pragma;
      elsif L = "pack" then
         return A_Pack_Pragma;
      elsif L = "page" then
         return A_Page_Pragma;
      elsif L = "preelaborate" then
         return A_Preelaborate_Pragma;
      elsif L = "priority" then
         return A_Priority_Pragma;
      elsif L = "pure" then
         return A_Pure_Pragma;
      elsif L = "queuing_policy" then
         return A_Queuing_Policy_Pragma;
      elsif L = "remote_call_interface" then
         return A_Remote_Call_Interface_Pragma;
      elsif L = "remote_types" then
         return A_Remote_Types_Pragma;
      elsif L = "restrictions" then
         return A_Restrictions_Pragma;
      elsif L = "reviewable" then
         return A_Reviewable_Pragma;
      elsif L = "shared_passive" then
         return A_Shared_Passive_Pragma;
      elsif L = "storage_size" then
         return A_Storage_Size_Pragma;
      elsif L = "suppress" then
         return A_Suppress_Pragma;
      elsif L = "task_dispatching_policy" then
         return A_Task_Dispatching_Policy_Pragma;
      elsif L = "volatile" then
         return A_Volatile_Pragma;
      elsif L = "volatile_components" then
         return A_Volatile_Components_Pragma;
      elsif L = "assert"
        or else L = "warnings"
        or else L = "style_checks"
        or else L = "unreferenced"
        or else L = "unmodified"
        or else L = "unsuppress"
        or else L = "interface_name"
        or else L = "inline_always"
        or else L = "no_return"
        or else L = "pure_function"
        or else L = "elaboration_checks"
        or else L = "source_file_name"
        or else L = "ada_95"
        or else L = "ada_83"
        or else L = "profile"
      then
         return An_Implementation_Defined_Pragma;
      else
         return An_Unknown_Pragma;
      end if;
   end Classify_Pragma;

   function Classify_Attribute (S : String) return Asis.Attribute_Kinds is
      L : constant String := To_Lower (S);
   begin
      if L = "access" then
         return An_Access_Attribute;
      elsif L = "address" then
         return An_Address_Attribute;
      elsif L = "adjacent" then
         return An_Adjacent_Attribute;
      elsif L = "aft" then
         return An_Aft_Attribute;
      elsif L = "alignment" then
         return An_Alignment_Attribute;
      elsif L = "base" then
         return A_Base_Attribute;
      elsif L = "bit_order" then
         return A_Bit_Order_Attribute;
      elsif L = "body_version" then
         return A_Body_Version_Attribute;
      elsif L = "callable" then
         return A_Callable_Attribute;
      elsif L = "caller" then
         return A_Caller_Attribute;
      elsif L = "ceiling" then
         return A_Ceiling_Attribute;
      elsif L = "class" then
         return A_Class_Attribute;
      elsif L = "component_size" then
         return A_Component_Size_Attribute;
      elsif L = "compose" then
         return A_Compose_Attribute;
      elsif L = "constrained" then
         return A_Constrained_Attribute;
      elsif L = "copy_sign" then
         return A_Copy_Sign_Attribute;
      elsif L = "count" then
         return A_Count_Attribute;
      elsif L = "definite" then
         return A_Definite_Attribute;
      elsif L = "delta" then
         return A_Delta_Attribute;
      elsif L = "denorm" then
         return A_Denorm_Attribute;
      elsif L = "digits" then
         return A_Digits_Attribute;
      elsif L = "exponent" then
         return An_Exponent_Attribute;
      elsif L = "external_tag" then
         return An_External_Tag_Attribute;
      elsif L = "first" then
         return A_First_Attribute;
      elsif L = "first_bit" then
         return A_First_Bit_Attribute;
      elsif L = "floor" then
         return A_Floor_Attribute;
      elsif L = "fore" then
         return A_Fore_Attribute;
      elsif L = "fraction" then
         return A_Fraction_Attribute;
      elsif L = "identity" then
         return An_Identity_Attribute;
      elsif L = "image" then
         return An_Image_Attribute;
      elsif L = "input" then
         return An_Input_Attribute;
      elsif L = "last" then
         return A_Last_Attribute;
      elsif L = "last_bit" then
         return A_Last_Bit_Attribute;
      elsif L = "leading_part" then
         return A_Leading_Part_Attribute;
      elsif L = "length" then
         return A_Length_Attribute;
      elsif L = "machine" then
         return A_Machine_Attribute;
      elsif L = "machine_emax" then
         return A_Machine_Emax_Attribute;
      elsif L = "machine_emin" then
         return A_Machine_Emin_Attribute;
      elsif L = "machine_mantissa" then
         return A_Machine_Mantissa_Attribute;
      elsif L = "machine_overflows" then
         return A_Machine_Overflows_Attribute;
      elsif L = "machine_radix" then
         return A_Machine_Radix_Attribute;
      elsif L = "machine_rounds" then
         return A_Machine_Rounds_Attribute;
      elsif L = "max" then
         return A_Max_Attribute;
      elsif L = "max_size_in_storage_elements" then
         return A_Max_Size_In_Storage_Elements_Attribute;
      elsif L = "min" then
         return A_Min_Attribute;
      elsif L = "model" then
         return A_Model_Attribute;
      elsif L = "model_emin" then
         return A_Model_Emin_Attribute;
      elsif L = "model_epsilon" then
         return A_Model_Epsilon_Attribute;
      elsif L = "model_mantissa" then
         return A_Model_Mantissa_Attribute;
      elsif L = "model_small" then
         return A_Model_Small_Attribute;
      elsif L = "modulus" then
         return A_Modulus_Attribute;
      elsif L = "output" then
         return An_Output_Attribute;
      elsif L = "partition_id" then
         return A_Partition_ID_Attribute;
      elsif L = "pos" then
         return A_Pos_Attribute;
      elsif L = "position" then
         return A_Position_Attribute;
      elsif L = "pred" then
         return A_Pred_Attribute;
      elsif L = "range" then
         return A_Range_Attribute;
      elsif L = "read" then
         return A_Read_Attribute;
      elsif L = "remainder" then
         return A_Remainder_Attribute;
      elsif L = "round" then
         return A_Round_Attribute;
      elsif L = "rounding" then
         return A_Rounding_Attribute;
      elsif L = "safe_first" then
         return A_Safe_First_Attribute;
      elsif L = "safe_last" then
         return A_Safe_Last_Attribute;
      elsif L = "scale" then
         return A_Scale_Attribute;
      elsif L = "scaling" then
         return A_Scaling_Attribute;
      elsif L = "signed_zeros" then
         return A_Signed_Zeros_Attribute;
      elsif L = "size" then
         return A_Size_Attribute;
      elsif L = "small" then
         return A_Small_Attribute;
      elsif L = "storage_pool" then
         return A_Storage_Pool_Attribute;
      elsif L = "storage_size" then
         return A_Storage_Size_Attribute;
      elsif L = "succ" then
         return A_Succ_Attribute;
      elsif L = "tag" then
         return A_Tag_Attribute;
      elsif L = "terminated" then
         return A_Terminated_Attribute;
      elsif L = "truncation" then
         return A_Truncation_Attribute;
      elsif L = "unbiased_rounding" then
         return An_Unbiased_Rounding_Attribute;
      elsif L = "unchecked_access" then
         return An_Unchecked_Access_Attribute;
      elsif L = "val" then
         return A_Val_Attribute;
      elsif L = "valid" then
         return A_Valid_Attribute;
      elsif L = "value" then
         return A_Value_Attribute;
      elsif L = "version" then
         return A_Version_Attribute;
      elsif L = "wide_image" then
         return A_Wide_Image_Attribute;
      elsif L = "wide_value" then
         return A_Wide_Value_Attribute;
      elsif L = "wide_width" then
         return A_Wide_Width_Attribute;
      elsif L = "width" then
         return A_Width_Attribute;
      elsif L = "write" then
         return A_Write_Attribute;
      elsif L = "img"
        or else L = "unrestricted_access"
        or else L = "object_size"
        or else L = "value_size"
        or else L = "code_address"
        or else L = "bit"
        or else L = "bit_position"
        or else L = "max_alignment_for_allocation"
        or else L = "null_parameter"
        or else L = "passed_by_reference"
        or else L = "type_class"
        or else L = "fixed_value"
        or else L = "integer_value"
      then
         return An_Implementation_Defined_Attribute;
      else
         return An_Unknown_Attribute;
      end if;
   end Classify_Attribute;

   -- =========================================================================
   -- Defining Names, Pragmas, With/Use Clauses, Dotted Name Flattening
   -- =========================================================================

   function Make_Ident_Expr
     (P    : Parse_State;
      Text : Name_Id;
      Sp   : Source_Span) return Node_Id
   is
      N   : constant Node_Id := New_Node (P.Unit, An_Expression, Sp);
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Expr_Kind := An_Identifier;
      Rec.Name      := Text;
      Set_Node (N, Rec);
      return N;
   end Make_Ident_Expr;

   function Make_Ident_Expr (P : Parse_State; Tok : Token) return Node_Id is
   begin
      return Make_Ident_Expr (P, Tok.Text, Tok.Span);
   end Make_Ident_Expr;

   function Make_Op_Expr
     (P       : Parse_State;
      Op_Kind : Asis.Operator_Kinds;
      Op_Name : Name_Id;
      Sp      : Source_Span) return Node_Id
   is
      N   : constant Node_Id := New_Node (P.Unit, An_Expression, Sp);
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Expr_Kind := An_Operator_Symbol;
      Rec.Op_Kind   := Op_Kind;
      Rec.Name      := Op_Name;
      Set_Node (N, Rec);
      return N;
   end Make_Op_Expr;

   function Make_Op_Expr (P : Parse_State; Tok : Token) return Node_Id is
   begin
      return Make_Op_Expr
        (P, Classify_Operator (Name_Text (Tok.Text)), Tok.Text, Tok.Span);
   end Make_Op_Expr;

   function Make_Selected_Component
     (P        : Parse_State;
      Prefix   : Node_Id;
      Selector : Node_Id) return Node_Id
   is
      Start_Sp : Source_Span := Nil_Source_Span;
      End_Sp   : Source_Span := Nil_Source_Span;
      SC       : Node_Id;
      SC_Rec   : Node_Rec;
   begin
      if Node_Valid (Prefix) then
         Start_Sp := Get_Node (Prefix).Span;
      end if;
      if Node_Valid (Selector) then
         End_Sp := Get_Node (Selector).Span;
      end if;
      SC     := New_Node (P.Unit, An_Expression, Span_From (Start_Sp, End_Sp));
      SC_Rec := Get_Node (SC);
      SC_Rec.Expr_Kind := A_Selected_Component;
      if Node_Valid (Selector) then
         SC_Rec.Name := Get_Node (Selector).Name;
      end if;
      SC_Rec.C1 := Prefix;
      SC_Rec.C2 := Selector;
      Set_Node (SC, SC_Rec);
      Set_Parent (Prefix, SC);
      Set_Parent (Selector, SC);
      return SC;
   end Make_Selected_Component;

   function Parse_Dotted_Name
     (P        : Parse_State;
      Allow_Op : Boolean := False) return Node_Id
   is
      Res : Node_Id;
   begin
      if Allow_Op and then Cur_Kind (P) = Tok_String_Lit then
         Res := Make_Op_Expr (P, Cur (P));
         Advance (P);
         return Res;
      end if;

      if Cur_Kind (P) = Tok_Ident then
         Res := Make_Ident_Expr (P, Cur (P));
         Advance (P);
      else
         Error_Cur (P, "expected identifier in name, found " & Token_Kind_Image (Cur_Kind (P)));
         return Make_Ident_Expr (P, Intern ("<error>"), Cur (P).Span);
      end if;

      while Match (P, Tok_Dot) loop
         declare
            Sel_N : Node_Id;
         begin
            if Allow_Op and then Cur_Kind (P) = Tok_String_Lit then
               Sel_N := Make_Op_Expr (P, Cur (P));
               Advance (P);
               Res := Make_Selected_Component (P, Res, Sel_N);
               exit;
            elsif Cur_Kind (P) = Tok_Ident then
               Sel_N := Make_Ident_Expr (P, Cur (P));
               Advance (P);
            else
               Error_Cur (P, "expected selector after '.', found " & Token_Kind_Image (Cur_Kind (P)));
               Sel_N := Make_Ident_Expr (P, Intern ("<error>"), Cur (P).Span);
            end if;
            Res := Make_Selected_Component (P, Res, Sel_N);
         end;
      end loop;

      return Res;
   end Parse_Dotted_Name;

   function Parse_Defining_Identifier (P : Parse_State) return Node_Id is
      Tok : Token;
      N   : Node_Id;
      Rec : Node_Rec;
   begin
      if Cur_Kind (P) = Tok_Ident then
         Tok := Cur (P);
         Advance (P);
         P.Panic_Mode := False;
      else
         if not P.Panic_Mode then
            Error_Cur
              (P,
               "expected defining identifier, found " & Token_Kind_Image (Cur_Kind (P)));
            P.Panic_Mode := True;
         end if;
         Tok := (Kind => Tok_Ident, Span => Cur (P).Span, Text => Intern ("<error>"));
      end if;

      N := New_Node (P.Unit, A_Defining_Name, Tok.Span);
      Rec := Get_Node (N);
      Rec.Def_Name_Kind := A_Defining_Identifier;
      Rec.Name          := Tok.Text;
      Set_Node (N, Rec);
      return N;
   end Parse_Defining_Identifier;

   function Parse_Defining_Program_Unit_Name (P : Parse_State) return Node_Id is
      Parts : Token_Vecs.Vector;
      Tok   : Token;
   begin
      if Cur_Kind (P) = Tok_Ident then
         Tok := Cur (P);
         Advance (P);
         P.Panic_Mode := False;
      else
         if not P.Panic_Mode then
            Error_Cur
              (P,
               "expected program unit name, found " & Token_Kind_Image (Cur_Kind (P)));
            P.Panic_Mode := True;
         end if;
         Tok := (Kind => Tok_Ident, Span => Cur (P).Span, Text => Intern ("<error>"));
      end if;

      Token_Vecs.Append (Parts, Tok);

      while Match (P, Tok_Dot) loop
         if Cur_Kind (P) = Tok_Ident then
            Token_Vecs.Append (Parts, Cur (P));
            Advance (P);
         else
            Error_Cur
              (P,
               "expected identifier after '.' in program unit name, found "
               & Token_Kind_Image (Cur_Kind (P)));
            Token_Vecs.Append (Parts, (Kind => Tok_Ident, Span => Cur (P).Span, Text => Intern ("<error>")));
            exit;
         end if;
      end loop;

      if Natural (Token_Vecs.Length (Parts)) = 1 then
         declare
            N   : constant Node_Id := New_Node (P.Unit, A_Defining_Name, Tok.Span);
            Rec : Node_Rec := Get_Node (N);
         begin
            Rec.Def_Name_Kind := A_Defining_Identifier;
            Rec.Name          := Tok.Text;
            Set_Node (N, Rec);
            return N;
         end;
      end if;

      -- Build Defining_Prefix (C1) from Parts (1 .. Last - 1)
      declare
         Count   : constant Positive := Positive (Token_Vecs.Length (Parts));
         Prefix  : Node_Id := Make_Ident_Expr (P, Token_Vecs.Element (Parts, 1));
         Last_T  : constant Token := Token_Vecs.Element (Parts, Count);
         Def_Sel : constant Node_Id := New_Node (P.Unit, A_Defining_Name, Last_T.Span);
         Sel_Rec : Node_Rec := Get_Node (Def_Sel);
         Exp     : constant Node_Id :=
           New_Node (P.Unit, A_Defining_Name, Span_From (Token_Vecs.Element (Parts, 1).Span, Last_T.Span));
         Exp_Rec : Node_Rec := Get_Node (Exp);
      begin
         for I in 2 .. Count - 1 loop
            Prefix := Make_Selected_Component
              (P, Prefix, Make_Ident_Expr (P, Token_Vecs.Element (Parts, I)));
         end loop;

         Sel_Rec.Def_Name_Kind := A_Defining_Identifier;
         Sel_Rec.Name          := Last_T.Text;
         Set_Node (Def_Sel, Sel_Rec);

         Exp_Rec.Def_Name_Kind := A_Defining_Expanded_Name;
         Exp_Rec.Name          := Last_T.Text;
         Exp_Rec.C1            := Prefix;
         Exp_Rec.C2            := Def_Sel;
         Set_Node (Exp, Exp_Rec);
         Set_Parent (Prefix, Exp);
         Set_Parent (Def_Sel, Exp);
         return Exp;
      end;
   end Parse_Defining_Program_Unit_Name;

   function Parse_Defining_Designator (P : Parse_State) return Node_Id is
   begin
      if Cur_Kind (P) = Tok_String_Lit then
         declare
            Tok : constant Token := Cur (P);
            Op  : constant Operator_Kinds := Classify_Operator (Name_Text (Tok.Text));
            N   : constant Node_Id := New_Node (P.Unit, A_Defining_Name, Tok.Span);
            Rec : Node_Rec := Get_Node (N);
         begin
            Advance (P);
            P.Panic_Mode := False;
            if Op = Not_An_Operator then
               Error_Span (P, Tok.Span, "invalid operator symbol: " & Name_Text (Tok.Text));
            end if;
            Rec.Def_Name_Kind := A_Defining_Operator_Symbol;
            Rec.Op_Kind       := Op;
            Rec.Name          := Tok.Text;
            Set_Node (N, Rec);
            return N;
         end;
      else
         return Parse_Defining_Program_Unit_Name (P);
      end if;
   end Parse_Defining_Designator;

   function Parse_Pragma_Args (P : Parse_State) return Node_Vecs.Vector is
      Args : Node_Vecs.Vector;
   begin
      Expect (P, Tok_LParen, "in pragma argument list");
      if Cur_Kind (P) /= Tok_RParen and then Cur_Kind (P) /= Tok_EOF then
         loop
            declare
               Arg_Start : constant Source_Span := Cur (P).Span;
               Formal    : Node_Id := Nil_Node_Id;
               Actual    : Node_Id;
               Assoc     : Node_Id;
               Assoc_Rec : Node_Rec;
            begin
               if Cur_Kind (P) = Tok_Ident and then Peek_Kind (P, 1) = Tok_Arrow then
                  Formal := Make_Ident_Expr (P, Cur (P));
                  Advance (P); -- identifier
                  Advance (P); -- =>
               end if;

               Actual := A95_Parser.Exprs.Parse_Expression (P);

               Assoc := New_Node (P.Unit, An_Association, Span_From (Arg_Start, Prev_Span (P)));
               Assoc_Rec := Get_Node (Assoc);
               Assoc_Rec.Assoc_Kind := A_Pragma_Argument_Association;
               Assoc_Rec.C1         := Formal;
               Assoc_Rec.C2         := Actual;
               Set_Node (Assoc, Assoc_Rec);
               Set_Parent (Formal, Assoc);
               Set_Parent (Actual, Assoc);
               Node_Vecs.Append (Args, Assoc);
            end;
            exit when not Match (P, Tok_Comma);
         end loop;
      end if;
      Expect (P, Tok_RParen, "closing pragma argument list");
      return Args;
   end Parse_Pragma_Args;

   function Parse_Pragma (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
      Id_Tok  : Token;
      Args    : Node_Vecs.Vector;
      N       : Node_Id;
      Rec     : Node_Rec;
   begin
      Expect (P, Tok_Pragma);
      if Cur_Kind (P) = Tok_Ident then
         Id_Tok := Cur (P);
         Advance (P);
      else
         Error_Cur (P, "expected pragma identifier, found " & Token_Kind_Image (Cur_Kind (P)));
         Id_Tok := (Kind => Tok_Ident, Span => Cur (P).Span, Text => Intern ("<unknown>"));
      end if;

      if Cur_Kind (P) = Tok_LParen then
         Args := Parse_Pragma_Args (P);
      end if;

      Expect (P, Tok_Semicolon, "after pragma");

      N := New_Node (P.Unit, A_Pragma, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Name        := Id_Tok.Text;
      Rec.Pragma_Kind := Classify_Pragma (Name_Text (Id_Tok.Text));
      Rec.L1          := Make_List (Args, N);
      Set_Node (N, Rec);
      return N;
   end Parse_Pragma;

   function Parse_Use_Clause (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
      Is_Type : Boolean := False;
      Names   : Node_Vecs.Vector;
      N       : Node_Id;
      Rec     : Node_Rec;
   begin
      Expect (P, Tok_Use);
      Is_Type := Match (P, Tok_Type);

      loop
         if Is_Type then
            Node_Vecs.Append (Names, A95_Parser.Exprs.Parse_Subtype_Mark (P));
         else
            Node_Vecs.Append (Names, Parse_Dotted_Name (P));
         end if;
         exit when not Match (P, Tok_Comma);
      end loop;

      Expect (P, Tok_Semicolon, "after use clause");

      N := New_Node (P.Unit, A_Clause, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      if Is_Type then
         Rec.Clause_Kind := A_Use_Type_Clause;
      else
         Rec.Clause_Kind := A_Use_Package_Clause;
      end if;
      Rec.L1          := Make_List (Names, N);
      Set_Node (N, Rec);
      return N;
   end Parse_Use_Clause;

   function Parse_With_Clause (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
      Names   : Node_Vecs.Vector;
      N       : Node_Id;
      Rec     : Node_Rec;
   begin
      Expect (P, Tok_With);

      loop
         Node_Vecs.Append (Names, Parse_Dotted_Name (P));
         exit when not Match (P, Tok_Comma);
      end loop;

      Expect (P, Tok_Semicolon, "after with clause");

      N := New_Node (P.Unit, A_Clause, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Clause_Kind := A_With_Clause;
      Rec.L1          := Make_List (Names, N);
      Set_Node (N, Rec);
      return N;
   end Parse_With_Clause;

   function Dotted_Name_Of (N : Node_Id) return String is
   begin
      if not Node_Valid (N) then
         return "";
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         case Rec.Elem_Kind is
            when A_Defining_Name =>
               if Rec.Def_Name_Kind = A_Defining_Expanded_Name then
                  declare
                     Pref : constant String := Dotted_Name_Of (Rec.C1);
                     Sel  : constant String := Name_Text (Rec.Name);
                  begin
                     if Pref'Length > 0 then
                        return Pref & "." & Sel;
                     else
                        return Sel;
                     end if;
                  end;
               else
                  return Name_Text (Rec.Name);
               end if;

            when An_Expression =>
               case Rec.Expr_Kind is
                  when A_Selected_Component =>
                     return Dotted_Name_Of (Rec.C1) & "." & Dotted_Name_Of (Rec.C2);
                  when An_Attribute_Reference =>
                     return Dotted_Name_Of (Rec.C1) & "'" & Dotted_Name_Of (Rec.C2);
                  when An_Identifier | An_Operator_Symbol
                     | A_Character_Literal | An_Enumeration_Literal =>
                     return Name_Text (Rec.Name);
                  when others =>
                     return Name_Text (Rec.Name);
               end case;

            when A_Declaration =>
               if List_Length (Rec.L1) >= 1 then
                  return Dotted_Name_Of (List_Item (Rec.L1, 1));
               else
                  return Name_Text (Rec.Name);
               end if;

            when others =>
               return Name_Text (Rec.Name);
         end case;
      end;
   end Dotted_Name_Of;

   -- =========================================================================
   -- Compilation Unit Classification & Top-Level Parsing
   -- =========================================================================

   function Classify_Unit_Kind
     (Decl_Node  : Node_Id;
      Is_Subunit : Boolean) return Unit_Kinds
   is
   begin
      if not Node_Valid (Decl_Node) then
         return An_Unknown_Unit;
      end if;

      declare
         DK : constant Declaration_Kinds := Get_Node (Decl_Node).Decl_Kind;
      begin
         if Is_Subunit then
            case DK is
               when A_Procedure_Body_Declaration => return A_Procedure_Body_Subunit;
               when A_Function_Body_Declaration  => return A_Function_Body_Subunit;
               when A_Package_Body_Declaration   => return A_Package_Body_Subunit;
               when A_Task_Body_Declaration      => return A_Task_Body_Subunit;
               when A_Protected_Body_Declaration => return A_Protected_Body_Subunit;
               when others                       => return An_Unknown_Unit;
            end case;
         else
            case DK is
               when A_Procedure_Declaration                 => return A_Procedure;
               when A_Function_Declaration                  => return A_Function;
               when A_Package_Declaration                   => return A_Package;
               when A_Generic_Procedure_Declaration         => return A_Generic_Procedure;
               when A_Generic_Function_Declaration          => return A_Generic_Function;
               when A_Generic_Package_Declaration           => return A_Generic_Package;
               when A_Procedure_Instantiation               => return A_Procedure_Instance;
               when A_Function_Instantiation                => return A_Function_Instance;
               when A_Package_Instantiation                 => return A_Package_Instance;
               when A_Procedure_Renaming_Declaration        => return A_Procedure_Renaming;
               when A_Function_Renaming_Declaration         => return A_Function_Renaming;
               when A_Package_Renaming_Declaration          => return A_Package_Renaming;
               when A_Generic_Procedure_Renaming_Declaration => return A_Generic_Procedure_Renaming;
               when A_Generic_Function_Renaming_Declaration => return A_Generic_Function_Renaming;
               when A_Generic_Package_Renaming_Declaration  => return A_Generic_Package_Renaming;
               when A_Procedure_Body_Declaration            => return A_Procedure_Body;
               when A_Function_Body_Declaration             => return A_Function_Body;
               when A_Package_Body_Declaration              => return A_Package_Body;
               when others                                  => return An_Unknown_Unit;
            end case;
         end if;
      end;
   end Classify_Unit_Kind;

   function Should_Attach_Trailing_Pragma (P : Parse_State) return Boolean is
      Off   : Natural := 1;
      Depth : Natural := 0;
      PK    : Pragma_Kinds := Not_A_Pragma;
   begin
      if Cur_Kind (P) /= Tok_Pragma then
         return False;
      end if;

      if Peek_Kind (P, 1) = Tok_Ident then
         PK := Classify_Pragma (Name_Text (Peek (P, 1).Text));
      end if;

      -- Scan to the semicolon terminating this pragma
      loop
         declare
            K : constant Token_Kind := Peek_Kind (P, Off);
         begin
            exit when K = Tok_EOF;
            if K = Tok_LParen then
               Depth := Depth + 1;
            elsif K = Tok_RParen and then Depth > 0 then
               Depth := Depth - 1;
            elsif K = Tok_Semicolon and then Depth = 0 then
               Off := Off + 1;
               exit;
            end if;
            Off := Off + 1;
         end;
      end loop;

      -- If EOF follows, all trailing pragmas belong to this unit
      if Peek_Kind (P, Off) = Tok_EOF then
         return True;
      end if;

      -- Program unit pragmas apply to the immediately preceding library unit
      case PK is
         when A_Pure_Pragma
            | A_Preelaborate_Pragma
            | An_Elaborate_Body_Pragma
            | A_Remote_Call_Interface_Pragma
            | A_Remote_Types_Pragma
            | A_Shared_Passive_Pragma
            | An_All_Calls_Remote_Pragma
            | An_Inline_Pragma
            | An_Import_Pragma
            | An_Export_Pragma
            | A_Convention_Pragma
            | A_Linker_Options_Pragma =>
            return True;
         when others =>
            -- If a `with` or `use` follows, leave this pragma for the next unit's context clause
            if (Peek_Kind (P, Off) = Tok_With or else Peek_Kind (P, Off) = Tok_Use) then
               return False;
            end if;
            return True;
      end case;
   end Should_Attach_Trailing_Pragma;

   procedure Scan_Pragmas_For_Flags
     (Slice : List_Slice;
      Rec   : in out Unit_Rec)
   is
      Len : constant Natural := List_Length (Slice);
   begin
      for I in 1 .. Len loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) then
               declare
                  NR : constant Node_Rec := Get_Node (Item);
               begin
                  if NR.Elem_Kind = A_Pragma then
                     case NR.Pragma_Kind is
                        when A_Pure_Pragma            => Rec.Is_Pure := True;
                        when A_Preelaborate_Pragma    => Rec.Is_Preelaborate := True;
                        when An_Elaborate_Body_Pragma => Rec.Has_Elab_Body := True;
                        when others                   => null;
                     end case;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Scan_Pragmas_For_Flags;

   -- Check whether a pragma Import in Slice (from Start_Index onward)
   -- completes the entity whose lower-cased local name is Lower_Name (RM B.1(38)).
   function Is_Imported_In_Slice
     (Slice       : List_Slice;
      Start_Index : Positive;
      Lower_Name  : String) return Boolean
   is
      Len : constant Natural := List_Length (Slice);
   begin
      for I in Start_Index .. Len loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) then
               declare
                  NR : constant Node_Rec := Get_Node (Item);
               begin
                  if NR.Elem_Kind = A_Pragma
                    and then NR.Pragma_Kind = An_Import_Pragma
                  then
                     declare
                        Arg_Count : constant Natural := List_Length (NR.L1);
                        Ent_Node  : Node_Id := Nil_Node_Id;
                     begin
                        for J in 1 .. Arg_Count loop
                           declare
                              A_Node : constant Node_Id := List_Item (NR.L1, J);
                           begin
                              if Node_Valid (A_Node) then
                                 declare
                                    AR : constant Node_Rec := Get_Node (A_Node);
                                 begin
                                    if Node_Valid (AR.C1)
                                      and then To_Lower (Name_Text (Get_Node (AR.C1).Name)) = "entity"
                                    then
                                       Ent_Node := AR.C2;
                                       exit;
                                    elsif J = 2 and then not Node_Valid (AR.C1) then
                                       Ent_Node := AR.C2;
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;

                        if Node_Valid (Ent_Node)
                          and then To_Lower (Dotted_Name_Of (Ent_Node)) = Lower_Name
                        then
                           return True;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;
      return False;
   end Is_Imported_In_Slice;

   -- Check whether an incomplete type declaration with lower-cased name Lower_Name
   -- is completed by a full type declaration in Slice from Start_Index onward.
   function Is_Type_Completed_In_Slice
     (Slice       : List_Slice;
      Start_Index : Positive;
      Lower_Name  : String) return Boolean
   is
      Len : constant Natural := List_Length (Slice);
   begin
      for I in Start_Index .. Len loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) then
               declare
                  NR : constant Node_Rec := Get_Node (Item);
               begin
                  if NR.Elem_Kind = A_Declaration
                    and then NR.Decl_Kind in A_Full_Type_Declaration
                    and then To_Lower (Dotted_Name_Of (Item)) = Lower_Name
                  then
                     return True;
                  end if;
               end;
            end if;
         end;
      end loop;
      return False;
   end Is_Type_Completed_In_Slice;

   -- RM 7.2(4) / ASIS 10.23: Determine whether a package_declaration or
   -- generic_package_declaration contains any declarative item requiring
   -- completion in a package body (recursively checking nested packages).
   function Package_Spec_Requires_Body (Pkg_Node : Node_Id) return Boolean is
      function Scan_Part
        (Part      : List_Slice;
         Tail_Part : List_Slice) return Boolean
      is
         Len : constant Natural := List_Length (Part);
      begin
         for I in 1 .. Len loop
            declare
               Item : constant Node_Id := List_Item (Part, I);
            begin
               if Node_Valid (Item) then
                  declare
                     NR : constant Node_Rec := Get_Node (Item);
                  begin
                     if NR.Elem_Kind = A_Pragma then
                        if NR.Pragma_Kind = An_Elaborate_Body_Pragma then
                           return True;
                        end if;
                     elsif NR.Elem_Kind = A_Declaration then
                        case NR.Decl_Kind is
                           when A_Procedure_Declaration | A_Function_Declaration =>
                              if not NR.Is_Abstract then
                                 declare
                                    Subp_Name : constant String :=
                                      To_Lower (Dotted_Name_Of (Item));
                                 begin
                                    if not Is_Imported_In_Slice (Part, I + 1, Subp_Name)
                                      and then not Is_Imported_In_Slice (Tail_Part, 1, Subp_Name)
                                    then
                                       return True;
                                    end if;
                                 end;
                              end if;

                           when A_Task_Type_Declaration
                              | A_Single_Task_Declaration
                              | A_Protected_Type_Declaration
                              | A_Single_Protected_Declaration
                              | A_Generic_Procedure_Declaration
                              | A_Generic_Function_Declaration
                           =>
                              return True;

                           when An_Incomplete_Type_Declaration =>
                              declare
                                 Type_Name : constant String :=
                                   To_Lower (Dotted_Name_Of (Item));
                              begin
                                 if not Is_Type_Completed_In_Slice (Part, I + 1, Type_Name)
                                   and then not Is_Type_Completed_In_Slice (Tail_Part, 1, Type_Name)
                                 then
                                    return True;
                                 end if;
                              end;

                           when A_Package_Declaration | A_Generic_Package_Declaration =>
                              if Package_Spec_Requires_Body (Item) then
                                 return True;
                              end if;

                           when others =>
                              null;
                        end case;
                     end if;
                  end;
               end if;
            end;
         end loop;
         return False;
      end Scan_Part;
   begin
      if not Node_Valid (Pkg_Node) then
         return False;
      end if;

      declare
         PR : constant Node_Rec := Get_Node (Pkg_Node);
      begin
         if PR.Elem_Kind /= A_Declaration
           or else (PR.Decl_Kind /= A_Package_Declaration and then PR.Decl_Kind /= A_Generic_Package_Declaration)
         then
            return False;
         end if;

         return Scan_Part (PR.L2, PR.L3)
           or else Scan_Part (PR.L3, Empty_Slice);
      end;
   end Package_Spec_Requires_Body;

   procedure Parse_Token_Stream
     (Ctx         : Context_Id;
      Source_File : String;
      Origin      : Asis.Unit_Origins;
      TS          : Token_Stream;
      Units       : out Asis.Store.Unit_Vecs.Vector;
      Diags       : in out A95_Diag.Diag_Bag)
   is
      Local_Diags : aliased A95_Diag.Diag_Bag := Diags;
      P           : constant Parse_State := new Parse_State_Rec;
   begin
      Asis.Store.Unit_Vecs.Clear (Units);

      P.Ctx        := Ctx;
      P.Unit       := Nil_Unit_Id;
      P.Origin     := Origin;
      P.TS         := TS;
      P.Pos        := 1;
      P.Diags      := Local_Diags'Unchecked_Access;
      P.Panic_Mode := False;

      while Cur_Kind (P) /= Tok_EOF loop
         declare
            Start_Pos    : constant Positive := P.Pos;
            U            : constant Unit_Id :=
              New_Unit
                (Ctx         => Ctx,
                 Full_Name   => "",
                 Kind        => Not_A_Unit,
                 Class       => Not_A_Class,
                 Origin      => Origin,
                 Source_File => Source_File);
            First_N      : constant Node_Id := Node_Id (Node_Count + 1);
            Ctx_Clauses  : Node_Vecs.Vector;
            Comp_Pragmas : Node_Vecs.Vector;
            Is_Subunit   : Boolean := False;
            Is_Private   : Boolean := False;
            Sep_Parent   : Unbounded_String := Null_Unbounded_String;
            Decl_Node    : Node_Id := Nil_Node_Id;
            URec         : Unit_Rec;
         begin
            P.Unit := U;
            P.Panic_Mode := False;

            -- 1. Parse context_clause: {with_clause | use_clause | pragma}
            while (Cur_Kind (P) = Tok_With or else Cur_Kind (P) = Tok_Use or else Cur_Kind (P) = Tok_Pragma) loop
               case Cur_Kind (P) is
                  when Tok_With   => Node_Vecs.Append (Ctx_Clauses, Parse_With_Clause (P));
                  when Tok_Use    => Node_Vecs.Append (Ctx_Clauses, Parse_Use_Clause (P));
                  when Tok_Pragma => Node_Vecs.Append (Ctx_Clauses, Parse_Pragma (P));
                  when others     => exit;
               end case;
            end loop;

            -- Configuration compilation (only pragmas / comments, no compilation unit)
            if Cur_Kind (P) = Tok_EOF then
               URec := Get_Unit (U);
               URec.Kind           := A_Configuration_Compilation;
               URec.Class          := Not_A_Class;
               URec.Origin         := Origin;
               URec.Full_Name      := Null_Unbounded_String;
               URec.Unique_Name    := To_Unbounded_String ("<configuration>:" & Unit_Id'Image (U));
               URec.Exists         := True;
               URec.Time_Of_Update := Ada.Calendar.Clock;
               URec.Comp_Pragmas   := Make_List (Ctx_Clauses, Nil_Node_Id);
               URec.Source_Lines   := P.TS.Lines;
               if Node_Count >= Natural (First_N) then
                  URec.First_Node := First_N;
                  URec.Last_Node  := Node_Id (Node_Count);
               end if;
               Set_Unit (U, URec);
               Asis.Store.Unit_Vecs.Append (Units, U);
               exit;
            end if;

            -- 2. Parse library_item or subunit
            if Cur_Kind (P) = Tok_Separate then
               Is_Subunit := True;
               A95_Parser.Decls.Parse_Subunit (P, Sep_Parent, Decl_Node);
            else
               Is_Private := Match (P, Tok_Private);
               Decl_Node := A95_Parser.Decls.Parse_Library_Item (P, Is_Private);
            end if;

            -- 3. Parse trailing compilation pragmas
            while Cur_Kind (P) = Tok_Pragma loop
               if Should_Attach_Trailing_Pragma (P) then
                  Node_Vecs.Append (Comp_Pragmas, Parse_Pragma (P));
               else
                  exit;
               end if;
            end loop;

            -- Populate Unit_Rec metadata
            URec := Get_Unit (U);
            URec.Kind            := Classify_Unit_Kind (Decl_Node, Is_Subunit);
            URec.Origin          := Origin;
            URec.Exists          := True;
            URec.Time_Of_Update  := Ada.Calendar.Clock;
            URec.Context_Clauses := Make_List (Ctx_Clauses, Nil_Node_Id);
            URec.Unit_Decl       := Decl_Node;
            URec.Comp_Pragmas    := Make_List (Comp_Pragmas, Nil_Node_Id);
            URec.Separate_Parent := Sep_Parent;
            URec.Is_Private_Unit := Is_Private;
            URec.Source_Lines    := P.TS.Lines;

            declare
               Unit_Simple_Name : constant String := Dotted_Name_Of (Decl_Node);
               Full_U           : Unbounded_String;
            begin
               if Is_Subunit and then Length (Sep_Parent) > 0 then
                  Full_U := To_Unbounded_String
                    (To_String (Sep_Parent) & "." & Unit_Simple_Name);
               else
                  Full_U := To_Unbounded_String (Unit_Simple_Name);
               end if;
               declare
                  Full_Str : constant String := To_String (Full_U);
               begin
                  URec.Full_Name   := Full_U;
                  URec.Unique_Name :=
                    To_Unbounded_String (To_Lower (Full_Str) & ":" & Unit_Kinds'Image (URec.Kind));

                  -- Classify Unit_Classes per RM 10.1.1 / 10.1.3 / 10.1.4(4)
                  if Is_Subunit then
                     URec.Class := A_Separate_Body;
                  elsif URec.Kind in A_Library_Unit_Body then
                     declare
                        Spec_U : constant Unit_Id :=
                          Find_Unit (Ctx, Full_Str, Want_Body => False);
                     begin
                        if Unit_Valid (Spec_U) and then Spec_U /= U then
                           if Get_Unit (Spec_U).Is_Private_Unit then
                              URec.Class := A_Private_Body;
                              URec.Is_Private_Unit := True;
                           else
                              URec.Class := A_Public_Body;
                           end if;
                        elsif URec.Kind in A_Subprogram_Body then
                           URec.Class := A_Public_Declaration_And_Body;
                        else
                           URec.Class := A_Public_Body;
                        end if;
                     end;
                  elsif URec.Kind = An_Unknown_Unit or else URec.Kind = Not_A_Unit then
                     URec.Class := Not_A_Class;
                  elsif Is_Private then
                     URec.Class := A_Private_Declaration;
                  else
                     URec.Class := A_Public_Declaration;
                  end if;
               end;
            end;

            -- Main subprogram eligibility (RM 10.2(29): parameterless library procedure)
            if not Is_Subunit
              and then not Is_Private
              and then Node_Valid (Decl_Node)
              and then (URec.Kind = A_Procedure_Body or else URec.Kind = A_Procedure or else URec.Kind = A_Procedure_Instance)
              and then List_Length (Get_Node (Decl_Node).L2) = 0
            then
               URec.Can_Be_Main := True;
            else
               URec.Can_Be_Main := False;
            end if;

            -- Scan pragmas for Pure / Preelaborate / Elaborate_Body flags
            Scan_Pragmas_For_Flags (URec.Context_Clauses, URec);
            Scan_Pragmas_For_Flags (URec.Comp_Pragmas, URec);
            if Node_Valid (Decl_Node)
              and then (Get_Node (Decl_Node).Decl_Kind = A_Package_Declaration or else Get_Node (Decl_Node).Decl_Kind = A_Generic_Package_Declaration)
            then
               Scan_Pragmas_For_Flags (Get_Node (Decl_Node).L2, URec);
            end if;

            -- RM 7.2(4) & ASIS 10.23: Is_Body_Required is True ONLY for library
            -- package / generic package declarations that require a body.
            if (URec.Kind = A_Package or else URec.Kind = A_Generic_Package) then
               URec.Is_Body_Req :=
                 URec.Has_Elab_Body or else Package_Spec_Requires_Body (Decl_Node);
            else
               URec.Is_Body_Req := False;
            end if;

            if Node_Count >= Natural (First_N) then
               URec.First_Node := First_N;
               URec.Last_Node  := Node_Id (Node_Count);
            end if;

            Set_Unit (U, URec);
            Asis.Store.Unit_Vecs.Append (Units, U);

            -- Guarantee forward progress on severely malformed input
            if P.Pos = Start_Pos and then Cur_Kind (P) /= Tok_EOF then
               Error_Cur (P, "unexpected token at compilation unit level: "
                          & Token_Kind_Image (Cur_Kind (P)));
               Advance (P);
            end if;
         end;
      end loop;

      Diags := Local_Diags;
   end Parse_Token_Stream;

   procedure Parse_Source
     (Ctx         : Context_Id;
      Source_File : String;
      Content     : String;
      Origin      : Asis.Unit_Origins := Asis.An_Application_Unit;
      Units       : out Asis.Store.Unit_Vecs.Vector;
      Diags       : in out A95_Diag.Diag_Bag)
   is
      TS : Token_Stream;
   begin
      Lex_String (Source_File, Content, TS, Diags);
      Parse_Token_Stream (Ctx, Source_File, Origin, TS, Units, Diags);
   end Parse_Source;

   procedure Parse_File
     (Ctx         : Context_Id;
      Source_File : String;
      Origin      : Asis.Unit_Origins := Asis.An_Application_Unit;
      Units       : out Asis.Store.Unit_Vecs.Vector;
      Diags       : in out A95_Diag.Diag_Bag)
   is
      TS : Token_Stream;
   begin
      Lex_File (Source_File, TS, Diags);
      Parse_Token_Stream (Ctx, Source_File, Origin, TS, Units, Diags);
   end Parse_File;

end A95_Parser;
