-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
-- Pass-6 regression test: Waves W5, W6, W7, W9.1 (aggregates, dynamic array concat,
-- rep-claused record copy, signed case/loop, private type elab order, formal (<>) -> Integer,
-- body-nested generic multi-instantiation, nested local generic captures, SS unwind, exc tags).

with Text_IO; use Text_IO;

procedure P6_Comp_Stmt_Gen is

   type Int_Vec is array (Integer range <>) of Integer;

   -- W5: Unaligned rep-claused record + OUT copy
   type Rep_Rec is record
      Flag : Boolean;
      Val  : Integer;
   end record;
   for Rep_Rec use record
      Flag at 0 range 0 .. 7;
      Val  at 1 range 0 .. 31;
   end record;

   -- W6.3 & W6.4: Signed i8 case & packed 8-bit loop
   type Tiny_S is range -5 .. 5;
   for Tiny_S'Size use 8;
   type Byte_U is range 0 .. 255;
   for Byte_U'Size use 8;

   -- W9.1: Deriving from generic formal discrete type (<>) instantiated with Integer
   generic
      type T is (<>);
   package Gen_Der_Dscrt is
      type D is new T;
      function Next_Val (X : D) return D;
   end Gen_Der_Dscrt;

   -- W7.1: Outer generic containing body-nested generic (multi-instantiation state isolation)
   generic
      Init_V : Integer;
   package Outer_Gen is
      function Read return Integer;
      procedure Add (Delta_V : Integer);
   end Outer_Gen;

   -- W7.4: Pragma inside generic formal part
   generic
      pragma List (Off);
      N : Integer;
   function Gen_Add_N (X : Integer) return Integer;

   -- W7.8: Local package named IO_Exceptions must NOT alias Standard IO_Exceptions
   package IO_Exceptions is
      Status_Error : exception;
   end IO_Exceptions;

   -- W6.1 & W6.6: Chained local renamed task entry + unconstrained record entry param
   type Msg_Rec (Len : Integer := 2) is record
      Buf : Int_Vec (1 .. Len) := (others => 0);
   end record;

   task Worker is
      entry Send (M : in out Msg_Rec);
      entry Stop;
   end Worker;

   -- W6.1: Chained local renamed task entry
   procedure Ren_1 (M : in out Msg_Rec) renames Worker.Send;
   procedure Ren_2 (M : in out Msg_Rec) renames Ren_1;

   -- Bodies (all after basic declarative items)
   function Dyn_Len (N : Integer) return Integer is
   begin
      return N;
   end Dyn_Len;

   package body Gen_Der_Dscrt is
      function Next_Val (X : D) return D is
      begin
         return D'Succ (X);
      end Next_Val;
   end Gen_Der_Dscrt;

   package body Outer_Gen is
      State : Integer := Init_V;
      generic
         Scale : Integer;
      package Inner_Gen is
         function Get return Integer;
         procedure Bump (K : Integer);
      end Inner_Gen;
      package body Inner_Gen is
         function Get return Integer is
         begin
            return State * Scale;
         end Get;
         procedure Bump (K : Integer) is
         begin
            State := State + K;
         end Bump;
      end Inner_Gen;
      package IG is new Inner_Gen (Scale => 10);
      function Read return Integer is
      begin
         return IG.Get;
      end Read;
      procedure Add (Delta_V : Integer) is
      begin
         IG.Bump (Delta_V);
      end Add;
   end Outer_Gen;

   function Gen_Add_N (X : Integer) return Integer is
   begin
      return X + N;
   end Gen_Add_N;

   task body Worker is
      Done : Boolean := False;
   begin
      while not Done loop
         select
            accept Send (M : in out Msg_Rec) do
               declare
                  procedure Touch is
                  begin
                     if M'Constrained then
                        M.Buf (1) := M.Buf (1) + 100;
                     else
                        M.Buf (1) := M.Buf (1) + 200;
                     end if;
                  end Touch;
               begin
                  Touch;
               end;
            end Send;
         or
            accept Stop do
               Done := True;
            end Stop;
         end select;
      end loop;
   end Worker;

   procedure Fill_Rep (R : out Rep_Rec) is
   begin
      R.Flag := True;
      R.Val := 123456;
   end Fill_Rep;

   -- W7.5: Secondary-stack unwind on unhandled exception from array-returning function
   function Make_Or_Boom (Fail : Boolean) return Int_Vec is
      Res : Int_Vec (1 .. 64) := (others => 7);
   begin
      if Fail then
         raise Constraint_Error;
      end if;
      return Res;
   end Make_Or_Boom;

   -- W7.2: Nested local generic package instantiations capturing enclosing local variables
   procedure Test_Nested_Local_Gens is
      Base_A : Integer := 10;
      Base_B : Integer := 20;
      generic
         Offset : Integer;
      package Local_G is
         function Eval return Integer;
      end Local_G;
      package body Local_G is
         generic
            Mult : Integer;
         package Inner_LG is
            function Compute return Integer;
         end Inner_LG;
         package body Inner_LG is
            function Compute return Integer is
            begin
               return (Base_A + Base_B + Offset) * Mult;
            end Compute;
         end Inner_LG;
         package I1 is new Inner_LG (2);
         package I2 is new Inner_LG (3);
         function Eval return Integer is
         begin
            return I1.Compute + I2.Compute;
         end Eval;
      end Local_G;
      package LG1 is new Local_G (1);
      package LG2 is new Local_G (5);
   begin
      -- LG1: (31)*2 + (31)*3 = 155; LG2: (35)*2 + (35)*3 = 175
      if LG1.Eval /= 155 or else LG2.Eval /= 175 then
         Put_Line ("FAIL: nested local generic capture");
         raise Program_Error;
      end if;
   end Test_Nested_Local_Gens;

   package Int_Der is new Gen_Der_Dscrt (Integer);
   package O1 is new Outer_Gen (Init_V => 3);
   package O2 is new Outer_Gen (Init_V => 7);
   function Plus_Five is new Gen_Add_N (N => 5);

