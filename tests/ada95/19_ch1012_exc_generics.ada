with Ada.Text_IO;        use Ada.Text_IO;
with Ada.Exceptions;     use Ada.Exceptions;
with Ada.IO_Exceptions;
with Ada.Strings.Fixed;

procedure Test_19_Ch1012_Exc_Generics is
   -- 1 & 2. Multi-identifier exceptions
   E1, E2 : exception;

   -- 6. Generic formal in (with default) and in out objects
   generic
      Factor : in Integer := 10;
      Target : in out Integer;
   procedure Scale_Add (Delta_V : Integer);

   procedure Scale_Add (Delta_V : Integer) is
   begin
      Target := Target + Delta_V * Factor;
   end Scale_Add;

   -- 7. Parameterless generic function instantiation
   generic
      type Discrete_T is (<>);
   function First_Pos return Integer;

   function First_Pos return Integer is
   begin
      return Discrete_T'Pos (Discrete_T'First);
   end First_Pos;

   function Bool_First is new First_Pos (Boolean);

   -- 8. Formal derived type resolving inherited & overridden primitives
   package Base_P is
      type Root is tagged record
         V : Integer := 1;
      end record;
      function Inherited_Fn (X : Root) return Integer;
      function Overridden_Fn (X : Root) return Integer;

      type Derived is new Root with record
         Extra : Integer := 2;
      end record;
      function Overridden_Fn (X : Derived) return Integer;
   end Base_P;

   package body Base_P is
      function Inherited_Fn (X : Root) return Integer is
      begin
         return X.V + 100;
      end Inherited_Fn;

      function Overridden_Fn (X : Root) return Integer is
      begin
         return X.V * 2;
      end Overridden_Fn;

      function Overridden_Fn (X : Derived) return Integer is
      begin
         return X.V * 10 + X.Extra;
      end Overridden_Fn;
   end Base_P;

   generic
      type T is new Base_P.Root with private;
   function Eval_Derived (Item : T) return Integer;

   function Eval_Derived (Item : T) return Integer is
   begin
      return Inherited_Fn (Item) + Overridden_Fn (Item);
   end Eval_Derived;

   function Eval_D is new Eval_Derived (Base_P.Derived);

   -- 9. Formal packages: (<>) with box default "+" on H.Elem, and (Elem => Integer)
   generic
      type Elem is private;
      with function "+" (L, R : Elem) return Elem is <>;
   package Holder is
      function Double (X : Elem) return Elem;
   end Holder;

   package body Holder is
      function Double (X : Elem) return Elem is
      begin
         return X + X;
      end Double;
   end Holder;

   package Int_Holder is new Holder (Elem => Integer);

   generic
      with package H is new Holder (<>);
   package Box_User is
      function Quad (X : H.Elem) return H.Elem;
   end Box_User;

   package body Box_User is
      function Quad (X : H.Elem) return H.Elem is
      begin
         return H.Double (H.Double (X));
      end Quad;
   end Box_User;

   generic
      with package H is new Holder (Elem => Integer);
   package Fixed_User is
      function Plus_One (X : Integer) return Integer;
   end Fixed_User;

   package body Fixed_User is
      function Plus_One (X : Integer) return Integer is
      begin
         return H.Double (X) + 1;
      end Plus_One;
   end Fixed_User;

   package BU is new Box_User (Int_Holder);
   package FU is new Fixed_User (Int_Holder);

   -- 10. Formal pool-specific access type accepting access all actual
   generic
      type Ptr is access Integer;
   function Read_Ptr (P : Ptr) return Integer;

   function Read_Ptr (P : Ptr) return Integer is
   begin
      return P.all;
   end Read_Ptr;

   type Gen_Int_Ptr is access all Integer;
   function Read_Gen is new Read_Ptr (Gen_Int_Ptr);

   -- 11. Formal subprogram default operator symbol ("-" and Standard."+")
   generic
      with function Op1 (A, B : Integer) return Integer is "-";
      with function Op2 (A, B : Integer) return Integer is Standard."+";
   function Apply_Ops (A, B : Integer) return Integer;

   function Apply_Ops (A, B : Integer) return Integer is
   begin
      return Op1 (A, B) * 100 + Op2 (A, B);
   end Apply_Ops;

   function Default_Ops is new Apply_Ops;

   -- 12. Record with default discriminants passed to 'type T is private;'
   type Mut_Rec (D : Integer := 5) is record
      Val : Integer := 99;
   end record;

   generic
      type T is private;
   procedure Swap_Priv (A, B : in out T);

   procedure Swap_Priv (A, B : in out T) is
      Tmp : T := A;
   begin
      A := B;
      B := Tmp;
   end Swap_Priv;

   procedure Swap_Mut is new Swap_Priv (Mut_Rec);

   -- 13. Nested generic inside generic
   generic
      Base_Offset : Integer;
   package Outer_Gen is
      generic
         Scale : Integer;
      package Inner_Gen is
         function Compute (X : Integer) return Integer;
      end Inner_Gen;
   end Outer_Gen;

   package body Outer_Gen is
      package body Inner_Gen is
         function Compute (X : Integer) return Integer is
         begin
            return Base_Offset + X * Scale;
         end Compute;
      end Inner_Gen;
   end Outer_Gen;

   package OG is new Outer_Gen (Base_Offset => 100);
   package IG is new OG.Inner_Gen (Scale => 3);

   -- Local variables
   Acc_Obj : Integer := 5;
   procedure Add_Def is new Scale_Add (Target => Acc_Obj);
   procedure Add_3   is new Scale_Add (Factor => 3, Target => Acc_Obj);

   Aliased_V : aliased Integer := 73;
   GP        : Gen_Int_Ptr := Aliased_V'Access;

   M1 : Mut_Rec := (D => 1, Val => 10);
   M2 : Mut_Rec := (D => 2, Val => 20);
