-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 statements (Chapters 5, 9, 11), exception handlers, and
-- Chapter 13 representation clauses parser.

with A95_Parser.Decls;
with A95_Parser.Exprs;
with Asis;       use Asis;
with Asis.Store; use Asis.Store;

package body A95_Parser.Stmts is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Is_Statement_Terminator (K : Token_Kind) return Boolean is
   begin
      case K is
         when Tok_End
            | Tok_Else
            | Tok_Elsif
            | Tok_Exception
            | Tok_When
            | Tok_Or
            | Tok_Then
            | Tok_EOF
         =>
            return True;
         when others =>
            return False;
      end case;
   end Is_Statement_Terminator;

   procedure Check_Matching_End_Name
     (P          : Parse_State;
      Stmt_Ident : Node_Id;
      Construct  : String;
      Required   : Boolean)
   is
   begin
      if Cur_Kind (P) = Tok_Ident then
         declare
            End_Tok : constant Token := Cur (P);
         begin
            Advance (P);
            if not Node_Valid (Stmt_Ident) then
               Error_Span
                 (P,
                  End_Tok.Span,
                  "unexpected identifier '" & Name_Text (End_Tok.Text)
                  & "' after 'end' of unnamed " & Construct);
            else
               declare
                  Start_Name : constant String :=
                    Name_Text (Get_Node (Stmt_Ident).Name);
                  End_Name   : constant String := Name_Text (End_Tok.Text);
               begin
                  if To_Lower (Start_Name) /= To_Lower (End_Name) then
                     Error_Span
                       (P,
                        End_Tok.Span,
                        "end identifier '" & End_Name
                        & "' does not match " & Construct
                        & " name '" & Start_Name & "'");
                  end if;
               end;
            end if;
         end;
      elsif Required and then Node_Valid (Stmt_Ident) then
         Error_Cur
           (P,
            "expected matching identifier '"
            & Name_Text (Get_Node (Stmt_Ident).Name)
            & "' after 'end' of named " & Construct);
      end if;
   end Check_Matching_End_Name;

   -- Lookahead inside `accept E (...)` to distinguish `(formal_part)` from
   -- `(entry_index)`. A formal_part begins with `ident {, ident} :`, whereas
   -- an Ada 95 expression can never contain a top-level `:`.
   function Looks_Like_Formal_Part (P : Parse_State) return Boolean is
      Off : Natural := 1;
   begin
      if Cur_Kind (P) /= Tok_LParen then
         return False;
      end if;
      if Peek_Kind (P, Off) /= Tok_Ident then
         return False;
      end if;
      Off := Off + 1;
      while Peek_Kind (P, Off) = Tok_Comma loop
         Off := Off + 1;
         if Peek_Kind (P, Off) /= Tok_Ident then
            return False;
         end if;
         Off := Off + 1;
      end loop;
      return Peek_Kind (P, Off) = Tok_Colon;
   end Looks_Like_Formal_Part;

   -- Wrap expression list items into A_Parameter_Association nodes if needed.
   function Ensure_Param_Associations
     (P      : Parse_State;
      Slice  : List_Slice;
      Parent : Node_Id) return List_Slice
   is
      Len : constant Natural := List_Length (Slice);
      Vec : Node_Vecs.Vector;
   begin
      if Len = 0 then
         return Empty_Slice;
      end if;

      -- Fast path: if every element is already An_Association, reparent in place
      declare
         All_Assoc : Boolean := True;
      begin
         for I in 1 .. Len loop
            declare
               Item : constant Node_Id := List_Item (Slice, I);
            begin
               if not Node_Valid (Item)
                 or else Get_Node (Item).Elem_Kind /= An_Association
               then
                  All_Assoc := False;
                  exit;
               end if;
            end;
         end loop;

         if All_Assoc then
            Set_List_Parents (Slice, Parent);
            return Slice;
         end if;
      end;

      -- Slow path: wrap raw actual expressions as positional A_Parameter_Association
      for I in 1 .. Len loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) then
               if Get_Node (Item).Elem_Kind = An_Association then
                  Node_Vecs.Append (Vec, Item);
               else
                  declare
                     Assoc : constant Node_Id :=
                       New_Node (P.Unit, An_Association, Get_Node (Item).Span);
                     ARec  : Node_Rec := Get_Node (Assoc);
                  begin
                     ARec.Assoc_Kind := A_Parameter_Association;
                     ARec.C1         := Nil_Node_Id;
                     ARec.C2         := Item;
                     Set_Node (Assoc, ARec);
                     Set_Parent (Item, Assoc);
                     Node_Vecs.Append (Vec, Assoc);
                  end;
               end if;
            end if;
         end;
      end loop;

      return Make_List (Vec, Parent => Parent);
   end Ensure_Param_Associations;

   function First_Real_Statement (V : Node_Vecs.Vector) return Node_Id is
   begin
      for I in 1 .. Natural (Node_Vecs.Length (V)) loop
         declare
            Item : constant Node_Id := Node_Vecs.Element (V, I);
         begin
            if Node_Valid (Item) and then Get_Node (Item).Elem_Kind = A_Statement then
               return Item;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end First_Real_Statement;

   procedure Upgrade_To_Entry_Call (Stmt : Node_Id) is
   begin
      if Node_Valid (Stmt) then
         declare
            Rec : Node_Rec := Get_Node (Stmt);
         begin
            if Rec.Elem_Kind = A_Statement
              and then Rec.Stmt_Kind = A_Procedure_Call_Statement
            then
               Rec.Stmt_Kind := An_Entry_Call_Statement;
               Set_Node (Stmt, Rec);
            end if;
         end;
      end if;
   end Upgrade_To_Entry_Call;

   -- =========================================================================
   -- Individual Statement Parsers
   -- =========================================================================

   function Parse_Null_Statement (P : Parse_State) return Node_Id is
      Start_Sp : constant Source_Span := Cur (P).Span;
      N        : Node_Id;
      Rec      : Node_Rec;
   begin
      Advance (P); -- null
      Expect (P, Tok_Semicolon, "null statement ';'");
      N := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      Rec := Get_Node (N);
      Rec.Stmt_Kind := A_Null_Statement;
      Set_Node (N, Rec);
      return N;
   end Parse_Null_Statement;

   function Parse_If_Statement (P : Parse_State) return Node_Id is
      Start_Sp : constant Source_Span := Cur (P).Span;
      Paths    : Node_Vecs.Vector;
      Stmt_Id  : Node_Id;
   begin
      -- if <cond> then <stmts>
      declare
         Path_Sp : constant Source_Span := Cur (P).Span;
         Cond    : Node_Id;
         Stmts   : Node_Vecs.Vector;
         Path_Id : Node_Id;
         PRec    : Node_Rec;
      begin
         Advance (P); -- if
         Cond := A95_Parser.Exprs.Parse_Expression (P);
         Expect (P, Tok_Then, "if statement 'then'");
         Parse_Statements (P, Stmts);

         Path_Id := New_Node (P.Unit, A_Path, Span_From (Path_Sp, Prev_Span (P)));
         PRec := Get_Node (Path_Id);
         PRec.Path_Kind := An_If_Path;
         PRec.C1        := Cond;
         PRec.L1        := Make_List (Stmts, Parent => Path_Id);
         Set_Node (Path_Id, PRec);
         Set_Parent (Cond, Path_Id);
         Node_Vecs.Append (Paths, Path_Id);
      end;

      -- {elsif <cond> then <stmts>}
      while Cur_Kind (P) = Tok_Elsif loop
         declare
            Path_Sp : constant Source_Span := Cur (P).Span;
            Cond    : Node_Id;
            Stmts   : Node_Vecs.Vector;
            Path_Id : Node_Id;
            PRec    : Node_Rec;
         begin
            Advance (P); -- elsif
            Cond := A95_Parser.Exprs.Parse_Expression (P);
            Expect (P, Tok_Then, "elsif clause 'then'");
            Parse_Statements (P, Stmts);

            Path_Id := New_Node (P.Unit, A_Path, Span_From (Path_Sp, Prev_Span (P)));
            PRec := Get_Node (Path_Id);
            PRec.Path_Kind := An_Elsif_Path;
            PRec.C1        := Cond;
            PRec.L1        := Make_List (Stmts, Parent => Path_Id);
            Set_Node (Path_Id, PRec);
            Set_Parent (Cond, Path_Id);
            Node_Vecs.Append (Paths, Path_Id);
         end;
      end loop;

      -- [else <stmts>]
      if Cur_Kind (P) = Tok_Else then
         declare
            Path_Sp : constant Source_Span := Cur (P).Span;
            Stmts   : Node_Vecs.Vector;
            Path_Id : Node_Id;
            PRec    : Node_Rec;
         begin
            Advance (P); -- else
            Parse_Statements (P, Stmts);

            Path_Id := New_Node (P.Unit, A_Path, Span_From (Path_Sp, Prev_Span (P)));
            PRec := Get_Node (Path_Id);
            PRec.Path_Kind := An_Else_Path;
            PRec.L1        := Make_List (Stmts, Parent => Path_Id);
            Set_Node (Path_Id, PRec);
            Node_Vecs.Append (Paths, Path_Id);
         end;
      end if;

      Expect (P, Tok_End, "if statement 'end'");
      Expect (P, Tok_If, "if statement 'end if'");
      Expect (P, Tok_Semicolon, "if statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := An_If_Statement;
         SRec.L1        := Make_List (Paths, Parent => Stmt_Id);
         Set_Node (Stmt_Id, SRec);
      end;
      return Stmt_Id;
   end Parse_If_Statement;

   function Parse_Case_Statement (P : Parse_State) return Node_Id is
      Start_Sp   : constant Source_Span := Cur (P).Span;
      Case_Expr  : Node_Id;
      Paths      : Node_Vecs.Vector;
      Has_Alt    : Boolean := False;
      Stmt_Id    : Node_Id;
   begin
      Advance (P); -- case
      Case_Expr := A95_Parser.Exprs.Parse_Expression (P);
      Expect (P, Tok_Is, "case statement 'is'");

      -- Pragmas permitted before the first `when` alternative (RM 2.8, ASIS 18.4)
      while Cur_Kind (P) = Tok_Pragma loop
         declare
            Prag : constant Node_Id := Parse_Pragma (P);
         begin
            if Node_Valid (Prag) then
               Node_Vecs.Append (Paths, Prag);
            end if;
         end;
      end loop;

      while Cur_Kind (P) = Tok_When loop
         Has_Alt := True;
         declare
            Path_Sp : constant Source_Span := Cur (P).Span;
            Choices : Node_Vecs.Vector;
            Stmts   : Node_Vecs.Vector;
            Path_Id : Node_Id;
            PRec    : Node_Rec;
         begin
            Advance (P); -- when
            Choices := A95_Parser.Exprs.Parse_Discrete_Choice_List (P);
            Expect (P, Tok_Arrow, "case alternative '=>'");
            Parse_Statements (P, Stmts);

            Path_Id := New_Node (P.Unit, A_Path, Span_From (Path_Sp, Prev_Span (P)));
            PRec := Get_Node (Path_Id);
            PRec.Path_Kind := A_Case_Path;
            PRec.L1        := Make_List (Choices, Parent => Path_Id);
            PRec.L2        := Make_List (Stmts, Parent => Path_Id);
            Set_Node (Path_Id, PRec);
            Node_Vecs.Append (Paths, Path_Id);
         end;
      end loop;

      if not Has_Alt then
         Error_Cur (P, "expected at least one 'when' alternative in case statement");
      end if;

      Expect (P, Tok_End, "case statement 'end'");
      Expect (P, Tok_Case, "case statement 'end case'");
      Expect (P, Tok_Semicolon, "case statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := A_Case_Statement;
         SRec.C1        := Case_Expr;
         SRec.L1        := Make_List (Paths, Parent => Stmt_Id);
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Case_Expr, Stmt_Id);
      return Stmt_Id;
   end Parse_Case_Statement;

   function Parse_Loop_Statement
     (P          : Parse_State;
      Stmt_Ident : Node_Id;
      Start_Sp   : Source_Span) return Node_Id
   is
      Kind      : Statement_Kinds := A_Loop_Statement;
      Iter_Node : Node_Id         := Nil_Node_Id;
      Stmts     : Node_Vecs.Vector;
      Stmt_Id   : Node_Id;
   begin
      if Cur_Kind (P) = Tok_While then
         Kind := A_While_Loop_Statement;
         Advance (P); -- while
         Iter_Node := A95_Parser.Exprs.Parse_Expression (P);
      elsif Cur_Kind (P) = Tok_For then
         Kind := A_For_Loop_Statement;
         Advance (P); -- for
         declare
            Spec_Sp  : constant Source_Span := Cur (P).Span;
            Loop_Var : constant Node_Id     := Parse_Defining_Identifier (P);
            Is_Rev   : Boolean;
            Sub_Def  : Node_Id;
            Spec_Id  : Node_Id;
            LRec     : Node_Rec;
         begin
            Expect (P, Tok_In, "for loop 'in'");
            Is_Rev := Match (P, Tok_Reverse);
            Sub_Def := A95_Parser.Exprs.Parse_Discrete_Range (P, For_Subtype => True);

            Spec_Id :=
              New_Node (P.Unit, A_Declaration, Span_From (Spec_Sp, Prev_Span (P)));
            LRec := Get_Node (Spec_Id);
            LRec.Decl_Kind  := A_Loop_Parameter_Specification;
            if Is_Rev then
               LRec.Trait_Kind := A_Reverse_Trait;
            else
               LRec.Trait_Kind := An_Ordinary_Trait;
            end if;
            LRec.Is_Reverse := Is_Rev;
            LRec.L1         := Make_List_1 (Loop_Var, Parent => Spec_Id);
            LRec.C1         := Sub_Def;
            Set_Node (Spec_Id, LRec);
            Set_Parent (Sub_Def, Spec_Id);
            Iter_Node := Spec_Id;
         end;
      end if;

      Expect (P, Tok_Loop, "loop statement 'loop'");
      Parse_Statements (P, Stmts);
      Expect (P, Tok_End, "loop statement 'end'");
      Expect (P, Tok_Loop, "loop statement 'end loop'");
      Check_Matching_End_Name (P, Stmt_Ident, "loop", Required => True);
      Expect (P, Tok_Semicolon, "loop statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := Kind;
         SRec.C1        := Stmt_Ident;
         SRec.C2        := Iter_Node;
         SRec.L1        := Make_List (Stmts, Parent => Stmt_Id);
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Stmt_Ident, Stmt_Id);
      Set_Parent (Iter_Node, Stmt_Id);
      return Stmt_Id;
   end Parse_Loop_Statement;

   function Parse_Block_Statement
     (P          : Parse_State;
      Stmt_Ident : Node_Id;
      Start_Sp   : Source_Span) return Node_Id
   is
      Decls    : Node_Vecs.Vector;
      Stmts    : Node_Vecs.Vector;
      Handlers : Node_Vecs.Vector;
      Stmt_Id  : Node_Id;
   begin
      if Match (P, Tok_Declare) then
         A95_Parser.Decls.Parse_Declarative_Part (P, Decls, Allow_Bodies => True);
      end if;

      Expect (P, Tok_Begin, "block statement 'begin'");
      Parse_Statements (P, Stmts);

      if Match (P, Tok_Exception) then
         Parse_Exception_Handlers (P, Handlers);
      end if;

      Expect (P, Tok_End, "block statement 'end'");
      Check_Matching_End_Name (P, Stmt_Ident, "block", Required => True);
      Expect (P, Tok_Semicolon, "block statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := A_Block_Statement;
         SRec.C1        := Stmt_Ident;
         SRec.L1        := Make_List (Decls, Parent => Stmt_Id);
         SRec.L2        := Make_List (Stmts, Parent => Stmt_Id);
         SRec.L3        := Make_List (Handlers, Parent => Stmt_Id);
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Stmt_Ident, Stmt_Id);
      return Stmt_Id;
   end Parse_Block_Statement;

   function Parse_Exit_Statement (P : Parse_State) return Node_Id is
      Start_Sp  : constant Source_Span := Cur (P).Span;
      Loop_Name : Node_Id := Nil_Node_Id;
      Cond      : Node_Id := Nil_Node_Id;
      Stmt_Id   : Node_Id;
   begin
      Advance (P); -- exit
      if Cur_Kind (P) /= Tok_When and then Cur_Kind (P) /= Tok_Semicolon then
         Loop_Name := A95_Parser.Exprs.Parse_Name (P);
      end if;
      if Match (P, Tok_When) then
         Cond := A95_Parser.Exprs.Parse_Expression (P);
      end if;
      Expect (P, Tok_Semicolon, "exit statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := An_Exit_Statement;
         SRec.C1        := Loop_Name;
         SRec.C2        := Cond;
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Loop_Name, Stmt_Id);
      Set_Parent (Cond, Stmt_Id);
      return Stmt_Id;
   end Parse_Exit_Statement;

   function Parse_Goto_Statement (P : Parse_State) return Node_Id is
      Start_Sp   : constant Source_Span := Cur (P).Span;
      Label_Name : Node_Id;
      Stmt_Id    : Node_Id;
   begin
      Advance (P); -- goto
      Label_Name := A95_Parser.Exprs.Parse_Name (P);
      Expect (P, Tok_Semicolon, "goto statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := A_Goto_Statement;
         SRec.C1        := Label_Name;
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Label_Name, Stmt_Id);
      return Stmt_Id;
   end Parse_Goto_Statement;

   function Parse_Return_Statement (P : Parse_State) return Node_Id is
      Start_Sp : constant Source_Span := Cur (P).Span;
      Expr     : Node_Id := Nil_Node_Id;
      Stmt_Id  : Node_Id;
   begin
      Advance (P); -- return
      if Cur_Kind (P) /= Tok_Semicolon then
         Expr := A95_Parser.Exprs.Parse_Expression (P);
      end if;
      Expect (P, Tok_Semicolon, "return statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := A_Return_Statement;
         SRec.C1        := Expr;
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Expr, Stmt_Id);
      return Stmt_Id;
   end Parse_Return_Statement;

   function Parse_Raise_Statement (P : Parse_State) return Node_Id is
      Start_Sp : constant Source_Span := Cur (P).Span;
      Exc_Name : Node_Id := Nil_Node_Id;
      Stmt_Id  : Node_Id;
   begin
      Advance (P); -- raise
      if Cur_Kind (P) /= Tok_Semicolon then
         Exc_Name := A95_Parser.Exprs.Parse_Name (P);
      end if;
      Expect (P, Tok_Semicolon, "raise statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := A_Raise_Statement;
         SRec.C1        := Exc_Name;
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Exc_Name, Stmt_Id);
      return Stmt_Id;
   end Parse_Raise_Statement;

   function Parse_Delay_Statement (P : Parse_State) return Node_Id is
      Start_Sp : constant Source_Span := Cur (P).Span;
      Is_Until : Boolean;
      Expr     : Node_Id;
      Stmt_Id  : Node_Id;
   begin
      Advance (P); -- delay
      Is_Until := Match (P, Tok_Until);
      Expr := A95_Parser.Exprs.Parse_Expression (P);
      Expect (P, Tok_Semicolon, "delay statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         if Is_Until then
            SRec.Stmt_Kind := A_Delay_Until_Statement;
         else
            SRec.Stmt_Kind := A_Delay_Relative_Statement;
         end if;
         SRec.C1 := Expr;
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Expr, Stmt_Id);
      return Stmt_Id;
   end Parse_Delay_Statement;

   function Parse_Abort_Statement (P : Parse_State) return Node_Id is
      Start_Sp : constant Source_Span := Cur (P).Span;
      Tasks    : Node_Vecs.Vector;
      Stmt_Id  : Node_Id;
   begin
      Advance (P); -- abort
      loop
         declare
            Task_Name : constant Node_Id := A95_Parser.Exprs.Parse_Name (P);
         begin
            if Node_Valid (Task_Name) then
               Node_Vecs.Append (Tasks, Task_Name);
            end if;
         end;
         exit when not Match (P, Tok_Comma);
      end loop;
      Expect (P, Tok_Semicolon, "abort statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := An_Abort_Statement;
         SRec.L1        := Make_List (Tasks, Parent => Stmt_Id);
         Set_Node (Stmt_Id, SRec);
      end;
      return Stmt_Id;
   end Parse_Abort_Statement;

   function Parse_Requeue_Statement (P : Parse_State) return Node_Id is
      Start_Sp   : constant Source_Span := Cur (P).Span;
      Entry_Name : Node_Id;
      With_Abort : Boolean := False;
      Stmt_Id    : Node_Id;
   begin
      Advance (P); -- requeue
      Entry_Name := A95_Parser.Exprs.Parse_Name (P);
      if Match (P, Tok_With) then
         Expect (P, Tok_Abort, "requeue 'with abort'");
         With_Abort := True;
      end if;
      Expect (P, Tok_Semicolon, "requeue statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         if With_Abort then
            SRec.Stmt_Kind := A_Requeue_Statement_With_Abort;
         else
            SRec.Stmt_Kind := A_Requeue_Statement;
         end if;
         SRec.Is_With_Abort := With_Abort;
         SRec.C1            := Entry_Name;
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Entry_Name, Stmt_Id);
      return Stmt_Id;
   end Parse_Requeue_Statement;

   function Parse_Terminate_Statement (P : Parse_State) return Node_Id is
      Start_Sp : constant Source_Span := Cur (P).Span;
      Stmt_Id  : Node_Id;
   begin
      Advance (P); -- terminate
      Expect (P, Tok_Semicolon, "terminate alternative ';'");
      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := A_Terminate_Alternative_Statement;
         Set_Node (Stmt_Id, SRec);
      end;
      return Stmt_Id;
   end Parse_Terminate_Statement;

   function Parse_Accept_Statement (P : Parse_State) return Node_Id is
      Start_Sp      : constant Source_Span := Cur (P).Span;
      Entry_Name    : Node_Id := Nil_Node_Id;
      Entry_Index   : Node_Id := Nil_Node_Id;
      Params        : Node_Vecs.Vector;
      Body_Stmts    : Node_Vecs.Vector;
      Body_Handlers : Node_Vecs.Vector;
      Stmt_Id       : Node_Id;
   begin
      Advance (P); -- accept

      -- Direct name of entry (ASIS 18.28: An_Identifier expression)
      if Cur_Kind (P) = Tok_Ident then
         Entry_Name := New_Node (P.Unit, An_Expression, Cur (P).Span);
         declare
            ERec : Node_Rec := Get_Node (Entry_Name);
         begin
            ERec.Expr_Kind := An_Identifier;
            ERec.Name      := Cur (P).Text;
            Set_Node (Entry_Name, ERec);
         end;
         Advance (P);
      else
         Error_Cur (P, "expected entry direct name after 'accept'");
      end if;

      -- Optional (entry_index) vs (formal_part)
      if Cur_Kind (P) = Tok_LParen and then not Looks_Like_Formal_Part (P) then
         Advance (P); -- (
         Entry_Index := A95_Parser.Exprs.Parse_Expression (P);
         Expect (P, Tok_RParen, "accept entry index ')'");
      end if;

      -- Optional formal_part
      if Cur_Kind (P) = Tok_LParen then
         Params := A95_Parser.Decls.Parse_Parameter_Profile (P);
      end if;

      -- Optional do <handled_sequence_of_statements> end [entry_identifier]
      if Match (P, Tok_Do) then
         Parse_Statements (P, Body_Stmts);
         if Match (P, Tok_Exception) then
            Parse_Exception_Handlers (P, Body_Handlers);
         end if;
         Expect (P, Tok_End, "accept statement 'end'");
         Check_Matching_End_Name (P, Entry_Name, "accept", Required => False);
      end if;

      Expect (P, Tok_Semicolon, "accept statement ';'");

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := An_Accept_Statement;
         SRec.C1        := Entry_Name;
         SRec.C2        := Entry_Index;
         SRec.L1        := Make_List (Params, Parent => Stmt_Id);
         SRec.L2        := Make_List (Body_Stmts, Parent => Stmt_Id);
         SRec.L3        := Make_List (Body_Handlers, Parent => Stmt_Id);
         Set_Node (Stmt_Id, SRec);
      end;
      Set_Parent (Entry_Name, Stmt_Id);
      Set_Parent (Entry_Index, Stmt_Id);
      return Stmt_Id;
   end Parse_Accept_Statement;

   function Parse_Select_Statement (P : Parse_State) return Node_Id is
      Start_Sp       : constant Source_Span := Cur (P).Span;
      Paths          : Node_Vecs.Vector;
      First_Guard    : Node_Id := Nil_Node_Id;
      First_Stmts    : Node_Vecs.Vector;
      First_Stmt     : Node_Id := Nil_Node_Id;
      Has_Any_Guard  : Boolean := False;
      Or_Count       : Natural := 0;
      Has_Else       : Boolean := False;
      Is_Async       : Boolean := False;
      Kind           : Statement_Kinds := A_Selective_Accept_Statement;
      Stmt_Id        : Node_Id;

      procedure Parse_Optional_Guard (Guard : out Node_Id) is
      begin
         Guard := Nil_Node_Id;
         if Match (P, Tok_When) then
            Guard := A95_Parser.Exprs.Parse_Expression (P);
            Expect (P, Tok_Arrow, "select guard '=>'");
         end if;
      end Parse_Optional_Guard;
   begin
      -- First branch: A_Select_Path
      declare
         Path_Sp : constant Source_Span := Cur (P).Span;
         Path_Id : Node_Id;
         PRec    : Node_Rec;
      begin
         Advance (P); -- select
         Parse_Optional_Guard (First_Guard);
         Has_Any_Guard := Node_Valid (First_Guard);
         Parse_Statements (P, First_Stmts);
         First_Stmt := First_Real_Statement (First_Stmts);

         Path_Id := New_Node (P.Unit, A_Path, Span_From (Path_Sp, Prev_Span (P)));
         PRec := Get_Node (Path_Id);
         PRec.Path_Kind := A_Select_Path;
         PRec.C1        := First_Guard;
         PRec.L1        := Make_List (First_Stmts, Parent => Path_Id);
         Set_Node (Path_Id, PRec);
         Set_Parent (First_Guard, Path_Id);
         Node_Vecs.Append (Paths, Path_Id);
      end;

      if Cur_Kind (P) = Tok_Then then
         -- Form 4: Asynchronous select (RM 9.7.4): triggering_alt then abort abortable_part
         Is_Async := True;
         declare
            Path_Sp     : constant Source_Span := Cur (P).Span;
            Abort_Stmts : Node_Vecs.Vector;
            Path_Id     : Node_Id;
            PRec        : Node_Rec;
         begin
            Advance (P); -- then
            Expect (P, Tok_Abort, "asynchronous select 'then abort'");
            Parse_Statements (P, Abort_Stmts);

            Path_Id := New_Node (P.Unit, A_Path, Span_From (Path_Sp, Prev_Span (P)));
            PRec := Get_Node (Path_Id);
            PRec.Path_Kind := A_Then_Abort_Path;
            PRec.L1        := Make_List (Abort_Stmts, Parent => Path_Id);
            Set_Node (Path_Id, PRec);
            Node_Vecs.Append (Paths, Path_Id);
         end;
      else
         -- {or [when Guard =>] <stmts>}
         while Cur_Kind (P) = Tok_Or loop
            Or_Count := Or_Count + 1;
            declare
               Path_Sp  : constant Source_Span := Cur (P).Span;
               Guard    : Node_Id;
               Or_Stmts : Node_Vecs.Vector;
               Path_Id  : Node_Id;
               PRec     : Node_Rec;
            begin
               Advance (P); -- or
               Parse_Optional_Guard (Guard);
               if Node_Valid (Guard) then
                  Has_Any_Guard := True;
               end if;
               Parse_Statements (P, Or_Stmts);

               Path_Id := New_Node (P.Unit, A_Path, Span_From (Path_Sp, Prev_Span (P)));
               PRec := Get_Node (Path_Id);
               PRec.Path_Kind := An_Or_Path;
               PRec.C1        := Guard;
               PRec.L1        := Make_List (Or_Stmts, Parent => Path_Id);
               Set_Node (Path_Id, PRec);
               Set_Parent (Guard, Path_Id);
               Node_Vecs.Append (Paths, Path_Id);
            end;
         end loop;

         -- [else <stmts>]
         if Cur_Kind (P) = Tok_Else then
            Has_Else := True;
            declare
               Path_Sp    : constant Source_Span := Cur (P).Span;
               Else_Stmts : Node_Vecs.Vector;
               Path_Id    : Node_Id;
               PRec       : Node_Rec;
            begin
               Advance (P); -- else
               Parse_Statements (P, Else_Stmts);

               Path_Id := New_Node (P.Unit, A_Path, Span_From (Path_Sp, Prev_Span (P)));
               PRec := Get_Node (Path_Id);
               PRec.Path_Kind := An_Else_Path;
               PRec.L1        := Make_List (Else_Stmts, Parent => Path_Id);
               Set_Node (Path_Id, PRec);
               Node_Vecs.Append (Paths, Path_Id);
            end;
         end if;
      end if;

      Expect (P, Tok_End, "select statement 'end'");
      Expect (P, Tok_Select, "select statement 'end select'");
      Expect (P, Tok_Semicolon, "select statement ';'");

      -- Classify which of the 4 Ada 95 select statement forms this is
      if Is_Async then
         Kind := An_Asynchronous_Select_Statement;
         Upgrade_To_Entry_Call (First_Stmt);
      else
         declare
            First_Is_Entry_Or_Requeue : Boolean := False;
         begin
            if Node_Valid (First_Stmt) then
               case Get_Node (First_Stmt).Stmt_Kind is
                  when A_Procedure_Call_Statement
                     | An_Entry_Call_Statement
                     | A_Requeue_Statement
                     | A_Requeue_Statement_With_Abort
                  =>
                     First_Is_Entry_Or_Requeue := True;
                  when others =>
                     null;
               end case;
            end if;

            if First_Is_Entry_Or_Requeue and then not Has_Any_Guard then
               if Or_Count = 1 and then not Has_Else then
                  Kind := A_Timed_Entry_Call_Statement;
                  Upgrade_To_Entry_Call (First_Stmt);
               elsif Or_Count = 0 and then Has_Else then
                  Kind := A_Conditional_Entry_Call_Statement;
                  Upgrade_To_Entry_Call (First_Stmt);
               else
                  Kind := A_Selective_Accept_Statement;
               end if;
            else
               Kind := A_Selective_Accept_Statement;
            end if;
         end;
      end if;

      Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
      declare
         SRec : Node_Rec := Get_Node (Stmt_Id);
      begin
         SRec.Stmt_Kind := Kind;
         SRec.L1        := Make_List (Paths, Parent => Stmt_Id);
         Set_Node (Stmt_Id, SRec);
      end;
      return Stmt_Id;
   end Parse_Select_Statement;

   function Parse_Assign_Or_Call_Statement (P : Parse_State) return Node_Id is
      Start_Sp  : constant Source_Span := Cur (P).Span;
      Name_Node : Node_Id := A95_Parser.Exprs.Parse_Name (P);
      Stmt_Id   : Node_Id;
   begin
      -- Code statement form: Subtype_Mark'(...) if Parse_Name stopped before '(
      if Node_Valid (Name_Node)
        and then Cur_Kind (P) = Tok_Tick
        and then Peek_Kind (P, 1) = Tok_LParen
      then
         Advance (P); -- '
         declare
            Arg_Expr  : constant Node_Id := A95_Parser.Exprs.Parse_Paren_Or_Aggregate (P);
            Qual_Node : constant Node_Id :=
              New_Node (P.Unit, An_Expression, Span_From (Start_Sp, Prev_Span (P)));
            QRec      : Node_Rec := Get_Node (Qual_Node);
         begin
            QRec.Expr_Kind := A_Qualified_Expression;
            QRec.C1        := Name_Node;
            QRec.C2        := Arg_Expr;
            Set_Node (Qual_Node, QRec);
            Set_Parent (Name_Node, Qual_Node);
            Set_Parent (Arg_Expr, Qual_Node);
            Name_Node := Qual_Node;
         end;
      end if;

      if Match (P, Tok_Assign) then
         -- Assignment statement: Name := Expr;
         declare
            Rhs : constant Node_Id := A95_Parser.Exprs.Parse_Expression (P);
         begin
            Expect (P, Tok_Semicolon, "assignment statement ';'");
            Stmt_Id :=
              New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));
            declare
               SRec : Node_Rec := Get_Node (Stmt_Id);
            begin
               SRec.Stmt_Kind := An_Assignment_Statement;
               SRec.C1        := Name_Node;
               SRec.C2        := Rhs;
               Set_Node (Stmt_Id, SRec);
            end;
            Set_Parent (Name_Node, Stmt_Id);
            Set_Parent (Rhs, Stmt_Id);
            return Stmt_Id;
         end;
      elsif Cur_Kind (P) = Tok_Semicolon then
         Advance (P); -- ;
         Stmt_Id := New_Node (P.Unit, A_Statement, Span_From (Start_Sp, Prev_Span (P)));

         -- Code statement (RM 13.8): qualified_expression;
         if Node_Valid (Name_Node)
           and then Get_Node (Name_Node).Elem_Kind = An_Expression
           and then Get_Node (Name_Node).Expr_Kind = A_Qualified_Expression
         then
            declare
               SRec : Node_Rec := Get_Node (Stmt_Id);
            begin
               SRec.Stmt_Kind := A_Code_Statement;
               SRec.C1        := Name_Node;
               Set_Node (Stmt_Id, SRec);
            end;
            Set_Parent (Name_Node, Stmt_Id);
            return Stmt_Id;
         end if;

         -- Procedure / Entry call statement: Name [(Actual_Parameter_Part)];
         declare
            Called : Node_Id    := Name_Node;
            Params : List_Slice := Empty_Slice;
         begin
            if Node_Valid (Name_Node)
              and then Get_Node (Name_Node).Elem_Kind = An_Expression
            then
               declare
                  NRec : Node_Rec := Get_Node (Name_Node);
               begin
                  if NRec.Expr_Kind = A_Function_Call
                    or else NRec.Expr_Kind = An_Indexed_Component
                  then
                     Called := NRec.C1;
                     Params := Ensure_Param_Associations (P, NRec.L1, Stmt_Id);
                  elsif NRec.Expr_Kind = An_Attribute_Reference
                    and then List_Length (NRec.L1) > 0
                  then
                     -- Attribute procedure call such as T'Write (Stream, Val);
                     Params  := Ensure_Param_Associations (P, NRec.L1, Stmt_Id);
                     NRec.L1 := Empty_Slice;
                     Set_Node (Name_Node, NRec);
                     Called  := Name_Node;
                  end if;
               end;
            end if;

            declare
               SRec : Node_Rec := Get_Node (Stmt_Id);
            begin
               SRec.Stmt_Kind := A_Procedure_Call_Statement;
               SRec.C1        := Called;
               SRec.L1        := Params;
               Set_Node (Stmt_Id, SRec);
            end;
            Set_Parent (Called, Stmt_Id);
            return Stmt_Id;
         end;
      else
         Error_Cur (P, "expected ':=' or ';' in statement");
         Sync_To_Semicolon (P);
         return Nil_Node_Id;
      end if;
   end Parse_Assign_Or_Call_Statement;

   -- =========================================================================
   -- Public Entry Points
   -- =========================================================================

   procedure Parse_Statements
     (P     : Parse_State;
      Stmts : out Asis.Store.Node_Vecs.Vector)
   is
      Real_Count : Natural := 0;
   begin
      Asis.Store.Node_Vecs.Clear (Stmts);
      while not Is_Statement_Terminator (Cur_Kind (P)) loop
         declare
            Start_Pos : constant Positive := P.Pos;
            Item      : Node_Id;
         begin
            if Cur_Kind (P) = Tok_Pragma then
               Item := Parse_Pragma (P);
            else
               Real_Count := Real_Count + 1;
               Item := Parse_Statement (P);
            end if;

            if Node_Valid (Item) then
               Asis.Store.Node_Vecs.Append (Stmts, Item);
            end if;

            -- Ensure forward progress on malformed input
            if P.Pos = Start_Pos then
               Advance (P);
            end if;
         end;
      end loop;

      -- RM 5.1(2): sequence_of_statements ::= statement {statement}
      -- A pragma is not a statement; at least one real statement is required.
      if Real_Count = 0 then
         Error_Cur (P, "expected at least one statement");
      end if;
   end Parse_Statements;

   function Parse_Statement (P : Parse_State) return Node_Id is
      First_Label_Sp : Source_Span := Nil_Source_Span;
      Labels         : Node_Vecs.Vector;
      Stmt_Id        : Node_Id     := Nil_Node_Id;
   begin
      -- Optional <<label>> list (multiple labels allowed on any statement)
      while Cur_Kind (P) = Tok_LL loop
         if Node_Vecs.Is_Empty (Labels) then
            First_Label_Sp := Cur (P).Span;
         end if;
         Advance (P); -- <<
         declare
            Lbl : constant Node_Id := Parse_Defining_Identifier (P);
         begin
            if Node_Valid (Lbl) then
               Node_Vecs.Append (Labels, Lbl);
            end if;
         end;
         Expect (P, Tok_GG, "statement label closing '>>'");

         -- RM 2.8 permits pragmas between labels and the labelled statement
         while Cur_Kind (P) = Tok_Pragma loop
            declare
               Ignored_Pragma : constant Node_Id := Parse_Pragma (P);
               pragma Unreferenced (Ignored_Pragma);
            begin
               null;
            end;
         end loop;
      end loop;

      -- Handle pragma if Parse_Statement was invoked directly on a pragma
      if Node_Vecs.Is_Empty (Labels) and then Cur_Kind (P) = Tok_Pragma then
         return Parse_Pragma (P);
      end if;

      -- Named loop or named block: Ident : (loop | while | for | declare | begin)
      if Cur_Kind (P) = Tok_Ident and then Peek_Kind (P, 1) = Tok_Colon then
         declare
            Named_Start : constant Source_Span := Cur (P).Span;
            Stmt_Ident  : constant Node_Id     := Parse_Defining_Identifier (P);
         begin
            Advance (P); -- :
            case Cur_Kind (P) is
               when Tok_Loop | Tok_While | Tok_For =>
                  Stmt_Id := Parse_Loop_Statement (P, Stmt_Ident, Named_Start);
               when Tok_Declare | Tok_Begin =>
                  Stmt_Id := Parse_Block_Statement (P, Stmt_Ident, Named_Start);
               when others =>
                  Error_Cur
                    (P,
                     "expected 'loop', 'while', 'for', 'declare', or 'begin' "
                     & "after statement identifier");
                  Sync_To_Semicolon (P);
            end case;
         end;
      else
         case Cur_Kind (P) is
            when Tok_Null =>
               Stmt_Id := Parse_Null_Statement (P);
            when Tok_If =>
               Stmt_Id := Parse_If_Statement (P);
            when Tok_Case =>
               Stmt_Id := Parse_Case_Statement (P);
            when Tok_Loop | Tok_While | Tok_For =>
               Stmt_Id := Parse_Loop_Statement (P, Nil_Node_Id, Cur (P).Span);
            when Tok_Declare | Tok_Begin =>
               Stmt_Id := Parse_Block_Statement (P, Nil_Node_Id, Cur (P).Span);
            when Tok_Exit =>
               Stmt_Id := Parse_Exit_Statement (P);
            when Tok_Goto =>
               Stmt_Id := Parse_Goto_Statement (P);
            when Tok_Return =>
               Stmt_Id := Parse_Return_Statement (P);
            when Tok_Raise =>
               Stmt_Id := Parse_Raise_Statement (P);
            when Tok_Delay =>
               Stmt_Id := Parse_Delay_Statement (P);
            when Tok_Abort =>
               Stmt_Id := Parse_Abort_Statement (P);
            when Tok_Requeue =>
               Stmt_Id := Parse_Requeue_Statement (P);
            when Tok_Accept =>
               Stmt_Id := Parse_Accept_Statement (P);
            when Tok_Select =>
               Stmt_Id := Parse_Select_Statement (P);
            when Tok_Terminate =>
               Stmt_Id := Parse_Terminate_Statement (P);
            when Tok_Ident | Tok_String_Lit =>
               Stmt_Id := Parse_Assign_Or_Call_Statement (P);
            when others =>
               Error_Cur
                 (P,
                  "unexpected token " & Token_Kind_Image (Cur_Kind (P))
                  & " at start of statement");
               Sync_To_Semicolon (P);
               return Nil_Node_Id;
         end case;
      end if;

      -- Attach any <<label>> defining identifiers to the statement
      if not Node_Vecs.Is_Empty (Labels) and then Node_Valid (Stmt_Id) then
         declare
            SRec : Node_Rec := Get_Node (Stmt_Id);
         begin
            SRec.Labels := Make_List (Labels, Parent => Stmt_Id);
            SRec.Span   := Span_From (First_Label_Sp, SRec.Span);
            Set_Node (Stmt_Id, SRec);
         end;
      end if;

      return Stmt_Id;
   end Parse_Statement;

   procedure Parse_Exception_Handlers
     (P        : Parse_State;
      Handlers : out Asis.Store.Node_Vecs.Vector)
   is
      Has_Handler : Boolean := False;
   begin
      Asis.Store.Node_Vecs.Clear (Handlers);

      -- Pragmas following `exception` and preceding the first `when` (ASIS 18.17)
      while Cur_Kind (P) = Tok_Pragma loop
         declare
            Prag : constant Node_Id := Parse_Pragma (P);
         begin
            if Node_Valid (Prag) then
               Asis.Store.Node_Vecs.Append (Handlers, Prag);
            end if;
         end;
      end loop;

      while Cur_Kind (P) = Tok_When loop
         Has_Handler := True;
         declare
            H_Start      : constant Source_Span := Cur (P).Span;
            Choice_Param : Node_Id := Nil_Node_Id;
            Choices      : Node_Vecs.Vector;
            H_Stmts      : Node_Vecs.Vector;
            Handler_Id   : Node_Id;
         begin
            Advance (P); -- when

            -- Optional choice_parameter_specification: `Ident :`
            if Cur_Kind (P) = Tok_Ident and then Peek_Kind (P, 1) = Tok_Colon then
               declare
                  Param_Sp : constant Source_Span := Cur (P).Span;
                  Def_Id   : constant Node_Id     := Parse_Defining_Identifier (P);
                  CP_Id    : Node_Id;
                  CPRec    : Node_Rec;
               begin
                  Advance (P); -- :
                  CP_Id :=
                    New_Node (P.Unit, A_Declaration, Span_From (Param_Sp, Prev_Span (P)));
                  CPRec := Get_Node (CP_Id);
                  CPRec.Decl_Kind := A_Choice_Parameter_Specification;
                  CPRec.L1        := Make_List_1 (Def_Id, Parent => CP_Id);
                  Set_Node (CP_Id, CPRec);
                  Choice_Param := CP_Id;
               end;
            end if;

            -- exception_choice {| exception_choice}
            loop
               if Cur_Kind (P) = Tok_Others then
                  declare
                     Others_Id : constant Node_Id :=
                       New_Node (P.Unit, A_Definition, Cur (P).Span);
                     ORec      : Node_Rec := Get_Node (Others_Id);
                  begin
                     ORec.Def_Kind := An_Others_Choice;
                     Set_Node (Others_Id, ORec);
                     Advance (P);
                     Node_Vecs.Append (Choices, Others_Id);
                  end;
               else
                  declare
                     Exc_Name : constant Node_Id := A95_Parser.Exprs.Parse_Name (P);
                  begin
                     if Node_Valid (Exc_Name) then
                        Node_Vecs.Append (Choices, Exc_Name);
                     end if;
                  end;
               end if;
               exit when not Match (P, Tok_Bar);
            end loop;

            Expect (P, Tok_Arrow, "exception handler '=>'");
            Parse_Statements (P, H_Stmts);

            Handler_Id :=
              New_Node (P.Unit, An_Exception_Handler, Span_From (H_Start, Prev_Span (P)));
            declare
               HRec : Node_Rec := Get_Node (Handler_Id);
            begin
               HRec.C1 := Choice_Param;
               HRec.L1 := Make_List (Choices, Parent => Handler_Id);
               HRec.L2 := Make_List (H_Stmts, Parent => Handler_Id);
               Set_Node (Handler_Id, HRec);
            end;
            Set_Parent (Choice_Param, Handler_Id);
            Asis.Store.Node_Vecs.Append (Handlers, Handler_Id);
         end;
      end loop;

      -- RM 11.2(2): exception exception_handler {exception_handler}
      if not Has_Handler then
         Error_Cur (P, "expected at least one 'when' exception handler");
      end if;
   end Parse_Exception_Handlers;

   function Parse_Rep_Clause (P : Parse_State) return Node_Id is
      Start_Sp    : constant Source_Span := Cur (P).Span;
      Target_Name : Node_Id;
      Clause_Id   : Node_Id;
   begin
      Expect (P, Tok_For, "representation clause 'for'");
      Target_Name := A95_Parser.Exprs.Parse_Name (P);
      Expect (P, Tok_Use, "representation clause 'use'");

      if Cur_Kind (P) = Tok_Record then
         -- Record representation clause (RM 13.5.1):
         -- for Local_Name use record [at mod Expr;] {Comp at Pos range Lo .. Hi;} end record;
         declare
            Mod_Expr     : Node_Id := Nil_Node_Id;
            Comp_Clauses : Node_Vecs.Vector;
         begin
            Advance (P); -- record

            -- Optional pragmas before mod_clause
            while Cur_Kind (P) = Tok_Pragma loop
               declare
                  Prag : constant Node_Id := Parse_Pragma (P);
               begin
                  if Node_Valid (Prag) then
                     Node_Vecs.Append (Comp_Clauses, Prag);
                  end if;
               end;
            end loop;

            -- Optional obsolescent mod_clause (RM J.8): at mod static_expression;
            if Cur_Kind (P) = Tok_At then
               Advance (P); -- at
               Expect (P, Tok_Mod, "record representation clause 'at mod'");
               Mod_Expr := A95_Parser.Exprs.Parse_Expression (P);
               Expect (P, Tok_Semicolon, "mod clause ';'");
            end if;

            -- Component clauses and pragmas
            while Cur_Kind (P) /= Tok_End and then Cur_Kind (P) /= Tok_EOF loop
               declare
                  Loop_Pos : constant Positive := P.Pos;
               begin
                  if Cur_Kind (P) = Tok_Pragma then
                     declare
                        Prag : constant Node_Id := Parse_Pragma (P);
                     begin
                        if Node_Valid (Prag) then
                           Node_Vecs.Append (Comp_Clauses, Prag);
                        end if;
                     end;
                  else
                     declare
                        Comp_Sp    : constant Source_Span := Cur (P).Span;
                        Comp_Name  : Node_Id;
                        Pos_Expr   : Node_Id;
                        Range_Node : Node_Id;
                        Comp_Id    : Node_Id;
                     begin
                        Comp_Name := A95_Parser.Exprs.Parse_Name (P);
                        Expect (P, Tok_At, "component clause 'at'");
                        Pos_Expr := A95_Parser.Exprs.Parse_Expression (P);
                        Expect (P, Tok_Range, "component clause 'range'");

                        declare
                           Range_Sp : constant Source_Span := Cur (P).Span;
                           Lo_Expr  : constant Node_Id :=
                             A95_Parser.Exprs.Parse_Simple_Expression (P);
                           Hi_Expr  : Node_Id;
                           RRec     : Node_Rec;
                        begin
                           Expect (P, Tok_Dot_Dot, "component clause range '..'");
                           Hi_Expr := A95_Parser.Exprs.Parse_Simple_Expression (P);
                           Range_Node :=
                             New_Node
                               (P.Unit, A_Definition, Span_From (Range_Sp, Prev_Span (P)));
                           RRec := Get_Node (Range_Node);
                           RRec.Def_Kind        := A_Discrete_Range;
                           RRec.Disc_Range_Kind := A_Discrete_Simple_Expression_Range;
                           RRec.C1              := Lo_Expr;
                           RRec.C2              := Hi_Expr;
                           Set_Node (Range_Node, RRec);
                           Set_Parent (Lo_Expr, Range_Node);
                           Set_Parent (Hi_Expr, Range_Node);
                        end;

                        Expect (P, Tok_Semicolon, "component clause ';'");

                        Comp_Id :=
                          New_Node
                            (P.Unit, A_Clause, Span_From (Comp_Sp, Prev_Span (P)));
                        declare
                           CRec : Node_Rec := Get_Node (Comp_Id);
                        begin
                           CRec.Clause_Kind := A_Component_Clause;
                           CRec.C1          := Comp_Name;
                           CRec.C2          := Pos_Expr;
                           CRec.C3          := Range_Node;
                           Set_Node (Comp_Id, CRec);
                        end;
                        Set_Parent (Comp_Name, Comp_Id);
                        Set_Parent (Pos_Expr, Comp_Id);
                        Set_Parent (Range_Node, Comp_Id);
                        Node_Vecs.Append (Comp_Clauses, Comp_Id);
                     end;
                  end if;

                  if P.Pos = Loop_Pos then
                     Sync_To_Semicolon (P);
                     if P.Pos = Loop_Pos then
                        Advance (P);
                     end if;
                  end if;
               end;
            end loop;

            Expect (P, Tok_End, "record representation clause 'end'");
            Expect (P, Tok_Record, "record representation clause 'end record'");
            Expect (P, Tok_Semicolon, "record representation clause ';'");

            Clause_Id :=
              New_Node (P.Unit, A_Clause, Span_From (Start_Sp, Prev_Span (P)));
            declare
               CRec : Node_Rec := Get_Node (Clause_Id);
            begin
               CRec.Clause_Kind     := A_Representation_Clause;
               CRec.Rep_Clause_Kind := A_Record_Representation_Clause;
               CRec.C1              := Target_Name;
               CRec.C2              := Mod_Expr;
               CRec.L1              := Make_List (Comp_Clauses, Parent => Clause_Id);
               Set_Node (Clause_Id, CRec);
            end;
            Set_Parent (Target_Name, Clause_Id);
            Set_Parent (Mod_Expr, Clause_Id);
            return Clause_Id;
         end;

      elsif Cur_Kind (P) = Tok_At then
         -- Obsolescent at_clause (RM J.7): for Local_Name use at Expr;
         declare
            Addr_Expr : Node_Id;
         begin
            Advance (P); -- at
            Addr_Expr := A95_Parser.Exprs.Parse_Expression (P);
            Expect (P, Tok_Semicolon, "at clause ';'");

            Clause_Id :=
              New_Node (P.Unit, A_Clause, Span_From (Start_Sp, Prev_Span (P)));
            declare
               CRec : Node_Rec := Get_Node (Clause_Id);
            begin
               CRec.Clause_Kind     := A_Representation_Clause;
               CRec.Rep_Clause_Kind := An_At_Clause;
               CRec.C1              := Target_Name;
               CRec.C2              := Addr_Expr;
               Set_Node (Clause_Id, CRec);
            end;
            Set_Parent (Target_Name, Clause_Id);
            Set_Parent (Addr_Expr, Clause_Id);
            return Clause_Id;
         end;

      elsif Node_Valid (Target_Name)
        and then Get_Node (Target_Name).Elem_Kind = An_Expression
        and then Get_Node (Target_Name).Expr_Kind = An_Attribute_Reference
      then
         -- Attribute definition clause (RM 13.3): for Local_Name'Attr use Expr;
         declare
            Val_Expr : constant Node_Id := A95_Parser.Exprs.Parse_Expression (P);
         begin
            Expect (P, Tok_Semicolon, "attribute definition clause ';'");

            Clause_Id :=
              New_Node (P.Unit, A_Clause, Span_From (Start_Sp, Prev_Span (P)));
            declare
               CRec : Node_Rec := Get_Node (Clause_Id);
            begin
               CRec.Clause_Kind     := A_Representation_Clause;
               CRec.Rep_Clause_Kind := An_Attribute_Definition_Clause;
               CRec.C1              := Target_Name;
               CRec.C2              := Val_Expr;
               Set_Node (Clause_Id, CRec);
            end;
            Set_Parent (Target_Name, Clause_Id);
            Set_Parent (Val_Expr, Clause_Id);
            return Clause_Id;
         end;

      else
         -- Enumeration representation clause (RM 13.4): for Local_Name use Aggregate;
         declare
            Agg_Expr : Node_Id;
         begin
            if Cur_Kind (P) = Tok_LParen then
               Agg_Expr := A95_Parser.Exprs.Parse_Paren_Or_Aggregate (P);
            else
               Agg_Expr := A95_Parser.Exprs.Parse_Expression (P);
            end if;
            Expect (P, Tok_Semicolon, "enumeration representation clause ';'");

            Clause_Id :=
              New_Node (P.Unit, A_Clause, Span_From (Start_Sp, Prev_Span (P)));
            declare
               CRec : Node_Rec := Get_Node (Clause_Id);
            begin
               CRec.Clause_Kind     := A_Representation_Clause;
               CRec.Rep_Clause_Kind := An_Enumeration_Representation_Clause;
               CRec.C1              := Target_Name;
               CRec.C2              := Agg_Expr;
               Set_Node (Clause_Id, CRec);
            end;
            Set_Parent (Target_Name, Clause_Id);
            Set_Parent (Agg_Expr, Clause_Id);
            return Clause_Id;
         end;
      end if;
   end Parse_Rep_Clause;

end A95_Parser.Stmts;