begin
   declare
      subtype Dyn_Vec is Int_Vec (1 .. Dyn_Len (3));
      type Vec_Arr is array (Integer range <>) of Dyn_Vec;

      -- W6.2: Private type completed by type depending on private-part object
      package Priv_Order is
         type Handle is private;
         function Get_Len (H : Handle) return Integer;
      private
         Priv_Bound : Integer := Dyn_Len (4);
         type Handle is record
            Data : Int_Vec (1 .. Priv_Bound) := (others => 9);
         end record;
      end Priv_Order;

      VA1          : Vec_Arr (1 .. 1) := (1 => (1, 2, 3));
      VA2          : Vec_Arr (1 .. 1) := (1 => (4, 5, 6));
      VAC          : Vec_Arr (1 .. 2) := VA1 & VA2;
      RR           : Rep_Rec;
      PH           : Priv_Order.Handle;
      Case_Hit     : Integer := 0;
      Loop_Sum     : Integer := 0;
      M_Con        : Msg_Rec (Len => 2) := (Len => 2, Buf => (1 => 5, 2 => 6));
      M_Unc        : Msg_Rec := (Len => 2, Buf => (1 => 5, 2 => 6));
      Caught_Local : Boolean := False;

      package body Priv_Order is
         function Get_Len (H : Handle) return Integer is
         begin
            return H.Data'Length;
         end Get_Len;
      end Priv_Order;
   begin
      -- 1. Concat deep-copy check (mutating VA1 must NOT mutate VAC)
      VA1 (1) (1) := 999;
      if VAC (1) (1) /= 1 or else VAC (2) (3) /= 6 then
         Put_Line ("FAIL: concat shallow copy");
         Worker.Stop;
         return;
      end if;

      -- 2. Unaligned rep-claused record OUT copy
      Fill_Rep (RR);
      if not RR.Flag or else RR.Val /= 123456 then
         Put_Line ("FAIL: rep record OUT");
         Worker.Stop;
         return;
      end if;

      -- 3. Signed i8 case & 8-bit full-range for loop
      for S in Tiny_S loop
         case S is
            when -5 .. -1 => Case_Hit := Case_Hit + 1;
            when 0        => Case_Hit := Case_Hit + 10;
            when 1 .. 5   => Case_Hit := Case_Hit + 100;
         end case;
      end loop;
      if Case_Hit /= 515 then
         Put_Line ("FAIL: signed case");
         Worker.Stop;
         return;
      end if;
      for B in Byte_U loop
         Loop_Sum := Loop_Sum + Integer (B);
      end loop;
      if Loop_Sum /= 32640 then
         Put_Line ("FAIL: Byte_U full-range loop");
         Worker.Stop;
         return;
      end if;

      -- 4. Private type deferred elaboration
      if Priv_Order.Get_Len (PH) /= 4 then
         Put_Line ("FAIL: Priv_Order");
         Worker.Stop;
         return;
      end if;

      -- 5. Generic formal (<>) derived & instantiated with Integer
      if Integer (Int_Der.Next_Val (Int_Der.D (41))) /= 42
        or else Int_Der."/=" (Int_Der.Next_Val (Int_Der.D (41)), Int_Der.D (42))
      then
         Put_Line ("FAIL: Gen_Der_Dscrt(Integer)");
         Worker.Stop;
         return;
      end if;

      -- 6. Multi-instantiation of body-nested generic
      O1.Add (2); -- 5 * 10 = 50
      O2.Add (1); -- 8 * 10 = 80
      if O1.Read /= 50 or else O2.Read /= 80 then
         Put_Line ("FAIL: body-nested generic isolation");
         Worker.Stop;
         return;
      end if;

      -- 7. Pragma in generic formal part
      if Plus_Five (37) /= 42 then
         Put_Line ("FAIL: Gen_Add_N");
         Worker.Stop;
         return;
      end if;

      -- 8. Nested local generics
      Test_Nested_Local_Gens;

      -- 9. Secondary stack unwind loop
      for I in 1 .. 200 loop
         begin
            declare
               Tmp : constant Int_Vec := Make_Or_Boom (Fail => True);
            begin
               if Tmp'Length = 0 then null; end if;
            end;
         exception
            when Constraint_Error =>
               null;
         end;
      end loop;

      -- 10. Local IO_Exceptions.Status_Error must NOT match Text_IO.Status_Error
      begin
         raise IO_Exceptions.Status_Error;
      exception
         when Text_IO.Status_Error =>
            Put_Line ("FAIL: local IO_Exceptions aliased Text_IO.Status_Error");
            Worker.Stop;
            return;
         when IO_Exceptions.Status_Error =>
            Caught_Local := True;
      end;
      if not Caught_Local then
         Put_Line ("FAIL: local IO_Exceptions not caught");
         Worker.Stop;
         return;
      end if;

      -- 11. Chained local renamed entry + captured unconstrained-record 'Constrained in accept
      Ren_2 (M_Con);
      Ren_2 (M_Unc);
      Worker.Stop;
      if M_Con.Buf (1) /= 105 or else M_Unc.Buf (1) /= 205 then
         Put_Line ("FAIL: accept Constrained / chained renamed entry");
         return;
      end if;
   end;

   Put_Line ("P6_COMP_STMT_GEN_OK");
end P6_Comp_Stmt_Gen;
