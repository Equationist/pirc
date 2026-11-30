-- Round-2 Regression Test 40: Bit-Packed Boolean Arrays (H13),
-- Negative SM_REP Char Strings (C1), Composite Record Rep Clauses (C2),
-- SM_REP Variant/Logical/Concat (H1-H3), and Aligned Allocators (M4).
with Text_IO; use Text_IO;
with Sequential_IO;
with System;
with Unchecked_Conversion;
procedure Test_40_R2_Packed_Rep is
   -- [H13] True in-memory bit-packed Boolean and derived Boolean arrays
   type Bits8 is array (0 .. 7) of Boolean;
   pragma Pack (Bits8);
   for Bits8'Size use 8;

   type Bits5 is array (1 .. 5) of Boolean;
   pragma Pack (Bits5);

   type Bits13 is array (0 .. 12) of Boolean;
   pragma Pack (Bits13);

   type Mat3x5 is array (1 .. 3, 1 .. 5) of Boolean;
   pragma Pack (Mat3x5);

   type My_Bool is new Boolean;
   type MBits8 is array (0 .. 7) of My_Bool;
   pragma Pack (MBits8);

   type Uncon_Bits is array (Integer range <>) of Boolean;
   pragma Pack (Uncon_Bits);

   type Unpacked_Bits8 is array (0 .. 7) of Boolean;

   type U8 is range 0 .. 255;
   for U8'Size use 8;
   function To_U8 is new Unchecked_Conversion (Bits8, U8);
   function To_Bits8 is new Unchecked_Conversion (U8, Bits8);

   type Rec_Packed is record
      Flags : Bits8;
      Tag   : Integer;
   end record;
   for Rec_Packed use record
      Flags at 0 range 0 .. 7;
      Tag   at 4 range 0 .. 31;
   end record;

   -- [C1] Negative SM_REP character enumeration string literal
   type Neg_Char is ('A', 'B', 'C');
   for Neg_Char use ('A' => -3, 'B' => -1, 'C' => 2);
   type Neg_Str is array (Positive range <>) of Neg_Char;

   -- [C2] Record rep clause on fixed/access/constrained/task components
   type My_Fix is delta 0.25 range -10.0 .. 10.0;
   type Int_Acc is access Integer;
   type Inner_R (D : Boolean := False) is record
      Val : Integer := 0;
   end record;
   task type T_C2 is
      entry Ping;
   end T_C2;
   type Rep_C2 is record
      F : My_Fix;
      P : Int_Acc;
      R : Inner_R (True);
      T : T_C2;
   end record;
   for Rep_C2 use record
      F at 0  range 0 .. 31;
      P at 8  range 0 .. 63;
      R at 16 range 0 .. 63;
      T at 24 range 0 .. 63;
   end record;

   -- [H1, H2, H3] SM_REP on variant default init, derived Boolean ops, &
   type Kind_E is (K_A, K_B, K_C);
   for Kind_E use (K_A => 10, K_B => 20, K_C => 30);
   type Int_Arr is array (Positive range <>) of Integer;
   type Var_R (K : Kind_E := K_B) is record
      case K is
         when K_A => X : Integer := 1;
         when K_B => A : Int_Arr (1 .. 3) := (7, 8, 9);
         when K_C => Y : Integer := 3;
      end case;
   end record;
   type KE_Arr is array (Positive range <>) of Kind_E;

   type Rep_Bool is new Boolean;
   for Rep_Bool use (False => 10, True => 20);
   type RB_Arr is array (1 .. 3) of Rep_Bool;

   -- [M4] Heap allocator alignment > 16 (at mod 64)
   type Aligned64 is record
      A : Integer := 11;
      B : Integer := 22;
   end record;
   for Aligned64 use record
      at mod 64;
      A at 0 range 0 .. 31;
      B at 4 range 0 .. 31;
   end record;
   type Aligned64_Acc is access Aligned64;

   function Addr_To_I64 is new Unchecked_Conversion
     (System.Address, Long_Integer);

   package Bits_IO is new Sequential_IO (Bits8);

   subtype UB10 is Uncon_Bits (1 .. 10);

   B8   : Bits8 := Bits8'(0 | 2 | 7 => True, others => False);
   B5   : Bits5 := Bits5'(1 | 5 => True, others => False);
   B13  : Bits13 := (others => False);
   M    : Mat3x5 := (others => (others => False));
   MB   : MBits8 := (others => False);
   RP   : Rec_Packed := (Flags => B8, Tag => 42);
   Bit3 : Boolean renames B8 (3);
   UB   : UB10 := UB10'(2 | 4 | 6 | 8 => True, others => False);
   UP   : Unpacked_Bits8;
   NS   : Neg_Str (1 .. 3) := "ACB";
   VR   : Var_R;
   KA   : KE_Arr (1 .. 3);
   RB1  : RB_Arr := (True, False, True);
   RB2  : RB_Arr := (False, True, True);
   RB3  : RB_Arr;
   AP1  : Aligned64_Acc;
   AP2  : Aligned64_Acc;
   BF   : Bits_IO.File_Type;
   B8_R : Bits8;
   Tmp  : Boolean;

   task body T_C2 is
   begin
      accept Ping;
   end T_C2;

   procedure Set_True (B : out Boolean) is
   begin
      B := True;
   end Set_True;

   procedure Flip_Bit (B : in out Boolean) is
   begin
      B := not B;
   end Flip_Bit;

   procedure Invert_Slice (S : in out Uncon_Bits) is
   begin
      for I in S'Range loop
         S (I) := not S (I);
      end loop;
   end Invert_Slice;

   function Count_True (S : Uncon_Bits) return Integer is
      C : Integer := 0;
   begin
      for I in S'Range loop
         if S (I) then
            C := C + 1;
         end if;
      end loop;
      return C;
   end Count_True;
