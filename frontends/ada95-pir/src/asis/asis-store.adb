-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Unified arena-allocated AST, semantic model, source text, and compilation
-- unit store backing ISO/IEC 15291:1999 (ASIS 2.0) and ada95-pir.

with Ada.Characters.Handling;
with A95_Containers.String_Maps;
with Ada.Strings.Fixed;
with Ada.Text_IO;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;

package body Asis.Store is

   -- =========================================================================
   -- Backing Arenas
   -- =========================================================================

   package Context_Vecs is new A95_Containers.Vectors (Positive, Context_Rec);
   package Unit_Rec_Vecs is new A95_Containers.Vectors (Positive, Unit_Rec);
   package Node_Rec_Vecs is new A95_Containers.Vectors (Positive, Node_Rec);

   package Name_Maps is new A95_Containers.String_Maps
     (Element_Type    => Name_Id);

   Initialized_Flag : Boolean := False;

   Contexts   : Context_Vecs.Vector;
   Units      : Unit_Rec_Vecs.Vector;
   Nodes      : Node_Rec_Vecs.Vector;
   List_Arena : Node_Vecs.Vector;
   Names      : Str_Vecs.Vector;
   Name_Index : Name_Maps.Map;

   -- =========================================================================
   -- Global Implementation Lifecycle
   -- =========================================================================

   procedure Initialize (Parameters : Wide_String := "") is
      pragma Unreferenced (Parameters);
   begin
      if not Initialized_Flag then
         Initialized_Flag := True;
      end if;
   end Initialize;

   procedure Finalize (Parameters : Wide_String := "") is
      pragma Unreferenced (Parameters);
   begin
      if Initialized_Flag then
         Reset_Store;
         Initialized_Flag := False;
      end if;
   end Finalize;

   function Is_Initialized return Boolean is
   begin
      return Initialized_Flag;
   end Is_Initialized;

   -- =========================================================================
   -- Context Management
   -- =========================================================================

   function Alloc_Context
     (Name       : String;
      Parameters : String := "";
      Lib_Dir    : String := "") return Context_Id
   is
      New_Id : constant Context_Id := Context_Id (Natural (Context_Vecs.Length (Contexts)) + 1);
      Rec    : Context_Rec;
   begin
      Rec.Id         := New_Id;
      Rec.Name       := To_Unbounded_String (Name);
      Rec.Parameters := To_Unbounded_String (Parameters);
      Rec.Lib_Dir    := To_Unbounded_String (Lib_Dir);
      Rec.Is_Assoc   := True;
      Rec.Is_Open    := False;
      Context_Vecs.Append (Contexts, Rec);
      return New_Id;
   end Alloc_Context;

   procedure Associate_Context
     (Ctx        : in out Context;
      Name       : String;
      Parameters : String := "")
   is
   begin
      if Ctx.Id = Nil_Context_Id
        or else Natural (Ctx.Id) > Natural (Context_Vecs.Length (Contexts))
      then
         Ctx.Id := Alloc_Context (Name => Name, Parameters => Parameters);
      else
         declare
            Idx : constant Positive := Positive (Ctx.Id);
            Rec : Context_Rec := Context_Vecs.Element (Contexts, Idx);
         begin
            Rec.Name       := To_Unbounded_String (Name);
            Rec.Parameters := To_Unbounded_String (Parameters);
            Rec.Is_Assoc   := True;
            Rec.Is_Open    := False;
            Context_Vecs.Replace_Element (Contexts, Idx, Rec);
         end;
      end if;
   end Associate_Context;

   procedure Open_Context (Ctx : in out Context) is
   begin
      if Context_Exists (Ctx.Id) then
         declare
            Idx : constant Positive := Positive (Ctx.Id);
            Rec : Context_Rec := Context_Vecs.Element (Contexts, Idx);
         begin
            Rec.Is_Open := True;
            Context_Vecs.Replace_Element (Contexts, Idx, Rec);
         end;
      end if;
   end Open_Context;

   procedure Close_Context (Ctx : in out Context) is
   begin
      if Context_Exists (Ctx.Id) then
         declare
            Idx : constant Positive := Positive (Ctx.Id);
            Rec : Context_Rec := Context_Vecs.Element (Contexts, Idx);
         begin
            Rec.Is_Open := False;
            Context_Vecs.Replace_Element (Contexts, Idx, Rec);
         end;
      end if;
   end Close_Context;

   procedure Dissociate_Context (Ctx : in out Context) is
   begin
      if Context_Exists (Ctx.Id) then
         declare
            Idx : constant Positive := Positive (Ctx.Id);
            Rec : Context_Rec := Context_Vecs.Element (Contexts, Idx);
         begin
            Rec.Is_Assoc   := False;
            Rec.Is_Open    := False;
            Rec.Name       := Null_Unbounded_String;
            Rec.Parameters := Null_Unbounded_String;
            Context_Vecs.Replace_Element (Contexts, Idx, Rec);
         end;
      end if;
      Ctx.Id := Nil_Context_Id;
   end Dissociate_Context;

   function Get_Context_Id (Ctx : Context) return Context_Id is
   begin
      return Ctx.Id;
   end Get_Context_Id;

   function Context_Exists (Id : Context_Id) return Boolean is
   begin
      return Id /= Nil_Context_Id
        and then Natural (Id) <= Natural (Context_Vecs.Length (Contexts))
        and then Context_Vecs.Element (Contexts, Positive (Id)).Is_Assoc;
   end Context_Exists;

   function Context_Is_Open (Id : Context_Id) return Boolean is
   begin
      return Context_Exists (Id)
        and then Context_Vecs.Element (Contexts, Positive (Id)).Is_Open;
   end Context_Is_Open;

   function Context_Name (Id : Context_Id) return String is
   begin
      if not Context_Exists (Id) then
         return "";
      end if;
      return To_String (Context_Vecs.Element (Contexts, Positive (Id)).Name);
   end Context_Name;

   function Context_Parameters (Id : Context_Id) return String is
   begin
      if not Context_Exists (Id) then
         return "";
      end if;
      return To_String (Context_Vecs.Element (Contexts, Positive (Id)).Parameters);
   end Context_Parameters;

   function Context_Lib_Dir (Id : Context_Id) return String is
   begin
      if not Context_Exists (Id) then
         return "";
      end if;
      return To_String (Context_Vecs.Element (Contexts, Positive (Id)).Lib_Dir);
   end Context_Lib_Dir;

   procedure Set_Context_Lib_Dir (Id : Context_Id; Dir : String) is
   begin
      if Context_Exists (Id) then
         declare
            Idx : constant Positive := Positive (Id);
            Rec : Context_Rec := Context_Vecs.Element (Contexts, Idx);
         begin
            Rec.Lib_Dir := To_Unbounded_String (Dir);
            Context_Vecs.Replace_Element (Contexts, Idx, Rec);
         end;
      end if;
   end Set_Context_Lib_Dir;

   function Context_Units (Id : Context_Id) return Unit_Vecs.Vector is
   begin
      if not Context_Exists (Id) then
         return Unit_Vecs.Empty_Vector;
      end if;
      return Context_Vecs.Element (Contexts, Positive (Id)).Units;
   end Context_Units;

   -- =========================================================================
   -- String / Identifier Interning
   -- =========================================================================

   function Intern (S : String) return Name_Id is
      Pos : constant Name_Maps.Cursor := Name_Maps.Find (Name_Index, S);
   begin
      if Name_Maps.Has_Element (Pos) then
         return Name_Maps.Element (Pos);
      end if;

      Str_Vecs.Append (Names, To_Unbounded_String (S));
      declare
         New_Id : constant Name_Id := Name_Id (Natural (Str_Vecs.Length (Names)));
      begin
         Name_Maps.Insert (Name_Index, S, New_Id);
         return New_Id;
      end;
   end Intern;

   function Intern_Lower (S : String) return Name_Id is
   begin
      return Intern (To_Lower (S));
   end Intern_Lower;

   function Name_Text (Id : Name_Id) return String is
   begin
      if Id = Nil_Name_Id or else Natural (Id) > Natural (Str_Vecs.Length (Names)) then
         return "";
      end if;
      return To_String (Str_Vecs.Element (Names, Positive (Id)));
   end Name_Text;

   function Name_Wide (Id : Name_Id) return Wide_String is
   begin
      return To_Wide (Name_Text (Id));
   end Name_Wide;

   function To_Wide (S : String) return Wide_String is
      Res : Wide_String (S'Range);
   begin
      for I in S'Range loop
         Res (I) := Wide_Character'Val (Character'Pos (S (I)));
      end loop;
      return Res;
   end To_Wide;

   function From_Wide (W : Wide_String) return String is
      Res : String (W'Range);
      P   : Natural;
   begin
      for I in W'Range loop
         P := Wide_Character'Pos (W (I));
         if P <= 255 then
            Res (I) := Character'Val (P);
         else
            Res (I) := '?';
         end if;
      end loop;
      return Res;
   end From_Wide;

   function To_Lower (S : String) return String is
   begin
      return Ada.Characters.Handling.To_Lower (S);
   end To_Lower;

   function To_Upper (S : String) return String is
   begin
      return Ada.Characters.Handling.To_Upper (S);
   end To_Upper;

   -- =========================================================================
   -- Compilation Unit Management
   -- =========================================================================

   function Make_Unique_Name
     (Full_Name : String;
      Kind      : Unit_Kinds;
      Id        : Unit_Id) return String
   is
   begin
      if Kind = A_Configuration_Compilation then
         return "<configuration>:" & Unit_Id'Image (Id);
      end if;
      return To_Lower (Full_Name) & ":" & Unit_Kinds'Image (Kind);
   end Make_Unique_Name;

   function New_Unit
     (Ctx         : Context_Id;
      Full_Name   : String;
      Kind        : Unit_Kinds;
      Class       : Unit_Classes;
      Origin      : Unit_Origins;
      Source_File : String := "") return Unit_Id
   is
      New_Id : constant Unit_Id := Unit_Id (Natural (Unit_Rec_Vecs.Length (Units)) + 1);
      Rec    : Unit_Rec;
   begin
      Rec.Id          := New_Id;
      Rec.Ctx         := Ctx;
      Rec.Kind        := Kind;
      Rec.Class       := Class;
      Rec.Origin      := Origin;
      Rec.Full_Name   := To_Unbounded_String (Full_Name);
      Rec.Unique_Name := To_Unbounded_String (Make_Unique_Name (Full_Name, Kind, New_Id));
      Rec.Source_File := To_Unbounded_String (Source_File);
      Rec.Exists      :=
        Kind /= Not_A_Unit
        and then Kind /= A_Nonexistent_Declaration
        and then Kind /= A_Nonexistent_Body;
      if Rec.Exists then
         Rec.Time_Of_Update := Ada.Calendar.Clock;
      end if;

      Unit_Rec_Vecs.Append (Units, Rec);

      if Ctx /= Nil_Context_Id and then Natural (Ctx) <= Natural (Context_Vecs.Length (Contexts)) then
         declare
            Idx  : constant Positive := Positive (Ctx);
            CRec : Context_Rec := Context_Vecs.Element (Contexts, Idx);
         begin
            Unit_Vecs.Append (CRec.Units, New_Id);
            Context_Vecs.Replace_Element (Contexts, Idx, CRec);
         end;
      end if;

      return New_Id;
   end New_Unit;

   function Make_CU (Ctx : Context_Id; U : Unit_Id) return Compilation_Unit is
   begin
      if U = Nil_Unit_Id then
         return Nil_Compilation_Unit;
      end if;
      return (Ctx => Ctx, Unit => U);
   end Make_CU;

   function CU_Ctx (U : Compilation_Unit) return Context_Id is
   begin
      return U.Ctx;
   end CU_Ctx;

   function CU_Id (U : Compilation_Unit) return Unit_Id is
   begin
      return U.Unit;
   end CU_Id;

   function Unit_Valid (U : Unit_Id) return Boolean is
   begin
      return U /= Nil_Unit_Id and then Natural (U) <= Natural (Unit_Rec_Vecs.Length (Units));
   end Unit_Valid;

   function Get_Unit (U : Unit_Id) return Unit_Rec is
      Empty : Unit_Rec;
   begin
      if not Unit_Valid (U) then
         return Empty;
      end if;
      return Unit_Rec_Vecs.Element (Units, Positive (U));
   end Get_Unit;

   procedure Set_Unit (U : Unit_Id; Rec : Unit_Rec) is
   begin
      if Unit_Valid (U) then
         Unit_Rec_Vecs.Replace_Element (Units, Positive (U), Rec);
      end if;
   end Set_Unit;

   procedure Set_Unit_Lines (U : Unit_Id; Lines : Str_Vecs.Vector) is
   begin
      if Unit_Valid (U) then
         declare
            Idx : constant Positive := Positive (U);
            Rec : Unit_Rec := Unit_Rec_Vecs.Element (Units, Idx);
         begin
            Str_Vecs.Copy_Vector (Rec.Source_Lines, Lines);
            Unit_Rec_Vecs.Replace_Element (Units, Idx, Rec);
         end;
      end if;
   end Set_Unit_Lines;

   function Get_Unit_Line (U : Unit_Id; Line_No : Positive) return String is
   begin
      if not Unit_Valid (U) then
         return "";
      end if;
      declare
         Idx : constant Positive := Positive (U);
      begin
         if Line_No > Natural (Str_Vecs.Length (Unit_Rec_Vecs.Element (Units, Idx).Source_Lines)) then
            return "";
         end if;
         return To_String (Str_Vecs.Element (Unit_Rec_Vecs.Element (Units, Idx).Source_Lines, Line_No));
      end;
   end Get_Unit_Line;

   function Unit_Line_Count (U : Unit_Id) return Natural is
   begin
      if not Unit_Valid (U) then
         return 0;
      end if;
      return Natural (Str_Vecs.Length (Unit_Rec_Vecs.Element (Units, Positive (U)).Source_Lines));
   end Unit_Line_Count;

   function Find_Unit
     (Ctx       : Context_Id;
      Full_Name : String;
      Want_Body : Boolean := False) return Unit_Id
   is
      Target : constant String := To_Lower (Full_Name);
      U_List : constant Unit_Vecs.Vector := Context_Units (Ctx);
   begin
      if Target'Length = 0 then
         return Nil_Unit_Id;
      end if;

      for I in 1 .. Natural (Unit_Vecs.Length (U_List)) loop
         declare
            U : constant Unit_Id := Unit_Vecs.Element (U_List, I);
         begin
            if Unit_Valid (U) then
               declare
                  Rec : constant Unit_Rec := Unit_Rec_Vecs.Element (Units, Positive (U));
               begin
                  if To_Lower (To_String (Rec.Full_Name)) = Target then
                     if Want_Body then
                        if Rec.Kind in A_Procedure_Body .. A_Protected_Body_Subunit then
                           return U;
                        end if;
                     else
                        if Rec.Kind in A_Procedure .. A_Generic_Package_Renaming then
                           return U;
                        end if;
                     end if;
                  end if;
               end;
            end if;
         end;
      end loop;

      return Nil_Unit_Id;
   end Find_Unit;

   procedure Add_Unit_Supporter (U : Unit_Id; Sup : Unit_Id) is
   begin
      if Unit_Valid (U) and then Sup /= Nil_Unit_Id and then Sup /= U then
         declare
            Idx : constant Positive := Positive (U);
            Rec : Unit_Rec := Unit_Rec_Vecs.Element (Units, Idx);
         begin
            Unit_Vecs.Append_Unique (Rec.Supporters, Sup);
            Unit_Rec_Vecs.Replace_Element (Units, Idx, Rec);
         end;
      end if;
   end Add_Unit_Supporter;

   procedure Add_Unit_Child (Parent : Unit_Id; Child : Unit_Id) is
   begin
      if Unit_Valid (Parent) and then Child /= Nil_Unit_Id and then Child /= Parent then
         declare
            Idx : constant Positive := Positive (Parent);
            Rec : Unit_Rec := Unit_Rec_Vecs.Element (Units, Idx);
         begin
            Unit_Vecs.Append_Unique (Rec.Children, Child);
            Unit_Rec_Vecs.Replace_Element (Units, Idx, Rec);
         end;
      end if;
   end Add_Unit_Child;

   procedure Add_Unit_Subunit (Parent : Unit_Id; Sub : Unit_Id) is
   begin
      if Unit_Valid (Parent) and then Sub /= Nil_Unit_Id and then Sub /= Parent then
         declare
            Idx : constant Positive := Positive (Parent);
            Rec : Unit_Rec := Unit_Rec_Vecs.Element (Units, Idx);
         begin
            Unit_Vecs.Append_Unique (Rec.Subunits, Sub);
            Unit_Rec_Vecs.Replace_Element (Units, Idx, Rec);
         end;
      end if;
   end Add_Unit_Subunit;

   -- =========================================================================
   -- AST Node Allocation, Access, Mutation & List Operations
   -- =========================================================================

   function New_Node
     (Unit      : Unit_Id;
      Elem_Kind : Element_Kinds;
      Span      : Source_Span := Nil_Source_Span) return Node_Id
   is
      New_Id : constant Node_Id := Node_Id (Natural (Node_Rec_Vecs.Length (Nodes)) + 1);
      Rec    : Node_Rec;
   begin
      Rec.Id        := New_Id;
      Rec.Unit      := Unit;
      Rec.Elem_Kind := Elem_Kind;
      Rec.Span      := Span;
      Node_Rec_Vecs.Append (Nodes, Rec);

      if Unit_Valid (Unit) then
         declare
            Idx  : constant Positive := Positive (Unit);
            URec : Unit_Rec := Unit_Rec_Vecs.Element (Units, Idx);
         begin
            if URec.First_Node = Nil_Node_Id then
               URec.First_Node := New_Id;
            end if;
            URec.Last_Node := New_Id;
            Unit_Rec_Vecs.Replace_Element (Units, Idx, URec);
         end;
      end if;

      return New_Id;
   end New_Node;

   function Node_Valid (N : Node_Id) return Boolean is
   begin
      return N /= Nil_Node_Id and then Natural (N) <= Natural (Node_Rec_Vecs.Length (Nodes));
   end Node_Valid;

   function Node_Count return Natural is
   begin
      return Natural (Node_Rec_Vecs.Length (Nodes));
   end Node_Count;

   function Get_Node (N : Node_Id) return Node_Rec is
      Empty : Node_Rec;
   begin
      if not Node_Valid (N) then
         return Empty;
      end if;
      return Node_Rec_Vecs.Element (Nodes, Positive (N));
   end Get_Node;

   procedure Set_Node (N : Node_Id; Rec : Node_Rec) is
   begin
      if Node_Valid (N) then
         Node_Rec_Vecs.Replace_Element (Nodes, Positive (N), Rec);
      end if;
   end Set_Node;

   procedure Set_Parent (Child : Node_Id; Parent : Node_Id) is
   begin
      if Node_Valid (Child) then
         declare
            Idx : constant Positive := Positive (Child);
            Rec : Node_Rec := Node_Rec_Vecs.Element (Nodes, Idx);
         begin
            Rec.Parent := Parent;
            Node_Rec_Vecs.Replace_Element (Nodes, Idx, Rec);
         end;
      end if;
   end Set_Parent;

   procedure Set_List_Parents (Slice : List_Slice; Parent : Node_Id) is
   begin
      for I in 1 .. Slice.Length loop
         Set_Parent (List_Item (Slice, I), Parent);
      end loop;
   end Set_List_Parents;

   function Make_List
     (Items  : Node_Vecs.Vector;
      Parent : Node_Id := Nil_Node_Id) return List_Slice
   is
      First : Natural;
      Len   : constant Natural := Natural (Node_Vecs.Length (Items));
   begin
      if Len = 0 then
         return Empty_Slice;
      end if;

      First := Natural (Node_Vecs.Length (List_Arena)) + 1;
      for I in 1 .. Len loop
         declare
            Item : constant Node_Id := Node_Vecs.Element (Items, I);
         begin
            Node_Vecs.Append (List_Arena, Item);
            if Parent /= Nil_Node_Id then
               Set_Parent (Item, Parent);
            end if;
         end;
      end loop;

      return (First => First, Length => Len);
   end Make_List;

   function Make_List_1
     (N1     : Node_Id;
      Parent : Node_Id := Nil_Node_Id) return List_Slice
   is
      First : constant Natural := Natural (Node_Vecs.Length (List_Arena)) + 1;
   begin
      Node_Vecs.Append (List_Arena, N1);
      if Parent /= Nil_Node_Id then
         Set_Parent (N1, Parent);
      end if;
      return (First => First, Length => 1);
   end Make_List_1;

   function Make_List_2
     (N1, N2 : Node_Id;
      Parent : Node_Id := Nil_Node_Id) return List_Slice
   is
      First : constant Natural := Natural (Node_Vecs.Length (List_Arena)) + 1;
   begin
      Node_Vecs.Append (List_Arena, N1);
      Node_Vecs.Append (List_Arena, N2);
      if Parent /= Nil_Node_Id then
         Set_Parent (N1, Parent);
         Set_Parent (N2, Parent);
      end if;
      return (First => First, Length => 2);
   end Make_List_2;

   function List_Length (S : List_Slice) return Natural is
   begin
      return S.Length;
   end List_Length;

   function List_Item (S : List_Slice; Idx : Positive) return Node_Id is
   begin
      if S.First = 0
        or else Idx > S.Length
        or else S.First + Idx - 1 > Natural (Node_Vecs.Length (List_Arena))
      then
         return Nil_Node_Id;
      end if;
      return Node_Vecs.Element (List_Arena, S.First + Idx - 1);
   end List_Item;

   procedure Set_List_Item (S : List_Slice; Idx : Positive; Val : Node_Id) is
   begin
      if S.First > 0
        and then Idx <= S.Length
        and then S.First + Idx - 1 <= Natural (Node_Vecs.Length (List_Arena))
      then
         Node_Vecs.Replace_Element (List_Arena, S.First + Idx - 1, Val);
      end if;
   end Set_List_Item;

   function List_To_Vec (S : List_Slice) return Node_Vecs.Vector is
      V : Node_Vecs.Vector;
   begin
      for I in 1 .. S.Length loop
         Node_Vecs.Append (V, List_Item (S, I));
      end loop;
      return V;
   end List_To_Vec;

   -- =========================================================================
   -- Element <-> Node_Id Bridge
   -- =========================================================================

   function Make_Elem (Ctx : Context_Id; U : Unit_Id; N : Node_Id) return Element is
   begin
      if N = Nil_Node_Id then
         return Nil_Element;
      end if;
      return (Ctx => Ctx, Unit => U, Node => N);
   end Make_Elem;

   function Make_Elem (N : Node_Id) return Element is
   begin
      if not Node_Valid (N) then
         return Nil_Element;
      end if;
      declare
         U : constant Unit_Id := Node_Rec_Vecs.Element (Nodes, Positive (N)).Unit;
         C : Context_Id := Nil_Context_Id;
      begin
         if Unit_Valid (U) then
            C := Unit_Rec_Vecs.Element (Units, Positive (U)).Ctx;
         end if;
         return (Ctx => C, Unit => U, Node => N);
      end;
   end Make_Elem;

   function Elem_Node (E : Element) return Node_Id is
   begin
      return E.Node;
   end Elem_Node;

   function Elem_Unit (E : Element) return Unit_Id is
   begin
      return E.Unit;
   end Elem_Unit;

   function Elem_Ctx (E : Element) return Context_Id is
   begin
      return E.Ctx;
   end Elem_Ctx;

   function List_To_Elems (S : List_Slice) return Element_List is
   begin
      if S.Length = 0 then
         return Nil_Element_List;
      end if;
      declare
         Result : Element_List (1 .. List_Index (S.Length));
      begin
         for I in 1 .. S.Length loop
            Result (List_Index (I)) := Make_Elem (List_Item (S, I));
         end loop;
         return Result;
      end;
   end List_To_Elems;

   function Vec_To_Elems (V : Node_Vecs.Vector) return Element_List is
      Len : constant Natural := Natural (Node_Vecs.Length (V));
   begin
      if Len = 0 then
         return Nil_Element_List;
      end if;
      declare
         Result : Element_List (1 .. List_Index (Len));
      begin
         for I in 1 .. Len loop
            Result (List_Index (I)) := Make_Elem (Node_Vecs.Element (V, I));
         end loop;
         return Result;
      end;
   end Vec_To_Elems;

   -- =========================================================================
   -- Shared ASIS Query Helpers
   -- =========================================================================

   procedure Raise_Inappropriate_Element
     (Query  : Wide_String;
      Detail : Wide_String := ": inappropriate element")
   is
   begin
      Asis.Implementation.Set_Status
        (Status    => Asis.Errors.Value_Error,
         Diagnosis => Query & Detail);
      raise Asis.Exceptions.ASIS_Inappropriate_Element;
   end Raise_Inappropriate_Element;

   function Fetch_Node
     (E        : Element;
      Expected : Element_Kinds;
      Query    : Wide_String) return Node_Rec
   is
      N : constant Node_Id := Elem_Node (E);
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate_Element (Query);
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
         Ok  : Boolean := Rec.Elem_Kind = Expected;
      begin
         if Ok then
            case Expected is
               when An_Expression =>
                  Ok := Rec.Expr_Kind /= Not_An_Expression;
               when An_Association =>
                  Ok := Rec.Assoc_Kind /= Not_An_Association;
               when A_Statement =>
                  Ok := Rec.Stmt_Kind /= Not_A_Statement;
               when A_Path =>
                  Ok := Rec.Path_Kind /= Not_A_Path;
               when others =>
                  null;
            end case;
         end if;
         if not Ok then
            Raise_Inappropriate_Element (Query);
         end if;
         return Rec;
      end;
   end Fetch_Node;

   function Trim_Img (S : String) return String is
   begin
      return Ada.Strings.Fixed.Trim (S, Ada.Strings.Both);
   end Trim_Img;

   function Filter_List_Elems
     (S               : List_Slice;
      Include_Pragmas : Boolean) return Element_List
   is
      Len : constant Natural := List_Length (S);
   begin
      if Len = 0 then
         return Nil_Element_List;
      end if;

      if Include_Pragmas then
         return List_To_Elems (S);
      end if;

      declare
         V : Node_Vecs.Vector;
      begin
         for I in 1 .. Len loop
            declare
               Item : constant Node_Id := List_Item (S, I);
            begin
               if Node_Valid (Item)
                 and then Get_Node (Item).Elem_Kind /= A_Pragma
               then
                  Node_Vecs.Append (V, Item);
               end if;
            end;
         end loop;
         return Vec_To_Elems (V);
      end;
   end Filter_List_Elems;

   function Same_Name (A, B : Name_Id) return Boolean is
   begin
      if A = Nil_Name_Id or else B = Nil_Name_Id then
         return False;
      end if;
      if A = B then
         return True;
      end if;
      return To_Lower (Name_Text (A)) = To_Lower (Name_Text (B));
   end Same_Name;

   function Defining_Simple_Name (Def_Node : Node_Id) return Name_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Def_Node) then
         return Nil_Name_Id;
      end if;
      Rec := Get_Node (Def_Node);
      if Rec.Elem_Kind = A_Defining_Name
        and then Rec.Def_Name_Kind = A_Defining_Expanded_Name
        and then Node_Valid (Rec.C2)
      then
         return Get_Node (Rec.C2).Name;
      end if;
      return Rec.Name;
   end Defining_Simple_Name;

   function Decl_Has_Name (Decl_Node : Node_Id; Target : Name_Id) return Boolean is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Decl_Node) or else Target = Nil_Name_Id then
         return False;
      end if;
      Rec := Get_Node (Decl_Node);
      for I in 1 .. List_Length (Rec.L1) loop
         if Same_Name (Defining_Simple_Name (List_Item (Rec.L1, I)), Target) then
            return True;
         end if;
      end loop;
      return False;
   end Decl_Has_Name;

   function Resolve_Name_To_Decl (Expr_Node : Node_Id) return Node_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Expr_Node) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (Expr_Node);
      if Node_Valid (Rec.Sem_Decl) then
         return Rec.Sem_Decl;
      end if;
      if Node_Valid (Rec.Sem_Def) then
         declare
            Def_Par : constant Node_Id := Get_Node (Rec.Sem_Def).Parent;
         begin
            if Node_Valid (Def_Par)
              and then Get_Node (Def_Par).Elem_Kind = A_Declaration
            then
               return Def_Par;
            end if;
         end;
      end if;
      if Rec.Elem_Kind = An_Expression then
         if Rec.Expr_Kind = A_Selected_Component and then Node_Valid (Rec.C2) then
            return Resolve_Name_To_Decl (Rec.C2);
         elsif Rec.Expr_Kind = An_Attribute_Reference
           and then Node_Valid (Rec.C1)
         then
            if Node_Valid (Rec.Sem_Type) then
               return Rec.Sem_Type;
            end if;
            return Resolve_Name_To_Decl (Rec.C1);
         end if;
      end if;
      if Node_Valid (Rec.Sem_Type)
        and then Get_Node (Rec.Sem_Type).Elem_Kind = A_Declaration
      then
         return Rec.Sem_Type;
      end if;
      return Nil_Node_Id;
   end Resolve_Name_To_Decl;

   function Resolve_Decl_From_Def (Def : Node_Id) return Node_Id is
   begin
      if not Node_Valid (Def) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Def);
      begin
         if R.Elem_Kind = A_Declaration then
            return Def;
         elsif R.Elem_Kind = A_Defining_Name then
            declare
               Par : Node_Id := R.Parent;
            begin
               if Node_Valid (Par) and then Get_Node (Par).Elem_Kind = A_Defining_Name then
                  Par := Get_Node (Par).Parent;
               end if;
               if Node_Valid (Par) and then Get_Node (Par).Elem_Kind = A_Declaration then
                  return Par;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Resolve_Decl_From_Def;

   function Unwind_One_Subtype (Sub_Node : Node_Id) return Node_Id is
      Rec  : constant Node_Rec := Get_Node (Sub_Node);
      View : Node_Id;
      Res  : Node_Id := Nil_Node_Id;
   begin
      if Rec.Decl_Kind /= A_Subtype_Declaration then
         return Sub_Node;
      end if;
      View := Rec.C2;
      if Node_Valid (View) then
         if Get_Node (View).Def_Kind = A_Subtype_Indication then
            Res := Resolve_Name_To_Decl (Get_Node (View).C1);
         end if;
         if not Node_Valid (Res)
           and then Node_Valid (Get_Node (View).Sem_Type)
           and then Get_Node (Get_Node (View).Sem_Type).Elem_Kind = A_Declaration
         then
            Res := Get_Node (View).Sem_Type;
         end if;
      end if;
      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Type)
        and then Rec.Sem_Type /= Sub_Node
        and then Get_Node (Rec.Sem_Type).Elem_Kind = A_Declaration
      then
         Res := Rec.Sem_Type;
      end if;
      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Base_Type)
        and then Rec.Sem_Base_Type /= Sub_Node
        and then Get_Node (Rec.Sem_Base_Type).Elem_Kind = A_Declaration
      then
         Res := Rec.Sem_Base_Type;
      end if;
      return Res;
   end Unwind_One_Subtype;

   function Strip_Line_Comment (S : String) return String is
      In_Str : Boolean := False;
   begin
      for I in S'Range loop
         if S (I) = '"' then
            In_Str := not In_Str;
         elsif not In_Str
           and then S (I) = '-'
           and then I < S'Last
           and then S (I + 1) = '-'
         then
            return S (S'First .. I - 1);
         end if;
      end loop;
      return S;
   end Strip_Line_Comment;

   function Is_Ident_Char (C : Character) return Boolean is
   begin
      return (C in 'a' .. 'z' or else C in 'A' .. 'Z' or else C in '0' .. '9' or else C = '_');
   end Is_Ident_Char;

   type Call_Formal_Entry is record
      Def_Name     : Node_Id := Nil_Node_Id;
      Default_Expr : Node_Id := Nil_Node_Id;
   end record;

   package Call_Formal_Vecs is new A95_Containers.Vectors (Positive, Call_Formal_Entry);

   function Get_Call_Formal_Profile
     (Call_Rec    : Node_Rec;
      Called_Decl : Node_Id) return List_Slice
   is
   begin
      if Node_Valid (Called_Decl) then
         declare
            DR : constant Node_Rec := Get_Node (Called_Decl);
         begin
            if (DR.Decl_Kind = A_Function_Instantiation or else DR.Decl_Kind = A_Procedure_Instantiation)
              and then Node_Valid (DR.Sem_Extra)
            then
               return Get_Node (DR.Sem_Extra).L2;
            end if;
            return DR.L2;
         end;
      end if;

      --  Access-to-subprogram implicit or explicit dereference
      if Node_Valid (Call_Rec.C1) then
         declare
            Pref_N : Node_Id := Call_Rec.C1;
         begin
            if Get_Node (Pref_N).Elem_Kind = An_Expression
              and then Get_Node (Pref_N).Expr_Kind = An_Explicit_Dereference
            then
               Pref_N := Get_Node (Pref_N).C1;
            end if;
            if Node_Valid (Pref_N) then
               declare
                  Type_N : Node_Id := Get_Node (Pref_N).Sem_Type;
               begin
                  if Node_Valid (Type_N)
                    and then Get_Node (Type_N).Elem_Kind = A_Declaration
                  then
                     if Get_Node (Type_N).Decl_Kind = A_Subtype_Declaration
                       and then Node_Valid (Get_Node (Type_N).Sem_Base_Type)
                     then
                        Type_N := Get_Node (Type_N).Sem_Base_Type;
                     end if;
                     declare
                        View_N : constant Node_Id := Get_Node (Type_N).C2;
                     begin
                        if Node_Valid (View_N) then
                           declare
                              VR : constant Node_Rec := Get_Node (View_N);
                           begin
                              if VR.Elem_Kind = A_Definition
                                and then VR.Def_Kind = A_Type_Definition
                                and then VR.Type_Kind = An_Access_Type_Definition
                                and then VR.Access_Type_Kind in Access_To_Subprogram_Definition
                              then
                                 return VR.L1;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      return Empty_Slice;
   end Get_Call_Formal_Profile;

   function Build_Normalized_Call_Params
     (Call_Id     : Node_Id;
      Called_Decl : Node_Id) return Element_List
   is
      Rec : Node_Rec := Get_Node (Call_Id);
   begin
      if List_Length (Rec.L2) > 0 then
         return List_To_Elems (Rec.L2);
      end if;

      declare
         Profile : constant List_Slice := Get_Call_Formal_Profile (Rec, Called_Decl);
         Formals : Call_Formal_Vecs.Vector;
      begin
         for I in 1 .. List_Length (Profile) loop
            declare
               P_Node : constant Node_Id := List_Item (Profile, I);
            begin
               if Node_Valid (P_Node) then
                  declare
                     PR : constant Node_Rec := Get_Node (P_Node);
                  begin
                     for J in 1 .. List_Length (PR.L1) loop
                        Call_Formal_Vecs.Append (Formals, (Def_Name     => List_Item (PR.L1, J),
                            Default_Expr => PR.C2));
                     end loop;
                  end;
               end if;
            end;
         end loop;

         if Call_Formal_Vecs.Is_Empty (Formals) then
            if List_Length (Rec.L1) = 0 then
               return Nil_Element_List;
            end if;

            declare
               Norm_Nodes : Node_Vecs.Vector;
            begin
               for I in 1 .. List_Length (Rec.L1) loop
                  declare
                     Orig_A : constant Node_Id := List_Item (Rec.L1, I);
                     ORec   : constant Node_Rec := Get_Node (Orig_A);
                     N_Id   : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, ORec.Span);
                     N_Rec  : Node_Rec := Get_Node (N_Id);
                  begin
                     N_Rec.Parent              := Call_Id;
                     N_Rec.Assoc_Kind          := A_Parameter_Association;
                     N_Rec.Is_Normalized       := True;
                     N_Rec.Is_Part_Of_Implicit := True;
                     N_Rec.Is_Defaulted_Assoc  := False;
                     N_Rec.C1                  := ORec.C1;
                     N_Rec.C2                  := ORec.C2;
                     Set_Node (N_Id, N_Rec);
                     Node_Vecs.Append (Norm_Nodes, N_Id);
                  end;
               end loop;
               Rec.L2 := Make_List (Norm_Nodes, Call_Id);
               Set_Node (Call_Id, Rec);
               return List_To_Elems (Rec.L2);
            end;
         end if;

         declare
            Num_F   : constant Natural := Natural (Call_Formal_Vecs.Length (Formals));
            Matched : array (1 .. Num_F) of Node_Id := (others => Nil_Node_Id);
            Pos_Idx : Natural := 0;
         begin
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  A_Id : constant Node_Id := List_Item (Rec.L1, I);
                  ARec : constant Node_Rec := Get_Node (A_Id);
               begin
                  if not Node_Valid (ARec.C1) then
                     Pos_Idx := Pos_Idx + 1;
                     if Pos_Idx <= Num_F then
                        Matched (Pos_Idx) := ARec.C2;
                     end if;
                  else
                     declare
                        F_Rec   : constant Node_Rec := Get_Node (ARec.C1);
                        F_Lower : constant String := To_Lower (Name_Text (F_Rec.Name));
                     begin
                        for K in 1 .. Num_F loop
                           declare
                              FD : constant Node_Id := Call_Formal_Vecs.Element (Formals, K).Def_Name;
                           begin
                              if (Node_Valid (F_Rec.Sem_Def) and then F_Rec.Sem_Def = FD)
                                or else
                                (Node_Valid (FD)
                                 and then To_Lower (Name_Text (Get_Node (FD).Name)) = F_Lower)
                              then
                                 Matched (K) := ARec.C2;
                                 exit;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end;
            end loop;

            declare
               Norm_Nodes : Node_Vecs.Vector;
            begin
               for K in 1 .. Num_F loop
                  declare
                     FE    : constant Call_Formal_Entry := Call_Formal_Vecs.Element (Formals, K);
                     N_Id  : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, Rec.Span);
                     N_Rec : Node_Rec := Get_Node (N_Id);
                  begin
                     N_Rec.Parent              := Call_Id;
                     N_Rec.Assoc_Kind          := A_Parameter_Association;
                     N_Rec.Is_Normalized       := True;
                     N_Rec.Is_Part_Of_Implicit := True;
                     N_Rec.C1                  := FE.Def_Name;
                     if Node_Valid (Matched (K)) then
                        N_Rec.C2                 := Matched (K);
                        N_Rec.Is_Defaulted_Assoc := False;
                     else
                        N_Rec.C2                 := FE.Default_Expr;
                        N_Rec.Is_Defaulted_Assoc := True;
                     end if;
                     Set_Node (N_Id, N_Rec);
                     Node_Vecs.Append (Norm_Nodes, N_Id);
                  end;
               end loop;

               Rec.L2 := Make_List (Norm_Nodes, Call_Id);
               Set_Node (Call_Id, Rec);
               return List_To_Elems (Rec.L2);
            end;
         end;
      end;
   end Build_Normalized_Call_Params;

   -- =========================================================================
   -- Deep AST Subtree Clone (Generic Instantiation)
   -- =========================================================================

   procedure Clone_Subtree
     (Root      : Node_Id;
      Dest_Unit : Unit_Id;
      New_Par   : Node_Id;
      Node_Map  : in out Node_Node_Maps.Map;
      Result    : out Node_Id;
      Mark_Inst : Boolean := True)
   is
      Cloned_Nodes : Node_Vecs.Vector;

      function Clone_Node_Rec
        (Orig_Id : Node_Id;
         Par_Id  : Node_Id) return Node_Id;

      function Clone_Slice
        (Slice  : List_Slice;
         Par_Id : Node_Id) return List_Slice
      is
         Items : Node_Vecs.Vector;
      begin
         if Slice.Length = 0 then
            return Empty_Slice;
         end if;
         for I in 1 .. Slice.Length loop
            Node_Vecs.Append (Items, Clone_Node_Rec (List_Item (Slice, I), Par_Id));
         end loop;
         return Make_List (Items, Parent => Par_Id);
      end Clone_Slice;

      function Clone_Node_Rec
        (Orig_Id : Node_Id;
         Par_Id  : Node_Id) return Node_Id
      is
      begin
         if not Node_Valid (Orig_Id) then
            return Nil_Node_Id;
         end if;

         declare
            Orig     : constant Node_Rec := Get_Node (Orig_Id);
            Clone_Id : constant Node_Id  := New_Node (Dest_Unit, Orig.Elem_Kind, Orig.Span);
            Clone    : Node_Rec          := Orig;
         begin
            Node_Node_Maps.Include (Node_Map, Orig_Id, Clone_Id);
            Node_Vecs.Append (Cloned_Nodes, Clone_Id);

            Clone.Id     := Clone_Id;
            Clone.Parent := Par_Id;
            Clone.Unit   := Dest_Unit;

            if Mark_Inst then
               Clone.Is_Part_Of_Instance := True;
               Clone.Sem_Inst_From       := Orig_Id;
            end if;

            Clone.C1     := Clone_Node_Rec (Orig.C1, Clone_Id);
            Clone.C2     := Clone_Node_Rec (Orig.C2, Clone_Id);
            Clone.C3     := Clone_Node_Rec (Orig.C3, Clone_Id);
            Clone.C4     := Clone_Node_Rec (Orig.C4, Clone_Id);
            Clone.C5     := Clone_Node_Rec (Orig.C5, Clone_Id);
            Clone.C6     := Clone_Node_Rec (Orig.C6, Clone_Id);
            Clone.L1     := Clone_Slice (Orig.L1, Clone_Id);
            Clone.L2     := Clone_Slice (Orig.L2, Clone_Id);
            Clone.L3     := Clone_Slice (Orig.L3, Clone_Id);
            Clone.L4     := Clone_Slice (Orig.L4, Clone_Id);
            Clone.L5     := Clone_Slice (Orig.L5, Clone_Id);
            Clone.Labels := Clone_Slice (Orig.Labels, Clone_Id);

            Set_Node (Clone_Id, Clone);
            return Clone_Id;
         end;
      end Clone_Node_Rec;

      function Remap (N : Node_Id) return Node_Id is
         Pos : constant Node_Node_Maps.Cursor := Node_Node_Maps.Find (Node_Map, N);
      begin
         if Node_Node_Maps.Has_Element (Pos) then
            return Node_Node_Maps.Element (Pos);
         end if;
         return N;
      end Remap;

      Res : Node_Id;
   begin
      if not Node_Valid (Root) then
         Result := Nil_Node_Id;
         return;
      end if;

      Res := Clone_Node_Rec (Root, New_Par);

      -- Remap internal semantic pointers onto the cloned nodes (leaving
      -- external references and Sem_Inst_From untouched).
      for I in 1 .. Natural (Node_Vecs.Length (Cloned_Nodes)) loop
         declare
            CID : constant Node_Id := Node_Vecs.Element (Cloned_Nodes, I);
            Rec : Node_Rec := Get_Node (CID);
         begin
            Rec.Sem_Def       := Remap (Rec.Sem_Def);
            Rec.Sem_Type      := Remap (Rec.Sem_Type);
            Rec.Sem_Decl      := Remap (Rec.Sem_Decl);
            Rec.Sem_Body      := Remap (Rec.Sem_Body);
            Rec.Sem_Base_Type := Remap (Rec.Sem_Base_Type);
            Rec.Sem_Root_Type := Remap (Rec.Sem_Root_Type);
            Rec.Sem_Extra     := Remap (Rec.Sem_Extra);
            Set_Node (CID, Rec);
         end;
      end loop;

      Result := Res;
   end Clone_Subtree;

   -- =========================================================================
   -- Store Reset & Debug Dump
   -- =========================================================================

   procedure Reset_Store is
   begin
      Context_Vecs.Clear (Contexts);
      Unit_Rec_Vecs.Clear (Units);
      Node_Rec_Vecs.Clear (Nodes);
      Node_Vecs.Clear (List_Arena);
      Str_Vecs.Clear (Names);
      Name_Maps.Clear (Name_Index);
   end Reset_Store;

   procedure Dump_Tree (Root : Node_Id; Indent : Natural := 0) is
      procedure Put_Indent (Depth : Natural) is
      begin
         for I in 1 .. Depth loop
            Ada.Text_IO.Put ("  ");
         end loop;
      end Put_Indent;

      procedure Dump_Slice (Label : String; S : List_Slice; Depth : Natural) is
      begin
         if S.Length = 0 then
            return;
         end if;
         Put_Indent (Depth);
         Ada.Text_IO.Put_Line (Label & ":");
         for I in 1 .. S.Length loop
            Dump_Tree (List_Item (S, I), Depth + 1);
         end loop;
      end Dump_Slice;

      procedure Dump_Child (Label : String; Child : Node_Id; Depth : Natural) is
      begin
         if not Node_Valid (Child) then
            return;
         end if;
         Put_Indent (Depth);
         Ada.Text_IO.Put_Line (Label & ":");
         Dump_Tree (Child, Depth + 1);
      end Dump_Child;
   begin
      if not Node_Valid (Root) then
         return;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (Root);
      begin
         Put_Indent (Indent);
         Ada.Text_IO.Put ("#" & Node_Id'Image (Rec.Id) & " " & Element_Kinds'Image (Rec.Elem_Kind));
         case Rec.Elem_Kind is
            when Not_An_Element =>
               null;
            when A_Pragma =>
               Ada.Text_IO.Put ("/" & Pragma_Kinds'Image (Rec.Pragma_Kind));
            when A_Defining_Name =>
               Ada.Text_IO.Put ("/" & Defining_Name_Kinds'Image (Rec.Def_Name_Kind));
            when A_Declaration =>
               Ada.Text_IO.Put ("/" & Declaration_Kinds'Image (Rec.Decl_Kind));
            when A_Definition =>
               Ada.Text_IO.Put ("/" & Definition_Kinds'Image (Rec.Def_Kind));
               if Rec.Type_Kind /= Not_A_Type_Definition then
                  Ada.Text_IO.Put ("/" & Type_Kinds'Image (Rec.Type_Kind));
               end if;
            when An_Expression =>
               Ada.Text_IO.Put ("/" & Expression_Kinds'Image (Rec.Expr_Kind));
            when An_Association =>
               Ada.Text_IO.Put ("/" & Association_Kinds'Image (Rec.Assoc_Kind));
            when A_Statement =>
               Ada.Text_IO.Put ("/" & Statement_Kinds'Image (Rec.Stmt_Kind));
            when A_Path =>
               Ada.Text_IO.Put ("/" & Path_Kinds'Image (Rec.Path_Kind));
            when A_Clause =>
               Ada.Text_IO.Put ("/" & Clause_Kinds'Image (Rec.Clause_Kind));
            when An_Exception_Handler =>
               null;
         end case;

         if Rec.Name /= Nil_Name_Id then
            Ada.Text_IO.Put (" """ & Name_Text (Rec.Name) & """");
         end if;
         if Rec.Span.First_Line > 0 then
            Ada.Text_IO.Put
              (" [" & Natural'Image (Rec.Span.First_Line) & ":"
               & Natural'Image (Rec.Span.First_Col) & ".."
               & Natural'Image (Rec.Span.Last_Line) & ":"
               & Natural'Image (Rec.Span.Last_Col) & "]");
         end if;
         Ada.Text_IO.New_Line;

         Dump_Slice ("Labels", Rec.Labels, Indent + 1);
         Dump_Child ("C1", Rec.C1, Indent + 1);
         Dump_Child ("C2", Rec.C2, Indent + 1);
         Dump_Child ("C3", Rec.C3, Indent + 1);
         Dump_Child ("C4", Rec.C4, Indent + 1);
         Dump_Child ("C5", Rec.C5, Indent + 1);
         Dump_Child ("C6", Rec.C6, Indent + 1);
         Dump_Slice ("L1", Rec.L1, Indent + 1);
         Dump_Slice ("L2", Rec.L2, Indent + 1);
         Dump_Slice ("L3", Rec.L3, Indent + 1);
         Dump_Slice ("L4", Rec.L4, Indent + 1);
         Dump_Slice ("L5", Rec.L5, Indent + 1);
      end;
   end Dump_Tree;

end Asis.Store;
