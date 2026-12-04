-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 declarations, types, subtypes, packages, subprograms, tasks,
-- protected units, and generic declarations parser.

with A95_Parser.Exprs;
with A95_Parser.Stmts;

with A95_Containers;

package body A95_Parser.Decls is

   use Asis;
   use Asis.Store;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Make_Trait
     (Is_Abstract : Boolean := False;
      Is_Limited  : Boolean := False;
      Is_Private  : Boolean := False) return Trait_Kinds
   is
   begin
      if Is_Abstract then
         if Is_Limited then
            if Is_Private then
               return An_Abstract_Limited_Private_Trait;
            else
               return An_Abstract_Limited_Trait;
            end if;
         else
            if Is_Private then
               return An_Abstract_Private_Trait;
            else
               return An_Abstract_Trait;
            end if;
         end if;
      else
         if Is_Limited then
            if Is_Private then
               return A_Limited_Private_Trait;
            else
               return A_Limited_Trait;
            end if;
         else
            if Is_Private then
               return A_Private_Trait;
            else
               return An_Ordinary_Trait;
            end if;
         end if;
      end if;
   end Make_Trait;

   procedure Check_Optional_End_Name
     (P         : Parse_State;
      Def_Name  : Node_Id;
      Construct : String;
      Allow_Op  : Boolean := False)
   is
      Start_Sp : constant Source_Span := Cur (P).Span;
      End_Name : Unbounded_String := Null_Unbounded_String;
      Has_Name : Boolean := False;
   begin
      if Cur_Kind (P) = Tok_String_Lit then
         if Allow_Op then
            End_Name := To_Unbounded_String (Name_Text (Cur (P).Text));
            Has_Name := True;
            Advance (P);
         else
            Error_Span
              (P,
               Start_Sp,
               "operator symbol cannot be used as end name of " & Construct);
            Advance (P);
            return;
         end if;
      elsif Cur_Kind (P) = Tok_Ident then
         End_Name := To_Unbounded_String (Name_Text (Cur (P).Text));
         Has_Name := True;
         Advance (P);
         while Match (P, Tok_Dot) loop
            if Cur_Kind (P) = Tok_Ident then
               Append (End_Name, "." & Name_Text (Cur (P).Text));
               Advance (P);
            elsif Allow_Op and then Cur_Kind (P) = Tok_String_Lit then
               Append (End_Name, "." & Name_Text (Cur (P).Text));
               Advance (P);
               exit;
            else
               Error_Cur
                 (P,
                  "expected identifier after '.' in end name of " & Construct);
               exit;
            end if;
         end loop;
      end if;

      if not Has_Name then
         return;
      end if;

      declare
         Expected : constant String := Dotted_Name_Of (Def_Name);
         Actual   : constant String := To_String (End_Name);
      begin
         if Expected'Length > 0
           and then Expected /= "<error>"
           and then To_Lower (Actual) /= To_Lower (Expected)
         then
            Error_Span
              (P,
               Span_From (Start_Sp, Prev_Span (P)),
               "end designator '" & Actual
               & "' does not match " & Construct
               & " name '" & Expected & "'");
         end if;
      end;
   end Check_Optional_End_Name;

   function Parse_Defining_Identifier_List (P : Parse_State) return Node_Vecs.Vector is
      Names : Node_Vecs.Vector;
   begin
      loop
         Node_Vecs.Append (Names, Parse_Defining_Identifier (P));
         exit when not Match (P, Tok_Comma);
      end loop;
      return Names;
   end Parse_Defining_Identifier_List;

   function Expr_Looks_Real (N : Node_Id) return Boolean is
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind = An_Expression and then Rec.Expr_Kind = A_Real_Literal then
            return True;
         end if;
         if Expr_Looks_Real (Rec.C1)
           or else Expr_Looks_Real (Rec.C2)
           or else Expr_Looks_Real (Rec.C3)
         then
            return True;
         end if;
         for I in 1 .. List_Length (Rec.L1) loop
            if Expr_Looks_Real (List_Item (Rec.L1, I)) then
               return True;
            end if;
         end loop;
         return False;
      end;
   end Expr_Looks_Real;

   procedure Adjust_Unary_Operator
     (Def_Name : Node_Id;
      Params   : Node_Vecs.Vector)
   is
      Total_Params : Natural := 0;
   begin
      if not Node_Valid (Def_Name) then
         return;
      end if;
      for I in 1 .. Natural (Node_Vecs.Length (Params)) loop
         declare
            PN : constant Node_Id := Node_Vecs.Element (Params, I);
         begin
            if Node_Valid (PN) then
               Total_Params := Total_Params + List_Length (Get_Node (PN).L1);
            end if;
         end;
      end loop;

      if Total_Params = 1 then
         declare
            Rec : Node_Rec := Get_Node (Def_Name);
         begin
            if Rec.Elem_Kind = A_Defining_Name
              and then Rec.Def_Name_Kind = A_Defining_Operator_Symbol
            then
               if Rec.Op_Kind = A_Plus_Operator then
                  Rec.Op_Kind := A_Unary_Plus_Operator;
                  Set_Node (Def_Name, Rec);
               elsif Rec.Op_Kind = A_Minus_Operator then
                  Rec.Op_Kind := A_Unary_Minus_Operator;
                  Set_Node (Def_Name, Rec);
               end if;
            end if;
         end;
      end if;
   end Adjust_Unary_Operator;

   -- Look ahead inside (...) starting at Cur = Tok_LParen to see if there is
   -- a top-level Target token (e.g. Tok_Colon for parameter_profile vs entry
   -- family, or Tok_Box for unconstrained vs constrained array).
   function Paren_Has_Top_Level
     (P      : Parse_State;
      Target : Token_Kind) return Boolean
   is
      Off   : Natural := 1;
      Depth : Natural := 0;
   begin
      if Cur_Kind (P) /= Tok_LParen then
         return False;
      end if;
      loop
         declare
            K : constant Token_Kind := Peek_Kind (P, Off);
         begin
            exit when K = Tok_EOF;
            if K = Tok_LParen then
               Depth := Depth + 1;
            elsif K = Tok_RParen then
               exit when Depth = 0;
               Depth := Depth - 1;
            elsif K = Target and then Depth = 0 then
               return True;
            end if;
            Off := Off + 1;
         end;
      end loop;
      return False;
   end Paren_Has_Top_Level;

   -- Look ahead inside (...) starting at Cur = Tok_LParen to classify
   -- index_constraint vs discriminant_constraint.
   function Looks_Like_Index_Constraint (P : Parse_State) return Boolean is
      Off          : Natural := 1;
      Depth        : Natural := 0;
      Has_Range    : Boolean := False;
      Has_Disc_Tok : Boolean := False;
      Has_Expr_Tok : Boolean := False;
   begin
      if Cur_Kind (P) /= Tok_LParen then
         return False;
      end if;

      loop
         declare
            K : constant Token_Kind := Peek_Kind (P, Off);
         begin
            exit when K = Tok_EOF;
            if K = Tok_LParen then
               Depth := Depth + 1;
               if Depth = 1 then
                  Has_Expr_Tok := True;
               end if;
            elsif K = Tok_RParen then
               exit when Depth = 0;
               Depth := Depth - 1;
            elsif Depth = 0 then
               case K is
                  when Tok_Dot_Dot | Tok_Range =>
                     Has_Range := True;
                  when Tok_Tick =>
                     if Peek_Kind (P, Off + 1) = Tok_Range
                       or else (Peek_Kind (P, Off + 1) = Tok_Ident
                                and then To_Lower (Name_Text (Peek (P, Off + 1).Text)) = "range")
                     then
                        Has_Range := True;
                     elsif Peek_Kind (P, Off + 1) = Tok_Ident
                       and then (To_Lower (Name_Text (Peek (P, Off + 1).Text)) = "base"
                                 or else To_Lower (Name_Text (Peek (P, Off + 1).Text)) = "class")
                     then
                        -- Subtype mark attributes ('Base, 'Class) are not value expressions
                        null;
                     else
                        -- Any other attribute reference ('First, 'Last, 'Length, 'Access, etc.)
                        -- or qualified expression is a value expression, not a subtype mark
                        Has_Expr_Tok := True;
                     end if;
                  when Tok_Arrow | Tok_Bar | Tok_In =>
                     Has_Disc_Tok := True;
                  when Tok_Int_Lit | Tok_Real_Lit | Tok_Char_Lit | Tok_String_Lit
                     | Tok_Null | Tok_All | Tok_Plus | Tok_Minus | Tok_Star | Tok_Slash
                     | Tok_Mod | Tok_Rem | Tok_Star_Star | Tok_Ampersand
                     | Tok_And | Tok_Or | Tok_Xor | Tok_Not | Tok_Abs
                     | Tok_EQ | Tok_NE | Tok_LT | Tok_LE | Tok_GT | Tok_GE
                     | Tok_New =>
                     Has_Expr_Tok := True;
                  when others =>
                     null;
               end case;
            end if;
            Off := Off + 1;
         end;
      end loop;

      if Has_Disc_Tok then
         return False;
      elsif Has_Range then
         return True;
      elsif Has_Expr_Tok then
         return False;
      else
         -- Plain subtype mark list such as Arr (Index_Subtype)
         return True;
      end if;
   end Looks_Like_Index_Constraint;

   -- Check if the current discriminant association has `selector {| selector} =>`
   function Disc_Assoc_Has_Arrow (P : Parse_State) return Boolean is
      Off   : Natural := 0;
      Depth : Natural := 0;
   begin
      loop
         declare
            K : constant Token_Kind := Peek_Kind (P, Off);
         begin
            exit when K = Tok_EOF;
            if K = Tok_LParen then
               Depth := Depth + 1;
            elsif K = Tok_RParen then
               exit when Depth = 0;
               Depth := Depth - 1;
            elsif Depth = 0 then
               if K = Tok_Arrow then
                  return True;
               elsif K = Tok_Comma then
                  return False;
               end if;
            end if;
            Off := Off + 1;
         end;
      end loop;
      return False;
   end Disc_Assoc_Has_Arrow;

   function Parse_Generic_Actual_Part (P : Parse_State) return Node_Vecs.Vector is
      Actuals : Node_Vecs.Vector;
   begin
      Expect (P, Tok_LParen, "in generic actual part");
      if Cur_Kind (P) /= Tok_RParen and then Cur_Kind (P) /= Tok_EOF then
         loop
            declare
               A_Start   : constant Source_Span := Cur (P).Span;
               Formal    : Node_Id := Nil_Node_Id;
               Actual    : Node_Id;
               Assoc     : Node_Id;
               Assoc_Rec : Node_Rec;
            begin
               if (Cur_Kind (P) = Tok_Ident or else Cur_Kind (P) = Tok_String_Lit)
                 and then Peek_Kind (P, 1) = Tok_Arrow
               then
                  if Cur_Kind (P) = Tok_Ident then
                     Formal := Make_Ident_Expr (P, Cur (P));
                  else
                     Formal := Make_Op_Expr (P, Cur (P));
                  end if;
                  Advance (P); -- formal selector
                  Advance (P); -- =>
               end if;

               Actual := A95_Parser.Exprs.Parse_Expression (P);

               Assoc := New_Node (P.Unit, An_Association, Span_From (A_Start, Prev_Span (P)));
               Assoc_Rec := Get_Node (Assoc);
               Assoc_Rec.Assoc_Kind := A_Generic_Association;
               Assoc_Rec.C1         := Formal;
               Assoc_Rec.C2         := Actual;
               Set_Node (Assoc, Assoc_Rec);
               Set_Parent (Formal, Assoc);
               Set_Parent (Actual, Assoc);
               Node_Vecs.Append (Actuals, Assoc);
            end;
            exit when not Match (P, Tok_Comma);
         end loop;
      end if;
      Expect (P, Tok_RParen, "closing generic actual part");
      return Actuals;
   end Parse_Generic_Actual_Part;

   -- =========================================================================
   -- Component Definition & Declaration, Array & Access Type Definitions
   -- =========================================================================

   function Parse_Component_Definition (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
      Is_Al   : constant Boolean := Match (P, Tok_Aliased);
      Sub_Ind : constant Node_Id := Parse_Subtype_Indication (P);
      N       : constant Node_Id :=
        New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
      Rec     : Node_Rec := Get_Node (N);
   begin
      Rec.Def_Kind   := A_Component_Definition;
      Rec.C1         := Sub_Ind;
      Rec.Is_Aliased := Is_Al;
      if Is_Al then
         Rec.Trait_Kind := An_Aliased_Trait;
      else
         Rec.Trait_Kind := An_Ordinary_Trait;
      end if;
      Set_Node (N, Rec);
      Set_Parent (Sub_Ind, N);
      return N;
   end Parse_Component_Definition;

   function Parse_Component_Declaration (P : Parse_State) return Node_Id is
      Start_S  : constant Source_Span := Cur (P).Span;
      Names    : constant Node_Vecs.Vector := Parse_Defining_Identifier_List (P);
      Comp_Def : Node_Id;
      Init     : Node_Id := Nil_Node_Id;
      N        : Node_Id;
      Rec      : Node_Rec;
   begin
      Expect (P, Tok_Colon, "in component declaration");
      Comp_Def := Parse_Component_Definition (P);
      if Match (P, Tok_Assign) then
         Init := A95_Parser.Exprs.Parse_Expression (P);
      end if;
      Expect (P, Tok_Semicolon, "after component declaration");

      N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Decl_Kind := A_Component_Declaration;
      Rec.L1        := Make_List (Names, N);
      Rec.C1        := Comp_Def;
      Rec.C2        := Init;
      Set_Node (N, Rec);
      Set_Parent (Comp_Def, N);
      Set_Parent (Init, N);
      return N;
   end Parse_Component_Declaration;

   function Parse_Array_Type_Def
     (P          : Parse_State;
      For_Formal : Boolean := False) return Node_Id
   is
      Start_S        : constant Source_Span := Cur (P).Span;
      Is_Unconstr    : Boolean := False;
      Indices        : Node_Vecs.Vector;
      Comp_Def       : Node_Id;
      N              : Node_Id;
      Rec            : Node_Rec;
   begin
      Expect (P, Tok_Array);
      Is_Unconstr := Paren_Has_Top_Level (P, Tok_Box);
      Expect (P, Tok_LParen, "in array type definition");

      if Is_Unconstr then
         loop
            declare
               Mark : constant Node_Id := A95_Parser.Exprs.Parse_Subtype_Mark (P);
            begin
               Expect (P, Tok_Range, "in unconstrained array index");
               Expect (P, Tok_Box, "in unconstrained array index");
               Node_Vecs.Append (Indices, Mark);
            end;
            exit when not Match (P, Tok_Comma);
         end loop;
      else
         loop
            Node_Vecs.Append (Indices, A95_Parser.Exprs.Parse_Discrete_Range (P, For_Subtype => True));
            exit when not Match (P, Tok_Comma);
         end loop;
      end if;

      Expect (P, Tok_RParen, "closing array index list");
      Expect (P, Tok_Of, "in array type definition");
      Comp_Def := Parse_Component_Definition (P);

      N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      if For_Formal then
         Rec.Def_Kind := A_Formal_Type_Definition;
         if Is_Unconstr then
            Rec.Formal_Type_Kind := A_Formal_Unconstrained_Array_Definition;
         else
            Rec.Formal_Type_Kind := A_Formal_Constrained_Array_Definition;
         end if;
      else
         Rec.Def_Kind := A_Type_Definition;
         if Is_Unconstr then
            Rec.Type_Kind := An_Unconstrained_Array_Definition;
         else
            Rec.Type_Kind := A_Constrained_Array_Definition;
         end if;
      end if;
      Rec.C1 := Comp_Def;
      Rec.L1 := Make_List (Indices, N);
      Set_Node (N, Rec);
      Set_Parent (Comp_Def, N);
      return N;
   end Parse_Array_Type_Def;

   function Parse_Access_Type_Def
     (P          : Parse_State;
      For_Formal : Boolean := False) return Node_Id
   is
      Start_S       : constant Source_Span := Cur (P).Span;
      AK            : Access_Type_Kinds := A_Pool_Specific_Access_To_Variable;
      Is_All_Flag   : Boolean := False;
      Is_Const_Flag : Boolean := False;
      Sub_Ind       : Node_Id := Nil_Node_Id;
      Params        : Node_Vecs.Vector;
      Ret_Mark      : Node_Id := Nil_Node_Id;
      N             : Node_Id;
      Rec           : Node_Rec;
   begin
      Expect (P, Tok_Access);

      if (Cur_Kind (P) = Tok_Protected or else Cur_Kind (P) = Tok_Procedure or else Cur_Kind (P) = Tok_Function) then
         declare
            Is_Prot : constant Boolean := Match (P, Tok_Protected);
         begin
            if Match (P, Tok_Procedure) then
               if Is_Prot then
                  AK := An_Access_To_Protected_Procedure;
               else
                  AK := An_Access_To_Procedure;
               end if;
               Params := Parse_Parameter_Profile (P);
            elsif Match (P, Tok_Function) then
               if Is_Prot then
                  AK := An_Access_To_Protected_Function;
               else
                  AK := An_Access_To_Function;
               end if;
               Params := Parse_Parameter_Profile (P);
               Expect (P, Tok_Return, "in access-to-function type definition");
               Ret_Mark := A95_Parser.Exprs.Parse_Subtype_Mark (P);
            else
               Error_Cur (P, "expected 'procedure' or 'function' after 'access protected'");
            end if;
         end;
      else
         if Match (P, Tok_All) then
            AK := An_Access_To_Variable;
            Is_All_Flag := True;
         elsif Match (P, Tok_Constant) then
            AK := An_Access_To_Constant;
            Is_Const_Flag := True;
         else
            AK := A_Pool_Specific_Access_To_Variable;
         end if;
         Sub_Ind := Parse_Subtype_Indication (P);
      end if;

      N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      if For_Formal then
         Rec.Def_Kind         := A_Formal_Type_Definition;
         Rec.Formal_Type_Kind := A_Formal_Access_Type_Definition;
      else
         Rec.Def_Kind  := A_Type_Definition;
         Rec.Type_Kind := An_Access_Type_Definition;
      end if;
      Rec.Access_Type_Kind := AK;
      Rec.Is_All           := Is_All_Flag;
      Rec.Is_Constant      := Is_Const_Flag;
      Rec.C1               := Sub_Ind;
      Rec.L1               := Make_List (Params, N);
      Rec.C3               := Ret_Mark;
      Set_Node (N, Rec);
      Set_Parent (Sub_Ind, N);
      Set_Parent (Ret_Mark, N);
      return N;
   end Parse_Access_Type_Def;

   -- =========================================================================
   -- Constraints, Subtype Indications, Discriminants, Record Definitions
   -- =========================================================================

   function Parse_Constraint (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
   begin
      case Cur_Kind (P) is
         when Tok_Range =>
            Advance (P);
            declare
               R   : constant Node_Id := A95_Parser.Exprs.Parse_Range (P);
               Rec : Node_Rec;
            begin
               if Node_Valid (R) then
                  Rec := Get_Node (R);
                  Rec.Span := Span_From (Start_S, Prev_Span (P));
                  Set_Node (R, Rec);
               end if;
               return R;
            end;

         when Tok_Digits =>
            Advance (P);
            declare
               Dig_E : constant Node_Id := A95_Parser.Exprs.Parse_Expression (P);
               Rng   : Node_Id := Nil_Node_Id;
               N     : Node_Id;
               Rec   : Node_Rec;
            begin
               if Match (P, Tok_Range) then
                  Rng := A95_Parser.Exprs.Parse_Range (P);
               end if;
               N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
               Rec := Get_Node (N);
               Rec.Def_Kind        := A_Constraint;
               Rec.Constraint_Kind := A_Digits_Constraint;
               Rec.C1              := Dig_E;
               Rec.C2              := Rng;
               Set_Node (N, Rec);
               Set_Parent (Dig_E, N);
               Set_Parent (Rng, N);
               return N;
            end;

         when Tok_Delta =>
            Advance (P);
            declare
               Del_E : constant Node_Id := A95_Parser.Exprs.Parse_Expression (P);
               Rng   : Node_Id := Nil_Node_Id;
               N     : Node_Id;
               Rec   : Node_Rec;
            begin
               if Match (P, Tok_Range) then
                  Rng := A95_Parser.Exprs.Parse_Range (P);
               end if;
               N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
               Rec := Get_Node (N);
               Rec.Def_Kind        := A_Constraint;
               Rec.Constraint_Kind := A_Delta_Constraint;
               Rec.C1              := Del_E;
               Rec.C2              := Rng;
               Set_Node (N, Rec);
               Set_Parent (Del_E, N);
               Set_Parent (Rng, N);
               return N;
            end;

         when Tok_LParen =>
            if Looks_Like_Index_Constraint (P) then
               declare
                  Ranges : Node_Vecs.Vector;
                  N      : Node_Id;
                  Rec    : Node_Rec;
               begin
                  Advance (P); -- '('
                  if Cur_Kind (P) /= Tok_RParen and then Cur_Kind (P) /= Tok_EOF then
                     loop
                        Node_Vecs.Append (Ranges, A95_Parser.Exprs.Parse_Discrete_Range (P, For_Subtype => False));
                        exit when not Match (P, Tok_Comma);
                     end loop;
                  end if;
                  Expect (P, Tok_RParen, "closing index constraint");

                  N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
                  Rec := Get_Node (N);
                  Rec.Def_Kind        := A_Constraint;
                  Rec.Constraint_Kind := An_Index_Constraint;
                  Rec.L1              := Make_List (Ranges, N);
                  Set_Node (N, Rec);
                  return N;
               end;
            else
               declare
                  Assocs : Node_Vecs.Vector;
                  N      : Node_Id;
                  Rec    : Node_Rec;
               begin
                  Advance (P); -- '('
                  if Cur_Kind (P) /= Tok_RParen and then Cur_Kind (P) /= Tok_EOF then
                     loop
                        declare
                           A_Start   : constant Source_Span := Cur (P).Span;
                           Sels      : Node_Vecs.Vector;
                           Expr      : Node_Id;
                           Assoc     : Node_Id;
                           Assoc_Rec : Node_Rec;
                        begin
                           if Disc_Assoc_Has_Arrow (P) then
                              loop
                                 if Cur_Kind (P) = Tok_Ident then
                                    Node_Vecs.Append (Sels, Make_Ident_Expr (P, Cur (P)));
                                    Advance (P);
                                 else
                                    Error_Cur (P, "expected discriminant selector name");
                                    exit;
                                 end if;
                                 exit when not Match (P, Tok_Bar);
                              end loop;
                              Expect (P, Tok_Arrow, "in discriminant association");
                           end if;

                           Expr := A95_Parser.Exprs.Parse_Expression (P);

                           Assoc :=
                             New_Node (P.Unit, An_Association, Span_From (A_Start, Prev_Span (P)));
                           Assoc_Rec := Get_Node (Assoc);
                           Assoc_Rec.Assoc_Kind := A_Discriminant_Association;
                           Assoc_Rec.L1         := Make_List (Sels, Assoc);
                           Assoc_Rec.C2         := Expr;
                           Set_Node (Assoc, Assoc_Rec);
                           Set_Parent (Expr, Assoc);
                           Node_Vecs.Append (Assocs, Assoc);
                        end;
                        exit when not Match (P, Tok_Comma);
                     end loop;
                  end if;
                  Expect (P, Tok_RParen, "closing discriminant constraint");

                  N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
                  Rec := Get_Node (N);
                  Rec.Def_Kind        := A_Constraint;
                  Rec.Constraint_Kind := A_Discriminant_Constraint;
                  Rec.L1              := Make_List (Assocs, N);
                  Set_Node (N, Rec);
                  return N;
               end;
            end if;

         when others =>
            Error_Cur (P, "expected constraint, found " & Token_Kind_Image (Cur_Kind (P)));
            return Nil_Node_Id;
      end case;
   end Parse_Constraint;

   function Finish_Subtype_Indication
     (P    : Parse_State;
      Mark : Node_Id) return Node_Id
   is
      Start_S : Source_Span := Cur (P).Span;
      Constr  : Node_Id := Nil_Node_Id;
      N       : Node_Id;
      Rec     : Node_Rec;
   begin
      if Node_Valid (Mark) then
         Start_S := Get_Node (Mark).Span;
      end if;
      if (Cur_Kind (P) = Tok_Range or else Cur_Kind (P) = Tok_Digits or else Cur_Kind (P) = Tok_Delta or else Cur_Kind (P) = Tok_LParen) then
         Constr := Parse_Constraint (P);
      end if;

      N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Def_Kind := A_Subtype_Indication;
      Rec.C1       := Mark;
      Rec.C2       := Constr;
      Set_Node (N, Rec);
      Set_Parent (Mark, N);
      Set_Parent (Constr, N);
      return N;
   end Finish_Subtype_Indication;

   function Parse_Subtype_Indication (P : Parse_State) return Node_Id is
      Mark : constant Node_Id := A95_Parser.Exprs.Parse_Subtype_Mark (P);
   begin
      return Finish_Subtype_Indication (P, Mark);
   end Parse_Subtype_Indication;

   function Parse_Discriminant_Part (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
   begin
      Expect (P, Tok_LParen, "starting discriminant part");

      if Match (P, Tok_Box) then
         Expect (P, Tok_RParen, "closing unknown discriminant part");
         declare
            N   : constant Node_Id :=
              New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
            Rec : Node_Rec := Get_Node (N);
         begin
            Rec.Def_Kind := An_Unknown_Discriminant_Part;
            Set_Node (N, Rec);
            return N;
         end;
      end if;

      declare
         Specs : Node_Vecs.Vector;
         N     : Node_Id;
         Rec   : Node_Rec;
      begin
         if Cur_Kind (P) /= Tok_RParen and then Cur_Kind (P) /= Tok_EOF then
            loop
               declare
                  D_Start  : constant Source_Span := Cur (P).Span;
                  Names    : constant Node_Vecs.Vector := Parse_Defining_Identifier_List (P);
                  Is_Acc   : Boolean := False;
                  Mark     : Node_Id;
                  Def_Expr : Node_Id := Nil_Node_Id;
                  Spec     : Node_Id;
                  Spec_Rec : Node_Rec;
               begin
                  Expect (P, Tok_Colon, "in discriminant specification");
                  if Cur_Kind (P) = Tok_Not
                    and then Peek_Kind (P, 1) = Tok_Null
                    and then Peek_Kind (P, 2) = Tok_Access
                  then
                     Advance (P); -- not
                     Advance (P); -- null
                     Advance (P); -- access
                     Is_Acc := True;
                  else
                     Is_Acc := Match (P, Tok_Access);
                  end if;
                  Mark   := A95_Parser.Exprs.Parse_Subtype_Mark (P);
                  if Match (P, Tok_Assign) then
                     Def_Expr := A95_Parser.Exprs.Parse_Expression (P);
                  end if;

                  Spec := New_Node (P.Unit, A_Declaration, Span_From (D_Start, Prev_Span (P)));
                  Spec_Rec := Get_Node (Spec);
                  Spec_Rec.Decl_Kind  := A_Discriminant_Specification;
                  Spec_Rec.L1         := Make_List (Names, Spec);
                  Spec_Rec.C1         := Mark;
                  Spec_Rec.C2         := Def_Expr;
                  if Is_Acc then
                     Spec_Rec.Trait_Kind := An_Access_Definition_Trait;
                  else
                     Spec_Rec.Trait_Kind := An_Ordinary_Trait;
                  end if;
                  Set_Node (Spec, Spec_Rec);
                  Set_Parent (Mark, Spec);
                  Set_Parent (Def_Expr, Spec);
                  Node_Vecs.Append (Specs, Spec);
               end;
               exit when not Match (P, Tok_Semicolon);
            end loop;
         end if;

         Expect (P, Tok_RParen, "closing known discriminant part");

         N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         Rec.Def_Kind := A_Known_Discriminant_Part;
         Rec.L1       := Make_List (Specs, N);
         Set_Node (N, Rec);
         return N;
      end;
   end Parse_Discriminant_Part;

   procedure Parse_Component_List
     (P     : Parse_State;
      Items : out Node_Vecs.Vector);

   function Parse_Variant_Part (P : Parse_State) return Node_Id is
      Start_S     : constant Source_Span := Cur (P).Span;
      Disc_N      : Node_Id;
      Variants    : Node_Vecs.Vector;
      Has_Variant : Boolean := False;
      N           : Node_Id;
      Rec         : Node_Rec;
   begin
      Expect (P, Tok_Case);
      if Cur_Kind (P) = Tok_Ident then
         Disc_N := Make_Ident_Expr (P, Cur (P));
         Advance (P);
      else
         Error_Cur (P, "expected discriminant name in variant part");
         Disc_N := Make_Ident_Expr
           (P, (Kind => Tok_Ident, Span => Cur (P).Span, Text => Intern ("<error>")));
      end if;
      Expect (P, Tok_Is, "in variant part");

      while (Cur_Kind (P) = Tok_When or else Cur_Kind (P) = Tok_Pragma) loop
         if Cur_Kind (P) = Tok_Pragma then
            Node_Vecs.Append (Variants, Parse_Pragma (P));
         else
            Has_Variant := True;
            declare
               V_Start : constant Source_Span := Cur (P).Span;
               Choices : Node_Vecs.Vector;
               Comps   : Node_Vecs.Vector;
               V       : Node_Id;
               V_Rec   : Node_Rec;
            begin
               Expect (P, Tok_When);
               Choices := A95_Parser.Exprs.Parse_Discrete_Choice_List (P);
               Expect (P, Tok_Arrow, "in variant");
               Parse_Component_List (P, Comps);

               V := New_Node (P.Unit, A_Definition, Span_From (V_Start, Prev_Span (P)));
               V_Rec := Get_Node (V);
               V_Rec.Def_Kind := A_Variant;
               V_Rec.L1       := Make_List (Choices, V);
               V_Rec.L2       := Make_List (Comps, V);
               Set_Node (V, V_Rec);
               Node_Vecs.Append (Variants, V);
            end;
         end if;
      end loop;

      if not Has_Variant then
         Error_Cur (P, "variant part must contain at least one variant");
      end if;

      Expect (P, Tok_End, "closing variant part");
      Expect (P, Tok_Case, "closing variant part");
      Expect (P, Tok_Semicolon, "after variant part");

      N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Def_Kind := A_Variant_Part;
      Rec.C1       := Disc_N;
      Rec.L1       := Make_List (Variants, N);
      Set_Node (N, Rec);
      Set_Parent (Disc_N, N);
      return N;
   end Parse_Variant_Part;

   procedure Parse_Component_List
     (P     : Parse_State;
      Items : out Node_Vecs.Vector)
   is
      Has_Item : Boolean := False;
   begin
      Node_Vecs.Clear (Items);

      while (Cur_Kind (P) /= Tok_End and then Cur_Kind (P) /= Tok_When and then Cur_Kind (P) /= Tok_EOF) loop
         declare
            Start_Pos : constant Positive := P.Pos;
         begin
            case Cur_Kind (P) is
               when Tok_Null =>
                  Has_Item := True;
                  declare
                     N_Start : constant Source_Span := Cur (P).Span;
                     Null_N  : Node_Id;
                     N_Rec   : Node_Rec;
                  begin
                     Advance (P); -- null
                     Expect (P, Tok_Semicolon, "after null component");
                     Null_N :=
                       New_Node (P.Unit, A_Definition, Span_From (N_Start, Prev_Span (P)));
                     N_Rec := Get_Node (Null_N);
                     N_Rec.Def_Kind := A_Null_Component;
                     Set_Node (Null_N, N_Rec);
                     Node_Vecs.Append (Items, Null_N);
                  end;

               when Tok_Case =>
                  Has_Item := True;
                  Node_Vecs.Append (Items, Parse_Variant_Part (P));

               when Tok_Pragma =>
                  Node_Vecs.Append (Items, Parse_Pragma (P));

               when Tok_For =>
                  Has_Item := True;
                  Node_Vecs.Append (Items, A95_Parser.Stmts.Parse_Rep_Clause (P));

               when Tok_Ident =>
                  Has_Item := True;
                  Node_Vecs.Append (Items, Parse_Component_Declaration (P));

               when others =>
                  Error_Cur
                    (P,
                     "unexpected token in record component list: "
                     & Token_Kind_Image (Cur_Kind (P)));
                  Sync_To_Semicolon (P);
            end case;

            if P.Pos = Start_Pos and then Cur_Kind (P) /= Tok_EOF then
               Advance (P);
            end if;
         end;
      end loop;

      if not Has_Item then
         Error_Cur
           (P, "record component list must contain a component, variant part, or 'null;'");
      end if;
   end Parse_Component_List;

   function Parse_Record_Definition (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
   begin
      if Match (P, Tok_Null) then
         Expect (P, Tok_Record, "in null record definition");
         declare
            N   : constant Node_Id :=
              New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
            Rec : Node_Rec := Get_Node (N);
         begin
            Rec.Def_Kind := A_Null_Record_Definition;
            Set_Node (N, Rec);
            return N;
         end;
      end if;

      Expect (P, Tok_Record, "in record definition");
      declare
         Comps : Node_Vecs.Vector;
         N     : Node_Id;
         Rec   : Node_Rec;
      begin
         Parse_Component_List (P, Comps);
         Expect (P, Tok_End, "closing record definition");
         Expect (P, Tok_Record, "closing record definition");

         N := New_Node (P.Unit, A_Definition, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         Rec.Def_Kind := A_Record_Definition;
         Rec.L1       := Make_List (Comps, N);
         Set_Node (N, Rec);
         return N;
      end;
   end Parse_Record_Definition;

   -- =========================================================================
   -- Type & Subtype Declarations
   -- =========================================================================

   function Parse_Type_Decl (P : Parse_State) return Node_Id is
      Start_S   : constant Source_Span := Cur (P).Span;
      Def_Id    : Node_Id;
      Disc_Part : Node_Id := Nil_Node_Id;
      View      : Node_Id := Nil_Node_Id;
      DK        : Declaration_Kinds := An_Ordinary_Type_Declaration;
      Decl_Tr   : Trait_Kinds := Not_A_Trait;
      D_Abs     : Boolean := False;
      D_Tag     : Boolean := False;
      D_Lim     : Boolean := False;
      D_Priv    : Boolean := False;
      N         : Node_Id;
      Rec       : Node_Rec;
   begin
      Expect (P, Tok_Type);
      Def_Id := Parse_Defining_Identifier (P);

      if Cur_Kind (P) = Tok_LParen then
         Disc_Part := Parse_Discriminant_Part (P);
      end if;

      -- Incomplete type declaration: `type T [(Disc)];`
      if Match (P, Tok_Semicolon) then
         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         Rec.Decl_Kind := An_Incomplete_Type_Declaration;
         Rec.L1        := Make_List_1 (Def_Id, N);
         Rec.C1        := Disc_Part;
         Set_Node (N, Rec);
         Set_Parent (Disc_Part, N);
         return N;
      end if;

      Expect (P, Tok_Is, "in type declaration");

      declare
         Def_Start : constant Source_Span := Cur (P).Span;
      begin
         case Cur_Kind (P) is
            when Tok_LParen =>
               -- Enumeration type definition
               Advance (P); -- '('
               declare
                  Lits : Node_Vecs.Vector;
                  VRec : Node_Rec;
               begin
                  if Cur_Kind (P) /= Tok_RParen and then Cur_Kind (P) /= Tok_EOF then
                     loop
                        declare
                           LT       : constant Token := Cur (P);
                           DN       : Node_Id;
                           DN_Rec   : Node_Rec;
                           Lit_Decl : Node_Id;
                           LD_Rec   : Node_Rec;
                        begin
                           if LT.Kind = Tok_Ident then
                              Advance (P);
                              DN := New_Node (P.Unit, A_Defining_Name, LT.Span);
                              DN_Rec := Get_Node (DN);
                              DN_Rec.Def_Name_Kind := A_Defining_Enumeration_Literal;
                              DN_Rec.Name          := LT.Text;
                              Set_Node (DN, DN_Rec);
                           elsif LT.Kind = Tok_Char_Lit then
                              Advance (P);
                              DN := New_Node (P.Unit, A_Defining_Name, LT.Span);
                              DN_Rec := Get_Node (DN);
                              DN_Rec.Def_Name_Kind := A_Defining_Character_Literal;
                              DN_Rec.Name          := LT.Text;
                              Set_Node (DN, DN_Rec);
                           else
                              Error_Cur (P, "expected enumeration literal");
                              DN := Parse_Defining_Identifier (P);
                           end if;

                           Lit_Decl := New_Node (P.Unit, A_Declaration, LT.Span);
                           LD_Rec := Get_Node (Lit_Decl);
                           LD_Rec.Decl_Kind := An_Enumeration_Literal_Specification;
                           LD_Rec.L1        := Make_List_1 (DN, Lit_Decl);
                           Set_Node (Lit_Decl, LD_Rec);
                           Node_Vecs.Append (Lits, Lit_Decl);
                        end;
                        exit when not Match (P, Tok_Comma);
                     end loop;
                  end if;
                  Expect (P, Tok_RParen, "closing enumeration type definition");

                  View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                  VRec := Get_Node (View);
                  VRec.Def_Kind  := A_Type_Definition;
                  VRec.Type_Kind := An_Enumeration_Type_Definition;
                  VRec.L1        := Make_List (Lits, View);
                  Set_Node (View, VRec);
               end;

            when Tok_Range =>
               -- Signed integer type definition
               Advance (P);
               declare
                  Rng  : constant Node_Id := A95_Parser.Exprs.Parse_Range (P);
                  VRec : Node_Rec;
               begin
                  View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                  VRec := Get_Node (View);
                  VRec.Def_Kind  := A_Type_Definition;
                  VRec.Type_Kind := A_Signed_Integer_Type_Definition;
                  VRec.C1        := Rng;
                  Set_Node (View, VRec);
                  Set_Parent (Rng, View);
               end;

            when Tok_Mod =>
               -- Modular type definition
               Advance (P);
               declare
                  Mod_E : constant Node_Id := A95_Parser.Exprs.Parse_Expression (P);
                  VRec  : Node_Rec;
               begin
                  View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                  VRec := Get_Node (View);
                  VRec.Def_Kind  := A_Type_Definition;
                  VRec.Type_Kind := A_Modular_Type_Definition;
                  VRec.C1        := Mod_E;
                  Set_Node (View, VRec);
                  Set_Parent (Mod_E, View);
               end;

            when Tok_Digits =>
               -- Floating point type definition
               Advance (P);
               declare
                  Dig_E : constant Node_Id := A95_Parser.Exprs.Parse_Expression (P);
                  Rng   : Node_Id := Nil_Node_Id;
                  VRec  : Node_Rec;
               begin
                  if Match (P, Tok_Range) then
                     Rng := A95_Parser.Exprs.Parse_Range (P);
                  end if;
                  View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                  VRec := Get_Node (View);
                  VRec.Def_Kind  := A_Type_Definition;
                  VRec.Type_Kind := A_Floating_Point_Definition;
                  VRec.C1        := Dig_E;
                  VRec.C2        := Rng;
                  Set_Node (View, VRec);
                  Set_Parent (Dig_E, View);
                  Set_Parent (Rng, View);
               end;

            when Tok_Delta =>
               -- Ordinary or Decimal fixed point type definition
               Advance (P);
               declare
                  Del_E : constant Node_Id := A95_Parser.Exprs.Parse_Expression (P);
                  Dig_E : Node_Id := Nil_Node_Id;
                  Rng   : Node_Id := Nil_Node_Id;
                  VRec  : Node_Rec;
               begin
                  if Match (P, Tok_Digits) then
                     Dig_E := A95_Parser.Exprs.Parse_Expression (P);
                     if Match (P, Tok_Range) then
                        Rng := A95_Parser.Exprs.Parse_Range (P);
                     end if;
                     View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                     VRec := Get_Node (View);
                     VRec.Def_Kind  := A_Type_Definition;
                     VRec.Type_Kind := A_Decimal_Fixed_Point_Definition;
                     VRec.C1        := Del_E;
                     VRec.C2        := Rng;
                     VRec.C3        := Dig_E;
                     Set_Node (View, VRec);
                     Set_Parent (Del_E, View);
                     Set_Parent (Rng, View);
                     Set_Parent (Dig_E, View);
                  else
                     Expect (P, Tok_Range, "in ordinary fixed point type definition");
                     Rng := A95_Parser.Exprs.Parse_Range (P);
                     View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                     VRec := Get_Node (View);
                     VRec.Def_Kind  := A_Type_Definition;
                     VRec.Type_Kind := An_Ordinary_Fixed_Point_Definition;
                     VRec.C1        := Del_E;
                     VRec.C2        := Rng;
                     Set_Node (View, VRec);
                     Set_Parent (Del_E, View);
                     Set_Parent (Rng, View);
                  end if;
               end;

            when Tok_Array =>
               View := Parse_Array_Type_Def (P, For_Formal => False);

            when Tok_Access =>
               View := Parse_Access_Type_Def (P, For_Formal => False);

            when Tok_Abstract | Tok_New | Tok_Tagged | Tok_Limited
               | Tok_Record | Tok_Null | Tok_Private =>
               declare
                  Is_Abs : constant Boolean := Match (P, Tok_Abstract);
                  Is_Tag : Boolean := False;
                  Is_Lim : Boolean := False;
                  VRec   : Node_Rec;
               begin
                  if Match (P, Tok_New) then
                     -- Derived type, Derived record extension, or Private extension
                     declare
                        Parent_Sub : constant Node_Id := Parse_Subtype_Indication (P);
                     begin
                        if Match (P, Tok_With) then
                           if Match (P, Tok_Private) then
                              -- Private extension declaration
                              DK      := A_Private_Extension_Declaration;
                              D_Abs   := Is_Abs;
                              D_Priv  := True;
                              Decl_Tr := Make_Trait (Is_Abs, False, True);

                              View :=
                                New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                              VRec := Get_Node (View);
                              VRec.Def_Kind    := A_Private_Extension_Definition;
                              VRec.C1          := Parent_Sub;
                              VRec.Is_Abstract := Is_Abs;
                              VRec.Is_Private  := True;
                              VRec.Trait_Kind  := Decl_Tr;
                              Set_Node (View, VRec);
                              Set_Parent (Parent_Sub, View);
                           else
                              -- Derived record extension
                              declare
                                 Rec_Def : constant Node_Id := Parse_Record_Definition (P);
                              begin
                                 View :=
                                   New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                                 VRec := Get_Node (View);
                                 VRec.Def_Kind    := A_Type_Definition;
                                 VRec.Type_Kind   := A_Derived_Record_Extension_Definition;
                                 VRec.C1          := Parent_Sub;
                                 VRec.C2          := Rec_Def;
                                 VRec.Is_Abstract := Is_Abs;
                                 VRec.Trait_Kind  := Make_Trait (Is_Abs, False, False);
                                 Set_Node (View, VRec);
                                 Set_Parent (Parent_Sub, View);
                                 Set_Parent (Rec_Def, View);
                              end;
                           end if;
                        else
                           -- Plain derived type
                           View :=
                             New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                           VRec := Get_Node (View);
                           VRec.Def_Kind    := A_Type_Definition;
                           VRec.Type_Kind   := A_Derived_Type_Definition;
                           VRec.C1          := Parent_Sub;
                           VRec.Is_Abstract := Is_Abs;
                           VRec.Trait_Kind  := Make_Trait (Is_Abs, False, False);
                           Set_Node (View, VRec);
                           Set_Parent (Parent_Sub, View);
                        end if;
                     end;
                  else
                     -- Private type or Record type: [[abstract] tagged] [limited] (private | record | null record)
                     Is_Tag := Match (P, Tok_Tagged);
                     Is_Lim := Match (P, Tok_Limited);
                     if not Is_Tag and then Cur_Kind (P) = Tok_Tagged then
                        Is_Tag := Match (P, Tok_Tagged);
                     end if;

                     if Match (P, Tok_Private) then
                        DK      := A_Private_Type_Declaration;
                        D_Abs   := Is_Abs;
                        D_Tag   := Is_Tag;
                        D_Lim   := Is_Lim;
                        D_Priv  := True;
                        Decl_Tr := Make_Trait (Is_Abs, Is_Lim, True);

                        View :=
                          New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                        VRec := Get_Node (View);
                        if Is_Tag then
                           VRec.Def_Kind := A_Tagged_Private_Type_Definition;
                        else
                           VRec.Def_Kind := A_Private_Type_Definition;
                        end if;
                        VRec.Is_Abstract := Is_Abs;
                        VRec.Is_Tagged   := Is_Tag;
                        VRec.Is_Limited  := Is_Lim;
                        VRec.Is_Private  := True;
                        VRec.Trait_Kind  := Decl_Tr;
                        Set_Node (View, VRec);
                     else
                        declare
                           Rec_Def : constant Node_Id := Parse_Record_Definition (P);
                        begin
                           View :=
                             New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                           VRec := Get_Node (View);
                           VRec.Def_Kind := A_Type_Definition;
                           if Is_Tag then
                              VRec.Type_Kind := A_Tagged_Record_Type_Definition;
                           else
                              VRec.Type_Kind := A_Record_Type_Definition;
                           end if;
                           VRec.C1          := Rec_Def;
                           VRec.Is_Abstract := Is_Abs;
                           VRec.Is_Tagged   := Is_Tag;
                           VRec.Is_Limited  := Is_Lim;
                           VRec.Trait_Kind  := Make_Trait (Is_Abs, Is_Lim, False);
                           Set_Node (View, VRec);
                           Set_Parent (Rec_Def, View);
                        end;
                     end if;
                  end if;
               end;

            when others =>
               Error_Cur
                 (P,
                  "expected type definition after 'is', found "
                  & Token_Kind_Image (Cur_Kind (P)));
               Sync_To_Semicolon (P);
               N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
               Rec := Get_Node (N);
               Rec.Decl_Kind := An_Ordinary_Type_Declaration;
               Rec.L1        := Make_List_1 (Def_Id, N);
               Rec.C1        := Disc_Part;
               Set_Node (N, Rec);
               Set_Parent (Disc_Part, N);
               return N;
         end case;
      end;

      Expect (P, Tok_Semicolon, "after type declaration");

      N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Decl_Kind   := DK;
      Rec.Trait_Kind  := Decl_Tr;
      Rec.Is_Abstract := D_Abs;
      Rec.Is_Tagged   := D_Tag;
      Rec.Is_Limited  := D_Lim;
      Rec.Is_Private  := D_Priv;
      Rec.L1          := Make_List_1 (Def_Id, N);
      Rec.C1          := Disc_Part;
      Rec.C2          := View;
      Set_Node (N, Rec);
      Set_Parent (Disc_Part, N);
      Set_Parent (View, N);
      return N;
   end Parse_Type_Decl;

   function Parse_Subtype_Decl (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
      Def_Id  : Node_Id;
      Sub_Ind : Node_Id;
      N       : Node_Id;
      Rec     : Node_Rec;
   begin
      Expect (P, Tok_Subtype);
      Def_Id := Parse_Defining_Identifier (P);
      Expect (P, Tok_Is, "in subtype declaration");
      Sub_Ind := Parse_Subtype_Indication (P);
      Expect (P, Tok_Semicolon, "after subtype declaration");

      N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Decl_Kind := A_Subtype_Declaration;
      Rec.L1        := Make_List_1 (Def_Id, N);
      Rec.C2        := Sub_Ind;
      Set_Node (N, Rec);
      Set_Parent (Sub_Ind, N);
      return N;
   end Parse_Subtype_Decl;

   -- =========================================================================
   -- Object / Constant / Number / Exception / Renaming Declarations
   -- =========================================================================

   function Parse_Object_Or_Exception_Decl (P : Parse_State) return Node_Id is
      Start_S  : constant Source_Span := Cur (P).Span;
      Names    : constant Node_Vecs.Vector := Parse_Defining_Identifier_List (P);
      N        : Node_Id;
      Rec      : Node_Rec;
   begin
      Expect (P, Tok_Colon, "in declaration");

      -- Exception declaration or exception renaming
      if Match (P, Tok_Exception) then
         if Match (P, Tok_Renames) then
            declare
               Renamed : constant Node_Id := A95_Parser.Exprs.Parse_Name (P);
            begin
               Expect (P, Tok_Semicolon, "after exception renaming");
               N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
               Rec := Get_Node (N);
               Rec.Decl_Kind := An_Exception_Renaming_Declaration;
               Rec.L1        := Make_List (Names, N);
               Rec.C2        := Renamed;
               Set_Node (N, Rec);
               Set_Parent (Renamed, N);
               return N;
            end;
         else
            Expect (P, Tok_Semicolon, "after exception declaration");
            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := An_Exception_Declaration;
            Rec.L1        := Make_List (Names, N);
            Set_Node (N, Rec);
            return N;
         end if;
      end if;

      declare
         Is_Al    : constant Boolean := Match (P, Tok_Aliased);
         Is_Const : constant Boolean := Match (P, Tok_Constant);
         View     : Node_Id := Nil_Node_Id;
         Init     : Node_Id := Nil_Node_Id;
         DK       : Declaration_Kinds;
      begin
         -- Number declaration: `X : constant := Expr;`
         if Is_Const and then not Is_Al and then Match (P, Tok_Assign) then
            Init := A95_Parser.Exprs.Parse_Expression (P);
            Expect (P, Tok_Semicolon, "after number declaration");
            if Expr_Looks_Real (Init) then
               DK := A_Real_Number_Declaration;
            else
               DK := An_Integer_Number_Declaration;
            end if;
            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind   := DK;
            Rec.Is_Constant := True;
            Rec.L1          := Make_List (Names, N);
            Rec.C2          := Init;
            Set_Node (N, Rec);
            Set_Parent (Init, N);
            return N;
         end if;

         -- Anonymous array object/constant declaration
         if Cur_Kind (P) = Tok_Array then
            View := Parse_Array_Type_Def (P, For_Formal => False);
         else
            declare
               Mark : constant Node_Id := A95_Parser.Exprs.Parse_Subtype_Mark (P);
            begin
               -- Object renaming: `X : Subtype_Mark renames Object_Name;`
               if not Is_Al and then not Is_Const and then Match (P, Tok_Renames) then
                  declare
                     Renamed : constant Node_Id := A95_Parser.Exprs.Parse_Name (P);
                  begin
                     Expect (P, Tok_Semicolon, "after object renaming");
                     N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
                     Rec := Get_Node (N);
                     Rec.Decl_Kind := An_Object_Renaming_Declaration;
                     Rec.L1        := Make_List (Names, N);
                     Rec.C1        := Mark;
                     Rec.C2        := Renamed;
                     Set_Node (N, Rec);
                     Set_Parent (Mark, N);
                     Set_Parent (Renamed, N);
                     return N;
                  end;
               end if;

               View := Finish_Subtype_Indication (P, Mark);
            end;
         end if;

         if Match (P, Tok_Assign) then
            Init := A95_Parser.Exprs.Parse_Expression (P);
         end if;
         Expect (P, Tok_Semicolon, "after object declaration");

         if Is_Const then
            if Node_Valid (Init) then
               DK := A_Constant_Declaration;
            else
               DK := A_Deferred_Constant_Declaration;
            end if;
         else
            DK := A_Variable_Declaration;
         end if;

         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         Rec.Decl_Kind   := DK;
         Rec.Is_Aliased  := Is_Al;
         Rec.Is_Constant := Is_Const;
         if Is_Al then
            Rec.Trait_Kind := An_Aliased_Trait;
         else
            Rec.Trait_Kind := An_Ordinary_Trait;
         end if;
         Rec.L1          := Make_List (Names, N);
         Rec.C1          := View;
         Rec.C2          := Init;
         Set_Node (N, Rec);
         Set_Parent (View, N);
         Set_Parent (Init, N);
         return N;
      end;
   end Parse_Object_Or_Exception_Decl;

   -- =========================================================================
   -- Parameter Profile & Subprogram Declarations / Bodies / Stubs / Renamings
   -- =========================================================================

   function Parse_Parameter_Profile (P : Parse_State) return Node_Vecs.Vector is
      Params : Node_Vecs.Vector;
   begin
      if Cur_Kind (P) /= Tok_LParen then
         return Params;
      end if;

      Advance (P); -- '('
      if Cur_Kind (P) /= Tok_RParen and then Cur_Kind (P) /= Tok_EOF then
         loop
            declare
               P_Start  : constant Source_Span := Cur (P).Span;
               Names    : constant Node_Vecs.Vector := Parse_Defining_Identifier_List (P);
               Is_Acc   : Boolean := False;
               Mode     : Mode_Kinds := A_Default_In_Mode;
               Mark     : Node_Id;
               Def_Expr : Node_Id := Nil_Node_Id;
               Param    : Node_Id;
               PRec     : Node_Rec;
            begin
               Expect (P, Tok_Colon, "in parameter specification");
               if Cur_Kind (P) = Tok_Not
                 and then Peek_Kind (P, 1) = Tok_Null
                 and then Peek_Kind (P, 2) = Tok_Access
               then
                  Advance (P); -- not
                  Advance (P); -- null
                  Advance (P); -- access
                  Is_Acc := True;
                  Mode   := A_Default_In_Mode;
               elsif Match (P, Tok_Access) then
                  Is_Acc := True;
                  Mode   := A_Default_In_Mode;
               else
                  if Match (P, Tok_In) then
                     if Match (P, Tok_Out) then
                        Mode := An_In_Out_Mode;
                     else
                        Mode := An_In_Mode;
                     end if;
                  elsif Match (P, Tok_Out) then
                     Mode := An_Out_Mode;
                  else
                     Mode := A_Default_In_Mode;
                  end if;
               end if;

               Mark := A95_Parser.Exprs.Parse_Subtype_Mark (P);
               if Match (P, Tok_Assign) then
                  Def_Expr := A95_Parser.Exprs.Parse_Expression (P);
               end if;

               Param := New_Node (P.Unit, A_Declaration, Span_From (P_Start, Prev_Span (P)));
               PRec := Get_Node (Param);
               PRec.Decl_Kind  := A_Parameter_Specification;
               PRec.Mode_Kind  := Mode;
               if Is_Acc then
                  PRec.Trait_Kind := An_Access_Definition_Trait;
               else
                  PRec.Trait_Kind := An_Ordinary_Trait;
               end if;
               PRec.L1         := Make_List (Names, Param);
               PRec.C1         := Mark;
               PRec.C2         := Def_Expr;
               Set_Node (Param, PRec);
               Set_Parent (Mark, Param);
               Set_Parent (Def_Expr, Param);
               Node_Vecs.Append (Params, Param);
            end;
            exit when not Match (P, Tok_Semicolon);
         end loop;
      end if;

      Expect (P, Tok_RParen, "closing parameter profile");
      return Params;
   end Parse_Parameter_Profile;

   function Parse_Subprogram_Decl_Or_Body
     (P            : Parse_State;
      Allow_Bodies : Boolean := True;
      Is_Generic   : Boolean := False;
      Gen_Formals  : List_Slice := Empty_Slice) return Node_Id
   is
      Start_S  : constant Source_Span := Cur (P).Span;
      Is_Func  : Boolean := False;
      Def_Name : Node_Id;
      Params   : Node_Vecs.Vector;
      Ret_Mark : Node_Id := Nil_Node_Id;
      N        : Node_Id;
      Rec      : Node_Rec;
   begin
      if Match (P, Tok_Function) then
         Is_Func  := True;
         Def_Name := Parse_Defining_Designator (P);
      else
         Expect (P, Tok_Procedure);
         Is_Func  := False;
         Def_Name := Parse_Defining_Program_Unit_Name (P);
      end if;

      -- Check for generic instantiation BEFORE expecting formal part or `return`:
      --   procedure P is new Gen_Proc [(Actuals)];
      --   function  F is new Gen_Func [(Actuals)];
      if not Is_Generic and then Cur_Kind (P) = Tok_Is and then Peek_Kind (P, 1) = Tok_New then
         Advance (P); -- is
         Advance (P); -- new
         declare
            Gen_Name : constant Node_Id := Parse_Dotted_Name (P, Allow_Op => Is_Func);
            Actuals  : Node_Vecs.Vector;
         begin
            if Cur_Kind (P) = Tok_LParen then
               Actuals := Parse_Generic_Actual_Part (P);
            end if;
            Expect (P, Tok_Semicolon, "after subprogram instantiation");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            if Is_Func then
               Rec.Decl_Kind := A_Function_Instantiation;
            else
               Rec.Decl_Kind := A_Procedure_Instantiation;
            end if;
            Rec.L1 := Make_List_1 (Def_Name, N);
            Rec.C1 := Gen_Name;
            Rec.L2 := Make_List (Actuals, N);
            Set_Node (N, Rec);
            Set_Parent (Gen_Name, N);
            return N;
         end;
      end if;

      Params := Parse_Parameter_Profile (P);
      if Is_Func then
         Adjust_Unary_Operator (Def_Name, Params);
         Expect (P, Tok_Return, "in function specification");
         Ret_Mark := A95_Parser.Exprs.Parse_Subtype_Mark (P);
      end if;

      -- Generic subprogram declaration: terminates with ';'
      if Is_Generic then
         Expect (P, Tok_Semicolon, "after generic subprogram declaration");
         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         if Is_Func then
            Rec.Decl_Kind := A_Generic_Function_Declaration;
         else
            Rec.Decl_Kind := A_Generic_Procedure_Declaration;
         end if;
         Rec.L1 := Make_List_1 (Def_Name, N);
         Rec.L2 := Make_List (Params, N);
         Rec.C1 := Ret_Mark;
         Rec.L5 := Gen_Formals;
         Set_Node (N, Rec);
         Set_Parent (Ret_Mark, N);
         Set_List_Parents (Gen_Formals, N);
         return N;
      end if;

      -- Subprogram declaration: `;`
      if Match (P, Tok_Semicolon) then
         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         if Is_Func then
            Rec.Decl_Kind := A_Function_Declaration;
         else
            Rec.Decl_Kind := A_Procedure_Declaration;
         end if;
         Rec.Trait_Kind := An_Ordinary_Trait;
         Rec.L1         := Make_List_1 (Def_Name, N);
         Rec.L2         := Make_List (Params, N);
         Rec.C1         := Ret_Mark;
         Set_Node (N, Rec);
         Set_Parent (Ret_Mark, N);
         return N;
      end if;

      -- Subprogram renaming: `renames callable_entity_name;`
      if Match (P, Tok_Renames) then
         declare
            Renamed : constant Node_Id := A95_Parser.Exprs.Parse_Name (P);
         begin
            Expect (P, Tok_Semicolon, "after subprogram renaming");
            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            if Is_Func then
               Rec.Decl_Kind := A_Function_Renaming_Declaration;
            else
               Rec.Decl_Kind := A_Procedure_Renaming_Declaration;
            end if;
            Rec.L1 := Make_List_1 (Def_Name, N);
            Rec.L2 := Make_List (Params, N);
            Rec.C1 := Ret_Mark;
            Rec.C2 := Renamed;
            Set_Node (N, Rec);
            Set_Parent (Ret_Mark, N);
            Set_Parent (Renamed, N);
            return N;
         end;
      end if;

      -- `is abstract;`, `is separate;`, or `is <body_decls> begin <stmts> [exception ...] end [name];`
      Expect (P, Tok_Is, "in subprogram declaration or body");

      if Match (P, Tok_Abstract) then
         Expect (P, Tok_Semicolon, "after abstract subprogram declaration");
         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         if Is_Func then
            Rec.Decl_Kind := A_Function_Declaration;
         else
            Rec.Decl_Kind := A_Procedure_Declaration;
         end if;
         Rec.Trait_Kind  := An_Abstract_Trait;
         Rec.Is_Abstract := True;
         Rec.L1          := Make_List_1 (Def_Name, N);
         Rec.L2          := Make_List (Params, N);
         Rec.C1          := Ret_Mark;
         Set_Node (N, Rec);
         Set_Parent (Ret_Mark, N);
         return N;
      end if;

      if Match (P, Tok_Separate) then
         Expect (P, Tok_Semicolon, "after subprogram body stub");
         if not Allow_Bodies then
            Error_Span (P, Start_S, "subprogram body stub not allowed in this declarative region");
         end if;
         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         if Is_Func then
            Rec.Decl_Kind := A_Function_Body_Stub;
         else
            Rec.Decl_Kind := A_Procedure_Body_Stub;
         end if;
         Rec.L1 := Make_List_1 (Def_Name, N);
         Rec.L2 := Make_List (Params, N);
         Rec.C1 := Ret_Mark;
         Set_Node (N, Rec);
         Set_Parent (Ret_Mark, N);
         return N;
      end if;

      -- Subprogram body
      if not Allow_Bodies then
         Error_Span (P, Start_S, "subprogram body not allowed in this declarative region");
      end if;

      declare
         Body_Decls    : Node_Vecs.Vector;
         Body_Stmts    : Node_Vecs.Vector;
         Body_Handlers : Node_Vecs.Vector;
      begin
         Parse_Declarative_Part (P, Body_Decls, Allow_Bodies => True);
         Expect (P, Tok_Begin, "in subprogram body");
         A95_Parser.Stmts.Parse_Statements (P, Body_Stmts);
         if Match (P, Tok_Exception) then
            A95_Parser.Stmts.Parse_Exception_Handlers (P, Body_Handlers);
         end if;
         Expect (P, Tok_End, "closing subprogram body");
         Check_Optional_End_Name
           (P, Def_Name, A95_Containers.Sel_Str (Is_Func, "function", "procedure"), Allow_Op => Is_Func);
         Expect (P, Tok_Semicolon, "after subprogram body");

         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         if Is_Func then
            Rec.Decl_Kind := A_Function_Body_Declaration;
         else
            Rec.Decl_Kind := A_Procedure_Body_Declaration;
         end if;
         Rec.L1 := Make_List_1 (Def_Name, N);
         Rec.L2 := Make_List (Params, N);
         Rec.C1 := Ret_Mark;
         Rec.L3 := Make_List (Body_Decls, N);
         Rec.L4 := Make_List (Body_Stmts, N);
         Rec.L5 := Make_List (Body_Handlers, N);
         Set_Node (N, Rec);
         Set_Parent (Ret_Mark, N);
         return N;
      end;
   end Parse_Subprogram_Decl_Or_Body;

   -- =========================================================================
   -- Package Declarations / Bodies / Stubs / Renamings / Instantiations
   -- =========================================================================

   function Parse_Package_Decl_Or_Body
     (P            : Parse_State;
      Allow_Bodies : Boolean := True;
      Is_Generic   : Boolean := False;
      Gen_Formals  : List_Slice := Empty_Slice) return Node_Id
   is
      Start_S  : constant Source_Span := Cur (P).Span;
      Def_Name : Node_Id;
      N        : Node_Id;
      Rec      : Node_Rec;
   begin
      Expect (P, Tok_Package);

      -- Package body or body stub
      if Match (P, Tok_Body) then
         if not Allow_Bodies then
            Error_Span (P, Start_S, "package body not allowed in this declarative region");
         end if;

         Def_Name := Parse_Defining_Program_Unit_Name (P);
         Expect (P, Tok_Is, "in package body");

         if Match (P, Tok_Separate) then
            Expect (P, Tok_Semicolon, "after package body stub");
            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := A_Package_Body_Stub;
            Rec.L1        := Make_List_1 (Def_Name, N);
            Set_Node (N, Rec);
            return N;
         end if;

         declare
            Body_Decls    : Node_Vecs.Vector;
            Body_Stmts    : Node_Vecs.Vector;
            Body_Handlers : Node_Vecs.Vector;
         begin
            Parse_Declarative_Part (P, Body_Decls, Allow_Bodies => True);
            if Match (P, Tok_Begin) then
               A95_Parser.Stmts.Parse_Statements (P, Body_Stmts);
               if Match (P, Tok_Exception) then
                  A95_Parser.Stmts.Parse_Exception_Handlers (P, Body_Handlers);
               end if;
            end if;
            Expect (P, Tok_End, "closing package body");
            Check_Optional_End_Name (P, Def_Name, "package body", Allow_Op => False);
            Expect (P, Tok_Semicolon, "after package body");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := A_Package_Body_Declaration;
            Rec.L1        := Make_List_1 (Def_Name, N);
            Rec.L2        := Make_List (Body_Decls, N);
            Rec.L3        := Make_List (Body_Stmts, N);
            Rec.L4        := Make_List (Body_Handlers, N);
            Set_Node (N, Rec);
            return N;
         end;
      end if;

      Def_Name := Parse_Defining_Program_Unit_Name (P);

      -- Package renaming: `package P renames Q;`
      if not Is_Generic and then Match (P, Tok_Renames) then
         declare
            Renamed : constant Node_Id := Parse_Dotted_Name (P, Allow_Op => False);
         begin
            Expect (P, Tok_Semicolon, "after package renaming");
            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := A_Package_Renaming_Declaration;
            Rec.L1        := Make_List_1 (Def_Name, N);
            Rec.C2        := Renamed;
            Set_Node (N, Rec);
            Set_Parent (Renamed, N);
            return N;
         end;
      end if;

      Expect (P, Tok_Is, "in package declaration");

      -- Package instantiation: `package P is new G [(Actuals)];`
      if not Is_Generic and then Match (P, Tok_New) then
         declare
            Gen_Name : constant Node_Id := Parse_Dotted_Name (P, Allow_Op => False);
            Actuals  : Node_Vecs.Vector;
         begin
            if Cur_Kind (P) = Tok_LParen then
               Actuals := Parse_Generic_Actual_Part (P);
            end if;
            Expect (P, Tok_Semicolon, "after package instantiation");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := A_Package_Instantiation;
            Rec.L1        := Make_List_1 (Def_Name, N);
            Rec.C1        := Gen_Name;
            Rec.L2        := Make_List (Actuals, N);
            Set_Node (N, Rec);
            Set_Parent (Gen_Name, N);
            return N;
         end;
      end if;

      -- Package specification / Generic package specification
      declare
         Vis_Items  : Node_Vecs.Vector;
         Priv_Items : Node_Vecs.Vector;
      begin
         Parse_Declarative_Part (P, Vis_Items, Allow_Bodies => False);
         if Match (P, Tok_Private) then
            Parse_Declarative_Part (P, Priv_Items, Allow_Bodies => False);
         end if;
         Expect (P, Tok_End, "closing package specification");
         Check_Optional_End_Name (P, Def_Name, "package", Allow_Op => False);
         Expect (P, Tok_Semicolon, "after package specification");

         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         if Is_Generic then
            Rec.Decl_Kind := A_Generic_Package_Declaration;
         else
            Rec.Decl_Kind := A_Package_Declaration;
         end if;
         Rec.L1 := Make_List_1 (Def_Name, N);
         Rec.L2 := Make_List (Vis_Items, N);
         Rec.L3 := Make_List (Priv_Items, N);
         if Is_Generic then
            Rec.L5 := Gen_Formals;
         end if;
         Set_Node (N, Rec);
         if Is_Generic then
            Set_List_Parents (Gen_Formals, N);
         end if;
         return N;
      end;
   end Parse_Package_Decl_Or_Body;

   -- =========================================================================
   -- Task, Protected, and Entry Declarations / Bodies / Stubs
   -- =========================================================================

   function Parse_Entry_Decl_Or_Body
     (P       : Parse_State;
      Is_Body : Boolean := False) return Node_Id
   is
      Start_S : constant Source_Span := Cur (P).Span;
      Def_Id  : Node_Id;
      N       : Node_Id;
      Rec     : Node_Rec;
   begin
      Expect (P, Tok_Entry);
      Def_Id := Parse_Defining_Identifier (P);

      if Is_Body then
         declare
            Idx_Spec      : Node_Id := Nil_Node_Id;
            Params        : Node_Vecs.Vector;
            Barrier       : Node_Id;
            Body_Decls    : Node_Vecs.Vector;
            Body_Stmts    : Node_Vecs.Vector;
            Body_Handlers : Node_Vecs.Vector;
         begin
            -- Optional `(for defining_identifier in discrete_subtype_definition)`
            if Cur_Kind (P) = Tok_LParen and then Peek_Kind (P, 1) = Tok_For then
               declare
                  I_Start : constant Source_Span := Cur (P).Span;
                  I_Name  : Node_Id;
                  I_Sub   : Node_Id;
                  I_Rec   : Node_Rec;
               begin
                  Advance (P); -- '('
                  Advance (P); -- 'for'
                  I_Name := Parse_Defining_Identifier (P);
                  Expect (P, Tok_In, "in entry index specification");
                  I_Sub := A95_Parser.Exprs.Parse_Discrete_Range (P, For_Subtype => True);
                  Expect (P, Tok_RParen, "closing entry index specification");

                  Idx_Spec :=
                    New_Node (P.Unit, A_Declaration, Span_From (I_Start, Prev_Span (P)));
                  I_Rec := Get_Node (Idx_Spec);
                  I_Rec.Decl_Kind := An_Entry_Index_Specification;
                  I_Rec.L1        := Make_List_1 (I_Name, Idx_Spec);
                  I_Rec.C1        := I_Sub;
                  Set_Node (Idx_Spec, I_Rec);
                  Set_Parent (I_Sub, Idx_Spec);
               end;
            end if;

            Params := Parse_Parameter_Profile (P);

            Expect (P, Tok_When, "in entry body barrier");
            Barrier := A95_Parser.Exprs.Parse_Expression (P);
            Expect (P, Tok_Is, "in entry body");

            Parse_Declarative_Part (P, Body_Decls, Allow_Bodies => True);
            Expect (P, Tok_Begin, "in entry body");
            A95_Parser.Stmts.Parse_Statements (P, Body_Stmts);
            if Match (P, Tok_Exception) then
               A95_Parser.Stmts.Parse_Exception_Handlers (P, Body_Handlers);
            end if;
            Expect (P, Tok_End, "closing entry body");
            Check_Optional_End_Name (P, Def_Id, "entry body", Allow_Op => False);
            Expect (P, Tok_Semicolon, "after entry body");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := An_Entry_Body_Declaration;
            Rec.L1        := Make_List_1 (Def_Id, N);
            Rec.C1        := Idx_Spec;
            Rec.C2        := Barrier;
            Rec.L2        := Make_List (Params, N);
            Rec.L3        := Make_List (Body_Decls, N);
            Rec.L4        := Make_List (Body_Stmts, N);
            Rec.L5        := Make_List (Body_Handlers, N);
            Set_Node (N, Rec);
            Set_Parent (Idx_Spec, N);
            Set_Parent (Barrier, N);
            return N;
         end;
      else
         -- Entry declaration: `entry Id [(discrete_subtype_definition)] [formal_part];`
         declare
            Family_Def : Node_Id := Nil_Node_Id;
            Params     : Node_Vecs.Vector;
         begin
            if Cur_Kind (P) = Tok_LParen and then not Paren_Has_Top_Level (P, Tok_Colon) then
               Advance (P); -- '('
               Family_Def := A95_Parser.Exprs.Parse_Discrete_Range (P, For_Subtype => True);
               Expect (P, Tok_RParen, "closing entry family definition");
            end if;

            Params := Parse_Parameter_Profile (P);
            Expect (P, Tok_Semicolon, "after entry declaration");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := An_Entry_Declaration;
            Rec.L1        := Make_List_1 (Def_Id, N);
            Rec.C1        := Family_Def;
            Rec.L2        := Make_List (Params, N);
            Set_Node (N, Rec);
            Set_Parent (Family_Def, N);
            return N;
         end;
      end if;
   end Parse_Entry_Decl_Or_Body;

   procedure Parse_Task_Items
     (P     : Parse_State;
      Items : out Node_Vecs.Vector)
   is
   begin
      Node_Vecs.Clear (Items);
      while (Cur_Kind (P) /= Tok_End and then Cur_Kind (P) /= Tok_Private and then Cur_Kind (P) /= Tok_EOF) loop
         declare
            Start_Pos : constant Positive := P.Pos;
         begin
            case Cur_Kind (P) is
               when Tok_Entry =>
                  Node_Vecs.Append (Items, Parse_Entry_Decl_Or_Body (P, Is_Body => False));
               when Tok_For =>
                  Node_Vecs.Append (Items, A95_Parser.Stmts.Parse_Rep_Clause (P));
               when Tok_Pragma =>
                  Node_Vecs.Append (Items, Parse_Pragma (P));
               when others =>
                  Error_Cur
                    (P,
                     "unexpected token in task definition: " & Token_Kind_Image (Cur_Kind (P)));
                  Sync_To_Semicolon (P);
            end case;
            if P.Pos = Start_Pos and then Cur_Kind (P) /= Tok_EOF then
               Advance (P);
            end if;
         end;
      end loop;
   end Parse_Task_Items;

   function Parse_Task_Decl_Or_Body
     (P            : Parse_State;
      Allow_Bodies : Boolean := True) return Node_Id
   is
      Start_S   : constant Source_Span := Cur (P).Span;
      Def_Id    : Node_Id;
      Disc_Part : Node_Id := Nil_Node_Id;
      Task_Def  : Node_Id := Nil_Node_Id;
      Is_Type   : Boolean := False;
      N         : Node_Id;
      Rec       : Node_Rec;
   begin
      Expect (P, Tok_Task);

      -- Task body or stub
      if Match (P, Tok_Body) then
         if not Allow_Bodies then
            Error_Span (P, Start_S, "task body not allowed in this declarative region");
         end if;

         Def_Id := Parse_Defining_Identifier (P);
         Expect (P, Tok_Is, "in task body");

         if Match (P, Tok_Separate) then
            Expect (P, Tok_Semicolon, "after task body stub");
            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := A_Task_Body_Stub;
            Rec.L1        := Make_List_1 (Def_Id, N);
            Set_Node (N, Rec);
            return N;
         end if;

         declare
            Body_Decls    : Node_Vecs.Vector;
            Body_Stmts    : Node_Vecs.Vector;
            Body_Handlers : Node_Vecs.Vector;
         begin
            Parse_Declarative_Part (P, Body_Decls, Allow_Bodies => True);
            Expect (P, Tok_Begin, "in task body");
            A95_Parser.Stmts.Parse_Statements (P, Body_Stmts);
            if Match (P, Tok_Exception) then
               A95_Parser.Stmts.Parse_Exception_Handlers (P, Body_Handlers);
            end if;
            Expect (P, Tok_End, "closing task body");
            Check_Optional_End_Name (P, Def_Id, "task body", Allow_Op => False);
            Expect (P, Tok_Semicolon, "after task body");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := A_Task_Body_Declaration;
            Rec.L1        := Make_List_1 (Def_Id, N);
            Rec.L2        := Make_List (Body_Decls, N);
            Rec.L3        := Make_List (Body_Stmts, N);
            Rec.L4        := Make_List (Body_Handlers, N);
            Set_Node (N, Rec);
            return N;
         end;
      end if;

      -- Task type or single task declaration
      Is_Type := Match (P, Tok_Type);
      Def_Id  := Parse_Defining_Identifier (P);

      if Is_Type and then Cur_Kind (P) = Tok_LParen then
         Disc_Part := Parse_Discriminant_Part (P);
      end if;

      if Match (P, Tok_Is) then
         declare
            Def_Start  : constant Source_Span := Cur (P).Span;
            Vis_Items  : Node_Vecs.Vector;
            Priv_Items : Node_Vecs.Vector;
            D_Rec      : Node_Rec;
         begin
            Parse_Task_Items (P, Vis_Items);
            if Match (P, Tok_Private) then
               Parse_Task_Items (P, Priv_Items);
            end if;
            Expect (P, Tok_End, "closing task definition");
            Check_Optional_End_Name (P, Def_Id, "task", Allow_Op => False);

            Task_Def := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
            D_Rec := Get_Node (Task_Def);
            D_Rec.Def_Kind := A_Task_Definition;
            D_Rec.L1       := Make_List (Vis_Items, Task_Def);
            D_Rec.L2       := Make_List (Priv_Items, Task_Def);
            Set_Node (Task_Def, D_Rec);
         end;
      end if;

      Expect (P, Tok_Semicolon, "after task declaration");

      N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.L1 := Make_List_1 (Def_Id, N);
      if Is_Type then
         Rec.Decl_Kind := A_Task_Type_Declaration;
         Rec.C1        := Disc_Part;
         Rec.C2        := Task_Def;
         Set_Node (N, Rec);
         Set_Parent (Disc_Part, N);
         Set_Parent (Task_Def, N);
      else
         Rec.Decl_Kind := A_Single_Task_Declaration;
         Rec.C1        := Task_Def;
         Set_Node (N, Rec);
         Set_Parent (Task_Def, N);
      end if;
      return N;
   end Parse_Task_Decl_Or_Body;

   procedure Parse_Protected_Spec_Items
     (P                : Parse_State;
      Items            : out Node_Vecs.Vector;
      Allow_Components : Boolean)
   is
   begin
      Node_Vecs.Clear (Items);
      while (Cur_Kind (P) /= Tok_End and then Cur_Kind (P) /= Tok_Private and then Cur_Kind (P) /= Tok_EOF) loop
         declare
            Start_Pos : constant Positive := P.Pos;
         begin
            case Cur_Kind (P) is
               when Tok_Procedure | Tok_Function =>
                  Node_Vecs.Append (Items, Parse_Subprogram_Decl_Or_Body (P, Allow_Bodies => False));
               when Tok_Entry =>
                  Node_Vecs.Append (Items, Parse_Entry_Decl_Or_Body (P, Is_Body => False));
               when Tok_For =>
                  Node_Vecs.Append (Items, A95_Parser.Stmts.Parse_Rep_Clause (P));
               when Tok_Pragma =>
                  Node_Vecs.Append (Items, Parse_Pragma (P));
               when Tok_Ident =>
                  if Allow_Components then
                     Node_Vecs.Append (Items, Parse_Component_Declaration (P));
                  else
                     Error_Cur (P, "data components must appear in the private part of a protected definition");
                     Node_Vecs.Append (Items, Parse_Component_Declaration (P));
                  end if;
               when others =>
                  Error_Cur
                    (P,
                     "unexpected token in protected definition: " & Token_Kind_Image (Cur_Kind (P)));
                  Sync_To_Semicolon (P);
            end case;
            if P.Pos = Start_Pos and then Cur_Kind (P) /= Tok_EOF then
               Advance (P);
            end if;
         end;
      end loop;
   end Parse_Protected_Spec_Items;

   function Parse_Protected_Decl_Or_Body
     (P            : Parse_State;
      Allow_Bodies : Boolean := True) return Node_Id
   is
      Start_S   : constant Source_Span := Cur (P).Span;
      Def_Id    : Node_Id;
      Disc_Part : Node_Id := Nil_Node_Id;
      Prot_Def  : Node_Id := Nil_Node_Id;
      Is_Type   : Boolean := False;
      N         : Node_Id;
      Rec       : Node_Rec;
   begin
      Expect (P, Tok_Protected);

      -- Protected body or stub
      if Match (P, Tok_Body) then
         if not Allow_Bodies then
            Error_Span (P, Start_S, "protected body not allowed in this declarative region");
         end if;

         Def_Id := Parse_Defining_Identifier (P);
         Expect (P, Tok_Is, "in protected body");

         if Match (P, Tok_Separate) then
            Expect (P, Tok_Semicolon, "after protected body stub");
            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := A_Protected_Body_Stub;
            Rec.L1        := Make_List_1 (Def_Id, N);
            Set_Node (N, Rec);
            return N;
         end if;

         declare
            Op_Items : Node_Vecs.Vector;
         begin
            while (Cur_Kind (P) /= Tok_End and then Cur_Kind (P) /= Tok_EOF) loop
               declare
                  Start_Pos : constant Positive := P.Pos;
               begin
                  case Cur_Kind (P) is
                     when Tok_Procedure | Tok_Function =>
                        Node_Vecs.Append (Op_Items, Parse_Subprogram_Decl_Or_Body (P, Allow_Bodies => True));
                     when Tok_Entry =>
                        Node_Vecs.Append (Op_Items, Parse_Entry_Decl_Or_Body (P, Is_Body => True));
                     when Tok_For =>
                        Node_Vecs.Append (Op_Items, A95_Parser.Stmts.Parse_Rep_Clause (P));
                     when Tok_Pragma =>
                        Node_Vecs.Append (Op_Items, Parse_Pragma (P));
                     when others =>
                        Error_Cur
                          (P,
                           "unexpected token in protected body: "
                           & Token_Kind_Image (Cur_Kind (P)));
                        Sync_To_Semicolon (P);
                  end case;
                  if P.Pos = Start_Pos and then Cur_Kind (P) /= Tok_EOF then
                     Advance (P);
                  end if;
               end;
            end loop;

            Expect (P, Tok_End, "closing protected body");
            Check_Optional_End_Name (P, Def_Id, "protected body", Allow_Op => False);
            Expect (P, Tok_Semicolon, "after protected body");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := A_Protected_Body_Declaration;
            Rec.L1        := Make_List_1 (Def_Id, N);
            Rec.L2        := Make_List (Op_Items, N);
            Set_Node (N, Rec);
            return N;
         end;
      end if;

      -- Protected type or single protected declaration
      Is_Type := Match (P, Tok_Type);
      Def_Id  := Parse_Defining_Identifier (P);

      if Is_Type and then Cur_Kind (P) = Tok_LParen then
         Disc_Part := Parse_Discriminant_Part (P);
      end if;

      Expect (P, Tok_Is, "in protected declaration");

      declare
         Def_Start  : constant Source_Span := Cur (P).Span;
         Vis_Items  : Node_Vecs.Vector;
         Priv_Items : Node_Vecs.Vector;
         D_Rec      : Node_Rec;
      begin
         Parse_Protected_Spec_Items (P, Vis_Items, Allow_Components => False);
         if Match (P, Tok_Private) then
            Parse_Protected_Spec_Items (P, Priv_Items, Allow_Components => True);
         end if;
         Expect (P, Tok_End, "closing protected definition");
         Check_Optional_End_Name (P, Def_Id, "protected", Allow_Op => False);

         Prot_Def := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
         D_Rec := Get_Node (Prot_Def);
         D_Rec.Def_Kind := A_Protected_Definition;
         D_Rec.L1       := Make_List (Vis_Items, Prot_Def);
         D_Rec.L2       := Make_List (Priv_Items, Prot_Def);
         Set_Node (Prot_Def, D_Rec);
      end;

      Expect (P, Tok_Semicolon, "after protected declaration");

      N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.L1 := Make_List_1 (Def_Id, N);
      if Is_Type then
         Rec.Decl_Kind := A_Protected_Type_Declaration;
         Rec.C1        := Disc_Part;
         Rec.C2        := Prot_Def;
         Set_Node (N, Rec);
         Set_Parent (Disc_Part, N);
         Set_Parent (Prot_Def, N);
      else
         Rec.Decl_Kind := A_Single_Protected_Declaration;
         Rec.C1        := Prot_Def;
         Set_Node (N, Rec);
         Set_Parent (Prot_Def, N);
      end if;
      return N;
   end Parse_Protected_Decl_Or_Body;

   -- =========================================================================
   -- Generic Declarations, Formal Parameters, and Generic Renamings
   -- =========================================================================

   function Parse_Formal_Type_Decl (P : Parse_State) return Node_Id is
      Start_S   : constant Source_Span := Cur (P).Span;
      Def_Id    : Node_Id;
      Disc_Part : Node_Id := Nil_Node_Id;
      View      : Node_Id := Nil_Node_Id;
      N         : Node_Id;
      Rec       : Node_Rec;
   begin
      Expect (P, Tok_Type);
      Def_Id := Parse_Defining_Identifier (P);
      if Cur_Kind (P) = Tok_LParen then
         Disc_Part := Parse_Discriminant_Part (P);
      end if;
      Expect (P, Tok_Is, "in formal type declaration");

      declare
         Def_Start : constant Source_Span := Cur (P).Span;
         VRec      : Node_Rec;
      begin
         case Cur_Kind (P) is
            when Tok_LParen =>
               -- Formal discrete type: `(<>)`
               Advance (P);
               Expect (P, Tok_Box, "in formal discrete type");
               Expect (P, Tok_RParen, "closing formal discrete type");
               View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
               VRec := Get_Node (View);
               VRec.Def_Kind         := A_Formal_Type_Definition;
               VRec.Formal_Type_Kind := A_Formal_Discrete_Type_Definition;
               Set_Node (View, VRec);

            when Tok_Range =>
               -- Formal signed integer type: `range <>`
               Advance (P);
               Expect (P, Tok_Box, "in formal signed integer type");
               View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
               VRec := Get_Node (View);
               VRec.Def_Kind         := A_Formal_Type_Definition;
               VRec.Formal_Type_Kind := A_Formal_Signed_Integer_Type_Definition;
               Set_Node (View, VRec);

            when Tok_Mod =>
               -- Formal modular type: `mod <>`
               Advance (P);
               Expect (P, Tok_Box, "in formal modular type");
               View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
               VRec := Get_Node (View);
               VRec.Def_Kind         := A_Formal_Type_Definition;
               VRec.Formal_Type_Kind := A_Formal_Modular_Type_Definition;
               Set_Node (View, VRec);

            when Tok_Digits =>
               -- Formal floating point type: `digits <>`
               Advance (P);
               Expect (P, Tok_Box, "in formal floating point type");
               View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
               VRec := Get_Node (View);
               VRec.Def_Kind         := A_Formal_Type_Definition;
               VRec.Formal_Type_Kind := A_Formal_Floating_Point_Definition;
               Set_Node (View, VRec);

            when Tok_Delta =>
               -- Formal ordinary fixed (`delta <>`) or decimal fixed (`delta <> digits <>`)
               Advance (P);
               Expect (P, Tok_Box, "in formal fixed point type");
               declare
                  Is_Decimal : Boolean := False;
               begin
                  if Match (P, Tok_Digits) then
                     Expect (P, Tok_Box, "in formal decimal fixed point type");
                     Is_Decimal := True;
                  end if;
                  View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                  VRec := Get_Node (View);
                  VRec.Def_Kind := A_Formal_Type_Definition;
                  if Is_Decimal then
                     VRec.Formal_Type_Kind := A_Formal_Decimal_Fixed_Point_Definition;
                  else
                     VRec.Formal_Type_Kind := A_Formal_Ordinary_Fixed_Point_Definition;
                  end if;
                  Set_Node (View, VRec);
               end;

            when Tok_Array =>
               View := Parse_Array_Type_Def (P, For_Formal => True);

            when Tok_Access =>
               View := Parse_Access_Type_Def (P, For_Formal => True);

            when Tok_Abstract | Tok_New | Tok_Tagged | Tok_Limited | Tok_Private =>
               declare
                  Is_Abs  : constant Boolean := Match (P, Tok_Abstract);
                  Is_Tag  : Boolean := False;
                  Is_Lim  : Boolean := False;
                  Has_Prv : Boolean := False;
               begin
                  if Match (P, Tok_New) then
                     -- Formal derived type: `[abstract] new subtype_mark [with private]`
                     declare
                        Mark : constant Node_Id := A95_Parser.Exprs.Parse_Subtype_Mark (P);
                     begin
                        if Match (P, Tok_With) then
                           Expect (P, Tok_Private, "in formal derived type");
                           Has_Prv := True;
                        end if;
                        View :=
                          New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                        VRec := Get_Node (View);
                        VRec.Def_Kind         := A_Formal_Type_Definition;
                        VRec.Formal_Type_Kind := A_Formal_Derived_Type_Definition;
                        VRec.C1               := Mark;
                        VRec.Is_Abstract      := Is_Abs;
                        VRec.Is_Private       := Has_Prv;
                        VRec.Trait_Kind       := Make_Trait (Is_Abs, False, Has_Prv);
                        Set_Node (View, VRec);
                        Set_Parent (Mark, View);
                     end;
                  else
                     -- Formal private type: `[[abstract] tagged] [limited] private`
                     Is_Tag := Match (P, Tok_Tagged);
                     Is_Lim := Match (P, Tok_Limited);
                     if not Is_Tag and then Cur_Kind (P) = Tok_Tagged then
                        Is_Tag := Match (P, Tok_Tagged);
                     end if;
                     Expect (P, Tok_Private, "in formal private type definition");

                     View := New_Node (P.Unit, A_Definition, Span_From (Def_Start, Prev_Span (P)));
                     VRec := Get_Node (View);
                     VRec.Def_Kind := A_Formal_Type_Definition;
                     if Is_Tag then
                        VRec.Formal_Type_Kind := A_Formal_Tagged_Private_Type_Definition;
                     else
                        VRec.Formal_Type_Kind := A_Formal_Private_Type_Definition;
                     end if;
                     VRec.Is_Abstract := Is_Abs;
                     VRec.Is_Tagged   := Is_Tag;
                     VRec.Is_Limited  := Is_Lim;
                     VRec.Is_Private  := True;
                     VRec.Trait_Kind  := Make_Trait (Is_Abs, Is_Lim, True);
                     Set_Node (View, VRec);
                  end if;
               end;

            when others =>
               Error_Cur
                 (P,
                  "expected formal type definition, found " & Token_Kind_Image (Cur_Kind (P)));
               Sync_To_Semicolon (P);
               N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
               Rec := Get_Node (N);
               Rec.Decl_Kind := A_Formal_Type_Declaration;
               Rec.L1        := Make_List_1 (Def_Id, N);
               Rec.C1        := Disc_Part;
               Set_Node (N, Rec);
               Set_Parent (Disc_Part, N);
               return N;
         end case;
      end;

      Expect (P, Tok_Semicolon, "after formal type declaration");

      N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Decl_Kind := A_Formal_Type_Declaration;
      Rec.L1        := Make_List_1 (Def_Id, N);
      Rec.C1        := Disc_Part;
      Rec.C2        := View;
      Set_Node (N, Rec);
      Set_Parent (Disc_Part, N);
      Set_Parent (View, N);
      return N;
   end Parse_Formal_Type_Decl;

   function Parse_Formal_Object_Decl (P : Parse_State) return Node_Id is
      Start_S  : constant Source_Span := Cur (P).Span;
      Names    : constant Node_Vecs.Vector := Parse_Defining_Identifier_List (P);
      Mode     : Mode_Kinds := A_Default_In_Mode;
      Mark     : Node_Id;
      Def_Expr : Node_Id := Nil_Node_Id;
      N        : Node_Id;
      Rec      : Node_Rec;
   begin
      Expect (P, Tok_Colon, "in formal object declaration");
      if Match (P, Tok_In) then
         if Match (P, Tok_Out) then
            Mode := An_In_Out_Mode;
         else
            Mode := An_In_Mode;
         end if;
      elsif Match (P, Tok_Out) then
         Mode := An_Out_Mode;
      else
         Mode := A_Default_In_Mode;
      end if;

      Mark := A95_Parser.Exprs.Parse_Subtype_Mark (P);
      if Match (P, Tok_Assign) then
         Def_Expr := A95_Parser.Exprs.Parse_Expression (P);
      end if;
      Expect (P, Tok_Semicolon, "after formal object declaration");

      N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Decl_Kind := A_Formal_Object_Declaration;
      Rec.Mode_Kind := Mode;
      Rec.L1        := Make_List (Names, N);
      Rec.C1        := Mark;
      Rec.C2        := Def_Expr;
      Set_Node (N, Rec);
      Set_Parent (Mark, N);
      Set_Parent (Def_Expr, N);
      return N;
   end Parse_Formal_Object_Decl;

   function Parse_Formal_With_Decl (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
      N       : Node_Id;
      Rec     : Node_Rec;
   begin
      Expect (P, Tok_With);

      -- Formal package declaration: `with package P is new G (<> | actuals);`
      if Match (P, Tok_Package) then
         declare
            Def_Id   : constant Node_Id := Parse_Defining_Identifier (P);
            Gen_Name : Node_Id;
            Actuals  : Node_Vecs.Vector;
            Has_Box  : Boolean := False;
         begin
            Expect (P, Tok_Is, "in formal package declaration");
            Expect (P, Tok_New, "in formal package declaration");
            Gen_Name := Parse_Dotted_Name (P, Allow_Op => False);

            if Cur_Kind (P) = Tok_LParen then
               if Peek_Kind (P, 1) = Tok_Box then
                  Advance (P); -- '('
                  Advance (P); -- '<>'
                  Expect (P, Tok_RParen, "closing formal package box");
                  Has_Box := True;
               else
                  Actuals := Parse_Generic_Actual_Part (P);
               end if;
            end if;

            Expect (P, Tok_Semicolon, "after formal package declaration");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            if Has_Box then
               Rec.Decl_Kind := A_Formal_Package_Declaration_With_Box;
            else
               Rec.Decl_Kind := A_Formal_Package_Declaration;
            end if;
            Rec.L1 := Make_List_1 (Def_Id, N);
            Rec.C1 := Gen_Name;
            Rec.L2 := Make_List (Actuals, N);
            Set_Node (N, Rec);
            Set_Parent (Gen_Name, N);
            return N;
         end;
      end if;

      -- Formal subprogram declaration: `with procedure/function ... [is <> | is Default];`
      declare
         Is_Func  : Boolean := False;
         Def_Name : Node_Id;
         Params   : Node_Vecs.Vector;
         Ret_Mark : Node_Id := Nil_Node_Id;
         Def_Kind : Subprogram_Default_Kinds := A_Nil_Default;
         Def_Subp : Node_Id := Nil_Node_Id;
      begin
         if Match (P, Tok_Function) then
            Is_Func  := True;
            Def_Name := Parse_Defining_Designator (P);
         else
            Expect (P, Tok_Procedure, "in formal subprogram declaration");
            Is_Func  := False;
            Def_Name := Parse_Defining_Program_Unit_Name (P);
         end if;

         Params := Parse_Parameter_Profile (P);
         if Is_Func then
            Adjust_Unary_Operator (Def_Name, Params);
            Expect (P, Tok_Return, "in formal function declaration");
            Ret_Mark := A95_Parser.Exprs.Parse_Subtype_Mark (P);
         end if;

         if Match (P, Tok_Is) then
            if Match (P, Tok_Box) then
               Def_Kind := A_Box_Default;
            else
               Def_Kind := A_Name_Default;
               Def_Subp := A95_Parser.Exprs.Parse_Name (P);
            end if;
         else
            Def_Kind := A_Nil_Default;
         end if;

         Expect (P, Tok_Semicolon, "after formal subprogram declaration");

         N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
         Rec := Get_Node (N);
         if Is_Func then
            Rec.Decl_Kind := A_Formal_Function_Declaration;
         else
            Rec.Decl_Kind := A_Formal_Procedure_Declaration;
         end if;
         Rec.Default_Kind := Def_Kind;
         Rec.L1           := Make_List_1 (Def_Name, N);
         Rec.L2           := Make_List (Params, N);
         Rec.C1           := Ret_Mark;
         Rec.C2           := Def_Subp;
         Set_Node (N, Rec);
         Set_Parent (Ret_Mark, N);
         Set_Parent (Def_Subp, N);
         return N;
      end;
   end Parse_Formal_With_Decl;

   -- Check if tokens starting at `package/procedure/function` form a generic renaming:
   --   package/procedure/function <Dotted_Name> renames ...
   function Looks_Like_Generic_Renaming (P : Parse_State) return Boolean is
      Off : Natural := 1;
   begin
      if (Cur_Kind (P) /= Tok_Package and then Cur_Kind (P) /= Tok_Procedure and then Cur_Kind (P) /= Tok_Function) then
         return False;
      end if;

      if Cur_Kind (P) = Tok_Function and then Peek_Kind (P, Off) = Tok_String_Lit then
         Off := Off + 1;
      elsif Peek_Kind (P, Off) = Tok_Ident then
         Off := Off + 1;
         while Peek_Kind (P, Off) = Tok_Dot loop
            Off := Off + 1;
            if Peek_Kind (P, Off) = Tok_Ident then
               Off := Off + 1;
            else
               return False;
            end if;
         end loop;
      else
         return False;
      end if;

      return Peek_Kind (P, Off) = Tok_Renames;
   end Looks_Like_Generic_Renaming;

   function Parse_Generic_Decl (P : Parse_State) return Node_Id is
      Start_S : constant Source_Span := Cur (P).Span;
      Formals : Node_Vecs.Vector;
   begin
      Expect (P, Tok_Generic);

      -- Generic renaming declaration: `generic package/procedure/function N renames G;`
      if Looks_Like_Generic_Renaming (P) then
         declare
            DK       : Declaration_Kinds;
            Is_Func  : Boolean := False;
            Def_Name : Node_Id;
            Renamed  : Node_Id;
            N        : Node_Id;
            Rec      : Node_Rec;
         begin
            if Match (P, Tok_Package) then
               DK       := A_Generic_Package_Renaming_Declaration;
               Def_Name := Parse_Defining_Program_Unit_Name (P);
            elsif Match (P, Tok_Procedure) then
               DK       := A_Generic_Procedure_Renaming_Declaration;
               Def_Name := Parse_Defining_Program_Unit_Name (P);
            else
               Expect (P, Tok_Function);
               DK       := A_Generic_Function_Renaming_Declaration;
               Is_Func  := True;
               Def_Name := Parse_Defining_Designator (P);
            end if;

            Expect (P, Tok_Renames, "in generic renaming declaration");
            Renamed := Parse_Dotted_Name (P, Allow_Op => Is_Func);
            Expect (P, Tok_Semicolon, "after generic renaming declaration");

            N := New_Node (P.Unit, A_Declaration, Span_From (Start_S, Prev_Span (P)));
            Rec := Get_Node (N);
            Rec.Decl_Kind := DK;
            Rec.L1        := Make_List_1 (Def_Name, N);
            Rec.C2        := Renamed;
            Set_Node (N, Rec);
            Set_Parent (Renamed, N);
            return N;
         end;
      end if;

      -- Generic formal part: {generic_formal_parameter_declaration | use_clause | pragma}
      while (Cur_Kind (P) /= Tok_Package and then Cur_Kind (P) /= Tok_Procedure and then Cur_Kind (P) /= Tok_Function and then Cur_Kind (P) /= Tok_EOF) loop
         declare
            Start_Pos : constant Positive := P.Pos;
         begin
            case Cur_Kind (P) is
               when Tok_Type =>
                  Node_Vecs.Append (Formals, Parse_Formal_Type_Decl (P));
               when Tok_With =>
                  Node_Vecs.Append (Formals, Parse_Formal_With_Decl (P));
               when Tok_Use =>
                  Node_Vecs.Append (Formals, Parse_Use_Clause (P));
               when Tok_Pragma =>
                  Node_Vecs.Append (Formals, Parse_Pragma (P));
               when Tok_Ident =>
                  Node_Vecs.Append (Formals, Parse_Formal_Object_Decl (P));
               when others =>
                  Error_Cur
                    (P,
                     "unexpected token in generic formal part: "
                     & Token_Kind_Image (Cur_Kind (P)));
                  Sync_To_Semicolon (P);
            end case;
            if P.Pos = Start_Pos and then Cur_Kind (P) /= Tok_EOF then
               Advance (P);
            end if;
         end;
      end loop;

      declare
         Gen_Slice : constant List_Slice := Make_List (Formals, Nil_Node_Id);
         Result    : Node_Id := Nil_Node_Id;
         Rec       : Node_Rec;
      begin
         if Cur_Kind (P) = Tok_Package then
            Result :=
              Parse_Package_Decl_Or_Body
                (P, Allow_Bodies => False, Is_Generic => True, Gen_Formals => Gen_Slice);
         elsif (Cur_Kind (P) = Tok_Procedure or else Cur_Kind (P) = Tok_Function) then
            Result :=
              Parse_Subprogram_Decl_Or_Body
                (P, Allow_Bodies => False, Is_Generic => True, Gen_Formals => Gen_Slice);
         else
            Error_Cur
              (P,
               "expected 'package', 'procedure', or 'function' after generic formal part, found "
               & Token_Kind_Image (Cur_Kind (P)));
            return Nil_Node_Id;
         end if;

         if Node_Valid (Result) then
            Rec := Get_Node (Result);
            Rec.Span := Span_From (Start_S, Rec.Span);
            Set_Node (Result, Rec);
         end if;
         return Result;
      end;
   end Parse_Generic_Decl;

   -- =========================================================================
   -- Declarative Part, Declarative Item, Library Item, Subunit
   -- =========================================================================

   function Parse_Decl_Item
     (P            : Parse_State;
      Allow_Bodies : Boolean := True) return Node_Id
   is
   begin
      case Cur_Kind (P) is
         when Tok_Type =>
            return Parse_Type_Decl (P);
         when Tok_Subtype =>
            return Parse_Subtype_Decl (P);
         when Tok_Procedure | Tok_Function =>
            return Parse_Subprogram_Decl_Or_Body (P, Allow_Bodies => Allow_Bodies);
         when Tok_Package =>
            return Parse_Package_Decl_Or_Body (P, Allow_Bodies => Allow_Bodies);
         when Tok_Task =>
            return Parse_Task_Decl_Or_Body (P, Allow_Bodies => Allow_Bodies);
         when Tok_Protected =>
            return Parse_Protected_Decl_Or_Body (P, Allow_Bodies => Allow_Bodies);
         when Tok_Generic =>
            return Parse_Generic_Decl (P);
         when Tok_Use =>
            return Parse_Use_Clause (P);
         when Tok_Pragma =>
            return Parse_Pragma (P);
         when Tok_For =>
            return A95_Parser.Stmts.Parse_Rep_Clause (P);
         when Tok_Ident =>
            return Parse_Object_Or_Exception_Decl (P);
         when others =>
            Error_Cur
              (P,
               "unexpected token in declarative part: " & Token_Kind_Image (Cur_Kind (P)));
            Sync_To_Semicolon (P);
            return Nil_Node_Id;
      end case;
   end Parse_Decl_Item;

   procedure Parse_Declarative_Part
     (P            : Parse_State;
      Items        : out Node_Vecs.Vector;
      Allow_Bodies : Boolean := True)
   is
   begin
      Node_Vecs.Clear (Items);

      while (Cur_Kind (P) /= Tok_Begin and then Cur_Kind (P) /= Tok_End and then Cur_Kind (P) /= Tok_Private and then Cur_Kind (P) /= Tok_Exception and then Cur_Kind (P) /= Tok_EOF) loop
         declare
            Start_Pos : constant Positive := P.Pos;
            Item      : constant Node_Id := Parse_Decl_Item (P, Allow_Bodies => Allow_Bodies);
         begin
            if Node_Valid (Item) then
               Node_Vecs.Append (Items, Item);
            end if;
            if P.Pos = Start_Pos and then Cur_Kind (P) /= Tok_EOF then
               Advance (P);
            end if;
         end;
      end loop;
   end Parse_Declarative_Part;

   function Parse_Library_Item
     (P          : Parse_State;
      Is_Private : Boolean := False) return Node_Id
   is
      N   : Node_Id := Nil_Node_Id;
      Rec : Node_Rec;
   begin
      case Cur_Kind (P) is
         when Tok_Package =>
            N := Parse_Package_Decl_Or_Body (P, Allow_Bodies => True);
         when Tok_Procedure | Tok_Function =>
            N := Parse_Subprogram_Decl_Or_Body (P, Allow_Bodies => True);
         when Tok_Generic =>
            N := Parse_Generic_Decl (P);
         when others =>
            Error_Cur
              (P,
               "expected library unit declaration or body, found "
               & Token_Kind_Image (Cur_Kind (P)));
            Sync_To_Semicolon (P);
            return Nil_Node_Id;
      end case;

      if Is_Private and then Node_Valid (N) then
         Rec := Get_Node (N);
         Rec.Is_Private := True;
         Set_Node (N, Rec);
      end if;

      return N;
   end Parse_Library_Item;

   procedure Parse_Subunit
     (P           : Parse_State;
      Parent_Name : out Unbounded_String;
      Result      : out Node_Id)
   is
      Parent_Node : Node_Id;
   begin
      Parent_Name := Null_Unbounded_String;
      Expect (P, Tok_Separate);
      Expect (P, Tok_LParen, "in subunit header");
      Parent_Node := Parse_Dotted_Name (P, Allow_Op => False);
      Parent_Name := To_Unbounded_String (Dotted_Name_Of (Parent_Node));
      Expect (P, Tok_RParen, "closing subunit parent name");

      case Cur_Kind (P) is
         when Tok_Procedure | Tok_Function =>
            Result := Parse_Subprogram_Decl_Or_Body (P, Allow_Bodies => True);
         when Tok_Package =>
            Result := Parse_Package_Decl_Or_Body (P, Allow_Bodies => True);
         when Tok_Task =>
            Result := Parse_Task_Decl_Or_Body (P, Allow_Bodies => True);
         when Tok_Protected =>
            Result := Parse_Protected_Decl_Or_Body (P, Allow_Bodies => True);
         when others =>
            Error_Cur
              (P,
               "expected proper body after 'separate (...)', found "
               & Token_Kind_Image (Cur_Kind (P)));
            Sync_To_Semicolon (P);
            Result := Nil_Node_Id;
      end case;
   end Parse_Subunit;

end A95_Parser.Decls;
