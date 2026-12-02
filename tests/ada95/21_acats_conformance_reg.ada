-- Regression test covering ISO/IEC 8652:1995 conformance fixes from ACATS 2.6K:
--   1. Wide_Character'Wide_Image / 'Wide_Value (control names, FFFE/FFFF, >255 literals)
--   2. View conversion to indefinite derived child is constrained (RM 4.6(54/1))
--   3. Unchecked_Conversion between Float and packed Boolean array + signed bit-packed int
--   4. Record rep clause with inline constrained String component & bitfield discriminant
--   5. Annex A Wide_Fixed / Wide_Bounded / Wide_Unbounded / Wide_Maps & Stream_IO
--   6. Text_IO bounded line length, Look_Ahead, Col/Line, and Status_Error
--   7. Generic formal 'in' constant & dynamic subtype bounds in component

with Ada.Text_IO;
with Ada.Streams;
with Ada.Streams.Stream_IO;
with Ada.Strings;
with Ada.Strings.Wide_Fixed;
with Ada.Strings.Wide_Bounded;
with Ada.Strings.Wide_Unbounded;
with Ada.Strings.Wide_Maps;
with Ada.Unchecked_Conversion;

procedure Test_21_Acats_Conformance_Reg is
   use Ada.Text_IO;

   -- 2. View conversion to indefinite derived subtype (RM 4.6(54/1))
   subtype Small_Idx is Positive range 1 .. 10;
   type Def_Parent (D1 : Small_Idx := 6) is record
      F : String (1 .. D1) := (others => 'a');
   end record;
   type Indef_Child (D2 : Small_Idx) is new Def_Parent (D1 => D2);

   procedure Mutate_Child (X : in out Indef_Child; Raised_CE : out Boolean) is
      C : Character renames X.F (3);
   begin
      Raised_CE := False;
      X := (1, "z");
      if C /= 'a' then
         Put_Line ("VIEW_CONV_BAD_C");
      end if;
   exception
      when Constraint_Error =>
         Raised_CE := True;
   end Mutate_Child;

   -- 3. Unchecked_Conversion Float <-> packed Boolean array & signed bits
   type Bool_Bits is array (1 .. Float'Size) of Boolean;
   pragma Pack (Bool_Bits);
   function Flt_To_Bits is new Ada.Unchecked_Conversion (Float, Bool_Bits);
   function Bits_To_Flt is new Ada.Unchecked_Conversion (Bool_Bits, Float);

   type Signed5 is range -16 .. 15;
   type Bits5 is array (1 .. 5) of Boolean;
   pragma Pack (Bits5);
   function Bits5_To_S5 is new Ada.Unchecked_Conversion (Bits5, Signed5);
   function S5_To_Bits5 is new Ada.Unchecked_Conversion (Signed5, Bits5);

   -- 4. Record rep clause with inline String (1..6) & bitfield discriminant
   type Origin_T is (Foreign, Domestic);
   for Origin_T'Size use 1;

   type Packed_Sales (Buyer : Origin_T) is record
      Name      : String (1 .. 6);
      Sale_Item : Boolean := False;
      case Buyer is
         when Foreign =>
            Qty_Disc : Boolean;
         when Domestic =>
            Cash_Disc : Boolean;
      end case;
   end record;

   for Packed_Sales use record
      Name      at 0 range 0 .. 47;
      Sale_Item at 6 range 0 .. 0;
      Buyer     at 6 range 1 .. 1;
      Qty_Disc  at 6 range 2 .. 2;
      Cash_Disc at 6 range 3 .. 3;
   end record;

   -- 7. Generic formal 'in' constant & dynamic subtype bounds in component
   generic
      N : in Integer;
   package Gen_Static_Test is
      type Gear_Rec is record
         Gear : Integer range -1 .. 5 := 0;
      end record;
      function Check_Val return Integer;
   end Gen_Static_Test;

   package body Gen_Static_Test is
      function Check_Val return Integer is
         G : Gear_Rec;
      begin
         return N + G.Gear;
      end Check_Val;
   end Gen_Static_Test;

   package Inst_G is new Gen_Static_Test (N => 42);

   -- Wide_Bounded instantiation
   package WB16 is new Ada.Strings.Wide_Bounded.Generic_Bounded_Length (16);

begin
   -- Test 1: Wide_Character'Wide_Image & 'Wide_Value
   declare
      W_Nul  : constant Wide_Character := Wide_Character'Wide_Value ("NUL");
      W_R132 : constant Wide_Character := Wide_Character'Wide_Value (Wide_Character'Wide_Image (Wide_Character'Val (132)));
      W_Hi   : constant Wide_Character := Wide_Character'Val (16#1234#);
      W_Hi2  : constant Wide_Character := Wide_Character'Wide_Value ("'" & W_Hi & "'");
      W_Last : constant Wide_String    := Wide_Character'Wide_Image (Wide_Character'Last);
      W_Pred : constant Wide_String    := Wide_Character'Wide_Image (Wide_Character'Pred (Wide_Character'Last));
   begin
      if W_Nul = Wide_Character'First
        and then W_R132 = Wide_Character'Val (132)
        and then W_Hi2 = W_Hi
        and then W_Last = "FFFF"
        and then W_Pred = "FFFE"
      then
         Put_Line ("T1_WIDE_VAL_OK");
      else
         Put_Line ("T1_WIDE_VAL_FAIL");
      end if;
   end;

   -- Test 2: View conversion to indefinite child
   declare
      Y      : Def_Parent;
      Got_CE : Boolean := False;
   begin
      Mutate_Child (Indef_Child (Y), Got_CE);
      if Got_CE and then Y.D1 = 6 and then Y.F = "aaaaaa" then
         Put_Line ("T2_VIEW_CONV_OK");
      else
         Put_Line ("T2_VIEW_CONV_FAIL");
      end if;
   end;

   -- Test 3: Unchecked_Conversion Float <-> packed Boolean array & signed 5-bit
   declare
      F_In  : Float := 123.5;
      B_Arr : Bool_Bits := Flt_To_Bits (F_In);
      F_Out : Float := Bits_To_Flt (B_Arr);
      S_In  : Signed5 := -7;
      S_Out : Signed5 := Bits5_To_S5 (S5_To_Bits5 (S_In));
   begin
      if F_Out = F_In and then S_Out = -7 then
         Put_Line ("T3_UC_PACKED_OK");
      else
         Put_Line ("T3_UC_PACKED_FAIL");
      end if;
   end;

   -- Test 4: Record rep clause inline constrained String + bitfield discriminant + Stream_IO
   declare
      R1 : Packed_Sales (Domestic) := (Domestic, "Buyer1", False, True);
      R2 : Packed_Sales (Domestic) := (Domestic, "XXXXXX", True, False);
      F  : Ada.Streams.Stream_IO.File_Type;
      S  : Ada.Streams.Stream_IO.Stream_Access;
   begin
      Ada.Streams.Stream_IO.Create (F, Ada.Streams.Stream_IO.Out_File, "");
      S := Ada.Streams.Stream_IO.Stream (F);
      Packed_Sales'Write (S, R1);
      Ada.Streams.Stream_IO.Reset (F, Ada.Streams.Stream_IO.In_File);
      Packed_Sales'Read (S, R2);
      Ada.Streams.Stream_IO.Delete (F);

      if R1 = R2 and then R2.Name = "Buyer1" and then R2.Buyer = Domestic
        and then R2.Sale_Item = False and then R2.Cash_Disc = True
      then
         Put_Line ("T4_REP_INLINE_STREAM_OK");
      else
         Put_Line ("T4_REP_INLINE_STREAM_FAIL");
      end if;
   end;

   -- Test 5: Wide_Fixed, Wide_Bounded, Wide_Unbounded, Wide_Maps
   declare
      WS : constant Wide_String := Ada.Strings.Wide_Fixed.Trim ("  Hello  ", Ada.Strings.Both);
      WB : WB16.Bounded_Wide_String := WB16.To_Bounded_Wide_String (WS);
      WU : Ada.Strings.Wide_Unbounded.Unbounded_Wide_String :=
             Ada.Strings.Wide_Unbounded.To_Unbounded_Wide_String (WB16.To_Wide_String (WB));
      M  : constant Ada.Strings.Wide_Maps.Wide_Character_Set :=
             Ada.Strings.Wide_Maps.To_Set ("aeiou");
   begin
      if WS = "Hello"
        and then Ada.Strings.Wide_Unbounded.To_Wide_String (WU) = "Hello"
        and then Ada.Strings.Wide_Maps.Is_In ('e', M)
        and then not Ada.Strings.Wide_Maps.Is_In ('z', M)
      then
         Put_Line ("T5_WIDE_STRINGS_OK");
      else
         Put_Line ("T5_WIDE_STRINGS_FAIL");
      end if;
   end;

   -- Test 6: Text_IO bounded line length, Look_Ahead, Col/Line, Status_Error
   declare
      TF  : File_Type;
      Ch  : Character;
      EOL : Boolean;
      SE  : Boolean := False;
   begin
      begin
         if End_Of_File (TF) then
            null;
         end if;
      exception
         when Status_Error =>
            SE := True;
      end;

      Create (TF, Out_File, "");
      Set_Line_Length (TF, 4);
      Put (TF, "ABCDEF");
      Reset (TF, In_File);
      Look_Ahead (TF, Ch, EOL);
      declare
         L1 : String (1 .. 10);
         N1 : Natural;
         L2 : String (1 .. 10);
         N2 : Natural;
      begin
         Get_Line (TF, L1, N1);
         Get_Line (TF, L2, N2);
         Delete (TF);
         if SE and then Ch = 'A' and then not EOL
           and then L1 (1 .. N1) = "ABCD" and then L2 (1 .. N2) = "EF"
         then
            Put_Line ("T6_TEXT_IO_OK");
         else
            Put_Line ("T6_TEXT_IO_FAIL");
         end if;
      end;
   end;

   -- Test 7: Generic instantiation + dynamic subtype bounds
   if Inst_G.Check_Val = 42 then
      Put_Line ("T7_GENERIC_DYN_BOUNDS_OK");
   else
      Put_Line ("T7_GENERIC_DYN_BOUNDS_FAIL");
   end if;
end Test_21_Acats_Conformance_Reg;
