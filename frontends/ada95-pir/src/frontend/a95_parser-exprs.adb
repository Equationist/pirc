-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 expressions, names, aggregates, attributes, qualified expressions,
-- allocators, and discrete ranges parser (RM 3.5, 3.6.1, 3.8.1, 4.1-4.8).

with A95_Parser.Decls;

package body A95_Parser.Exprs is

   use Asis;
   use Asis.Store;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Node_Span (N : Node_Id) return Source_Span is
   begin
      if Node_Valid (N) then
         return Get_Node (N).Span;
      end if;
      return Nil_Source_Span;
   end Node_Span;

   procedure Link_Child (Child : Node_Id; Parent : Node_Id) is
   begin
      if Node_Valid (Child) and then Node_Valid (Parent) then
         Set_Parent (Child, Parent);
      end if;
   end Link_Child;

   function Make_Ident_Node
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
   end Make_Ident_Node;

   function Make_Op_Symbol_Node
     (P       : Parse_State;
      Op_Kind : Operator_Kinds;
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
   end Make_Op_Symbol_Node;

   function Make_Param_Assoc
     (P      : Parse_State;
      Formal : Node_Id;
      Actual : Node_Id;
      Sp     : Source_Span) return Node_Id
   is
      N   : constant Node_Id := New_Node (P.Unit, An_Association, Sp);
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Assoc_Kind := A_Parameter_Association;
      Rec.C1         := Formal;
      Rec.C2         := Actual;
      Set_Node (N, Rec);
      Link_Child (Formal, N);
      Link_Child (Actual, N);
      return N;
   end Make_Param_Assoc;

   function Make_Binary_Op_Call
     (P       : Parse_State;
      Op_Kind : Operator_Kinds;
      Op_Img  : String;
      Op_Span : Source_Span;
      Left    : Node_Id;
      Right   : Node_Id) return Node_Id
   is
      Full_Sp : constant Source_Span := Span_From (Node_Span (Left), Node_Span (Right));
      Op_Node : constant Node_Id :=
        Make_Op_Symbol_Node (P, Op_Kind, Intern ("""" & Op_Img & """"), Op_Span);
      A1      : constant Node_Id := Make_Param_Assoc (P, Nil_Node_Id, Left, Node_Span (Left));
      A2      : constant Node_Id := Make_Param_Assoc (P, Nil_Node_Id, Right, Node_Span (Right));
      Call    : constant Node_Id := New_Node (P.Unit, An_Expression, Full_Sp);
      Rec     : Node_Rec := Get_Node (Call);
   begin
      Rec.Expr_Kind      := A_Function_Call;
      Rec.Is_Prefix_Call := False;
      Rec.C1             := Op_Node;
      Rec.L1             := Make_List_2 (A1, A2, Parent => Call);
      Set_Node (Call, Rec);
      Link_Child (Op_Node, Call);
      return Call;
   end Make_Binary_Op_Call;

   function Make_Unary_Op_Call
     (P       : Parse_State;
      Op_Kind : Operator_Kinds;
      Op_Img  : String;
      Op_Span : Source_Span;
      Operand : Node_Id) return Node_Id
   is
      Full_Sp : constant Source_Span := Span_From (Op_Span, Node_Span (Operand));
      Op_Node : constant Node_Id :=
        Make_Op_Symbol_Node (P, Op_Kind, Intern ("""" & Op_Img & """"), Op_Span);
      A1      : constant Node_Id := Make_Param_Assoc (P, Nil_Node_Id, Operand, Node_Span (Operand));
      Call    : constant Node_Id := New_Node (P.Unit, An_Expression, Full_Sp);
      Rec     : Node_Rec := Get_Node (Call);
   begin
      Rec.Expr_Kind      := A_Function_Call;
      Rec.Is_Prefix_Call := False;
      Rec.C1             := Op_Node;
      Rec.L1             := Make_List_1 (A1, Parent => Call);
      Set_Node (Call, Rec);
      Link_Child (Op_Node, Call);
      return Call;
   end Make_Unary_Op_Call;

   function Is_Range_Attr (N : Node_Id) return Boolean is
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         return Rec.Elem_Kind = An_Expression
           and then Rec.Expr_Kind = An_Attribute_Reference
           and then Rec.Attr_Kind = A_Range_Attribute;
      end;
   end Is_Range_Attr;

   function Is_Subtype_Mark_Shape (N : Node_Id) return Boolean is
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Expression then
            return False;
         end if;
         case Rec.Expr_Kind is
            when An_Identifier | A_Selected_Component =>
               return True;
            when An_Attribute_Reference =>
               return Rec.Attr_Kind in A_Base_Attribute | A_Class_Attribute;
            when others =>
               return False;
         end case;
      end;
   end Is_Subtype_Mark_Shape;

   function Attr_Designator_Name (Tok : Token) return Name_Id is
   begin
      if Tok.Text /= Nil_Name_Id then
         return Tok.Text;
      end if;
      case Tok.Kind is
         when Tok_Range  => return Intern ("Range");
         when Tok_Digits => return Intern ("Digits");
         when Tok_Delta  => return Intern ("Delta");
         when Tok_Access => return Intern ("Access");
         when Tok_Mod    => return Intern ("Mod");
         when others     => return Intern (Token_Kind_Image (Tok.Kind));
      end case;
   end Attr_Designator_Name;

   function Make_Simple_Range_Constraint
     (P  : Parse_State;
      Lo : Node_Id;
      Hi : Node_Id) return Node_Id
   is
      End_Sp : constant Source_Span :=
        (if Node_Valid (Hi) then Node_Span (Hi) else Node_Span (Lo));
      N      : constant Node_Id :=
        New_Node (P.Unit, A_Definition, Span_From (Node_Span (Lo), End_Sp));
      Rec    : Node_Rec := Get_Node (N);
   begin
      Rec.Def_Kind        := A_Constraint;
      Rec.Constraint_Kind := A_Simple_Expression_Range;
      Rec.C1              := Lo;
      Rec.C2              := Hi;
      Set_Node (N, Rec);
      Link_Child (Lo, N);
      Link_Child (Hi, N);
      return N;
   end Make_Simple_Range_Constraint;

   function Make_Attr_Range_Constraint
     (P    : Parse_State;
      Attr : Node_Id) return Node_Id
   is
      N   : constant Node_Id := New_Node (P.Unit, A_Definition, Node_Span (Attr));
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Def_Kind        := A_Constraint;
      Rec.Constraint_Kind := A_Range_Attribute_Reference;
      Rec.C3              := Attr;
      Set_Node (N, Rec);
      Link_Child (Attr, N);
      return N;
   end Make_Attr_Range_Constraint;

   function Make_Discrete_Simple_Range
     (P           : Parse_State;
      Lo          : Node_Id;
      Hi          : Node_Id;
      For_Subtype : Boolean := False) return Node_Id
   is
      N   : constant Node_Id :=
        New_Node (P.Unit, A_Definition, Span_From (Node_Span (Lo), Node_Span (Hi)));
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Def_Kind        :=
        (if For_Subtype then A_Discrete_Subtype_Definition else A_Discrete_Range);
      Rec.Disc_Range_Kind := A_Discrete_Simple_Expression_Range;
      Rec.C1              := Lo;
      Rec.C2              := Hi;
      Set_Node (N, Rec);
      Link_Child (Lo, N);
      Link_Child (Hi, N);
      return N;
   end Make_Discrete_Simple_Range;

   function Make_Discrete_Attr_Range
     (P           : Parse_State;
      Attr        : Node_Id;
      For_Subtype : Boolean := False) return Node_Id
   is
      N   : constant Node_Id := New_Node (P.Unit, A_Definition, Node_Span (Attr));
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Def_Kind        :=
        (if For_Subtype then A_Discrete_Subtype_Definition else A_Discrete_Range);
      Rec.Disc_Range_Kind := A_Discrete_Range_Attribute_Reference;
      Rec.C3              := Attr;
      Set_Node (N, Rec);
      Link_Child (Attr, N);
      return N;
   end Make_Discrete_Attr_Range;

   function Make_Discrete_Subtype_Ind
     (P           : Parse_State;
      Mark        : Node_Id;
      Constr      : Node_Id;
      For_Subtype : Boolean := False) return Node_Id
   is
      End_Sp : constant Source_Span :=
        (if Node_Valid (Constr) then Node_Span (Constr) else Node_Span (Mark));
      N      : constant Node_Id :=
        New_Node (P.Unit, A_Definition, Span_From (Node_Span (Mark), End_Sp));
      Rec    : Node_Rec := Get_Node (N);
   begin
      Rec.Def_Kind        :=
        (if For_Subtype then A_Discrete_Subtype_Definition else A_Discrete_Range);
      Rec.Disc_Range_Kind := A_Discrete_Subtype_Indication;
      Rec.C1              := Mark;
      Rec.C2              := Constr;
      Set_Node (N, Rec);
      Link_Child (Mark, N);
      Link_Child (Constr, N);
      return N;
   end Make_Discrete_Subtype_Ind;

   function Make_Others_Choice (P : Parse_State; Sp : Source_Span) return Node_Id is
      N   : constant Node_Id := New_Node (P.Unit, A_Definition, Sp);
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Def_Kind := An_Others_Choice;
      Set_Node (N, Rec);
      return N;
   end Make_Others_Choice;

   -- Refine unary "+"/"-" operator kind for single-argument prefix calls like "-"(X)
   procedure Maybe_Refine_Unary_Prefix_Op (Prefix : Node_Id; Arg_Count : Natural) is
   begin
      if Arg_Count /= 1 or else not Node_Valid (Prefix) then
         return;
      end if;
      declare
         Target : Node_Id := Prefix;
         Rec    : Node_Rec := Get_Node (Target);
      begin
         if Rec.Expr_Kind = A_Selected_Component and then Node_Valid (Rec.C2) then
            Target := Rec.C2;
            Rec := Get_Node (Target);
         end if;
         if Rec.Expr_Kind = An_Operator_Symbol then
            if Rec.Op_Kind = A_Plus_Operator then
               Rec.Op_Kind := A_Unary_Plus_Operator;
               Set_Node (Target, Rec);
            elsif Rec.Op_Kind = A_Minus_Operator then
               Rec.Op_Kind := A_Unary_Minus_Operator;
               Set_Node (Target, Rec);
            end if;
         end if;
      end;
   end Maybe_Refine_Unary_Prefix_Op;

   -- Forward declarations for factored relation/expression continuations
   function Finish_Relation (P : in out Parse_State; First : Node_Id) return Node_Id;
   function Finish_Expression (P : in out Parse_State; First_Rel : Node_Id) return Node_Id;

   -- =========================================================================
   -- Expression Hierarchy (RM 4.4)
   -- =========================================================================

   function Finish_Expression (P : in out Parse_State; First_Rel : Node_Id) return Node_Id is
      type Logic_Op_Kind is
        (Logic_None, Logic_And, Logic_And_Then, Logic_Or, Logic_Or_Else, Logic_Xor);

      Left         : Node_Id := First_Rel;
      Active_Logic : Logic_Op_Kind := Logic_None;
   begin
      while Cur_Kind (P) in Tok_And | Tok_Or | Tok_Xor loop
         declare
            Op_Sp      : Source_Span := Cur (P).Span;
            Next_Logic : Logic_Op_Kind;
            Right      : Node_Id;
         begin
            case Cur_Kind (P) is
               when Tok_And =>
                  Advance (P);
                  if Cur_Kind (P) = Tok_Then then
                     Op_Sp := Span_From (Op_Sp, Cur (P).Span);
                     Advance (P);
                     Next_Logic := Logic_And_Then;
                  else
                     Next_Logic := Logic_And;
                  end if;

               when Tok_Or =>
                  Advance (P);
                  if Cur_Kind (P) = Tok_Else then
                     Op_Sp := Span_From (Op_Sp, Cur (P).Span);
                     Advance (P);
                     Next_Logic := Logic_Or_Else;
                  else
                     Next_Logic := Logic_Or;
                  end if;

               when Tok_Xor =>
                  Advance (P);
                  Next_Logic := Logic_Xor;

               when others =>
                  exit;
            end case;

            if Active_Logic = Logic_None then
               Active_Logic := Next_Logic;
            elsif Active_Logic /= Next_Logic then
               Error_Span
                 (P, Op_Sp,
                  "cannot mix different logical operators without parentheses");
            end if;

            Right := Parse_Relation (P);

            case Next_Logic is
               when Logic_And_Then =>
                  declare
                     N   : constant Node_Id :=
                       New_Node
                         (P.Unit, An_Expression,
                          Span_From (Node_Span (Left), Node_Span (Right)));
                     Rec : Node_Rec := Get_Node (N);
                  begin
                     Rec.Expr_Kind := An_And_Then_Short_Circuit;
                     Rec.C1        := Left;
                     Rec.C2        := Right;
                     Set_Node (N, Rec);
                     Link_Child (Left, N);
                     Link_Child (Right, N);
                     Left := N;
                  end;

               when Logic_Or_Else =>
                  declare
                     N   : constant Node_Id :=
                       New_Node
                         (P.Unit, An_Expression,
                          Span_From (Node_Span (Left), Node_Span (Right)));
                     Rec : Node_Rec := Get_Node (N);
                  begin
                     Rec.Expr_Kind := An_Or_Else_Short_Circuit;
                     Rec.C1        := Left;
                     Rec.C2        := Right;
                     Set_Node (N, Rec);
                     Link_Child (Left, N);
                     Link_Child (Right, N);
                     Left := N;
                  end;

               when Logic_And =>
                  Left := Make_Binary_Op_Call (P, An_And_Operator, "and", Op_Sp, Left, Right);

               when Logic_Or =>
                  Left := Make_Binary_Op_Call (P, An_Or_Operator, "or", Op_Sp, Left, Right);

               when Logic_Xor =>
                  Left := Make_Binary_Op_Call (P, An_Xor_Operator, "xor", Op_Sp, Left, Right);

               when Logic_None =>
                  null;
            end case;
         end;
      end loop;

      return Left;
   end Finish_Expression;

   function Parse_Expression (P : in out Parse_State) return Node_Id is
      First_Rel : constant Node_Id := Parse_Relation (P);
   begin
      return Finish_Expression (P, First_Rel);
   end Parse_Expression;

   function Finish_Relation (P : in out Parse_State; First : Node_Id) return Node_Id is
      Left : constant Node_Id := First;
   begin
      case Cur_Kind (P) is
         when Tok_EQ | Tok_NE | Tok_LT | Tok_LE | Tok_GT | Tok_GE =>
            declare
               K     : constant Token_Kind := Cur_Kind (P);
               Op_Sp : constant Source_Span := Cur (P).Span;
               Right : Node_Id;
            begin
               Advance (P);
               Right := Parse_Simple_Expression (P);
               case K is
                  when Tok_EQ =>
                     return Make_Binary_Op_Call (P, An_Equal_Operator, "=", Op_Sp, Left, Right);
                  when Tok_NE =>
                     return Make_Binary_Op_Call
                       (P, A_Not_Equal_Operator, "/=", Op_Sp, Left, Right);
                  when Tok_LT =>
                     return Make_Binary_Op_Call
                       (P, A_Less_Than_Operator, "<", Op_Sp, Left, Right);
                  when Tok_LE =>
                     return Make_Binary_Op_Call
                       (P, A_Less_Than_Or_Equal_Operator, "<=", Op_Sp, Left, Right);
                  when Tok_GT =>
                     return Make_Binary_Op_Call
                       (P, A_Greater_Than_Operator, ">", Op_Sp, Left, Right);
                  when Tok_GE =>
                     return Make_Binary_Op_Call
                       (P, A_Greater_Than_Or_Equal_Operator, ">=", Op_Sp, Left, Right);
                  when others =>
                     return Left;
               end case;
            end;

         when Tok_In | Tok_Not =>
            if Cur_Kind (P) = Tok_Not and then Peek_Kind (P) /= Tok_In then
               return Left;
            end if;

            declare
               Is_Not : Boolean := False;
               RHS    : Node_Id;
               Target : Node_Id;
               EK     : Expression_Kinds;
            begin
               if Cur_Kind (P) = Tok_Not then
                  Is_Not := True;
                  Advance (P); -- 'not'
               end if;
               Advance (P); -- 'in'

               RHS := Parse_Simple_Expression (P);

               if Cur_Kind (P) = Tok_Dot_Dot then
                  Advance (P);
                  declare
                     Hi : constant Node_Id := Parse_Simple_Expression (P);
                  begin
                     Target := Make_Simple_Range_Constraint (P, RHS, Hi);
                     EK :=
                       (if Is_Not then A_Not_In_Range_Membership_Test
                        else An_In_Range_Membership_Test);
                  end;
               elsif Is_Range_Attr (RHS) then
                  Target := Make_Attr_Range_Constraint (P, RHS);
                  EK :=
                    (if Is_Not then A_Not_In_Range_Membership_Test
                     else An_In_Range_Membership_Test);
               else
                  if not Is_Subtype_Mark_Shape (RHS) then
                     Error_Span
                       (P, Node_Span (RHS),
                        "expected range or subtype mark in membership test");
                  end if;
                  Target := RHS;
                  EK :=
                    (if Is_Not then A_Not_In_Type_Membership_Test
                     else An_In_Type_Membership_Test);
               end if;

               declare
                  N   : constant Node_Id :=
                    New_Node
                      (P.Unit, An_Expression,
                       Span_From (Node_Span (Left), Node_Span (Target)));
                  Rec : Node_Rec := Get_Node (N);
               begin
                  Rec.Expr_Kind := EK;
                  Rec.C1        := Left;
                  Rec.C2        := Target;
                  Set_Node (N, Rec);
                  Link_Child (Left, N);
                  Link_Child (Target, N);
                  return N;
               end;
            end;

         when others =>
            return Left;
      end case;
   end Finish_Relation;

   function Parse_Relation (P : in out Parse_State) return Node_Id is
      First : constant Node_Id := Parse_Simple_Expression (P);
   begin
      return Finish_Relation (P, First);
   end Parse_Relation;

   function Parse_Simple_Expression (P : in out Parse_State) return Node_Id is
      Left : Node_Id;
   begin
      -- Optional leading unary adding operator (+ / -)
      if Cur_Kind (P) = Tok_Plus then
         declare
            Op_Sp : constant Source_Span := Cur (P).Span;
            Opnd  : Node_Id;
         begin
            Advance (P);
            Opnd := Parse_Term (P);
            Left := Make_Unary_Op_Call (P, A_Unary_Plus_Operator, "+", Op_Sp, Opnd);
         end;
      elsif Cur_Kind (P) = Tok_Minus then
         declare
            Op_Sp : constant Source_Span := Cur (P).Span;
            Opnd  : Node_Id;
         begin
            Advance (P);
            Opnd := Parse_Term (P);
            Left := Make_Unary_Op_Call (P, A_Unary_Minus_Operator, "-", Op_Sp, Opnd);
         end;
      else
         Left := Parse_Term (P);
      end if;

      -- Binary adding operators (+, -, &)
      while Cur_Kind (P) in Tok_Plus | Tok_Minus | Tok_Ampersand loop
         declare
            K     : constant Token_Kind := Cur_Kind (P);
            Op_Sp : constant Source_Span := Cur (P).Span;
            Right : Node_Id;
         begin
            Advance (P);
            Right := Parse_Term (P);
            case K is
               when Tok_Plus =>
                  Left := Make_Binary_Op_Call (P, A_Plus_Operator, "+", Op_Sp, Left, Right);
               when Tok_Minus =>
                  Left := Make_Binary_Op_Call (P, A_Minus_Operator, "-", Op_Sp, Left, Right);
               when Tok_Ampersand =>
                  Left := Make_Binary_Op_Call (P, A_Concatenate_Operator, "&", Op_Sp, Left, Right);
               when others =>
                  exit;
            end case;
         end;
      end loop;

      return Left;
   end Parse_Simple_Expression;

   function Parse_Term (P : in out Parse_State) return Node_Id is
      Left : Node_Id := Parse_Factor (P);
   begin
      while Cur_Kind (P) in Tok_Star | Tok_Slash | Tok_Mod | Tok_Rem loop
         declare
            K     : constant Token_Kind := Cur_Kind (P);
            Op_Sp : constant Source_Span := Cur (P).Span;
            Right : Node_Id;
         begin
            Advance (P);
            Right := Parse_Factor (P);
            case K is
               when Tok_Star =>
                  Left := Make_Binary_Op_Call (P, A_Multiply_Operator, "*", Op_Sp, Left, Right);
               when Tok_Slash =>
                  Left := Make_Binary_Op_Call (P, A_Divide_Operator, "/", Op_Sp, Left, Right);
               when Tok_Mod =>
                  Left := Make_Binary_Op_Call (P, A_Mod_Operator, "mod", Op_Sp, Left, Right);
               when Tok_Rem =>
                  Left := Make_Binary_Op_Call (P, A_Rem_Operator, "rem", Op_Sp, Left, Right);
               when others =>
                  exit;
            end case;
         end;
      end loop;

      return Left;
   end Parse_Term;

   function Parse_Factor (P : in out Parse_State) return Node_Id is
   begin
      if Cur_Kind (P) = Tok_Abs then
         declare
            Op_Sp : constant Source_Span := Cur (P).Span;
            Opnd  : Node_Id;
         begin
            Advance (P);
            Opnd := Parse_Primary (P);
            return Make_Unary_Op_Call (P, An_Abs_Operator, "abs", Op_Sp, Opnd);
         end;
      elsif Cur_Kind (P) = Tok_Not then
         declare
            Op_Sp : constant Source_Span := Cur (P).Span;
            Opnd  : Node_Id;
         begin
            Advance (P);
            Opnd := Parse_Primary (P);
            return Make_Unary_Op_Call (P, A_Not_Operator, "not", Op_Sp, Opnd);
         end;
      else
         declare
            Left : Node_Id := Parse_Primary (P);
         begin
            if Cur_Kind (P) = Tok_Star_Star then
               declare
                  Op_Sp : constant Source_Span := Cur (P).Span;
                  Right : Node_Id;
               begin
                  Advance (P);
                  Right := Parse_Primary (P);
                  Left := Make_Binary_Op_Call
                    (P, An_Exponentiate_Operator, "**", Op_Sp, Left, Right);

                  -- Ada RM 4.4(6): '**' is non-associative
                  while Cur_Kind (P) = Tok_Star_Star loop
                     declare
                        Bad_Sp : constant Source_Span := Cur (P).Span;
                        Extra  : Node_Id;
                     begin
                        Error_Span
                          (P, Bad_Sp,
                           "exponentiation operator '**' is not associative; use parentheses");
                        Advance (P);
                        Extra := Parse_Primary (P);
                        Left := Make_Binary_Op_Call
                          (P, An_Exponentiate_Operator, "**", Bad_Sp, Left, Extra);
                     end;
                  end loop;
               end;
            end if;
            return Left;
         end;
      end if;
   end Parse_Factor;

   -- =========================================================================
   -- Allocator Helper (RM 4.8)
   -- =========================================================================

   function Parse_Allocator (P : in out Parse_State) return Node_Id is
      Start_Sp : constant Source_Span := Cur (P).Span;
      Mark     : Node_Id;
   begin
      Advance (P); -- 'new'
      Mark := Parse_Subtype_Mark (P);

      -- new subtype_mark '( ... ) -> An_Allocation_From_Qualified_Expression
      if Cur_Kind (P) = Tok_Tick and then Peek_Kind (P) = Tok_LParen then
         Advance (P); -- '''
         declare
            Raw_Opnd : constant Node_Id := Parse_Paren_Or_Aggregate (P);
            End_Sp   : constant Source_Span := Node_Span (Raw_Opnd);
            Opnd     : Node_Id := Raw_Opnd;
            Qual     : Node_Id;
            Alloc    : Node_Id;
         begin
            if Node_Valid (Raw_Opnd)
              and then Get_Node (Raw_Opnd).Expr_Kind = A_Parenthesized_Expression
              and then Node_Valid (Get_Node (Raw_Opnd).C1)
            then
               Opnd := Get_Node (Raw_Opnd).C1;
            end if;

            Qual := New_Node (P.Unit, An_Expression, Span_From (Node_Span (Mark), End_Sp));
            declare
               Q_Rec : Node_Rec := Get_Node (Qual);
            begin
               Q_Rec.Expr_Kind := A_Qualified_Expression;
               Q_Rec.C1        := Mark;
               Q_Rec.C2        := Opnd;
               Set_Node (Qual, Q_Rec);
            end;
            Link_Child (Mark, Qual);
            Link_Child (Opnd, Qual);

            Alloc := New_Node (P.Unit, An_Expression, Span_From (Start_Sp, End_Sp));
            declare
               A_Rec : Node_Rec := Get_Node (Alloc);
            begin
               A_Rec.Expr_Kind := An_Allocation_From_Qualified_Expression;
               A_Rec.C1        := Qual;
               Set_Node (Alloc, A_Rec);
            end;
            Link_Child (Qual, Alloc);
            return Alloc;
         end;
      end if;

      -- new subtype_indication -> An_Allocation_From_Subtype
      declare
         Constr : Node_Id := Nil_Node_Id;
         End_Sp : Source_Span := Node_Span (Mark);
         Sub_Id : Node_Id;
         Alloc  : Node_Id;
      begin
         if Cur_Kind (P) in Tok_Range | Tok_Digits | Tok_Delta | Tok_LParen then
            Constr := A95_Parser.Decls.Parse_Constraint (P);
            if Node_Valid (Constr) then
               End_Sp := Node_Span (Constr);
            end if;
         end if;

         Sub_Id := New_Node (P.Unit, A_Definition, Span_From (Node_Span (Mark), End_Sp));
         declare
            S_Rec : Node_Rec := Get_Node (Sub_Id);
         begin
            S_Rec.Def_Kind := A_Subtype_Indication;
            S_Rec.C1       := Mark;
            S_Rec.C2       := Constr;
            Set_Node (Sub_Id, S_Rec);
         end;
         Link_Child (Mark, Sub_Id);
         Link_Child (Constr, Sub_Id);

         Alloc := New_Node (P.Unit, An_Expression, Span_From (Start_Sp, End_Sp));
         declare
            A_Rec : Node_Rec := Get_Node (Alloc);
         begin
            A_Rec.Expr_Kind := An_Allocation_From_Subtype;
            A_Rec.C1        := Sub_Id;
            Set_Node (Alloc, A_Rec);
         end;
         Link_Child (Sub_Id, Alloc);
         return Alloc;
      end;
   end Parse_Allocator;

   -- =========================================================================
   -- Primary (RM 4.4)
   -- =========================================================================

   function Parse_Primary (P : in out Parse_State) return Node_Id is
      Tok : constant Token := Cur (P);
   begin
      case Tok.Kind is
         when Tok_Int_Lit =>
            declare
               N   : constant Node_Id := New_Node (P.Unit, An_Expression, Tok.Span);
               Rec : Node_Rec := Get_Node (N);
            begin
               Rec.Expr_Kind := An_Integer_Literal;
               Rec.Name      := Tok.Text;
               Set_Node (N, Rec);
               Advance (P);
               return N;
            end;

         when Tok_Real_Lit =>
            declare
               N   : constant Node_Id := New_Node (P.Unit, An_Expression, Tok.Span);
               Rec : Node_Rec := Get_Node (N);
            begin
               Rec.Expr_Kind := A_Real_Literal;
               Rec.Name      := Tok.Text;
               Set_Node (N, Rec);
               Advance (P);
               return N;
            end;

         when Tok_Null =>
            declare
               N   : constant Node_Id := New_Node (P.Unit, An_Expression, Tok.Span);
               Rec : Node_Rec := Get_Node (N);
            begin
               Rec.Expr_Kind := A_Null_Literal;
               Rec.Name      := (if Tok.Text /= Nil_Name_Id then Tok.Text else Intern ("null"));
               Set_Node (N, Rec);
               Advance (P);
               return N;
            end;

         when Tok_String_Lit =>
            -- Prefix operator call, attribute, or expanded name on operator symbol:
            -- "+"(A, B), "+"'Access, or "+".X (RM 4.1.3(4))
            if Is_Operator_Literal (Name_Text (Tok.Text))
              and then Peek_Kind (P) in Tok_LParen | Tok_Tick | Tok_Dot
            then
               return Parse_Name (P);
            end if;
            declare
               N   : constant Node_Id := New_Node (P.Unit, An_Expression, Tok.Span);
               Rec : Node_Rec := Get_Node (N);
            begin
               Rec.Expr_Kind := A_String_Literal;
               Rec.Name      := Tok.Text;
               Set_Node (N, Rec);
               Advance (P);
               return N;
            end;

         when Tok_LParen =>
            return Parse_Paren_Or_Aggregate (P);

         when Tok_New =>
            return Parse_Allocator (P);

         when Tok_Ident | Tok_Char_Lit =>
            return Parse_Name (P);

         when others =>
            Error_Cur (P, "expected expression");
            return Make_Ident_Node (P, Nil_Name_Id, Tok.Span);
      end case;
   end Parse_Primary;

   -- =========================================================================
   -- Names (RM 4.1) & Qualified Expressions (RM 4.7)
   -- =========================================================================

   function Parse_Name (P : in out Parse_State) return Node_Id is
      Tok    : constant Token := Cur (P);
      Prefix : Node_Id;
   begin
      case Tok.Kind is
         when Tok_Ident =>
            Prefix := Make_Ident_Node (P, Tok.Text, Tok.Span);
            Advance (P);

         when Tok_Char_Lit =>
            Prefix := New_Node (P.Unit, An_Expression, Tok.Span);
            declare
               Rec : Node_Rec := Get_Node (Prefix);
            begin
               Rec.Expr_Kind := A_Character_Literal;
               Rec.Name      := Tok.Text;
               Set_Node (Prefix, Rec);
            end;
            Advance (P);

         when Tok_String_Lit =>
            declare
               Img : constant String := Name_Text (Tok.Text);
            begin
               if not Is_Operator_Literal (Img) then
                  Error_Cur (P, "invalid operator symbol in name");
               end if;
               Prefix := Make_Op_Symbol_Node (P, Classify_Operator (Img), Tok.Text, Tok.Span);
            end;
            Advance (P);

         when others =>
            Error_Cur (P, "expected name");
            return Make_Ident_Node (P, Nil_Name_Id, Tok.Span);
      end case;

      -- Suffix loop: .all, .Sel, 'Attr[(Args)], '(Qual), (Slice | Call)
      loop
         case Cur_Kind (P) is
            when Tok_Dot =>
               Advance (P); -- '.'
               declare
                  Sel_Tok : constant Token := Cur (P);
               begin
                  case Sel_Tok.Kind is
                     when Tok_All =>
                        Advance (P);
                        declare
                           Deref : constant Node_Id :=
                             New_Node
                               (P.Unit, An_Expression,
                                Span_From (Node_Span (Prefix), Sel_Tok.Span));
                           Rec   : Node_Rec := Get_Node (Deref);
                        begin
                           Rec.Expr_Kind := An_Explicit_Dereference;
                           Rec.C1        := Prefix;
                           Set_Node (Deref, Rec);
                           Link_Child (Prefix, Deref);
                           Prefix := Deref;
                        end;

                     when Tok_Ident =>
                        Advance (P);
                        declare
                           Sel  : constant Node_Id :=
                             Make_Ident_Node (P, Sel_Tok.Text, Sel_Tok.Span);
                           Comp : constant Node_Id :=
                             New_Node
                               (P.Unit, An_Expression,
                                Span_From (Node_Span (Prefix), Sel_Tok.Span));
                           Rec  : Node_Rec := Get_Node (Comp);
                        begin
                           Rec.Expr_Kind := A_Selected_Component;
                           Rec.C1        := Prefix;
                           Rec.C2        := Sel;
                           Set_Node (Comp, Rec);
                           Link_Child (Prefix, Comp);
                           Link_Child (Sel, Comp);
                           Prefix := Comp;
                        end;

                     when Tok_Char_Lit =>
                        Advance (P);
                        declare
                           Sel     : constant Node_Id :=
                             New_Node (P.Unit, An_Expression, Sel_Tok.Span);
                           Sel_Rec : Node_Rec := Get_Node (Sel);
                           Comp    : constant Node_Id :=
                             New_Node
                               (P.Unit, An_Expression,
                                Span_From (Node_Span (Prefix), Sel_Tok.Span));
                           Rec     : Node_Rec := Get_Node (Comp);
                        begin
                           Sel_Rec.Expr_Kind := A_Character_Literal;
                           Sel_Rec.Name      := Sel_Tok.Text;
                           Set_Node (Sel, Sel_Rec);

                           Rec.Expr_Kind := A_Selected_Component;
                           Rec.C1        := Prefix;
                           Rec.C2        := Sel;
                           Set_Node (Comp, Rec);
                           Link_Child (Prefix, Comp);
                           Link_Child (Sel, Comp);
                           Prefix := Comp;
                        end;

                     when Tok_String_Lit =>
                        declare
                           Img : constant String := Name_Text (Sel_Tok.Text);
                        begin
                           if not Is_Operator_Literal (Img) then
                              Error_Cur (P, "expected operator symbol after '.'");
                           end if;
                           Advance (P);
                           declare
                              Sel  : constant Node_Id :=
                                Make_Op_Symbol_Node
                                  (P, Classify_Operator (Img), Sel_Tok.Text, Sel_Tok.Span);
                              Comp : constant Node_Id :=
                                New_Node
                                  (P.Unit, An_Expression,
                                   Span_From (Node_Span (Prefix), Sel_Tok.Span));
                              Rec  : Node_Rec := Get_Node (Comp);
                           begin
                              Rec.Expr_Kind := A_Selected_Component;
                              Rec.C1        := Prefix;
                              Rec.C2        := Sel;
                              Set_Node (Comp, Rec);
                              Link_Child (Prefix, Comp);
                              Link_Child (Sel, Comp);
                              Prefix := Comp;
                           end;
                        end;

                     when others =>
                        Error_Cur (P, "expected selector name or 'all' after '.'");
                        exit;
                  end case;
               end;

            when Tok_Tick =>
               Advance (P); -- '''
               case Cur_Kind (P) is
                  when Tok_LParen =>
                     -- Qualified expression: Subtype_Mark'(Expr | Aggregate)
                     declare
                        Raw_Opnd : constant Node_Id := Parse_Paren_Or_Aggregate (P);
                        End_Sp   : constant Source_Span := Node_Span (Raw_Opnd);
                        Opnd     : Node_Id := Raw_Opnd;
                        Qual     : constant Node_Id :=
                          New_Node
                            (P.Unit, An_Expression,
                             Span_From (Node_Span (Prefix), End_Sp));
                        Rec      : Node_Rec := Get_Node (Qual);
                     begin
                        if Node_Valid (Raw_Opnd)
                          and then Get_Node (Raw_Opnd).Expr_Kind = A_Parenthesized_Expression
                          and then Node_Valid (Get_Node (Raw_Opnd).C1)
                        then
                           Opnd := Get_Node (Raw_Opnd).C1;
                        end if;
                        Rec.Expr_Kind := A_Qualified_Expression;
                        Rec.C1        := Prefix;
                        Rec.C2        := Opnd;
                        Set_Node (Qual, Rec);
                        Link_Child (Prefix, Qual);
                        Link_Child (Opnd, Qual);
                        Prefix := Qual;
                        exit;
                     end;

                  when Tok_Ident | Tok_Range | Tok_Digits | Tok_Delta | Tok_Access | Tok_Mod =>
                     declare
                        Attr_Tok  : constant Token := Cur (P);
                        Attr_Name : constant Name_Id := Attr_Designator_Name (Attr_Tok);
                        Attr_Id   : constant Node_Id :=
                          Make_Ident_Node (P, Attr_Name, Attr_Tok.Span);
                        AK        : constant Attribute_Kinds :=
                          Classify_Attribute (Name_Text (Attr_Name));
                        Args      : Node_Vecs.Vector;
                        End_Sp    : Source_Span := Attr_Tok.Span;
                        Attr_Node : Node_Id;
                     begin
                        Advance (P);

                        -- Attribute designator arguments (RM 4.1.4 / ASIS 17.14):
                        -- ONLY A'First(N), A'Last(N), A'Length(N), and A'Range(N) take
                        -- static dimension designator expressions in L1. Function-like
                        -- attributes (T'Pos(X), T'Max(A,B), M'Mod(X), etc.) leave (...)
                        -- for the next loop iteration as A_Function_Call.
                        if Cur_Kind (P) = Tok_LParen
                          and then AK in A_First_Attribute
                                       | A_Last_Attribute
                                       | A_Length_Attribute
                                       | A_Range_Attribute
                        then
                           Advance (P); -- '('
                           if Cur_Kind (P) /= Tok_RParen then
                              loop
                                 Args.Append (Parse_Expression (P));
                                 exit when not Match (P, Tok_Comma);
                              end loop;
                           end if;
                           Expect (P, Tok_RParen, "expected ')' in attribute designator");
                           End_Sp := Prev_Span (P);
                        end if;

                        Attr_Node :=
                          New_Node
                            (P.Unit, An_Expression,
                             Span_From (Node_Span (Prefix), End_Sp));
                        declare
                           Rec : Node_Rec := Get_Node (Attr_Node);
                        begin
                           Rec.Expr_Kind     := An_Attribute_Reference;
                           Rec.Attr_Kind     := AK;
                           Rec.Is_Class_Wide := (AK = A_Class_Attribute);
                           Rec.C1            := Prefix;
                           Rec.C2            := Attr_Id;
                           if not Args.Is_Empty then
                              Rec.L1 := Make_List (Args, Parent => Attr_Node);
                           end if;
                           Set_Node (Attr_Node, Rec);
                        end;
                        Link_Child (Prefix, Attr_Node);
                        Link_Child (Attr_Id, Attr_Node);
                        Prefix := Attr_Node;
                     end;

                  when others =>
                     Error_Cur (P, "expected attribute designator or '(' after '''");
                     exit;
               end case;

            when Tok_LParen =>
               Advance (P); -- '('

               if Cur_Kind (P) = Tok_RParen then
                  Error_Cur (P, "empty argument list '()' is not allowed in Ada 95");
                  Advance (P); -- ')'
                  declare
                     Call : constant Node_Id :=
                       New_Node
                         (P.Unit, An_Expression,
                          Span_From (Node_Span (Prefix), Prev_Span (P)));
                     Rec  : Node_Rec := Get_Node (Call);
                  begin
                     Rec.Expr_Kind      := A_Function_Call;
                     Rec.Is_Prefix_Call := True;
                     Rec.C1             := Prefix;
                     Set_Node (Call, Rec);
                     Link_Child (Prefix, Call);
                     Prefix := Call;
                  end;

               elsif Cur_Kind (P) = Tok_Ident and then Peek_Kind (P) = Tok_Arrow then
                  -- Definitely a named call parameter list
                  declare
                     Assocs : constant Node_Vecs.Vector :=
                       Parse_Association_List (P, A_Parameter_Association);
                     Call   : Node_Id;
                  begin
                     Expect (P, Tok_RParen, "expected ')' after call arguments");
                     Call :=
                       New_Node
                         (P.Unit, An_Expression,
                          Span_From (Node_Span (Prefix), Prev_Span (P)));
                     declare
                        Rec : Node_Rec := Get_Node (Call);
                     begin
                        Rec.Expr_Kind      := A_Function_Call;
                        Rec.Is_Prefix_Call := True;
                        Rec.C1             := Prefix;
                        Rec.L1             := Make_List (Assocs, Parent => Call);
                        Set_Node (Call, Rec);
                     end;
                     Link_Child (Prefix, Call);
                     Maybe_Refine_Unary_Prefix_Op (Prefix, Natural (Assocs.Length));
                     Prefix := Call;
                  end;

               else
                  -- Could be a Slice (Lo .. Hi, Mark range ..., Arr'Range) or a Call/Index/Conv
                  declare
                     First_Simple : constant Node_Id := Parse_Simple_Expression (P);
                  begin
                     if Cur_Kind (P) = Tok_Dot_Dot then
                        Advance (P); -- '..'
                        declare
                           Hi    : constant Node_Id := Parse_Simple_Expression (P);
                           DR    : constant Node_Id :=
                             Make_Discrete_Simple_Range (P, First_Simple, Hi, For_Subtype => False);
                           Slice : Node_Id;
                        begin
                           Expect (P, Tok_RParen, "expected ')' after slice range");
                           Slice :=
                             New_Node
                               (P.Unit, An_Expression,
                                Span_From (Node_Span (Prefix), Prev_Span (P)));
                           declare
                              Rec : Node_Rec := Get_Node (Slice);
                           begin
                              Rec.Expr_Kind := A_Slice;
                              Rec.C1        := Prefix;
                              Rec.C2        := DR;
                              Set_Node (Slice, Rec);
                           end;
                           Link_Child (Prefix, Slice);
                           Link_Child (DR, Slice);
                           Prefix := Slice;
                        end;

                     elsif Cur_Kind (P) = Tok_Range then
                        Advance (P); -- 'range'
                        declare
                           Rng   : constant Node_Id := Parse_Range (P);
                           DR    : constant Node_Id :=
                             Make_Discrete_Subtype_Ind (P, First_Simple, Rng, For_Subtype => False);
                           Slice : Node_Id;
                        begin
                           Expect (P, Tok_RParen, "expected ')' after slice range");
                           Slice :=
                             New_Node
                               (P.Unit, An_Expression,
                                Span_From (Node_Span (Prefix), Prev_Span (P)));
                           declare
                              Rec : Node_Rec := Get_Node (Slice);
                           begin
                              Rec.Expr_Kind := A_Slice;
                              Rec.C1        := Prefix;
                              Rec.C2        := DR;
                              Set_Node (Slice, Rec);
                           end;
                           Link_Child (Prefix, Slice);
                           Link_Child (DR, Slice);
                           Prefix := Slice;
                        end;

                     elsif Cur_Kind (P) = Tok_RParen and then Is_Range_Attr (First_Simple) then
                        Advance (P); -- ')'
                        declare
                           DR    : constant Node_Id :=
                             Make_Discrete_Attr_Range (P, First_Simple, For_Subtype => False);
                           Slice : constant Node_Id :=
                             New_Node
                               (P.Unit, An_Expression,
                                Span_From (Node_Span (Prefix), Prev_Span (P)));
                           Rec   : Node_Rec := Get_Node (Slice);
                        begin
                           Rec.Expr_Kind := A_Slice;
                           Rec.C1        := Prefix;
                           Rec.C2        := DR;
                           Set_Node (Slice, Rec);
                           Link_Child (Prefix, Slice);
                           Link_Child (DR, Slice);
                           Prefix := Slice;
                        end;

                     else
                        -- Finish first argument expression and parse remaining associations
                        declare
                           First_Expr : constant Node_Id :=
                             Finish_Expression (P, Finish_Relation (P, First_Simple));
                           Assocs     : Node_Vecs.Vector;
                           Call       : Node_Id;
                        begin
                           Assocs.Append
                             (Make_Param_Assoc
                                (P, Nil_Node_Id, First_Expr, Node_Span (First_Expr)));

                           if Match (P, Tok_Comma) then
                              declare
                                 Rest : constant Node_Vecs.Vector :=
                                   Parse_Association_List (P, A_Parameter_Association);
                              begin
                                 for Item of Rest loop
                                    Assocs.Append (Item);
                                 end loop;
                              end;
                           end if;

                           Expect (P, Tok_RParen, "expected ')' after argument list");
                           Call :=
                             New_Node
                               (P.Unit, An_Expression,
                                Span_From (Node_Span (Prefix), Prev_Span (P)));
                           declare
                              Rec : Node_Rec := Get_Node (Call);
                           begin
                              Rec.Expr_Kind      := A_Function_Call;
                              Rec.Is_Prefix_Call := True;
                              Rec.C1             := Prefix;
                              Rec.L1             := Make_List (Assocs, Parent => Call);
                              Set_Node (Call, Rec);
                           end;
                           Link_Child (Prefix, Call);
                           Maybe_Refine_Unary_Prefix_Op (Prefix, Natural (Assocs.Length));
                           Prefix := Call;
                        end;
                     end if;
                  end;
               end if;

            when others =>
               exit;
         end case;
      end loop;

      return Prefix;
   end Parse_Name;

   -- =========================================================================
   -- Subtype Mark (RM 3.2.2)
   -- =========================================================================

   function Parse_Subtype_Mark (P : in out Parse_State) return Node_Id is
      Tok  : constant Token := Cur (P);
      Mark : Node_Id;
   begin
      if Tok.Kind /= Tok_Ident then
         Error_Cur (P, "expected subtype mark");
         return Make_Ident_Node (P, Nil_Name_Id, Tok.Span);
      end if;

      Mark := Make_Ident_Node (P, Tok.Text, Tok.Span);
      Advance (P);

      -- Dotted selected names: Pkg.Subpkg.My_Type
      while Cur_Kind (P) = Tok_Dot loop
         Advance (P);
         if Cur_Kind (P) = Tok_Ident then
            declare
               Sel_Tok : constant Token := Cur (P);
               Sel     : constant Node_Id := Make_Ident_Node (P, Sel_Tok.Text, Sel_Tok.Span);
               Comp    : constant Node_Id :=
                 New_Node (P.Unit, An_Expression, Span_From (Node_Span (Mark), Sel_Tok.Span));
               Rec     : Node_Rec := Get_Node (Comp);
            begin
               Advance (P);
               Rec.Expr_Kind := A_Selected_Component;
               Rec.C1        := Mark;
               Rec.C2        := Sel;
               Set_Node (Comp, Rec);
               Link_Child (Mark, Comp);
               Link_Child (Sel, Comp);
               Mark := Comp;
            end;
         else
            Error_Cur (P, "expected identifier after '.' in subtype mark");
            exit;
         end if;
      end loop;

      -- Optional 'Base or 'Class attributes (and combinations such as T'Base'Class)
      while Cur_Kind (P) = Tok_Tick
        and then Peek_Kind (P) = Tok_Ident
        and then Classify_Attribute (Name_Text (Peek (P).Text))
                   in A_Base_Attribute | A_Class_Attribute
      loop
         Advance (P); -- '''
         declare
            Attr_Tok  : constant Token := Cur (P);
            AK        : constant Attribute_Kinds :=
              Classify_Attribute (Name_Text (Attr_Tok.Text));
            Attr_Id   : constant Node_Id := Make_Ident_Node (P, Attr_Tok.Text, Attr_Tok.Span);
            Attr_Node : constant Node_Id :=
              New_Node (P.Unit, An_Expression, Span_From (Node_Span (Mark), Attr_Tok.Span));
            Rec       : Node_Rec := Get_Node (Attr_Node);
         begin
            Advance (P);
            Rec.Expr_Kind     := An_Attribute_Reference;
            Rec.Attr_Kind     := AK;
            Rec.Is_Class_Wide := (AK = A_Class_Attribute);
            Rec.C1            := Mark;
            Rec.C2            := Attr_Id;
            Set_Node (Attr_Node, Rec);
            Link_Child (Mark, Attr_Node);
            Link_Child (Attr_Id, Attr_Node);
            Mark := Attr_Node;
         end;
      end loop;

      return Mark;
   end Parse_Subtype_Mark;

   -- =========================================================================
   -- Ranges & Discrete Ranges (RM 3.5, 3.6.1)
   -- =========================================================================

   function Parse_Range (P : in out Parse_State) return Node_Id is
      Lo : Node_Id;
   begin
      -- Accept optional leading 'range' keyword if caller did not consume it
      if Cur_Kind (P) = Tok_Range then
         Advance (P);
      end if;

      Lo := Parse_Simple_Expression (P);

      if Cur_Kind (P) = Tok_Dot_Dot then
         Advance (P);
         declare
            Hi : constant Node_Id := Parse_Simple_Expression (P);
         begin
            return Make_Simple_Range_Constraint (P, Lo, Hi);
         end;
      elsif Is_Range_Attr (Lo) then
         return Make_Attr_Range_Constraint (P, Lo);
      else
         Error_Cur (P, "expected '..' or '''Range in range");
         return Make_Simple_Range_Constraint (P, Lo, Nil_Node_Id);
      end if;
   end Parse_Range;

   function Parse_Discrete_Range
     (P           : in out Parse_State;
      For_Subtype : Boolean := False) return Node_Id
   is
      First : constant Node_Id := Parse_Simple_Expression (P);
   begin
      if Cur_Kind (P) = Tok_Dot_Dot then
         Advance (P);
         declare
            Hi : constant Node_Id := Parse_Simple_Expression (P);
         begin
            return Make_Discrete_Simple_Range (P, First, Hi, For_Subtype => For_Subtype);
         end;
      elsif Cur_Kind (P) = Tok_Range then
         Advance (P);
         declare
            Rng : constant Node_Id := Parse_Range (P);
         begin
            return Make_Discrete_Subtype_Ind (P, First, Rng, For_Subtype => For_Subtype);
         end;
      elsif Is_Range_Attr (First) then
         return Make_Discrete_Attr_Range (P, First, For_Subtype => For_Subtype);
      else
         if not Is_Subtype_Mark_Shape (First) then
            Error_Span
              (P, Node_Span (First),
               "expected discrete range or discrete subtype mark");
         end if;
         return Make_Discrete_Subtype_Ind (P, First, Nil_Node_Id, For_Subtype => For_Subtype);
      end if;
   end Parse_Discrete_Range;

   -- =========================================================================
   -- Discrete Choice List (RM 3.8.1, 4.3.3, 5.4)
   -- =========================================================================

   function Parse_Single_Discrete_Choice (P : in out Parse_State) return Node_Id is
   begin
      if Cur_Kind (P) = Tok_Others then
         declare
            Sp : constant Source_Span := Cur (P).Span;
         begin
            Advance (P);
            return Make_Others_Choice (P, Sp);
         end;
      end if;

      declare
         First : constant Node_Id := Parse_Simple_Expression (P);
      begin
         if Cur_Kind (P) = Tok_Dot_Dot then
            Advance (P);
            declare
               Hi : constant Node_Id := Parse_Simple_Expression (P);
            begin
               return Make_Discrete_Simple_Range (P, First, Hi, For_Subtype => False);
            end;
         elsif Cur_Kind (P) = Tok_Range then
            Advance (P);
            declare
               Rng : constant Node_Id := Parse_Range (P);
            begin
               return Make_Discrete_Subtype_Ind (P, First, Rng, For_Subtype => False);
            end;
         elsif Is_Range_Attr (First) then
            return Make_Discrete_Attr_Range (P, First, For_Subtype => False);
         else
            return Finish_Expression (P, Finish_Relation (P, First));
         end if;
      end;
   end Parse_Single_Discrete_Choice;

   function Parse_Discrete_Choice_List (P : in out Parse_State) return Asis.Store.Node_Vecs.Vector is
      Result : Node_Vecs.Vector;
   begin
      loop
         Result.Append (Parse_Single_Discrete_Choice (P));
         exit when not Match (P, Tok_Bar);
      end loop;
      return Result;
   end Parse_Discrete_Choice_List;

   -- =========================================================================
   -- Parenthesized Expression or Aggregate (RM 4.3, 4.4)
   -- =========================================================================

   function Choice_Forces_Array (Choice : Node_Id) return Boolean is
   begin
      if not Node_Valid (Choice) then
         return False;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (Choice);
      begin
         if Rec.Elem_Kind = A_Definition then
            return Rec.Def_Kind = A_Discrete_Range;
         elsif Rec.Elem_Kind = An_Expression then
            return Rec.Expr_Kind /= An_Identifier;
         end if;
         return False;
      end;
   end Choice_Forces_Array;

   function Make_Component_Assoc
     (P          : Parse_State;
      Assoc_Kind : Association_Kinds;
      Choices    : Node_Vecs.Vector;
      Val        : Node_Id;
      Start_Sp   : Source_Span) return Node_Id
   is
      N   : constant Node_Id :=
        New_Node (P.Unit, An_Association, Span_From (Start_Sp, Node_Span (Val)));
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Assoc_Kind := Assoc_Kind;
      if not Choices.Is_Empty then
         Rec.L1 := Make_List (Choices, Parent => N);
      end if;
      Rec.C2 := Val;
      Set_Node (N, Rec);
      Link_Child (Val, N);
      return N;
   end Make_Component_Assoc;

   procedure Parse_Next_Component_Assoc
     (P              : in out Parse_State;
      Assocs         : in out Node_Vecs.Vector;
      Has_Positional : in out Boolean;
      Has_Named      : in out Boolean;
      Has_Others     : in out Boolean;
      Must_Be_Array  : in out Boolean)
   is
      Start_Sp : constant Source_Span := Cur (P).Span;
      Choices  : Node_Vecs.Vector;
   begin
      if Cur_Kind (P) = Tok_Others then
         declare
            Others_Node : constant Node_Id := Make_Others_Choice (P, Start_Sp);
            Val         : Node_Id;
         begin
            Advance (P);
            Expect (P, Tok_Arrow, "expected '=>' after 'others'");
            Val := Parse_Expression (P);
            Choices.Append (Others_Node);
            Has_Others := True;
            Assocs.Append
              (Make_Component_Assoc
                 (P, A_Record_Component_Association, Choices, Val, Start_Sp));
            return;
         end;
      end if;

      declare
         First_Simple : constant Node_Id := Parse_Simple_Expression (P);
         First_Choice : Node_Id := Nil_Node_Id;
         Is_Choice    : Boolean := False;
      begin
         if Cur_Kind (P) = Tok_Dot_Dot then
            Advance (P);
            declare
               Hi : constant Node_Id := Parse_Simple_Expression (P);
            begin
               First_Choice  := Make_Discrete_Simple_Range (P, First_Simple, Hi);
               Is_Choice     := True;
               Must_Be_Array := True;
            end;
         elsif Cur_Kind (P) = Tok_Range then
            Advance (P);
            declare
               Rng : constant Node_Id := Parse_Range (P);
            begin
               First_Choice  := Make_Discrete_Subtype_Ind (P, First_Simple, Rng);
               Is_Choice     := True;
               Must_Be_Array := True;
            end;
         elsif Is_Range_Attr (First_Simple) and then Cur_Kind (P) in Tok_Bar | Tok_Arrow then
            First_Choice  := Make_Discrete_Attr_Range (P, First_Simple);
            Is_Choice     := True;
            Must_Be_Array := True;
         else
            declare
               First_Expr : constant Node_Id :=
                 Finish_Expression (P, Finish_Relation (P, First_Simple));
            begin
               if Cur_Kind (P) in Tok_Bar | Tok_Arrow then
                  First_Choice := First_Expr;
                  Is_Choice    := True;
                  if Choice_Forces_Array (First_Choice) then
                     Must_Be_Array := True;
                  end if;
               else
                  -- Positional component expression
                  Has_Positional := True;
                  Assocs.Append
                    (Make_Component_Assoc
                       (P, A_Record_Component_Association, Choices, First_Expr, Start_Sp));
                  return;
               end if;
            end;
         end if;

         if Is_Choice then
            Choices.Append (First_Choice);
            while Match (P, Tok_Bar) loop
               declare
                  Next_C : constant Node_Id := Parse_Single_Discrete_Choice (P);
               begin
                  if Choice_Forces_Array (Next_C) then
                     Must_Be_Array := True;
                  end if;
                  Choices.Append (Next_C);
               end;
            end loop;

            Expect (P, Tok_Arrow, "expected '=>' after component choices");
            declare
               Val : constant Node_Id := Parse_Expression (P);
            begin
               Has_Named := True;
               Assocs.Append
                 (Make_Component_Assoc
                    (P, A_Record_Component_Association, Choices, Val, Start_Sp));
            end;
         end if;
      end;
   end Parse_Next_Component_Assoc;

   procedure Set_Assoc_Kinds (Assocs : Node_Vecs.Vector; Kind : Association_Kinds) is
   begin
      for A of Assocs loop
         if Node_Valid (A) then
            declare
               Rec : Node_Rec := Get_Node (A);
            begin
               if Rec.Assoc_Kind /= Kind then
                  Rec.Assoc_Kind := Kind;
                  Set_Node (A, Rec);
               end if;
            end;
         end if;
      end loop;
   end Set_Assoc_Kinds;

   function Parse_Paren_Or_Aggregate (P : in out Parse_State) return Node_Id is
      LParen_Sp      : constant Source_Span := Cur (P).Span;
      Assocs         : Node_Vecs.Vector;
      Has_Positional : Boolean := False;
      Has_Named      : Boolean := False;
      Has_Others     : Boolean := False;
      Must_Be_Array  : Boolean := False;
   begin
      Expect (P, Tok_LParen, "expected '('");

      -- Empty () error recovery
      if Cur_Kind (P) = Tok_RParen then
         Error_Cur (P, "empty parenthesized expression or aggregate");
         Advance (P);
         declare
            N   : constant Node_Id :=
              New_Node (P.Unit, An_Expression, Span_From (LParen_Sp, Prev_Span (P)));
            Rec : Node_Rec := Get_Node (N);
         begin
            Rec.Expr_Kind := A_Parenthesized_Expression;
            Set_Node (N, Rec);
            return N;
         end;
      end if;

      -- Null record aggregate: (null record)
      if Cur_Kind (P) = Tok_Null and then Peek_Kind (P) = Tok_Record then
         Advance (P); -- 'null'
         Advance (P); -- 'record'
         Expect (P, Tok_RParen, "expected ')' after 'null record'");
         declare
            Agg : constant Node_Id :=
              New_Node (P.Unit, An_Expression, Span_From (LParen_Sp, Prev_Span (P)));
            Rec : Node_Rec := Get_Node (Agg);
         begin
            Rec.Expr_Kind := A_Record_Aggregate;
            Set_Node (Agg, Rec);
            return Agg;
         end;
      end if;

      -- Leading others => Expr
      if Cur_Kind (P) = Tok_Others then
         Parse_Next_Component_Assoc
           (P, Assocs, Has_Positional, Has_Named, Has_Others, Must_Be_Array);
      else
         -- Parse first item: could be (Expr), (Anc with ...), (Choice {| Choice} => Val),
         -- or positional (E1, E2, ...)
         declare
            Item_Sp      : constant Source_Span := Cur (P).Span;
            First_Simple : constant Node_Id := Parse_Simple_Expression (P);
            First_Choice : Node_Id := Nil_Node_Id;
            Is_Choice    : Boolean := False;
         begin
            if Cur_Kind (P) = Tok_Dot_Dot then
               Advance (P);
               declare
                  Hi : constant Node_Id := Parse_Simple_Expression (P);
               begin
                  First_Choice  := Make_Discrete_Simple_Range (P, First_Simple, Hi);
                  Is_Choice     := True;
                  Must_Be_Array := True;
               end;
            elsif Cur_Kind (P) = Tok_Range then
               Advance (P);
               declare
                  Rng : constant Node_Id := Parse_Range (P);
               begin
                  First_Choice  := Make_Discrete_Subtype_Ind (P, First_Simple, Rng);
                  Is_Choice     := True;
                  Must_Be_Array := True;
               end;
            elsif Is_Range_Attr (First_Simple) and then Cur_Kind (P) in Tok_Bar | Tok_Arrow then
               First_Choice  := Make_Discrete_Attr_Range (P, First_Simple);
               Is_Choice     := True;
               Must_Be_Array := True;
            else
               declare
                  First_Expr : constant Node_Id :=
                    Finish_Expression (P, Finish_Relation (P, First_Simple));
               begin
                  -- Plain parenthesized expression: (Expr)
                  if Cur_Kind (P) = Tok_RParen then
                     Advance (P); -- ')'
                     declare
                        Paren : constant Node_Id :=
                          New_Node
                            (P.Unit, An_Expression, Span_From (LParen_Sp, Prev_Span (P)));
                        Rec   : Node_Rec := Get_Node (Paren);
                     begin
                        Rec.Expr_Kind := A_Parenthesized_Expression;
                        Rec.C1        := First_Expr;
                        Set_Node (Paren, Rec);
                        Link_Child (First_Expr, Paren);
                        return Paren;
                     end;
                  end if;

                  -- Extension aggregate: (Ancestor with null record | Comp_Assocs)
                  if Cur_Kind (P) = Tok_With then
                     Advance (P); -- 'with'
                     if Cur_Kind (P) = Tok_Null and then Peek_Kind (P) = Tok_Record then
                        Advance (P); -- 'null'
                        Advance (P); -- 'record'
                        Expect (P, Tok_RParen, "expected ')' after 'with null record'");
                        declare
                           Ext : constant Node_Id :=
                             New_Node
                               (P.Unit, An_Expression, Span_From (LParen_Sp, Prev_Span (P)));
                           Rec : Node_Rec := Get_Node (Ext);
                        begin
                           Rec.Expr_Kind := An_Extension_Aggregate;
                           Rec.C1        := First_Expr;
                           Set_Node (Ext, Rec);
                           Link_Child (First_Expr, Ext);
                           return Ext;
                        end;
                     else
                        loop
                           Parse_Next_Component_Assoc
                             (P, Assocs, Has_Positional, Has_Named, Has_Others, Must_Be_Array);
                           exit when not Match (P, Tok_Comma);
                        end loop;
                        Expect (P, Tok_RParen, "expected ')' to close extension aggregate");
                        Set_Assoc_Kinds (Assocs, A_Record_Component_Association);
                        declare
                           Ext : constant Node_Id :=
                             New_Node
                               (P.Unit, An_Expression, Span_From (LParen_Sp, Prev_Span (P)));
                           Rec : Node_Rec := Get_Node (Ext);
                        begin
                           Rec.Expr_Kind := An_Extension_Aggregate;
                           Rec.C1        := First_Expr;
                           Rec.L1        := Make_List (Assocs, Parent => Ext);
                           Set_Node (Ext, Rec);
                           Link_Child (First_Expr, Ext);
                           return Ext;
                        end;
                     end if;
                  end if;

                  -- Named association starting with First_Expr
                  if Cur_Kind (P) in Tok_Bar | Tok_Arrow then
                     First_Choice := First_Expr;
                     Is_Choice    := True;
                     if Choice_Forces_Array (First_Choice) then
                        Must_Be_Array := True;
                     end if;
                  elsif Cur_Kind (P) = Tok_Comma then
                     -- Positional first component of multi-element aggregate
                     declare
                        Empty_Choices : Node_Vecs.Vector;
                     begin
                        Has_Positional := True;
                        Assocs.Append
                          (Make_Component_Assoc
                             (P, A_Record_Component_Association,
                              Empty_Choices, First_Expr, Item_Sp));
                     end;
                  else
                     Error_Cur (P, "expected ')' or ',' in parenthesized expression");
                     declare
                        Paren : constant Node_Id :=
                          New_Node
                            (P.Unit, An_Expression, Span_From (LParen_Sp, Node_Span (First_Expr)));
                        Rec   : Node_Rec := Get_Node (Paren);
                     begin
                        Rec.Expr_Kind := A_Parenthesized_Expression;
                        Rec.C1        := First_Expr;
                        Set_Node (Paren, Rec);
                        Link_Child (First_Expr, Paren);
                        return Paren;
                     end;
                  end if;
               end;
            end if;

            if Is_Choice then
               declare
                  Choices : Node_Vecs.Vector;
               begin
                  Choices.Append (First_Choice);
                  while Match (P, Tok_Bar) loop
                     declare
                        Next_C : constant Node_Id := Parse_Single_Discrete_Choice (P);
                     begin
                        if Choice_Forces_Array (Next_C) then
                           Must_Be_Array := True;
                        end if;
                        Choices.Append (Next_C);
                     end;
                  end loop;

                  Expect (P, Tok_Arrow, "expected '=>' after component choices");
                  declare
                     Val : constant Node_Id := Parse_Expression (P);
                  begin
                     Has_Named := True;
                     Assocs.Append
                       (Make_Component_Assoc
                          (P, A_Record_Component_Association, Choices, Val, Item_Sp));
                  end;
               end;
            end if;
         end;
      end if;

      -- Parse remaining comma-separated component associations
      while Match (P, Tok_Comma) loop
         Parse_Next_Component_Assoc
           (P, Assocs, Has_Positional, Has_Named, Has_Others, Must_Be_Array);
      end loop;

      Expect (P, Tok_RParen, "expected ')' to close aggregate");

      -- Syntactically classify aggregate & component associations
      declare
         Agg_Kind : Expression_Kinds;
         Assoc_K  : Association_Kinds;
         Agg      : constant Node_Id :=
           New_Node (P.Unit, An_Expression, Span_From (LParen_Sp, Prev_Span (P)));
         Rec      : Node_Rec := Get_Node (Agg);
      begin
         if Has_Positional and then not Has_Named then
            -- (A, B, ...) or (A, B, others => C)
            Agg_Kind := A_Positional_Array_Aggregate;
            Assoc_K  := An_Array_Component_Association;
         elsif Has_Positional and then Has_Named then
            -- Mixed positional and named: only legal for record aggregates (RM 4.3.1 vs 4.3.3)
            Agg_Kind := A_Record_Aggregate;
            Assoc_K  := A_Record_Component_Association;
         elsif Must_Be_Array or else (Has_Others and then not Has_Named) then
            -- Range / literal / expression choices, or standalone (others => Expr)
            Agg_Kind := A_Named_Array_Aggregate;
            Assoc_K  := An_Array_Component_Association;
         else
            -- Identifier-named choices (A => B, C | D => E[, others => F])
            Agg_Kind := A_Record_Aggregate;
            Assoc_K  := A_Record_Component_Association;
         end if;

         Set_Assoc_Kinds (Assocs, Assoc_K);
         Rec.Expr_Kind := Agg_Kind;
         Rec.L1        := Make_List (Assocs, Parent => Agg);
         Set_Node (Agg, Rec);
         return Agg;
      end;
   end Parse_Paren_Or_Aggregate;

   -- =========================================================================
   -- Association List Inside (...) (RM 2.8, 3.7.1, 6.4, 12.3)
   -- =========================================================================

   function Parse_Association_List
     (P          : in out Parse_State;
      Assoc_Kind : Asis.Association_Kinds) return Asis.Store.Node_Vecs.Vector
   is
      Result : Node_Vecs.Vector;
   begin
      if Cur_Kind (P) = Tok_RParen then
         return Result;
      end if;

      loop
         if Assoc_Kind = A_Discriminant_Association then
            declare
               Start_Sp  : constant Source_Span := Cur (P).Span;
               Selectors : Node_Vecs.Vector;
               Val       : Node_Id;
               Assoc     : Node_Id;
            begin
               if Cur_Kind (P) = Tok_Ident and then Peek_Kind (P) in Tok_Bar | Tok_Arrow then
                  loop
                     if Cur_Kind (P) = Tok_Ident then
                        Selectors.Append (Make_Ident_Node (P, Cur (P).Text, Cur (P).Span));
                        Advance (P);
                     else
                        Error_Cur (P, "expected discriminant selector name");
                        exit;
                     end if;
                     exit when not Match (P, Tok_Bar);
                  end loop;
                  Expect (P, Tok_Arrow, "expected '=>' in discriminant association");
               end if;

               Val   := Parse_Expression (P);
               Assoc := New_Node (P.Unit, An_Association, Span_From (Start_Sp, Node_Span (Val)));
               declare
                  Rec : Node_Rec := Get_Node (Assoc);
               begin
                  Rec.Assoc_Kind := A_Discriminant_Association;
                  if not Selectors.Is_Empty then
                     Rec.L1 := Make_List (Selectors, Parent => Assoc);
                  end if;
                  Rec.C2 := Val;
                  Set_Node (Assoc, Rec);
               end;
               Link_Child (Val, Assoc);
               Result.Append (Assoc);
            end;
         else
            declare
               Start_Sp : constant Source_Span := Cur (P).Span;
               Formal   : Node_Id := Nil_Node_Id;
               Actual   : Node_Id;
               Assoc    : Node_Id;
            begin
               if Cur_Kind (P) = Tok_Ident and then Peek_Kind (P) = Tok_Arrow then
                  Formal := Make_Ident_Node (P, Cur (P).Text, Cur (P).Span);
                  Advance (P); -- formal identifier
                  Advance (P); -- '=>'
               elsif Assoc_Kind = A_Generic_Association
                 and then Cur_Kind (P) = Tok_String_Lit
                 and then Is_Operator_Literal (Name_Text (Cur (P).Text))
                 and then Peek_Kind (P) = Tok_Arrow
               then
                  declare
                     Img : constant String := Name_Text (Cur (P).Text);
                  begin
                     Formal :=
                       Make_Op_Symbol_Node (P, Classify_Operator (Img), Cur (P).Text, Cur (P).Span);
                  end;
                  Advance (P); -- operator symbol
                  Advance (P); -- '=>'
               end if;

               Actual := Parse_Expression (P);
               Assoc  :=
                 New_Node (P.Unit, An_Association, Span_From (Start_Sp, Node_Span (Actual)));
               declare
                  Rec : Node_Rec := Get_Node (Assoc);
               begin
                  Rec.Assoc_Kind := Assoc_Kind;
                  Rec.C1         := Formal;
                  Rec.C2         := Actual;
                  Set_Node (Assoc, Rec);
               end;
               Link_Child (Formal, Assoc);
               Link_Child (Actual, Assoc);
               Result.Append (Assoc);
            end;
         end if;

         exit when not Match (P, Tok_Comma);
      end loop;

      return Result;
   end Parse_Association_List;

end A95_Parser.Exprs;
