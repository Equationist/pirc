-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Comprehensive ISO/IEC 15291:1999 ASIS 2.0 Conformance Test Program for ada95-pir.

with Ada.Exceptions;
with Ada.Text_IO;
with A95_Diag;
with A95_Ids;
with A95_Parser;
with A95_Sem;
with Asis;
with Asis.Ada_Environments;
with Asis.Clauses;
with Asis.Compilation_Units;
with Asis.Compilation_Units.Relations;
with Asis.Declarations;
with Asis.Definitions;
with Asis.Elements;
with Asis.Exceptions;
with Asis.Expressions;
with Asis.Ids;
with Asis.Implementation;
with Asis.Iterator;
with Asis.Statements;
with Asis.Store;
with Asis.Text;

procedure Test_Asis is
   use Asis;
   use Asis.Elements;

   Ctx    : Asis.Context;
   Ctx_Id : A95_Ids.Context_Id;
   Diags  : aliased A95_Diag.Diag_Bag;
   Units  : Asis.Store.Unit_Vecs.Vector;
   Sem    : A95_Sem.Sem_Context;

   Sample_Src : constant String :=
     "package Demo is" & ASCII.LF &
     "   type Base is tagged record" & ASCII.LF &
     "      Val : Integer := 1;" & ASCII.LF &
     "   end record;" & ASCII.LF &
     "   function Get (X : Base) return Integer;" & ASCII.LF &
     "   type Derived is new Base with record" & ASCII.LF &
     "      Extra : Integer := 2;" & ASCII.LF &
     "   end record;" & ASCII.LF &
     "   function Get (X : Derived) return Integer;" & ASCII.LF &
     "   generic" & ASCII.LF &
     "      type T is private;" & ASCII.LF &
     "   package Box is" & ASCII.LF &
     "      Item : T;" & ASCII.LF &
     "   end Box;" & ASCII.LF &
     "   package Int_Box is new Box (Integer);" & ASCII.LF &
     "end Demo;" & ASCII.LF &
     "package body Demo is" & ASCII.LF &
     "   function Get (X : Base) return Integer is" & ASCII.LF &
     "   begin" & ASCII.LF &
     "      return X.Val;" & ASCII.LF &
     "   end Get;" & ASCII.LF &
     "   function Get (X : Derived) return Integer is" & ASCII.LF &
     "   begin" & ASCII.LF &
     "      return X.Val + X.Extra;" & ASCII.LF &
     "   end Get;" & ASCII.LF &
     "end Demo;" & ASCII.LF &
     "with Demo; use Demo;" & ASCII.LF &
     "procedure Demo_Main is" & ASCII.LF &
     "   D : Derived;" & ASCII.LF &
     "   R : Integer := 0;" & ASCII.LF &
     "   function Call_CW (S : Base'Class) return Integer is" & ASCII.LF &
     "   begin" & ASCII.LF &
     "      return Get (S);" & ASCII.LF &
     "   end Call_CW;" & ASCII.LF &
     "begin" & ASCII.LF &
     "   for I in 1 .. 3 loop" & ASCII.LF &
     "      R := R + Call_CW (D);" & ASCII.LF &
     "   end loop;" & ASCII.LF &
     "end Demo_Main;" & ASCII.LF;

   type Walk_State is record
      Total_Elems     : Natural := 0;
      Decl_Count      : Natural := 0;
      Stmt_Count      : Natural := 0;
      Expr_Count      : Natural := 0;
      Tagged_Found    : Boolean := False;
      Ext_Found       : Boolean := False;
      Disp_Op_Found   : Boolean := False;
      Disp_Call_Found : Boolean := False;
      Gen_Inst_Found  : Boolean := False;
      For_Loop_Found  : Boolean := False;
      Infix_Op_Found  : Boolean := False;
      Def_Resolved    : Natural := 0;
      Type_Resolved   : Natural := 0;
   end record;

   procedure Pre_Op
     (Element : in     Asis.Element;
      Control : in out Asis.Traverse_Control;
      State   : in out Walk_State)
   is
      pragma Unreferenced (Control);
      EK : constant Element_Kinds := Element_Kind (Element);
   begin
      State.Total_Elems := State.Total_Elems + 1;
      case EK is
         when A_Declaration =>
            State.Decl_Count := State.Decl_Count + 1;
            case Declaration_Kind (Element) is
               when An_Ordinary_Type_Declaration =>
                  declare
                     V : constant Definition := Asis.Declarations.Type_Declaration_View (Element);
                  begin
                     if Type_Kind (V) = A_Tagged_Record_Type_Definition then
                        State.Tagged_Found := True;
                     elsif Type_Kind (V) = A_Derived_Record_Extension_Definition then
                        State.Ext_Found := True;
                     end if;
                  end;
               when A_Function_Declaration =>
                  if Asis.Declarations.Is_Dispatching_Operation (Element) then
                     State.Disp_Op_Found := True;
                  end if;
               when A_Package_Instantiation =>
                  declare
                     Exp : constant Declaration := Asis.Declarations.Corresponding_Declaration (Element);
                  begin
                     if not Is_Nil (Exp) and then Is_Part_Of_Instance (Exp) then
                        State.Gen_Inst_Found := True;
                     end if;
                  end;
               when others =>
                  null;
            end case;

         when A_Statement =>
            State.Stmt_Count := State.Stmt_Count + 1;
            if Statement_Kind (Element) = A_For_Loop_Statement then
               State.For_Loop_Found := True;
            end if;

         when An_Expression =>
            State.Expr_Count := State.Expr_Count + 1;
            if Expression_Kind (Element) = An_Identifier then
               declare
                  Par : constant Asis.Element := Enclosing_Element (Element);
               begin
                  if not (Expression_Kind (Par) = An_Attribute_Reference
                          and then Is_Identical (Asis.Expressions.Attribute_Designator_Identifier (Par), Element))
                  then
                     declare
                        Def : constant Asis.Element := Asis.Expressions.Corresponding_Name_Definition (Element);
                     begin
                        if not Is_Nil (Def) then
                           State.Def_Resolved := State.Def_Resolved + 1;
                        end if;
                     end;
                  end if;
               end;
            elsif Expression_Kind (Element) = A_Function_Call then
               if not Asis.Expressions.Is_Prefix_Call (Element) then
                  State.Infix_Op_Found := True;
               end if;
               if Asis.Statements.Is_Dispatching_Call (Element) then
                  State.Disp_Call_Found := True;
               end if;
               if not Is_Nil (Asis.Expressions.Corresponding_Expression_Type (Element)) then
                  State.Type_Resolved := State.Type_Resolved + 1;
               end if;
            end if;

         when others =>
            null;
      end case;
   end Pre_Op;

   procedure Post_Op
     (Element : in     Asis.Element;
      Control : in out Asis.Traverse_Control;
      State   : in out Walk_State)
   is
      pragma Unreferenced (Element, Control, State);
   begin
      null;
   end Post_Op;

   procedure Traverse is new Asis.Iterator.Traverse_Element
     (State_Information => Walk_State,
      Pre_Operation     => Pre_Op,
      Post_Operation    => Post_Op);

   -- Verify Traverse_Control Abandon_Children and Terminate_Immediately
   type Stop_State is record
      Visited : Natural := 0;
   end record;

   procedure Stop_Pre
     (Element : in     Asis.Element;
      Control : in out Asis.Traverse_Control;
      State   : in out Stop_State)
   is
      pragma Unreferenced (Element);
   begin
      State.Visited := State.Visited + 1;
      if State.Visited = 3 then
         Control := Terminate_Immediately;
      end if;
   end Stop_Pre;

   procedure Stop_Post
     (Element : in     Asis.Element;
      Control : in out Asis.Traverse_Control;
      State   : in out Stop_State)
   is
      pragma Unreferenced (Element, Control, State);
   begin
      null;
   end Stop_Post;

   procedure Traverse_Stop is new Asis.Iterator.Traverse_Element
     (State_Information => Stop_State,
      Pre_Operation     => Stop_Pre,
      Post_Operation    => Stop_Post);

   procedure Check (Cond : Boolean; Msg : String) is
   begin
      if not Cond then
         Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ASIS CHECK FAILED: " & Msg);
         Ada.Exceptions.Raise_Exception (Program_Error'Identity, Msg);
      end if;
   end Check;

   function Decl_Name_Eq (Decl : Asis.Declaration; Target : String) return Boolean is
      Nms : constant Asis.Defining_Name_List := Asis.Declarations.Names (Decl);
   begin
      if Nms'Length = 0 then
         return False;
      end if;
      return Asis.Store.To_Lower
               (Asis.Store.From_Wide
                  (Asis.Declarations.Defining_Name_Image (Nms (Nms'First))))
             = Asis.Store.To_Lower (Target);
   end Decl_Name_Eq;

   function Find_Decl
     (List : Asis.Declarative_Item_List;
      Name : String) return Asis.Declaration
   is
   begin
      for I in List'Range loop
         if Element_Kind (List (I)) = A_Declaration
           and then Decl_Name_Eq (List (I), Name)
         then
            return List (I);
         end if;
      end loop;
      return Nil_Element;
   end Find_Decl;

   procedure Run_Audit_Regressions is
      Ctx2       : Asis.Context;
      Closed_Ctx : Asis.Context;
      Ctx2_Id    : A95_Ids.Context_Id;
      Diags2     : aliased A95_Diag.Diag_Bag;
      Units2     : Asis.Store.Unit_Vecs.Vector;
      Sem2       : A95_Sem.Sem_Context;

      Audit_Src : constant String :=
        "pragma Pure;" & ASCII.LF &
        "package Pure_Pkg is" & ASCII.LF &
        "   Const_Val : constant Integer := 42;" & ASCII.LF &
        "end Pure_Pkg;" & ASCII.LF &
        "package Audit_Pkg is" & ASCII.LF &
        "   type Base is tagged record" & ASCII.LF &
        "      Val : Integer := 0;" & ASCII.LF &
        "   end record;" & ASCII.LF &
        "   function Op (X : Base) return Integer;" & ASCII.LF &
        "   function ""="" (A, B : Base) return Boolean;" & ASCII.LF &
        "   type Sub is new Base with record" & ASCII.LF &
        "      Extra : Integer := 1;" & ASCII.LF &
        "   end record;" & ASCII.LF &
        "   type My_Int is range -100 .. 100;" & ASCII.LF &
        "   type Int_Arr is array (1 .. 4) of Integer;" & ASCII.LF &
        "   pragma Pack (Int_Arr);" & ASCII.LF &
        "   type Color is (Red, Green, Blue, 'R');" & ASCII.LF &
        "   for Color use (Red => 1, Green => 2, Blue => 4, 'R' => 8);" & ASCII.LF &
        "   type Sub_Color is new Color;" & ASCII.LF &
        "   procedure Orig_P (X : Integer);" & ASCII.LF &
        "   procedure Ren_P (X : Integer) renames Orig_P;" & ASCII.LF &
        "   procedure Spec_RB (X : Integer);" & ASCII.LF &
        "   procedure Ext_C (X : Integer);" & ASCII.LF &
        "   pragma Import (C, Ext_C, ""ext_c"");" & ASCII.LF &
        "   generic" & ASCII.LF &
        "      type T is private;" & ASCII.LF &
        "   package Box is" & ASCII.LF &
        "      Item : T;" & ASCII.LF &
        "      function Get_Item return T;" & ASCII.LF &
        "   end Box;" & ASCII.LF &
        "   generic package G_Ren renames Box;" & ASCII.LF &
        "   package Int_Box is new Box (T => Integer);" & ASCII.LF &
        "   procedure Exc_Proc;" & ASCII.LF &
        "end Audit_Pkg;" & ASCII.LF &
        "package body Audit_Pkg is" & ASCII.LF &
        "   function Op (X : Base) return Integer is" & ASCII.LF &
        "   begin" & ASCII.LF &
        "      return X.Val;" & ASCII.LF &
        "   end Op;" & ASCII.LF &
        "   function ""="" (A, B : Base) return Boolean is" & ASCII.LF &
        "   begin" & ASCII.LF &
        "      return A.Val = B.Val;" & ASCII.LF &
        "   end ""="";" & ASCII.LF &
        "   procedure Orig_P (X : Integer) is" & ASCII.LF &
        "      Tmp : Integer := X;" & ASCII.LF &
        "   begin" & ASCII.LF &
        "      Tmp := Tmp + 1;" & ASCII.LF &
        "   end Orig_P;" & ASCII.LF &
        "   procedure Spec_RB (X : Integer) renames Orig_P;" & ASCII.LF &
        "   package body Box is" & ASCII.LF &
        "      function Get_Item return T is" & ASCII.LF &
        "      begin" & ASCII.LF &
        "         return Item;" & ASCII.LF &
        "      end Get_Item;" & ASCII.LF &
        "   end Box;" & ASCII.LF &
        "   procedure Exc_Proc is" & ASCII.LF &
        "   begin" & ASCII.LF &
        "      null;" & ASCII.LF &
        "   exception" & ASCII.LF &
        "      pragma Page;" & ASCII.LF &
        "      when others =>" & ASCII.LF &
        "         null;" & ASCII.LF &
        "   end Exc_Proc;" & ASCII.LF &
        "end Audit_Pkg;" & ASCII.LF &
        "package Needs_Body is" & ASCII.LF &
        "   procedure Missing_Proc;" & ASCII.LF &
        "end Needs_Body;" & ASCII.LF &
        "procedure Standalone_Spec (X : Integer);" & ASCII.LF;
   begin
      Asis.Ada_Environments.Associate (Ctx2, "AuditCtx", "");
      Asis.Ada_Environments.Open (Ctx2);
      Check (Asis.Ada_Environments.Is_Open (Ctx2), "AuditCtx Is_Open");

      Ctx2_Id := Asis.Store.Get_Context_Id (Ctx2);
      A95_Parser.Parse_Source
        (Ctx         => Ctx2_Id,
         Source_File => "audit_regressions.ada",
         Content     => Audit_Src,
         Units       => Units2,
         Diags       => Diags2);
      if A95_Diag.Has_Errors (Diags2) then
         A95_Diag.Print_All (Diags2);
         Check (False, "Audit_Src Parse_Source had errors");
      end if;
      Check (Natural (Asis.Store.Unit_Vecs.Length (Units2)) = 5, "Expected 5 compilation units in Audit_Src");

      A95_Sem.Init_Sem (Sem2, Ctx2_Id, "", "frontends/ada95-pir/rtl", Diags2'Unchecked_Access);
      A95_Sem.Analyze_Units (Sem2, Units2);
      if A95_Diag.Has_Errors (Diags2) then
         A95_Diag.Print_All (Diags2);
         Check (False, "Audit_Src Analyze_Units had errors");
      end if;

      declare
         Pure_CU       : constant Compilation_Unit :=
           Asis.Compilation_Units.Library_Unit_Declaration ("Pure_Pkg", Ctx2);
         Audit_Spec_CU : constant Compilation_Unit :=
           Asis.Compilation_Units.Library_Unit_Declaration ("Audit_Pkg", Ctx2);
         Audit_Body_CU : constant Compilation_Unit :=
           Asis.Compilation_Units.Compilation_Unit_Body ("Audit_Pkg", Ctx2);
         Needs_Body_CU : constant Compilation_Unit :=
           Asis.Compilation_Units.Library_Unit_Declaration ("Needs_Body", Ctx2);
         Standalone_CU : constant Compilation_Unit :=
           Asis.Compilation_Units.Library_Unit_Declaration ("Standalone_Spec", Ctx2);

         Pure_Decl       : constant Declaration := Unit_Declaration (Pure_CU);
         Audit_Spec_Decl : constant Declaration := Unit_Declaration (Audit_Spec_CU);
         Audit_Body_Decl : constant Declaration := Unit_Declaration (Audit_Body_CU);
         Needs_Body_Decl : constant Declaration := Unit_Declaration (Needs_Body_CU);
         Standalone_Decl : constant Declaration := Unit_Declaration (Standalone_CU);

         Spec_Items : constant Declarative_Item_List :=
           Asis.Declarations.Visible_Part_Declarative_Items
             (Audit_Spec_Decl, Include_Pragmas => True);
         Body_Items : constant Declarative_Item_List :=
           Asis.Declarations.Body_Declarative_Items
             (Audit_Body_Decl, Include_Pragmas => True);

         Base_Op_Decl   : constant Declaration := Find_Decl (Spec_Items, "Op");
         Eq_Decl        : constant Declaration := Find_Decl (Spec_Items, """=""");
         Sub_Decl       : constant Declaration := Find_Decl (Spec_Items, "Sub");
         My_Int_Decl    : constant Declaration := Find_Decl (Spec_Items, "My_Int");
         Int_Arr_Decl   : constant Declaration := Find_Decl (Spec_Items, "Int_Arr");
         Sub_Color_Decl : constant Declaration := Find_Decl (Spec_Items, "Sub_Color");
         Ren_P_Decl     : constant Declaration := Find_Decl (Spec_Items, "Ren_P");
         Spec_RB_Spec   : constant Declaration := Find_Decl (Spec_Items, "Spec_RB");
         Ext_C_Decl     : constant Declaration := Find_Decl (Spec_Items, "Ext_C");
         G_Ren_Decl     : constant Declaration := Find_Decl (Spec_Items, "G_Ren");
         Int_Box_Decl   : constant Declaration := Find_Decl (Spec_Items, "Int_Box");

         Base_Op_Body  : constant Declaration := Find_Decl (Body_Items, "Op");
         Spec_RB_Ren   : constant Declaration := Find_Decl (Body_Items, "Spec_RB");
         Exc_Proc_Body : constant Declaration := Find_Decl (Body_Items, "Exc_Proc");
      begin
         Check (not Is_Nil (Base_Op_Decl), "Found Base.Op spec");
         Check (not Is_Nil (Base_Op_Body), "Found Base.Op body");
         Check (not Is_Nil (Eq_Decl), "Found Base.""="""" spec");
         Check (not Is_Nil (Sub_Decl), "Found Sub type decl");
         Check (not Is_Nil (My_Int_Decl), "Found My_Int type decl");
         Check (not Is_Nil (Int_Arr_Decl), "Found Int_Arr type decl");
         Check (not Is_Nil (Sub_Color_Decl), "Found Sub_Color type decl");
         Check (not Is_Nil (Ren_P_Decl), "Found Ren_P decl");
         Check (not Is_Nil (Spec_RB_Spec), "Found Spec_RB spec");
         Check (not Is_Nil (Spec_RB_Ren), "Found Spec_RB renaming-as-body");
         Check (not Is_Nil (Ext_C_Decl), "Found Ext_C decl");
         Check (not Is_Nil (G_Ren_Decl), "Found G_Ren decl");
         Check (not Is_Nil (Int_Box_Decl), "Found Int_Box decl");
         Check (not Is_Nil (Exc_Proc_Body), "Found Exc_Proc body");

         -- ---------------------------------------------------------------------
         -- 1. ASIS C1: Inherited subprogram derivation / declaration / body
         -- ---------------------------------------------------------------------
         declare
            Sub_Def  : constant Definition := Asis.Declarations.Type_Declaration_View (Sub_Decl);
            Inh_Subs : constant Declaration_List :=
              Asis.Definitions.Implicit_Inherited_Subprograms (Sub_Def);
            Inh_Op   : Declaration := Nil_Element;
         begin
            for I in Inh_Subs'Range loop
               if Decl_Name_Eq (Inh_Subs (I), "Op") then
                  Inh_Op := Inh_Subs (I);
                  exit;
               end if;
            end loop;
            Check (not Is_Nil (Inh_Op), "C1: Implicit_Inherited_Subprograms contains Op");
            Check (Is_Part_Of_Inherited (Inh_Op), "C1: Inh_Op Is_Part_Of_Inherited");
            declare
               Deriv : constant Declaration :=
                 Asis.Declarations.Corresponding_Subprogram_Derivation (Inh_Op);
               Decl  : constant Declaration :=
                 Asis.Declarations.Corresponding_Declaration (Inh_Op);
               Bod   : constant Declaration :=
                 Asis.Declarations.Corresponding_Body (Inh_Op);
            begin
               Check (Is_Identical (Deriv, Base_Op_Decl),
                      "C1: Corresponding_Subprogram_Derivation returns parent Op");
               Check (Is_Identical (Decl, Base_Op_Decl)
                      and then not Is_Part_Of_Inherited (Decl),
                      "C1: Corresponding_Declaration returns non-inherited parent Op");
               Check (Is_Identical (Bod, Base_Op_Body),
                      "C1: Corresponding_Body returns parent Op body");
            end;
            Ada.Text_IO.Put_Line ("ASIS_C1_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 2. ASIS C2: Corresponding_Type on predefined "<" of My_Int
         -- ---------------------------------------------------------------------
         declare
            My_Int_Def : constant Type_Definition :=
              Asis.Declarations.Type_Declaration_View (My_Int_Decl);
            Ops        : constant Declaration_List :=
              Asis.Definitions.Corresponding_Type_Operators (My_Int_Def);
            Lt_Op      : Declaration := Nil_Element;
         begin
            for I in Ops'Range loop
               declare
                  Nms : constant Defining_Name_List := Asis.Declarations.Names (Ops (I));
               begin
                  if Nms'Length >= 1
                    and then Is_Part_Of_Implicit (Ops (I))
                    and then Operator_Kind (Nms (Nms'First)) = A_Less_Than_Operator
                  then
                     Lt_Op := Ops (I);
                     exit;
                  end if;
               end;
            end loop;
            Check (not Is_Nil (Lt_Op), "C2: Predefined ""<"" operator found for My_Int");
            declare
               CT : constant Type_Definition := Asis.Declarations.Corresponding_Type (Lt_Op);
            begin
               Check (not Is_Nil (CT), "C2: Corresponding_Type (""<"") non-nil");
               Check (Type_Kind (CT) = A_Signed_Integer_Type_Definition,
                      "C2: Corresponding_Type (""<"") is A_Signed_Integer_Type_Definition");
               Check (Is_Identical (CT, My_Int_Def),
                      "C2: Corresponding_Type (""<"") is My_Int's type definition");
            end;
            Ada.Text_IO.Put_Line ("ASIS_C2_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 3. ASIS C3: Renaming-as-decl, generic renaming, renaming-as-body
         -- ---------------------------------------------------------------------
         Check (Declaration_Kind (Ren_P_Decl) = A_Procedure_Renaming_Declaration,
                "C3: Ren_P is A_Procedure_Renaming_Declaration");
         Check (Is_Identical (Asis.Declarations.Corresponding_Declaration (Ren_P_Decl), Ren_P_Decl),
                "C3: Corresponding_Declaration (Ren_P) = Ren_P");

         Check (Declaration_Kind (G_Ren_Decl) = A_Generic_Package_Renaming_Declaration,
                "C3: G_Ren is A_Generic_Package_Renaming_Declaration");
         Check (Is_Identical (Asis.Declarations.Corresponding_Declaration (G_Ren_Decl), G_Ren_Decl),
                "C3: Corresponding_Declaration (G_Ren) = G_Ren");

         Check (Declaration_Kind (Spec_RB_Ren) = A_Procedure_Renaming_Declaration,
                "C3: Spec_RB_Ren is A_Procedure_Renaming_Declaration");
         Check (Is_Identical (Asis.Declarations.Corresponding_Declaration (Spec_RB_Ren), Spec_RB_Spec),
                "C3: Corresponding_Declaration (Spec_RB_Ren) = Spec_RB_Spec");
         Check (Is_Identical (Asis.Declarations.Corresponding_Body (Spec_RB_Spec), Spec_RB_Ren),
                "C3: Corresponding_Body (Spec_RB_Spec) = Spec_RB_Ren");
         Ada.Text_IO.Put_Line ("ASIS_C3_PASS");

         -- ---------------------------------------------------------------------
         -- 4. ASIS C4: Corresponding_Name_Definition inside pragma Pack (Int_Arr)
         -- ---------------------------------------------------------------------
         declare
            Pack_Prag : Pragma_Element := Nil_Element;
            Arr_Names : constant Defining_Name_List := Asis.Declarations.Names (Int_Arr_Decl);
         begin
            for I in Spec_Items'Range loop
               if Element_Kind (Spec_Items (I)) = A_Pragma
                 and then Pragma_Kind (Spec_Items (I)) = A_Pack_Pragma
               then
                  Pack_Prag := Spec_Items (I);
                  exit;
               end if;
            end loop;
            Check (not Is_Nil (Pack_Prag), "C4: Found pragma Pack (Int_Arr)");
            declare
               Args     : constant Association_List :=
                 Asis.Elements.Pragma_Argument_Associations (Pack_Prag);
               Arg_Expr : constant Expression :=
                 Asis.Expressions.Actual_Parameter (Args (Args'First));
               Arg_Def  : constant Defining_Name :=
                 Asis.Expressions.Corresponding_Name_Definition (Arg_Expr);
            begin
               Check (not Is_Nil (Arg_Def),
                      "C4: Corresponding_Name_Definition on Int_Arr in pragma Pack non-nil");
               Check (Is_Identical (Arg_Def, Arr_Names (Arr_Names'First)),
                      "C4: Corresponding_Name_Definition returns Int_Arr defining identifier");
            end;
            Ada.Text_IO.Put_Line ("ASIS_C4_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 5. ASIS C5: Implicit_Inherited_Declarations on derived enumeration
         -- ---------------------------------------------------------------------
         declare
            Sub_Color_Def : constant Definition :=
              Asis.Declarations.Type_Declaration_View (Sub_Color_Decl);
            Inh_Decls     : constant Declaration_List :=
              Asis.Definitions.Implicit_Inherited_Declarations (Sub_Color_Def);
         begin
            Check (Inh_Decls'Length = 4,
                   "C5: Implicit_Inherited_Declarations returns 4 enum literals");
            for I in Inh_Decls'Range loop
               Check (Declaration_Kind (Inh_Decls (I)) = An_Enumeration_Literal_Specification,
                      "C5: Inherited decl is An_Enumeration_Literal_Specification");
               Check (Is_Part_Of_Implicit (Inh_Decls (I))
                      and then Is_Part_Of_Inherited (Inh_Decls (I)),
                      "C5: Inherited enum literal is implicit and inherited");
            end loop;
            Check (Decl_Name_Eq (Inh_Decls (Inh_Decls'First), "Red")
                   and then Decl_Name_Eq (Inh_Decls (Inh_Decls'First + 1), "Green")
                   and then Decl_Name_Eq (Inh_Decls (Inh_Decls'First + 2), "Blue")
                   and then Decl_Name_Eq (Inh_Decls (Inh_Decls'First + 3), "'R'"),
                   "C5: Inherited enum literal names match Red, Green, Blue, 'R'");
            Ada.Text_IO.Put_Line ("ASIS_C5_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 6. ASIS H1: Closed (associated but unopened) Context raises exception
         -- ---------------------------------------------------------------------
         declare
            Raised_H1 : Boolean := False;
         begin
            Asis.Ada_Environments.Associate (Closed_Ctx, "ClosedCtx", "");
            Check (not Asis.Ada_Environments.Is_Open (Closed_Ctx), "H1: Closed_Ctx is not open");
            begin
               declare
                  Unused : constant Declaration :=
                    Asis.Declarations.Corresponding_Declaration (Audit_Spec_Decl, Closed_Ctx);
               begin
                  Check (Is_Nil (Unused) and then False,
                         "H1: Expected ASIS_Inappropriate_Context");
               end;
            exception
               when Asis.Exceptions.ASIS_Inappropriate_Context =>
                  Raised_H1 := True;
            end;
            Asis.Ada_Environments.Dissociate (Closed_Ctx);
            Check (Raised_H1,
                   "H1: Corresponding_Declaration with unopened Context raised ASIS_Inappropriate_Context");
            Ada.Text_IO.Put_Line ("ASIS_H1_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 7. ASIS H2: Is_Body_Required & A_Nonexistent_Body
         -- ---------------------------------------------------------------------
         declare
            NB_Body : constant Compilation_Unit :=
              Asis.Compilation_Units.Corresponding_Body (Needs_Body_CU);
            SS_Body : constant Compilation_Unit :=
              Asis.Compilation_Units.Corresponding_Body (Standalone_CU);
         begin
            Check (Asis.Compilation_Units.Is_Body_Required (Needs_Body_CU),
                   "H2: Needs_Body Is_Body_Required = True");
            Check (Asis.Compilation_Units.Unit_Kind (NB_Body) = A_Nonexistent_Body,
                   "H2: Needs_Body Corresponding_Body = A_Nonexistent_Body");
            Check (not Asis.Compilation_Units.Is_Body_Required (Standalone_CU),
                   "H2: Standalone_Spec Is_Body_Required = False");
            Check (Asis.Compilation_Units.Unit_Kind (SS_Body) = A_Nonexistent_Body,
                   "H2: Standalone_Spec Corresponding_Body = A_Nonexistent_Body");
            Ada.Text_IO.Put_Line ("ASIS_H2_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 8. ASIS H3: Corresponding_Body for pragma Import & generic instantiation
         -- ---------------------------------------------------------------------
         declare
            Ext_C_Body : constant Declaration :=
              Asis.Declarations.Corresponding_Body (Ext_C_Decl);
            Inst_Body  : constant Declaration :=
              Asis.Declarations.Corresponding_Body (Int_Box_Decl);
         begin
            Check (not Is_Nil (Ext_C_Body)
                   and then Element_Kind (Ext_C_Body) = A_Pragma
                   and then Pragma_Kind (Ext_C_Body) = An_Import_Pragma,
                   "H3: Corresponding_Body (Ext_C) returns An_Import_Pragma");
            Check (not Is_Nil (Inst_Body)
                   and then Declaration_Kind (Inst_Body) = A_Package_Body_Declaration
                   and then Is_Part_Of_Instance (Inst_Body),
                   "H3: Corresponding_Body (Int_Box) returns non-nil instantiated package body");
            Ada.Text_IO.Put_Line ("ASIS_H3_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 9. ASIS H4: Corresponding_Name_Definition for generic selector,
         --             enum rep choices, and unary "-" in range bound
         -- ---------------------------------------------------------------------
         declare
            -- (a) Named generic formal selector T in new Box (T => Integer)
            Actuals : constant Association_List :=
              Asis.Declarations.Generic_Actual_Part (Int_Box_Decl, Normalized => False);
            FP      : constant Expression :=
              Asis.Expressions.Formal_Parameter (Actuals (Actuals'First));
            FP_Def  : constant Defining_Name :=
              Asis.Expressions.Corresponding_Name_Definition (FP);

            -- (b) Enum rep clause choices Red, Green
            Enum_Rep : Clause := Nil_Element;

            -- (c) Unary "-" in type My_Int is range -100 .. 100;
            My_Int_Def : constant Type_Definition :=
              Asis.Declarations.Type_Declaration_View (My_Int_Decl);
            RC         : constant Range_Constraint :=
              Asis.Definitions.Integer_Constraint (My_Int_Def);
            LB         : constant Expression := Asis.Definitions.Lower_Bound (RC);
            Op_Expr    : constant Expression := Asis.Expressions.Prefix (LB);
            Op_Def     : constant Defining_Name :=
              Asis.Expressions.Corresponding_Name_Definition (Op_Expr);
         begin
            Check (not Is_Nil (FP_Def)
                   and then Asis.Store.To_Lower
                              (Asis.Store.From_Wide
                                 (Asis.Declarations.Defining_Name_Image (FP_Def))) = "t",
                   "H4: Named generic formal selector T resolves to defining name T");

            for I in Spec_Items'Range loop
               if Element_Kind (Spec_Items (I)) = A_Clause
                 and then Clause_Kind (Spec_Items (I)) = A_Representation_Clause
                 and then Representation_Clause_Kind (Spec_Items (I)) =
                            An_Enumeration_Representation_Clause
               then
                  Enum_Rep := Spec_Items (I);
                  exit;
               end if;
            end loop;
            Check (not Is_Nil (Enum_Rep), "H4: Found enumeration representation clause");
            declare
               Rep_Expr : constant Expression :=
                 Asis.Clauses.Representation_Clause_Expression (Enum_Rep);
               Assocs   : constant Association_List :=
                 Asis.Expressions.Array_Component_Associations (Rep_Expr);
               Red_Cs   : constant Expression_List :=
                 Asis.Expressions.Array_Component_Choices (Assocs (Assocs'First));
               Green_Cs : constant Expression_List :=
                 Asis.Expressions.Array_Component_Choices (Assocs (Assocs'First + 1));
               Red_Ch   : constant Expression := Red_Cs (Red_Cs'First);
               Green_Ch : constant Expression := Green_Cs (Green_Cs'First);
               Red_Def  : constant Defining_Name :=
                 Asis.Expressions.Corresponding_Name_Definition (Red_Ch);
               Grn_Def  : constant Defining_Name :=
                 Asis.Expressions.Corresponding_Name_Definition (Green_Ch);
            begin
               Check (Expression_Kind (Red_Ch) = An_Enumeration_Literal,
                      "H4: Enum rep choice Red has Expression_Kind = An_Enumeration_Literal");
               Check (Expression_Kind (Green_Ch) = An_Enumeration_Literal,
                      "H4: Enum rep choice Green has Expression_Kind = An_Enumeration_Literal");
               Check (not Is_Nil (Red_Def)
                      and then Asis.Store.To_Lower
                                 (Asis.Store.From_Wide
                                    (Asis.Declarations.Defining_Name_Image (Red_Def))) = "red",
                      "H4: Enum rep choice Red resolves to Red defining name");
               Check (not Is_Nil (Grn_Def)
                      and then Asis.Store.To_Lower
                                 (Asis.Store.From_Wide
                                    (Asis.Declarations.Defining_Name_Image (Grn_Def))) = "green",
                      "H4: Enum rep choice Green resolves to Green defining name");
            end;

            Check (Expression_Kind (LB) = A_Function_Call,
                   "H4: Lower bound -100 is A_Function_Call");
            Check (Expression_Kind (Op_Expr) = An_Operator_Symbol
                   and then Operator_Kind (Op_Expr) = A_Unary_Minus_Operator,
                   "H4: Prefix of -100 is A_Unary_Minus_Operator");
            Check (not Is_Nil (Op_Def),
                   "H4: Corresponding_Name_Definition on unary ""-"" in -100 is non-nil");
            Ada.Text_IO.Put_Line ("ASIS_H4_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 10. ASIS H5: Compilation_Unit_Span strictly smaller than Compilation_Span
         -- ---------------------------------------------------------------------
         declare
            Unit_Decls : constant array (1 .. 5) of Declaration :=
              (Pure_Decl, Audit_Spec_Decl, Audit_Body_Decl, Needs_Body_Decl, Standalone_Decl);
            Prev_Last  : Asis.Text.Line_Number := 0;
         begin
            for I in Unit_Decls'Range loop
               declare
                  U_Span : constant Asis.Text.Span :=
                    Asis.Text.Compilation_Unit_Span (Unit_Decls (I));
                  C_Span : constant Asis.Text.Span :=
                    Asis.Text.Compilation_Span (Unit_Decls (I));
                  U_Len  : constant Asis.Text.Line_Number :=
                    U_Span.Last_Line - U_Span.First_Line;
                  C_Len  : constant Asis.Text.Line_Number :=
                    C_Span.Last_Line - C_Span.First_Line;
               begin
                  Check (not Asis.Text.Is_Nil (U_Span),
                         "H5: Compilation_Unit_Span non-nil");
                  Check (not Asis.Text.Is_Nil (C_Span),
                         "H5: Compilation_Span non-nil");
                  Check (U_Len < C_Len,
                         "H5: Compilation_Unit_Span strictly smaller than Compilation_Span");
                  Check (U_Span.First_Line > Prev_Last,
                         "H5: Compilation_Unit_Span line ranges strictly ordered across units");
                  Prev_Last := U_Span.Last_Line;
               end;
            end loop;
            Ada.Text_IO.Put_Line ("ASIS_H5_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 11. ASIS M1: Corresponding_Equality_Operator ("=" <-> implicit "/=")
         -- ---------------------------------------------------------------------
         declare
            Neq_Decl : constant Declaration :=
              Asis.Declarations.Corresponding_Equality_Operator (Eq_Decl);
            Back_Eq  : constant Declaration :=
              Asis.Declarations.Corresponding_Equality_Operator (Neq_Decl);
            Neq_Nms  : constant Defining_Name_List := Asis.Declarations.Names (Neq_Decl);
         begin
            Check (not Is_Nil (Neq_Decl)
                   and then Declaration_Kind (Neq_Decl) = A_Function_Declaration
                   and then Is_Part_Of_Implicit (Neq_Decl)
                   and then Neq_Nms'Length >= 1
                   and then Operator_Kind (Neq_Nms (Neq_Nms'First)) = A_Not_Equal_Operator,
                   "M1: Corresponding_Equality_Operator (""="") returns implicit ""/=""");
            Check (not Is_Nil (Back_Eq) and then Is_Identical (Back_Eq, Eq_Decl),
                   "M1: Corresponding_Equality_Operator (implicit ""/="") returns explicit ""=""");
            Ada.Text_IO.Put_Line ("ASIS_M1_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 12. ASIS M2: Pragmas on procedure body includes pragma in exception handlers
         -- ---------------------------------------------------------------------
         declare
            Body_Prags : constant Pragma_Element_List :=
              Asis.Elements.Pragmas (Exc_Proc_Body);
            Found_Page : Boolean := False;
         begin
            for I in Body_Prags'Range loop
               if Pragma_Kind (Body_Prags (I)) = A_Page_Pragma then
                  Found_Page := True;
                  exit;
               end if;
            end loop;
            Check (Found_Page,
                   "M2: Pragmas (Exc_Proc_Body) includes pragma Page in exception handler list");
            Ada.Text_IO.Put_Line ("ASIS_M2_PASS");
         end;

         -- ---------------------------------------------------------------------
         -- 13. ASIS M3: Corresponding_Pragmas on package preceded by pragma Pure
         -- ---------------------------------------------------------------------
         declare
            Pure_Prags : constant Pragma_Element_List :=
              Asis.Elements.Corresponding_Pragmas (Pure_Decl);
            Found_Pure : Boolean := False;
         begin
            for I in Pure_Prags'Range loop
               if Pragma_Kind (Pure_Prags (I)) = A_Pure_Pragma then
                  Found_Pure := True;
                  exit;
               end if;
            end loop;
            Check (Found_Pure,
                   "M3: Corresponding_Pragmas (Pure_Pkg) returns A_Pure_Pragma");
            Ada.Text_IO.Put_Line ("ASIS_M3_PASS");
         end;
      end;

      Asis.Ada_Environments.Close (Ctx2);
      Asis.Ada_Environments.Dissociate (Ctx2);
   end Run_Audit_Regressions;

begin
   Asis.Implementation.Initialize ("");
   Check (Asis.Implementation.Is_Initialized, "Is_Initialized");

   Asis.Ada_Environments.Associate (Ctx, "TestCtx", "");
   Asis.Ada_Environments.Open (Ctx);
   Check (Asis.Ada_Environments.Is_Open (Ctx), "Context Is_Open");

   Ctx_Id := Asis.Store.Get_Context_Id (Ctx);
   A95_Parser.Parse_Source
     (Ctx         => Ctx_Id,
      Source_File => "demo.ada",
      Content     => Sample_Src,
      Units       => Units,
      Diags       => Diags);
   Check (not A95_Diag.Has_Errors (Diags), "Parse_Source had errors");
   Check (Natural (Asis.Store.Unit_Vecs.Length (Units)) = 3, "Expected 3 compilation units (spec + body + main)");

   A95_Sem.Init_Sem (Sem, Ctx_Id, "", "frontends/ada95-pir/rtl", Diags'Unchecked_Access);
   A95_Sem.Analyze_Units (Sem, Units);
   if A95_Diag.Has_Errors (Diags) then
      A95_Diag.Print_All (Diags);
      Check (False, "Analyze_Units had errors");
   end if;

   declare
      Spec_CU   : constant Compilation_Unit :=
        Asis.Compilation_Units.Library_Unit_Declaration ("Demo", Ctx);
      Body_CU   : constant Compilation_Unit :=
        Asis.Compilation_Units.Compilation_Unit_Body ("Demo", Ctx);
      Main_CU   : constant Compilation_Unit :=
        Asis.Compilation_Units.Compilation_Unit_Body ("Demo_Main", Ctx);
      Spec_Decl : constant Declaration := Unit_Declaration (Spec_CU);
      Body_Decl : constant Declaration := Unit_Declaration (Body_CU);
      Main_Decl : constant Declaration := Unit_Declaration (Main_CU);
      Ctx_Cl    : constant Context_Clause_List := Context_Clause_Elements (Main_CU);
      Spec_Span : constant Asis.Text.Span := Asis.Text.Element_Span (Spec_Decl);
      Spec_Lns  : constant Asis.Text.Line_List := Asis.Text.Lines (Spec_Decl);
      Spec_Id   : constant Asis.Ids.Id := Asis.Ids.Create_Id (Spec_Decl);
      Back_Elem : constant Element := Asis.Ids.Create_Element (Spec_Id, Ctx);
      Rel_U     : constant Compilation_Unit_List (1 .. 1) := (1 => Main_CU);
      Sup_Rel   : constant Asis.Compilation_Units.Relations.Relationship :=
        Asis.Compilation_Units.Relations.Semantic_Dependence_Order
          (Compilation_Units => Rel_U,
           Dependent_Units   => Nil_Compilation_Unit_List,
           The_Context       => Ctx,
           Relation          => Supporters);
      State     : Walk_State;
      Ctrl      : Traverse_Control := Continue;
      SState    : Stop_State;
      SCtrl     : Traverse_Control := Continue;
   begin
      Check (not Asis.Compilation_Units.Is_Nil (Spec_CU), "Spec_CU found");
      Check (not Asis.Compilation_Units.Is_Nil (Body_CU), "Body_CU found");
      Check (not Asis.Compilation_Units.Is_Nil (Main_CU), "Main_CU found");
      Check (Asis.Compilation_Units.Unit_Kind (Spec_CU) = A_Package, "Spec_CU is A_Package");
      Check (Asis.Compilation_Units.Unit_Kind (Body_CU) = A_Package_Body, "Body_CU is A_Package_Body");
      Check (Asis.Compilation_Units.Unit_Kind (Main_CU) = A_Procedure_Body, "Main_CU is A_Procedure_Body");
      Check (Asis.Compilation_Units.Is_Equal (Asis.Compilation_Units.Corresponding_Body (Spec_CU), Body_CU),
             "Corresponding_Body(Spec_CU) = Body_CU");
      Check (Asis.Compilation_Units.Is_Equal (Asis.Compilation_Units.Corresponding_Declaration (Body_CU), Spec_CU),
             "Corresponding_Declaration(Body_CU) = Spec_CU");
      Check (Ctx_Cl'Length = 2, "Main_CU has 2 context clauses (with + use)");
      Check (Clause_Kind (Ctx_Cl (Ctx_Cl'First)) = A_With_Clause, "First context clause is A_With_Clause");
      Check (Asis.Clauses.Clause_Names (Ctx_Cl (Ctx_Cl'First))'Length = 1, "With clause has 1 name");
      Check (Is_Identical (Spec_Decl, Back_Elem), "Asis.Ids roundtrip");
      Check (Spec_Span.First_Line = 1, "Spec starts on line 1");
      Check (Spec_Lns'Length >= 15, "Asis.Text.Lines returned spec source lines");
      Check (Sup_Rel.Consistent'Length >= 1, "Semantic_Dependence_Order Supporters non-empty");

      Traverse (Spec_Decl, Ctrl, State);
      Traverse (Body_Decl, Ctrl, State);
      Traverse (Main_Decl, Ctrl, State);

      Check (State.Total_Elems > 90, "Traversed > 90 ASIS elements");
      Check (State.Tagged_Found, "Found A_Tagged_Record_Type_Definition");
      Check (State.Ext_Found, "Found A_Derived_Record_Extension_Definition");
      Check (State.Disp_Op_Found, "Found dispatching operation");
      Check (State.Disp_Call_Found, "Found dispatching call on Base'Class");
      Check (State.Gen_Inst_Found, "Found expanded generic instantiation with Is_Part_Of_Instance");
      Check (State.For_Loop_Found, "Found A_For_Loop_Statement");
      Check (State.Infix_Op_Found, "Found infix operator A_Function_Call (Is_Prefix_Call = False)");
      Check (State.Def_Resolved >= 25, "Corresponding_Name_Definition resolved >= 25 identifiers");
      Check (State.Type_Resolved >= 2, "Corresponding_Expression_Type resolved call types");

      Traverse_Stop (Spec_Decl, SCtrl, SState);
      Check (SState.Visited = 3 and then SCtrl = Terminate_Immediately, "Terminate_Immediately stops traversal");

      Ada.Text_IO.Put_Line
        ("ASIS_TEST_PASS elems=" & Natural'Image (State.Total_Elems) &
         " resolved=" & Natural'Image (State.Def_Resolved) &
         " lines=" & Natural'Image (Spec_Lns'Length));
   end;

   Asis.Ada_Environments.Close (Ctx);
   Asis.Ada_Environments.Dissociate (Ctx);

   Run_Audit_Regressions;

   Asis.Implementation.Finalize ("");
end Test_Asis;
