with Text_IO; use Text_IO;
with Calendar;

procedure Refactor_Pass2_Regressions is

   procedure Fail (Msg : String) is
   begin
      Put_Line ("FAIL: " & Msg);
      raise Program_Error;
   end Fail;

   -- 1. Unsigned narrowing U32 -> U8 range check & null-slice 'Range on U8
   procedure Test_Unsigned_And_Null_Slice is
      type U8 is range 0 .. 255;
      type U32 is range 0 .. 2_000_000_000;
      type U8_Arr is array (U8 range <>) of Integer;

      function Id32 (X : U32) return U32;
      function Id8 (X : U8) return U8;

      X   : U32 := 0;
      Y   : U8  := 0;
      Hit : Boolean := False;
      A   : U8_Arr (0 .. 10) := (others => 7);
      Cnt : Integer := 0;

      function Id32 (X : U32) return U32 is
      begin
         return X;
      end Id32;

      function Id8 (X : U8) return U8 is
      begin
         return X;
      end Id8;
   begin
      X := Id32 (300);
      Y := U8 (Id32 (255));
      if Y /= 255 then
         Fail ("U32(255)->U8");
      end if;

      begin
         Y := U8 (X);
         Fail ("U32(300)->U8 should raise Constraint_Error");
      exception
         when Constraint_Error =>
            Hit := True;
      end;
      if not Hit then
         Fail ("U32(300)->U8 flag");
      end if;

      -- Null slice on U8 index type (2 .. 1) and (0 .. 0) vs (1 .. 0)
      for I in A (Id8 (2) .. Id8 (1))'Range loop
         Cnt := Cnt + 1;
         if I = 0 then
            Cnt := Cnt + 10;
         end if;
      end loop;
      if Cnt /= 0 then
         Fail ("null slice U8 'Range iterated");
      end if;
      if A (Id8 (2) .. Id8 (1))'Length /= 0 then
         Fail ("null slice U8 'Length /= 0");
      end if;
      if A (Id8 (2) .. Id8 (1))'First /= 2 or else A (Id8 (2) .. Id8 (1))'Last /= 1 then
         Fail ("null slice U8 'First/'Last");
      end if;
      if A (Id8 (1) .. Id8 (0))'Length /= 0 then
         Fail ("null slice U8 (1..0) 'Length /= 0");
      end if;
   end Test_Unsigned_And_Null_Slice;

   -- 2. Based-float DATA_ERROR validation & Fixed_IO.Get rounding/overflow
   procedure Test_Float_And_Fixed_IO is
      type Fx is delta 0.25 range -4.0 .. 4.0;
      package Flt_IO is new Text_IO.Float_IO (Float);
      package Fx_IO is new Text_IO.Fixed_IO (Fx);

      F    : Float := 0.0;
      X    : Fx := 0.0;
      Last : Positive := 1;
      Hit  : Boolean;
   begin
      Flt_IO.Get ("16#1.8#", F, Last);
      if F /= 1.5 or else Last /= 7 then
         Fail ("based float valid 16#1.8#");
      end if;

      Hit := False;
      begin
         Flt_IO.Get ("8#9.0#", F, Last);
         Fail ("based float 8#9.0# should raise Data_Error");
      exception
         when Text_IO.Data_Error =>
            Hit := True;
      end;
      if not Hit then
         Fail ("based float 8#9.0# flag");
      end if;

      Hit := False;
      begin
         Flt_IO.Get ("10#1.A#", F, Last);
         Fail ("based float 10#1.A# should raise Data_Error");
      exception
         when Text_IO.Data_Error =>
            Hit := True;
      end;
      if not Hit then
         Fail ("based float 10#1.A# flag");
      end if;

      Hit := False;
      begin
         Flt_IO.Get ("17#1.0#", F, Last);
         Fail ("based float 17#1.0# should raise Data_Error");
      exception
         when Text_IO.Data_Error =>
            Hit := True;
      end;
      if not Hit then
         Fail ("based float 17#1.0# flag");
      end if;

      -- Fixed_IO.Get rounding & overflow -> DATA_ERROR
      Fx_IO.Get ("1.375", X, Last);
      if X /= 1.5 then
         Fail ("Fixed_IO.Get 1.375 rounding");
      end if;
      Fx_IO.Get ("-1.375", X, Last);
      if X /= -1.5 then
         Fail ("Fixed_IO.Get -1.375 rounding");
      end if;

      Hit := False;
      begin
         Fx_IO.Get ("1.0E30", X, Last);
         Fail ("Fixed_IO.Get 1.0E30 should raise Data_Error");
      exception
         when Text_IO.Data_Error =>
            Hit := True;
      end;
      if not Hit then
         Fail ("Fixed_IO.Get 1.0E30 flag");
      end if;

      Hit := False;
      begin
         Fx_IO.Get ("5.0", X, Last);
         Fail ("Fixed_IO.Get 5.0 out-of-range should raise Data_Error");
      exception
         when Text_IO.Data_Error =>
            Hit := True;
      end;
      if not Hit then
         Fail ("Fixed_IO.Get 5.0 flag");
      end if;
   end Test_Float_And_Fixed_IO;

   -- 3. Generic package spec with PRAGMA (Map_Decl_List_Ids) + dynamic array in loop (Has_Dyn)
   procedure Test_Generics_Pragma_And_Dyn is
      generic
         N : Positive;
      package Dyn_Gen is
         pragma List (On);
         Val : Integer := N * 3;
         pragma Page;
         function Compute return Integer;
      end Dyn_Gen;

      Acc : Integer := 0;

      package body Dyn_Gen is
         Arr : array (1 .. N) of Integer := (others => 2);
         function Compute return Integer is
            S : Integer := Val;
         begin
            for I in Arr'Range loop
               S := S + Arr (I);
            end loop;
            return S;
         end Compute;
      end Dyn_Gen;
   begin
      for K in 1 .. 50 loop
         declare
            package Inst is new Dyn_Gen (N => K);
         begin
            Acc := Acc + Inst.Compute;
         end;
      end loop;
      -- Sum_{k=1..50} (3k + 2k) = 5 * 50 * 51 / 2 = 6375
      if Acc /= 6375 then
         Fail ("Dyn_Gen loop sum mismatch");
      end if;
   end Test_Generics_Pragma_And_Dyn;

   -- 4. Local generic elaboration check across nested subprogram (captured local gen elab flag)
   procedure Test_Captured_Gen_Elab is
      generic
         X : Integer;
      function Add_One return Integer;

      function Try_Inst return Integer;
      function Premature return Integer;

      Hit   : Boolean := False;
      Dummy : Integer := 0;

      -- Trigger premature instantiation BEFORE Add_One body is elaborated!
      package Elab_Trigger is
      end Elab_Trigger;

      function Try_Inst return Integer is
         function F is new Add_One (X => 41);
      begin
         return F;
      end Try_Inst;

      function Premature return Integer is
      begin
         return Try_Inst;
      exception
         when Program_Error =>
            Hit := True;
            return -1;
      end Premature;

      package body Elab_Trigger is
      begin
         Dummy := Premature;
      end Elab_Trigger;

      function Add_One return Integer is
      begin
         return X + 1;
      end Add_One;
   begin
      if not Hit or else Dummy /= -1 then
         Fail ("premature local generic inst via nested subp did not raise Program_Error");
      end if;
      if Try_Inst /= 42 then
         Fail ("post-elab local generic inst via nested subp failed");
      end if;
   end Test_Captured_Gen_Elab;

   -- 5. Unified 1D Boolean array NOT / AND / OR / XOR & derived record discriminant check
   procedure Test_Bool_Arr_And_Derived_Rec is
      type Bits is array (Positive range <>) of Boolean;
      A : Bits (1 .. 4) := (True, False, True, False);
      B : Bits (11 .. 14) := (True, True, False, False);
      C : Bits (1 .. 4);
      N1 : Bits (5 .. 4);
      Hit : Boolean := False;

      type Base_Rec (D : Integer := 1) is record
         case D is
            when 1 =>
               V1 : Integer := 10;
            when others =>
               V2 : Integer := 20;
         end case;
      end record;
      type Der_Rec is new Base_Rec;

      R1 : Der_Rec (1);
      R2 : Der_Rec (2);
      RU : Der_Rec;

      function Arr_Len (X : Bits) return Natural is
      begin
         return X'Length;
      end Arr_Len;
   begin
      C := not A;
      if C /= (False, True, False, True) or else C'First /= 1 then
         Fail ("bool array NOT");
      end if;
      C := A and B;
      if C /= (True, False, False, False) then
         Fail ("bool array AND");
      end if;
      C := A or B;
      if C /= (True, True, True, False) then
         Fail ("bool array OR");
      end if;
      C := A xor B;
      if C /= (False, True, True, False) then
         Fail ("bool array XOR");
      end if;
      if Arr_Len (not N1) /= 0 or else Arr_Len (N1 and N1) /= 0 then
         Fail ("null bool array logic op");
      end if;

      begin
         C := A and B (11 .. 13);
         Fail ("mismatched bool array AND should raise Constraint_Error");
      exception
         when Constraint_Error =>
            Hit := True;
      end;
      if not Hit then
         Fail ("mismatched bool array flag");
      end if;

      RU := R2;
      if RU.D /= 2 or else RU.V2 /= 20 then
         Fail ("unconstrained derived rec assign");
      end if;

      Hit := False;
      begin
         R1 := R2;
         Fail ("constrained derived rec disc mismatch should raise Constraint_Error");
      exception
         when Constraint_Error =>
            Hit := True;
      end;
      if not Hit then
         Fail ("derived rec disc mismatch flag");
      end if;
   end Test_Bool_Arr_And_Derived_Rec;

   -- 6. Calendar.Time_Of basic sanity
   procedure Test_Calendar is
      T : Calendar.Time := Calendar.Time_Of (Year => 2026, Month => 6, Day => 15, Seconds => 12.5);
   begin
      if Calendar.Year (T) /= 2026 or else Calendar.Month (T) /= 6 or else Calendar.Day (T) /= 15 then
         Fail ("Calendar.Time_Of roundtrip");
      end if;
   end Test_Calendar;

begin
   Test_Unsigned_And_Null_Slice;
   Test_Float_And_Fixed_IO;
   Test_Generics_Pragma_And_Dyn;
   Test_Captured_Gen_Elab;
   Test_Bool_Arr_And_Derived_Rec;
   Test_Calendar;
   Put_Line ("PASS: 33_refactor_pass2_regressions");
end Refactor_Pass2_Regressions;