begin
   -- H13: Sizes & LSB-first bit layout
   if Bits8'Size /= 8 or Bits5'Size /= 5 or Bits13'Size /= 13
     or Mat3x5'Size /= 15 or MBits8'Size /= 8
   then
      Put_Line ("FAIL H13 size");
      raise Program_Error;
   end if;
   if To_U8 (B8) /= 133 then -- 2^0 + 2^2 + 2^7 = 1 + 4 + 128 = 133
      Put_Line ("FAIL H13 UC=" & U8'Image (To_U8 (B8)));
      raise Program_Error;
   end if;
   if To_U8 (RP.Flags) /= 133 or RP.Tag /= 42 then
      Put_Line ("FAIL H13 rec");
      raise Program_Error;
   end if;
   B8 := To_Bits8 (170); -- 10101010 -> bits 1,3,5,7
   if B8 (0) or not B8 (1) or B8 (2) or not B8 (3) or not B8 (7) then
      Put_Line ("FAIL H13 To_Bits8");
      raise Program_Error;
   end if;
   Bit3 := False;
   Set_True (B8 (0));
   Flip_Bit (B8 (1));
   if To_U8 (B8) /= 161 then -- bits 0,5,7 = 1+32+128 = 161
      Put_Line ("FAIL H13 elem=" & U8'Image (To_U8 (B8)));
      raise Program_Error;
   end if;
   -- 2D & derived Boolean
   M (2, 4) := True;
   M (3, 1) := True;
   if not M (2, 4) or not M (3, 1) or M (1, 1) then
      Put_Line ("FAIL H13 2D");
      raise Program_Error;
   end if;
   MB (0) := True;
   MB (6) := True;
   if not Boolean (MB (0)) or Boolean (MB (1)) or not Boolean (MB (6)) then
      Put_Line ("FAIL H13 MB");
      raise Program_Error;
   end if;
   -- Non-byte-aligned slices, overlapping copy, ops, concat, conversion
   Invert_Slice (UB (3 .. 8)); -- orig 3..8 = F,T,F,T,F,T -> T,F,T,F,T,F
   if Count_True (UB (3 .. 8)) /= 3 or not UB (3) or UB (4) then
      Put_Line ("FAIL H13 slice");
      raise Program_Error;
   end if;
   B13 (0 .. 4) := (True, False, True, True, False);
   B13 (2 .. 6) := B13 (0 .. 4);
   if not B13 (2) or B13 (3) or not B13 (4) or not B13 (5) or B13 (6) then
      Put_Line ("FAIL H13 overlap");
      raise Program_Error;
   end if;
   B8 := (B8 and To_Bits8 (255)) xor To_Bits8 (1);
   if To_U8 (B8) /= 160 then
      Put_Line ("FAIL H13 logic");
      raise Program_Error;
   end if;
   declare
      Cat : constant Uncon_Bits := UB (1 .. 3) & UB (7 .. 9);
   begin
      if Cat'Length /= 6 or Cat (1) /= UB (1) or Cat (4) /= UB (7) then
         Put_Line ("FAIL H13 concat");
         raise Program_Error;
      end if;
   end;
   UP := Unpacked_Bits8 (B8);
   if UP (5) /= B8 (5) or UP (7) /= B8 (7) then
      Put_Line ("FAIL H13 conv");
      raise Program_Error;
   end if;
   -- Packed Boolean Sequential_IO
   Bits_IO.Create (BF, Bits_IO.Out_File, "");
   Bits_IO.Write (BF, B8);
   Bits_IO.Reset (BF, Bits_IO.In_File);
   Bits_IO.Read (BF, B8_R);
   Bits_IO.Close (BF);
   if To_U8 (B8_R) /= 160 then
      Put_Line ("FAIL H13 SeqIO");
      raise Program_Error;
   end if;

   -- C1
   if NS (1) /= 'A' or NS (2) /= 'C' or NS (3) /= 'B' then
      Put_Line ("FAIL C1");
      raise Program_Error;
   end if;

   -- C2
   declare
      C2_Obj : Rep_C2;
   begin
      C2_Obj.F := 2.5;
      C2_Obj.P := new Integer'(99);
      C2_Obj.T.Ping;
      if C2_Obj.F /= 2.5 or C2_Obj.P.all /= 99 or not C2_Obj.R.D then
         Put_Line ("FAIL C2");
         raise Program_Error;
      end if;
   end;

   -- H1, H2, H3
   if VR.K /= K_B or VR.A (1) /= 7 or VR.A (3) /= 9 then
      Put_Line ("FAIL H1");
      raise Program_Error;
   end if;
   RB3 := RB1 xor RB2;
   if RB3 (1) /= True or RB3 (2) /= True or RB3 (3) /= False then
      Put_Line ("FAIL H2 xor");
      raise Program_Error;
   end if;
   RB3 := not RB1;
   if RB3 (1) /= False or RB3 (2) /= True or RB3 (3) /= False then
      Put_Line ("FAIL H2 not");
      raise Program_Error;
   end if;
   KA := K_A & K_C & K_B;
   if KA (1) /= K_A or KA (2) /= K_C or KA (3) /= K_B then
      Put_Line ("FAIL H3");
      raise Program_Error;
   end if;

   -- M4: Aligned64 heap allocation
   AP1 := new Aligned64;
   AP2 := new Aligned64'(A => 33, B => 44);
   if (Addr_To_I64 (AP1.all'Address) mod 64) /= 0
     or (Addr_To_I64 (AP2.all'Address) mod 64) /= 0
     or AP2.A /= 33 or AP2.B /= 44
   then
      Put_Line ("FAIL M4 align");
      raise Program_Error;
   end if;
   Tmp := B5 (1);
   if not Tmp then
      raise Program_Error;
   end if;

   Put_Line ("R2_40_PACKED_REP_OK");
end Test_40_R2_Packed_Rep;
