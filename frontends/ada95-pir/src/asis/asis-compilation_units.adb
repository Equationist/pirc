-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Compilation_Units body.

with Ada.Strings.Unbounded;
with A95_Ids;
with Asis.Ada_Environments;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;

package body Asis.Compilation_Units is

   use A95_Ids;
   use Ada.Strings.Unbounded;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   procedure Ensure_Open_Context (The_Context : in Asis.Context; Caller : Wide_String) is
   begin
      if not Asis.Ada_Environments.Is_Open (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => Caller & ": Context is not open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;
   end Ensure_Open_Context;

   procedure Raise_Inappropriate_Unit (Caller : Wide_String; Reason : Wide_String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Asis.Errors.Value_Error,
         Diagnosis => Caller & ": " & Reason);
      raise Asis.Exceptions.ASIS_Inappropriate_Compilation_Unit;
   end Raise_Inappropriate_Unit;

   function Get_Or_Create_Nonexistent
     (Ctx_Id    : Context_Id;
      Full_Name : String;
      Kind      : Unit_Kinds) return Asis.Compilation_Unit
   is
      Target : constant String := Asis.Store.To_Lower (Full_Name);
      All_U  : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
      New_Id : Unit_Id;
   begin
      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
         declare
            U   : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
            Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
         begin
            if Rec.Kind = Kind
              and then Asis.Store.To_Lower (To_String (Rec.Full_Name)) = Target
            then
               return Asis.Store.Make_CU (Ctx_Id, U);
            end if;
         end;
      end loop;

      New_Id := Asis.Store.New_Unit
        (Ctx       => Ctx_Id,
         Full_Name => Full_Name,
         Kind      => Kind,
         Class     => Not_A_Class,
         Origin    => Not_An_Origin);
      return Asis.Store.Make_CU (Ctx_Id, New_Id);
   end Get_Or_Create_Nonexistent;

   function Find_Equal_In_Context
     (Target : Asis.Compilation_Unit;
      Ctx_Id : Context_Id) return Asis.Compilation_Unit
   is
      T_Rec  : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (Asis.Store.CU_Id (Target));
      T_Name : constant String := Asis.Store.To_Lower (To_String (T_Rec.Full_Name));
      All_U  : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
   begin
      if Asis.Store.CU_Ctx (Target) = Ctx_Id then
         return Target;
      end if;

      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
         declare
            U   : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
            Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
         begin
            if Rec.Kind = T_Rec.Kind
              and then Asis.Store.To_Lower (To_String (Rec.Full_Name)) = T_Name
            then
               return Asis.Store.Make_CU (Ctx_Id, U);
            end if;
         end;
      end loop;

      if (T_Rec.Kind = A_Nonexistent_Declaration or else T_Rec.Kind = A_Nonexistent_Body) then
         return Get_Or_Create_Nonexistent (Ctx_Id, To_String (T_Rec.Full_Name), T_Rec.Kind);
      end if;

      return Nil_Compilation_Unit;
   end Find_Equal_In_Context;

   function Last_Dot_Pos (S : String) return Natural is
   begin
      for I in reverse S'Range loop
         if S (I) = '.' then
            return I;
         end if;
      end loop;
      return 0;
   end Last_Dot_Pos;

   function Has_Dot (S : String) return Boolean is
   begin
      for I in S'Range loop
         if S (I) = '.' then
            return True;
         end if;
      end loop;
      return False;
   end Has_Dot;

   function Vec_To_CU_List
     (Ctx_Id : Context_Id;
      Vec    : Asis.Store.Unit_Vecs.Vector) return Asis.Compilation_Unit_List
   is
   begin
      if Asis.Store.Unit_Vecs.Is_Empty (Vec) then
         return Nil_Compilation_Unit_List;
      end if;
      declare
         Result : Asis.Compilation_Unit_List (1 .. List_Index (Asis.Store.Unit_Vecs.Length (Vec)));
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Vec)) loop
            Result (List_Index (I)) := Asis.Store.Make_CU (Ctx_Id, Asis.Store.Unit_Vecs.Element (Vec, I));
         end loop;
         return Result;
      end;
   end Vec_To_CU_List;

   procedure Append_Unique
     (Vec : in out Asis.Store.Unit_Vecs.Vector;
      U   : Unit_Id)
   is
   begin
      if U /= Nil_Unit_Id then
         Asis.Store.Unit_Vecs.Append_Unique (Vec, U);
      end if;
   end Append_Unique;

   function Decl_First_Name (N : Node_Id) return String is
      Rec : constant Asis.Store.Node_Rec := Asis.Store.Get_Node (N);
      DN  : Node_Id;
   begin
      if Asis.Store.List_Length (Rec.L1) = 0 then
         return "";
      end if;
      DN := Asis.Store.List_Item (Rec.L1, 1);
      if not Asis.Store.Node_Valid (DN) then
         return "";
      end if;
      return Asis.Store.Name_Text (Asis.Store.Get_Node (DN).Name);
   end Decl_First_Name;

   -- =========================================================================
   -- 10.1 .. 10.5 Classification & Enclosing Context / Container
   -- =========================================================================

   function Unit_Kind
     (Compilation_Unit : in Asis.Compilation_Unit) return Asis.Unit_Kinds
   is
      U : constant Unit_Id := Asis.Store.CU_Id (Compilation_Unit);
   begin
      if not Asis.Store.Unit_Valid (U) then
         return Not_A_Unit;
      end if;
      return Asis.Store.Get_Unit (U).Kind;
   end Unit_Kind;

   function Unit_Class
     (Compilation_Unit : in Asis.Compilation_Unit) return Asis.Unit_Classes
   is
      U : constant Unit_Id := Asis.Store.CU_Id (Compilation_Unit);
   begin
      if not Asis.Store.Unit_Valid (U) then
         return Not_A_Class;
      end if;
      return Asis.Store.Get_Unit (U).Class;
   end Unit_Class;

   function Unit_Origin
     (Compilation_Unit : in Asis.Compilation_Unit) return Asis.Unit_Origins
   is
      U : constant Unit_Id := Asis.Store.CU_Id (Compilation_Unit);
      K : Unit_Kinds;
   begin
      if not Asis.Store.Unit_Valid (U) then
         return Not_An_Origin;
      end if;
      K := Asis.Store.Get_Unit (U).Kind;
      if (K = Not_A_Unit or else K = An_Unknown_Unit or else K = A_Nonexistent_Declaration or else K = A_Nonexistent_Body) then
         return Not_An_Origin;
      end if;
      return Asis.Store.Get_Unit (U).Origin;
   end Unit_Origin;

   function Enclosing_Context
     (Compilation_Unit : in Asis.Compilation_Unit) return Asis.Context
   is
   begin
      if Is_Nil (Compilation_Unit) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Enclosing_Context", "Nil_Compilation_Unit");
      end if;

      return (Id => Asis.Store.CU_Ctx (Compilation_Unit));
   end Enclosing_Context;

   function Enclosing_Container
     (Compilation_Unit : in Asis.Compilation_Unit)
      return Asis.Ada_Environments.Containers.Container
   is
   begin
      if Is_Nil (Compilation_Unit) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Enclosing_Container", "Nil_Compilation_Unit");
      end if;

      declare
         Conts : constant Asis.Ada_Environments.Containers.Container_List :=
           Asis.Ada_Environments.Containers.Defining_Containers
             (Enclosing_Context (Compilation_Unit));
      begin
         return Conts (Conts'First);
      end;
   end Enclosing_Container;

   -- =========================================================================
   -- 10.6 .. 10.10 Context Queries
   -- =========================================================================

   function Library_Unit_Declaration
     (Name        : in Wide_String;
      The_Context : in Asis.Context) return Asis.Compilation_Unit
   is
      Ctx_Id : Context_Id;
      U      : Unit_Id;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Library_Unit_Declaration");
      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      U      := Asis.Store.Find_Unit (Ctx_Id, Asis.Store.From_Wide (Name), Want_Body => False);
      if U = Nil_Unit_Id then
         return Nil_Compilation_Unit;
      end if;
      return Asis.Store.Make_CU (Ctx_Id, U);
   end Library_Unit_Declaration;

   function Compilation_Unit_Body
     (Name        : in Wide_String;
      The_Context : in Asis.Context) return Asis.Compilation_Unit
   is
      Ctx_Id : Context_Id;
      U      : Unit_Id;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Compilation_Unit_Body");
      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      U      := Asis.Store.Find_Unit (Ctx_Id, Asis.Store.From_Wide (Name), Want_Body => True);
      if U = Nil_Unit_Id then
         return Nil_Compilation_Unit;
      end if;
      return Asis.Store.Make_CU (Ctx_Id, U);
   end Compilation_Unit_Body;

   function Library_Unit_Declarations
     (The_Context : in Asis.Context) return Asis.Compilation_Unit_List
   is
      Ctx_Id : Context_Id;
      Found  : Asis.Store.Unit_Vecs.Vector;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Library_Unit_Declarations");
      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      declare
         All_U : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
            declare
               U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
            begin
               if Asis.Store.Get_Unit (U).Kind in A_Procedure .. A_Generic_Package_Renaming then
                  Asis.Store.Unit_Vecs.Append (Found, U);
               end if;
            end;
         end loop;
      end;
      return Vec_To_CU_List (Ctx_Id, Found);
   end Library_Unit_Declarations;

   function Compilation_Unit_Bodies
     (The_Context : in Asis.Context) return Asis.Compilation_Unit_List
   is
      Ctx_Id : Context_Id;
      Found  : Asis.Store.Unit_Vecs.Vector;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Compilation_Unit_Bodies");
      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      declare
         All_U : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
            declare
               U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
            begin
               if Asis.Store.Get_Unit (U).Kind in A_Procedure_Body .. A_Protected_Body_Subunit then
                  Asis.Store.Unit_Vecs.Append (Found, U);
               end if;
            end;
         end loop;
      end;
      return Vec_To_CU_List (Ctx_Id, Found);
   end Compilation_Unit_Bodies;

   function Compilation_Units
     (The_Context : in Asis.Context) return Asis.Compilation_Unit_List
   is
      Ctx_Id : Context_Id;
      Found  : Asis.Store.Unit_Vecs.Vector;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Compilation_Units");
      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      declare
         All_U : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
            declare
               U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
               K : constant Unit_Kinds := Asis.Store.Get_Unit (U).Kind;
            begin
               if K in A_Procedure .. A_Protected_Body_Subunit or else K = An_Unknown_Unit then
                  Asis.Store.Unit_Vecs.Append (Found, U);
               end if;
            end;
         end loop;
      end;
      return Vec_To_CU_List (Ctx_Id, Found);
   end Compilation_Units;

   -- =========================================================================
   -- 10.11 Corresponding_Children
   -- =========================================================================

   function Corresponding_Children
     (Library_Unit : in Asis.Compilation_Unit) return Asis.Compilation_Unit_List
   is
   begin
      if Is_Nil (Library_Unit) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Children", "Nil_Compilation_Unit");
      end if;
      return Corresponding_Children (Library_Unit, Enclosing_Context (Library_Unit));
   end Corresponding_Children;

   function Corresponding_Children
     (Library_Unit : in Asis.Compilation_Unit;
      The_Context  : in Asis.Context) return Asis.Compilation_Unit_List
   is
      K      : constant Unit_Kinds := Unit_Kind (Library_Unit);
      Ctx_Id : Context_Id;
      P_Rec  : Asis.Store.Unit_Rec;
      Found  : Asis.Store.Unit_Vecs.Vector;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Corresponding_Children");
      if (K /= A_Package and then K /= A_Generic_Package and then K /= A_Package_Instance) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Children",
            "Expected A_Package, A_Generic_Package, or A_Package_Instance");
      end if;

      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      P_Rec  := Asis.Store.Get_Unit (Asis.Store.CU_Id (Library_Unit));

      declare
         Parent_Low : constant String := Asis.Store.To_Lower (To_String (P_Rec.Full_Name));
         Prefix     : constant String := Parent_Low & ".";
      begin
         if Asis.Store.CU_Ctx (Library_Unit) = Ctx_Id then
            for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (P_Rec.Children)) loop
               declare
                  C  : constant Unit_Id := Asis.Store.Unit_Vecs.Element (P_Rec.Children, I);
                  CK : constant Unit_Kinds := Asis.Store.Get_Unit (C).Kind;
               begin
                  if CK in A_Procedure .. A_Package_Body or else CK = An_Unknown_Unit then
                     Append_Unique (Found, C);
                  end if;
               end;
            end loop;
         end if;

         declare
            All_U : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
         begin
            for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
               declare
                  U    : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
                  Cand : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
               begin
                  if Cand.Kind in A_Procedure .. A_Package_Body or else Cand.Kind = An_Unknown_Unit then
                     declare
                        C_Low : constant String := Asis.Store.To_Lower (To_String (Cand.Full_Name));
                     begin
                        if Parent_Low = "standard" then
                           if C_Low'Length > 0
                             and then C_Low /= "standard"
                             and then not Has_Dot (C_Low)
                           then
                              Append_Unique (Found, U);
                           end if;
                        elsif C_Low'Length > Prefix'Length
                          and then C_Low (C_Low'First .. C_Low'First + Prefix'Length - 1) = Prefix
                        then
                           declare
                              Rest : constant String :=
                                C_Low (C_Low'First + Prefix'Length .. C_Low'Last);
                           begin
                              if not Has_Dot (Rest) then
                                 Append_Unique (Found, U);
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end;

      return Vec_To_CU_List (Ctx_Id, Found);
   end Corresponding_Children;

   -- =========================================================================
   -- 10.12 Corresponding_Parent_Declaration
   -- =========================================================================

   function Corresponding_Parent_Declaration
     (Library_Unit : in Asis.Compilation_Unit) return Asis.Compilation_Unit
   is
   begin
      if Is_Nil (Library_Unit) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Parent_Declaration", "Nil_Compilation_Unit");
      end if;
      return Corresponding_Parent_Declaration (Library_Unit, Enclosing_Context (Library_Unit));
   end Corresponding_Parent_Declaration;

   function Corresponding_Parent_Declaration
     (Library_Unit : in Asis.Compilation_Unit;
      The_Context  : in Asis.Context) return Asis.Compilation_Unit
   is
      K      : constant Unit_Kinds := Unit_Kind (Library_Unit);
      Ctx_Id : Context_Id;
      U_Rec  : Asis.Store.Unit_Rec;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Corresponding_Parent_Declaration");
      if K not in A_Procedure .. A_Package_Body then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Parent_Declaration",
            "Inappropriate Unit_Kind for Corresponding_Parent_Declaration");
      end if;

      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      U_Rec  := Asis.Store.Get_Unit (Asis.Store.CU_Id (Library_Unit));

      declare
         Full     : constant String := To_String (U_Rec.Full_Name);
         Full_Low : constant String := Asis.Store.To_Lower (Full);
         Dot      : constant Natural := Last_Dot_Pos (Full);
      begin
         if Full_Low = "standard" then
            return Nil_Compilation_Unit;
         end if;

         if Dot = 0 then
            declare
               Std_Id : constant Unit_Id :=
                 Asis.Store.Find_Unit (Ctx_Id, "Standard", Want_Body => False);
            begin
               if Std_Id /= Nil_Unit_Id then
                  return Asis.Store.Make_CU (Ctx_Id, Std_Id);
               elsif Asis.Store.CU_Ctx (Library_Unit) = Ctx_Id
                 and then U_Rec.Parent_Unit /= Nil_Unit_Id
               then
                  return Asis.Store.Make_CU (Ctx_Id, U_Rec.Parent_Unit);
               else
                  return Nil_Compilation_Unit;
               end if;
            end;
         else
            declare
               Parent_Name : constant String := Full (Full'First .. Dot - 1);
               P_Id        : constant Unit_Id :=
                 Asis.Store.Find_Unit (Ctx_Id, Parent_Name, Want_Body => False);
            begin
               if P_Id /= Nil_Unit_Id then
                  return Asis.Store.Make_CU (Ctx_Id, P_Id);
               elsif Asis.Store.CU_Ctx (Library_Unit) = Ctx_Id
                 and then U_Rec.Parent_Unit /= Nil_Unit_Id
                 and then Asis.Store.Unit_Valid (U_Rec.Parent_Unit)
               then
                  return Asis.Store.Make_CU (Ctx_Id, U_Rec.Parent_Unit);
               else
                  return Get_Or_Create_Nonexistent
                    (Ctx_Id, Parent_Name, A_Nonexistent_Declaration);
               end if;
            end;
         end if;
      end;
   end Corresponding_Parent_Declaration;

   -- =========================================================================
   -- 10.13 Corresponding_Declaration
   -- =========================================================================

   function Corresponding_Declaration
     (Library_Item : in Asis.Compilation_Unit) return Asis.Compilation_Unit
   is
   begin
      if Is_Nil (Library_Item) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Declaration", "Nil_Compilation_Unit");
      end if;
      return Corresponding_Declaration (Library_Item, Enclosing_Context (Library_Item));
   end Corresponding_Declaration;

   function Corresponding_Declaration
     (Library_Item : in Asis.Compilation_Unit;
      The_Context  : in Asis.Context) return Asis.Compilation_Unit
   is
      K      : constant Unit_Kinds := Unit_Kind (Library_Item);
      Ctx_Id : Context_Id;
      U_Rec  : Asis.Store.Unit_Rec;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Corresponding_Declaration");
      if (K = Not_A_Unit or else K = A_Configuration_Compilation) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Declaration",
            "Inappropriate Unit_Kind for Corresponding_Declaration");
      end if;

      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);

      if K not in A_Procedure_Body .. A_Package_Body then
         return Find_Equal_In_Context (Library_Item, Ctx_Id);
      end if;

      U_Rec := Asis.Store.Get_Unit (Asis.Store.CU_Id (Library_Item));

      if Asis.Store.CU_Ctx (Library_Item) = Ctx_Id
        and then U_Rec.Corresp_Decl /= Nil_Unit_Id
        and then Asis.Store.Unit_Valid (U_Rec.Corresp_Decl)
      then
         return Asis.Store.Make_CU (Ctx_Id, U_Rec.Corresp_Decl);
      end if;

      if U_Rec.Class = A_Public_Declaration_And_Body then
         return Nil_Compilation_Unit;
      end if;

      declare
         Decl_Id : constant Unit_Id :=
           Asis.Store.Find_Unit (Ctx_Id, To_String (U_Rec.Full_Name), Want_Body => False);
      begin
         if Decl_Id /= Nil_Unit_Id then
            return Asis.Store.Make_CU (Ctx_Id, Decl_Id);
         end if;
         return Nil_Compilation_Unit;
      end;
   end Corresponding_Declaration;

   -- =========================================================================
   -- 10.14 Corresponding_Body
   -- =========================================================================

   function Corresponding_Body
     (Library_Item : in Asis.Compilation_Unit) return Asis.Compilation_Unit
   is
   begin
      if Is_Nil (Library_Item) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Body", "Nil_Compilation_Unit");
      end if;
      return Corresponding_Body (Library_Item, Enclosing_Context (Library_Item));
   end Corresponding_Body;

   function Corresponding_Body
     (Library_Item : in Asis.Compilation_Unit;
      The_Context  : in Asis.Context) return Asis.Compilation_Unit
   is
      K      : constant Unit_Kinds := Unit_Kind (Library_Item);
      Ctx_Id : Context_Id;
      U_Rec  : Asis.Store.Unit_Rec;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Corresponding_Body");
      if (K = Not_A_Unit or else K = A_Configuration_Compilation) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Body",
            "Inappropriate Unit_Kind for Corresponding_Body");
      end if;

      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);

      if (K /= A_Procedure and then K /= A_Function and then K /= A_Package and then K /= A_Generic_Procedure and then K /= A_Generic_Function and then K /= A_Generic_Package)
      then
         return Find_Equal_In_Context (Library_Item, Ctx_Id);
      end if;

      U_Rec := Asis.Store.Get_Unit (Asis.Store.CU_Id (Library_Item));

      if Asis.Store.CU_Ctx (Library_Item) = Ctx_Id
        and then U_Rec.Corresp_Body /= Nil_Unit_Id
        and then Asis.Store.Unit_Valid (U_Rec.Corresp_Body)
      then
         return Asis.Store.Make_CU (Ctx_Id, U_Rec.Corresp_Body);
      end if;

      declare
         Body_Id : constant Unit_Id :=
           Asis.Store.Find_Unit (Ctx_Id, To_String (U_Rec.Full_Name), Want_Body => True);
      begin
         if Body_Id /= Nil_Unit_Id
           and then Asis.Store.Get_Unit (Body_Id).Kind in A_Library_Unit_Body
         then
            return Asis.Store.Make_CU (Ctx_Id, Body_Id);
         end if;

         if U_Rec.Is_Body_Req
           or else (U_Rec.Kind = A_Procedure or else U_Rec.Kind = A_Function or else U_Rec.Kind = A_Generic_Procedure or else U_Rec.Kind = A_Generic_Function)
         then
            return Get_Or_Create_Nonexistent
              (Ctx_Id, To_String (U_Rec.Full_Name), A_Nonexistent_Body);
         end if;

         return Nil_Compilation_Unit;
      end;
   end Corresponding_Body;

   -- =========================================================================
   -- 10.15 .. 10.23 Nil, Equality, Naming & Properties
   -- =========================================================================

   function Is_Nil (Right : in Asis.Compilation_Unit) return Boolean is
   begin
      return Asis.Store.CU_Id (Right) = Nil_Unit_Id;
   end Is_Nil;

   function Is_Nil (Right : in Asis.Compilation_Unit_List) return Boolean is
   begin
      return Right'Length = 0;
   end Is_Nil;

   function Is_Equal
     (Left  : in Asis.Compilation_Unit;
      Right : in Asis.Compilation_Unit) return Boolean
   is
   begin
      if Is_Nil (Left) and then Is_Nil (Right) then
         return True;
      end if;
      if Is_Nil (Left) or else Is_Nil (Right) then
         return False;
      end if;
      if Asis.Store.CU_Id (Left) = Asis.Store.CU_Id (Right) then
         return True;
      end if;

      declare
         L : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (Asis.Store.CU_Id (Left));
         R : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (Asis.Store.CU_Id (Right));
      begin
         if L.Kind /= R.Kind then
            return False;
         end if;
         if Asis.Store.To_Lower (To_String (L.Full_Name))
            /= Asis.Store.To_Lower (To_String (R.Full_Name))
         then
            return False;
         end if;
         if (L.Kind = A_Nonexistent_Declaration or else L.Kind = A_Nonexistent_Body) then
            return True;
         end if;
         return L.Class = R.Class;
      end;
   end Is_Equal;

   function Is_Identical
     (Left  : in Asis.Compilation_Unit;
      Right : in Asis.Compilation_Unit) return Boolean
   is
   begin
      if Is_Nil (Left) and then Is_Nil (Right) then
         return True;
      end if;
      if Is_Nil (Left) or else Is_Nil (Right) then
         return False;
      end if;
      if Asis.Store.CU_Ctx (Left) /= Asis.Store.CU_Ctx (Right) then
         return False;
      end if;
      if Asis.Store.CU_Id (Left) = Asis.Store.CU_Id (Right) then
         return True;
      end if;
      return Is_Equal (Left, Right);
   end Is_Identical;

   function Unit_Full_Name
     (Compilation_Unit : in Asis.Compilation_Unit) return Wide_String
   is
      K : constant Unit_Kinds := Unit_Kind (Compilation_Unit);
   begin
      if (K = Not_A_Unit or else K = A_Configuration_Compilation) then
         return "";
      end if;
      return Asis.Store.To_Wide
        (To_String (Asis.Store.Get_Unit (Asis.Store.CU_Id (Compilation_Unit)).Full_Name));
   end Unit_Full_Name;

   function Unique_Name
     (Compilation_Unit : in Asis.Compilation_Unit) return Wide_String
   is
   begin
      if Is_Nil (Compilation_Unit) then
         return "";
      end if;
      return Asis.Store.To_Wide
        (To_String (Asis.Store.Get_Unit (Asis.Store.CU_Id (Compilation_Unit)).Unique_Name));
   end Unique_Name;

   function Exists (Compilation_Unit : in Asis.Compilation_Unit) return Boolean is
      K : constant Unit_Kinds := Unit_Kind (Compilation_Unit);
   begin
      return K /= Not_A_Unit
        and then K /= A_Nonexistent_Declaration
        and then K /= A_Nonexistent_Body;
   end Exists;

   function Can_Be_Main_Program
     (Compilation_Unit : in Asis.Compilation_Unit) return Boolean
   is
   begin
      if not Exists (Compilation_Unit) then
         return False;
      end if;
      return Asis.Store.Get_Unit (Asis.Store.CU_Id (Compilation_Unit)).Can_Be_Main;
   end Can_Be_Main_Program;

   function Is_Body_Required
     (Compilation_Unit : in Asis.Compilation_Unit) return Boolean
   is
   begin
      if not Exists (Compilation_Unit) then
         return False;
      end if;
      declare
         U_Rec : constant Asis.Store.Unit_Rec :=
           Asis.Store.Get_Unit (Asis.Store.CU_Id (Compilation_Unit));
      begin
         if (U_Rec.Kind = A_Package or else U_Rec.Kind = A_Generic_Package) then
            return U_Rec.Is_Body_Req;
         end if;
         return False;
      end;
   end Is_Body_Required;

   -- =========================================================================
   -- 10.24 .. 10.31 Text, Object, Options & Attributes
   -- =========================================================================

   function Text_Name
     (Compilation_Unit : in Asis.Compilation_Unit) return Wide_String
   is
   begin
      if not Exists (Compilation_Unit) then
         return "";
      end if;
      return Asis.Store.To_Wide
        (To_String (Asis.Store.Get_Unit (Asis.Store.CU_Id (Compilation_Unit)).Source_File));
   end Text_Name;

   function Text_Form
     (Compilation_Unit : in Asis.Compilation_Unit) return Wide_String
   is
   begin
      if not Exists (Compilation_Unit) then
         return "";
      end if;
      return Asis.Store.To_Wide
        (To_String (Asis.Store.Get_Unit (Asis.Store.CU_Id (Compilation_Unit)).Text_Form));
   end Text_Form;

   function Object_Name
     (Compilation_Unit : in Asis.Compilation_Unit) return Wide_String
   is
   begin
      if not Exists (Compilation_Unit) then
         return "";
      end if;
      return Asis.Store.To_Wide
        (To_String (Asis.Store.Get_Unit (Asis.Store.CU_Id (Compilation_Unit)).Object_File));
   end Object_Name;

   function Object_Form
     (Compilation_Unit : in Asis.Compilation_Unit) return Wide_String
   is
      pragma Unreferenced (Compilation_Unit);
   begin
      return "";
   end Object_Form;

   function Compilation_Command_Line_Options
     (Compilation_Unit : in Asis.Compilation_Unit) return Wide_String
   is
      pragma Unreferenced (Compilation_Unit);
   begin
      return "";
   end Compilation_Command_Line_Options;

   function Has_Attribute
     (Compilation_Unit : in Asis.Compilation_Unit;
      Attribute        : in Wide_String) return Boolean
   is
      pragma Unreferenced (Compilation_Unit, Attribute);
   begin
      return False;
   end Has_Attribute;

   function Attribute_Value_Delimiter return Wide_String is
   begin
      return "";
   end Attribute_Value_Delimiter;

   function Attribute_Values
     (Compilation_Unit : in Asis.Compilation_Unit;
      Attribute        : in Wide_String) return Wide_String
   is
      pragma Unreferenced (Compilation_Unit, Attribute);
   begin
      return "";
   end Attribute_Values;

   -- =========================================================================
   -- 10.32 .. 10.33 Subunits & Corresponding_Subunit_Parent_Body
   -- =========================================================================

   function Subunits
     (Parent_Body : in Asis.Compilation_Unit) return Asis.Compilation_Unit_List
   is
   begin
      if Is_Nil (Parent_Body) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Subunits", "Nil_Compilation_Unit");
      end if;
      return Subunits (Parent_Body, Enclosing_Context (Parent_Body));
   end Subunits;

   function Subunits
     (Parent_Body : in Asis.Compilation_Unit;
      The_Context : in Asis.Context) return Asis.Compilation_Unit_List
   is
      Ctx_Id : Context_Id;
      P_Rec  : Asis.Store.Unit_Rec;
      Found  : Asis.Store.Unit_Vecs.Vector;

      procedure Collect_Body_Stubs (Decl_Node : Node_Id; Prefix : String) is
         Rec : Asis.Store.Node_Rec;

         procedure Scan_Decl_List (S : List_Slice; Scope_Prefix : String) is
         begin
            for I in 1 .. Asis.Store.List_Length (S) loop
               declare
                  Item : constant Node_Id := Asis.Store.List_Item (S, I);
                  IRec : constant Asis.Store.Node_Rec := Asis.Store.Get_Node (Item);
               begin
                  if IRec.Elem_Kind = A_Declaration then
                     if IRec.Decl_Kind in A_Procedure_Body_Stub .. A_Protected_Body_Stub then
                        declare
                           Stub_Name : constant String := Decl_First_Name (Item);
                        begin
                           if Stub_Name'Length > 0 then
                              declare
                                 Full_Sub : constant String := Scope_Prefix & "." & Stub_Name;
                                 Sub_Id   : constant Unit_Id :=
                                   Asis.Store.Find_Unit (Ctx_Id, Full_Sub, Want_Body => True);
                              begin
                                 if Sub_Id /= Nil_Unit_Id
                                   and then Asis.Store.Get_Unit (Sub_Id).Kind in A_Subunit
                                 then
                                    Append_Unique (Found, Sub_Id);
                                 else
                                    declare
                                       Nonex : constant Asis.Compilation_Unit :=
                                         Get_Or_Create_Nonexistent
                                           (Ctx_Id, Full_Sub, A_Nonexistent_Body);
                                    begin
                                       Append_Unique (Found, Asis.Store.CU_Id (Nonex));
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     elsif (IRec.Decl_Kind = A_Procedure_Body_Declaration or else IRec.Decl_Kind = A_Function_Body_Declaration or else IRec.Decl_Kind = A_Package_Body_Declaration or else IRec.Decl_Kind = A_Task_Body_Declaration or else IRec.Decl_Kind = A_Protected_Body_Declaration)
                     then
                        declare
                           Inner_Name : constant String := Decl_First_Name (Item);
                        begin
                           if Inner_Name'Length > 0 then
                              Collect_Body_Stubs (Item, Scope_Prefix & "." & Inner_Name);
                           end if;
                        end;
                     end if;
                  end if;
               end;
            end loop;
         end Scan_Decl_List;
      begin
         if not Asis.Store.Node_Valid (Decl_Node) then
            return;
         end if;
         Rec := Asis.Store.Get_Node (Decl_Node);
         if Rec.Elem_Kind /= A_Declaration then
            return;
         end if;
         case Rec.Decl_Kind is
            when A_Procedure_Body_Declaration | A_Function_Body_Declaration =>
               Scan_Decl_List (Rec.L3, Prefix);
            when A_Package_Body_Declaration
               | A_Task_Body_Declaration
               | A_Protected_Body_Declaration =>
               Scan_Decl_List (Rec.L2, Prefix);
            when others =>
               null;
         end case;
      end Collect_Body_Stubs;
   begin
      Ensure_Open_Context (The_Context, "Asis.Compilation_Units.Subunits");
      if Is_Nil (Parent_Body) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Subunits", "Nil_Compilation_Unit");
      end if;

      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      P_Rec  := Asis.Store.Get_Unit (Asis.Store.CU_Id (Parent_Body));

      if P_Rec.Kind not in A_Procedure_Body .. A_Protected_Body_Subunit then
         return Nil_Compilation_Unit_List;
      end if;

      declare
         P_Full     : constant String := To_String (P_Rec.Full_Name);
         P_Full_Low : constant String := Asis.Store.To_Lower (P_Full);
      begin
         if Asis.Store.CU_Ctx (Parent_Body) = Ctx_Id then
            for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (P_Rec.Subunits)) loop
               declare
                  S : constant Unit_Id := Asis.Store.Unit_Vecs.Element (P_Rec.Subunits, I);
               begin
                  if Asis.Store.Unit_Valid (S) then
                     Append_Unique (Found, S);
                  end if;
               end;
            end loop;
         end if;

         declare
            All_U : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
         begin
            for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
               declare
                  U    : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
                  Cand : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
               begin
                  if Cand.Kind in A_Subunit then
                     declare
                        Sep_Par : constant String :=
                          Asis.Store.To_Lower (To_String (Cand.Separate_Parent));
                     begin
                        if Sep_Par = P_Full_Low then
                           Append_Unique (Found, U);
                        elsif Sep_Par'Length = 0 then
                           declare
                              C_Full : constant String :=
                                Asis.Store.To_Lower (To_String (Cand.Full_Name));
                              Dot    : constant Natural := Last_Dot_Pos (C_Full);
                           begin
                              if Dot > 0 and then C_Full (C_Full'First .. Dot - 1) = P_Full_Low then
                                 Append_Unique (Found, U);
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;

         if P_Rec.Unit_Decl /= Nil_Node_Id then
            Collect_Body_Stubs (P_Rec.Unit_Decl, P_Full);
         end if;
      end;

      return Vec_To_CU_List (Ctx_Id, Found);
   end Subunits;

   function Corresponding_Subunit_Parent_Body
     (Subunit : in Asis.Compilation_Unit) return Asis.Compilation_Unit
   is
   begin
      if Is_Nil (Subunit) then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Subunit_Parent_Body", "Nil_Compilation_Unit");
      end if;
      return Corresponding_Subunit_Parent_Body (Subunit, Enclosing_Context (Subunit));
   end Corresponding_Subunit_Parent_Body;

   function Corresponding_Subunit_Parent_Body
     (Subunit     : in Asis.Compilation_Unit;
      The_Context : in Asis.Context) return Asis.Compilation_Unit
   is
      K      : constant Unit_Kinds := Unit_Kind (Subunit);
      Ctx_Id : Context_Id;
      S_Rec  : Asis.Store.Unit_Rec;
   begin
      Ensure_Open_Context
        (The_Context, "Asis.Compilation_Units.Corresponding_Subunit_Parent_Body");
      if K not in A_Subunit then
         Raise_Inappropriate_Unit
           ("Asis.Compilation_Units.Corresponding_Subunit_Parent_Body",
            "Expected a subunit Compilation_Unit");
      end if;

      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);
      S_Rec  := Asis.Store.Get_Unit (Asis.Store.CU_Id (Subunit));

      declare
         function Resolve_Parent_Name return String is
            Sep : constant String := To_String (S_Rec.Separate_Parent);
         begin
            if Sep'Length > 0 then
               return Sep;
            end if;
            declare
               Full : constant String := To_String (S_Rec.Full_Name);
               Dot  : constant Natural := Last_Dot_Pos (Full);
            begin
               if Dot > 0 then
                  return Full (Full'First .. Dot - 1);
               end if;
               return "";
            end;
         end Resolve_Parent_Name;

         Parent_Name : constant String := Resolve_Parent_Name;
         P_Id        : Unit_Id := Nil_Unit_Id;
      begin
         if Parent_Name'Length > 0 then
            P_Id := Asis.Store.Find_Unit (Ctx_Id, Parent_Name, Want_Body => True);
         end if;

         if P_Id /= Nil_Unit_Id then
            return Asis.Store.Make_CU (Ctx_Id, P_Id);
         elsif Asis.Store.CU_Ctx (Subunit) = Ctx_Id
           and then S_Rec.Parent_Unit /= Nil_Unit_Id
           and then Asis.Store.Unit_Valid (S_Rec.Parent_Unit)
         then
            return Asis.Store.Make_CU (Ctx_Id, S_Rec.Parent_Unit);
         elsif Parent_Name'Length > 0 then
            return Get_Or_Create_Nonexistent (Ctx_Id, Parent_Name, A_Nonexistent_Body);
         else
            return Nil_Compilation_Unit;
         end if;
      end;
   end Corresponding_Subunit_Parent_Body;

   -- =========================================================================
   -- 10.34 Debug_Image
   -- =========================================================================

   function Debug_Image
     (Compilation_Unit : in Asis.Compilation_Unit) return Wide_String
   is
      U : constant Unit_Id := Asis.Store.CU_Id (Compilation_Unit);
   begin
      if not Asis.Store.Unit_Valid (U) then
         return "Nil_Compilation_Unit";
      end if;
      declare
         Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
      begin
         return Asis.Store.To_Wide
           ("Compilation_Unit(Id=" & Unit_Id'Image (U)
            & ", Name=""" & To_String (Rec.Full_Name)
            & """, Kind=" & Unit_Kinds'Image (Rec.Kind)
            & ", Class=" & Unit_Classes'Image (Rec.Class)
            & ", Origin=" & Unit_Origins'Image (Rec.Origin) & ")");
      end;
   end Debug_Image;

end Asis.Compilation_Units;