begin
   -- 1. Nested exception handler raising/catching E2 then bare raise; still propagating E1
   declare
      Propagated_E1 : Boolean := False;
      Inner_E2      : Boolean := False;
   begin
      begin
         begin
            raise E1;
         exception
            when E1 =>
               begin
                  raise E2;
               exception
                  when E2 =>
                     Inner_E2 := True;
               end;
               raise; -- must reraise E1, NOT E2!
         end;
      exception
         when E1 =>
            Propagated_E1 := True;
         when E2 =>
            Propagated_E1 := False;
      end;
      Put_Line ("NESTED_RERAISE=" & Boolean'Image (Inner_E2) & ","
                & Boolean'Image (Propagated_E1));
   end;

   -- 2. Multi-identifier exceptions: distinct 'Identity and distinct handlers
   declare
      Hit_E1 : Boolean := False;
      Hit_E2 : Boolean := False;
   begin
      Put_Line ("EXC_ID_DIFF=" & Boolean'Image (E1'Identity /= E2'Identity));
      begin
         raise E1;
      exception
         when E1 => Hit_E1 := True;
         when E2 => Hit_E1 := False;
      end;
      begin
         raise E2;
      exception
         when E1 => Hit_E2 := False;
         when E2 => Hit_E2 := True;
      end;
      Put_Line ("MULTI_EXC_HANDLERS=" & Boolean'Image (Hit_E1) & "," & Boolean'Image (Hit_E2));
   end;

   -- 3. Reraise_Occurrence(Null_Occurrence), Null_Id/Null_Occurrence CE, Exception_Information
   declare
      Null_Reraise_OK : Boolean := False;
      Null_Name_CE    : Boolean := False;
      Null_Msg_CE     : Boolean := False;
      Null_Info_CE    : Boolean := False;
      Has_Secret      : Boolean := False;
   begin
      Reraise_Occurrence (Null_Occurrence);
      Null_Reraise_OK := True;

      begin
         declare
            S : constant String := Exception_Name (Null_Id);
         begin
            Null_Name_CE := S'Length < 0;
         end;
      exception
         when Constraint_Error =>
            Null_Name_CE := True;
      end;

      begin
         declare
            S : constant String := Exception_Message (Null_Occurrence);
         begin
            Null_Msg_CE := S'Length < 0;
         end;
      exception
         when Constraint_Error =>
            Null_Msg_CE := True;
      end;

      begin
         declare
            S : constant String := Exception_Information (Null_Occurrence);
         begin
            Null_Info_CE := S'Length < 0;
         end;
      exception
         when Constraint_Error =>
            Null_Info_CE := True;
      end;

      begin
         Raise_Exception (E1'Identity, "secret_detail");
      exception
         when Occ : E1 =>
            Has_Secret := Ada.Strings.Fixed.Index (Exception_Information (Occ), "secret_detail") > 0;
      end;

      Put_Line ("EXC_OPS=" & Boolean'Image (Null_Reraise_OK) & ","
                & Boolean'Image (Null_Name_CE) & ","
                & Boolean'Image (Null_Msg_CE) & ","
                & Boolean'Image (Null_Info_CE) & ","
                & Boolean'Image (Has_Secret));
   end;

   -- 4. Qualified Ada.IO_Exceptions.Data_Error'Identity
   declare
      Match_Id : Boolean := False;
   begin
      begin
         raise Ada.IO_Exceptions.Data_Error;
      exception
         when Occ : others =>
            Match_Id := Exception_Identity (Occ) = Ada.IO_Exceptions.Data_Error'Identity;
      end;
      Put_Line ("IO_EXC_ID=" & Boolean'Image (Match_Id));
   end;

   -- 5. Local Access-Before-Elaboration raising Program_Error
   declare
      ABE_PE : Boolean := False;
   begin
      begin
         declare
            function Not_Yet return Integer;
            X : Integer := Not_Yet;
            function Not_Yet return Integer is
            begin
               return 42;
            end Not_Yet;
         begin
            Put_Line ("ABE_FAIL=" & Integer'Image (X));
         end;
      exception
         when Program_Error =>
            ABE_PE := True;
      end;
      Put_Line ("ABE_PE=" & Boolean'Image (ABE_PE));
   end;

   -- 6. Generic formal in (default) and in out objects
   Add_Def (2);  -- 5 + 2*10 = 25
   Add_3 (4);    -- 25 + 4*3 = 37
   Put_Line ("GEN_OBJ=" & Integer'Image (Acc_Obj));

   -- 7. Parameterless generic function instantiation
   Put_Line ("GEN_PARAM=" & Integer'Image (Bool_First));

   -- 8. Formal derived type
   Put_Line ("GEN_DERIVED=" & Integer'Image (Eval_D ((V => 4, Extra => 9))));

   -- 9. Formal packages
   Put_Line ("GEN_FPKG=" & Integer'Image (BU.Quad (6)) & "," & Integer'Image (FU.Plus_One (10)));

   -- 10. Formal pool-specific access accepting access all actual
   Put_Line ("GEN_ACC=" & Integer'Image (Read_Gen (GP)));

   -- 11. Formal subprogram default operator symbol
   Put_Line ("GEN_OP_DEF=" & Integer'Image (Default_Ops (10, 3)));

   -- 12. Record with default discriminants passed to 'type T is private;'
   Swap_Mut (M1, M2);
   Put_Line ("GEN_PRIV_DISC=" & Integer'Image (M1.D) & "," & Integer'Image (M1.Val)
             & "," & Integer'Image (M2.D) & "," & Integer'Image (M2.Val));

   -- 13. Nested generic inside generic
   Put_Line ("GEN_NESTED=" & Integer'Image (IG.Compute (7)));
end Test_19_Ch1012_Exc_Generics;
