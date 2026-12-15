-- Pre-release regression test 49 (ADA-2, ADA-3, ADA-5, ADA-6):
--   ADA-2: pragma Export/Import (C, ...) returning non-record composites (arrays & String)
--   ADA-3: __ada_display_pop_to stores %cur (0 on miss) instead of stale %saved
--   ADA-5: float abs lowers to fabs.f32 / fabs.f64 (abs(-0.0) clears sign bit)
--   ADA-6: Bio_Write_Exact large Sequential_IO write/read round-trip

package Prerel_CExp_Pkg is
   type Vec4 is array (1 .. 4) of Integer;
   type Vec6 is array (1 .. 6) of Integer;

   function Make_Vec4 (Base : Integer) return Vec4;
   pragma Export (C, Make_Vec4, "prerel_make_vec4");

   function Make_Vec6 (Base : Integer) return Vec6;
   pragma Export (C, Make_Vec6, "prerel_make_vec6");

   function Make_Tag (N : Integer) return String;
   pragma Export (C, Make_Tag, "prerel_make_tag");
end Prerel_CExp_Pkg;

package body Prerel_CExp_Pkg is
   function Make_Vec4 (Base : Integer) return Vec4 is
      R : Vec4;
   begin
      for I in 1 .. 4 loop
         R (I) := Base + (I - 1);
      end loop;
      return R;
   end Make_Vec4;

   function Make_Vec6 (Base : Integer) return Vec6 is
      R : Vec6;
   begin
      for I in 1 .. 6 loop
         R (I) := Base + (I - 1) * 2;
      end loop;
      return R;
   end Make_Vec6;

   function Make_Tag (N : Integer) return String is
      D : constant Character := Character'Val (Character'Pos ('0') + (N mod 10));
   begin
      return "TAG" & D;
   end Make_Tag;
end Prerel_CExp_Pkg;

with Prerel_CExp_Pkg; use Prerel_CExp_Pkg;
with Sequential_IO;
with System;
with Text_IO; use Text_IO;
with Unchecked_Conversion;

procedure Test_49_Prerel_Fixes is
   function F32_To_I32 is new Unchecked_Conversion (Float, Integer);
   function F64_To_I64 is new Unchecked_Conversion (Long_Float, Long_Integer);

   function C_Make_Vec4 (Base : Integer) return Vec4;
   pragma Import (C, C_Make_Vec4, "prerel_c_make_vec4");

   function C_Verify_Exports return Integer;
   pragma Import (C, C_Verify_Exports, "prerel_c_verify_exports");

   type Raw_Ptr is access Integer;
   function Addr_To_Ptr is new Unchecked_Conversion (System.Address, Raw_Ptr);
   function Ptr_To_I64 is new Unchecked_Conversion (Raw_Ptr, Long_Integer);
   function I64_To_Ptr is new Unchecked_Conversion (Long_Integer, Raw_Ptr);

   function Display_Get return Raw_Ptr;
   pragma Import (C, Display_Get, "__ada_display_get");

   procedure Display_Push (Node : Raw_Ptr; Key : Raw_Ptr; Val : Raw_Ptr);
   pragma Import (C, Display_Push, "__ada_display_push");

   procedure Display_Pop_To (Saved : Raw_Ptr);
   pragma Import (C, Display_Pop_To, "__ada_display_pop_to");

   -- ADA-6: Large Sequential_IO record (> 64 KB)
   type Big_Buf is array (1 .. 16384) of Integer;
   package Big_Seq_IO is new Sequential_IO (Big_Buf);

   -- Helper to prevent compile-time constant folding of -0.0
   function Neg_F32 (X : Float) return Float is
   begin
      return -X;
   end Neg_F32;

   function Neg_F64 (X : Long_Float) return Long_Float is
   begin
      return -X;
   end Neg_F64;

   procedure Test_Ada2 is
      A4 : Vec4;
      A6 : Vec6;
      C4 : Vec4;
      RC : Integer;
   begin
      A4 := Make_Vec4 (10);
      if A4 (1) /= 10 or else A4 (2) /= 11 or else A4 (3) /= 12 or else A4 (4) /= 13 then
         Put_Line ("FAIL ADA-2 Ada->Export Vec4");
         raise Program_Error;
      end if;
      A6 := Make_Vec6 (50);
      for I in 1 .. 6 loop
         if A6 (I) /= 50 + (I - 1) * 2 then
            Put_Line ("FAIL ADA-2 Ada->Export Vec6");
            raise Program_Error;
         end if;
      end loop;
      if Make_Tag (7) /= "TAG7" then
         Put_Line ("FAIL ADA-2 Ada->Export String");
         raise Program_Error;
      end if;
      C4 := C_Make_Vec4 (5);
      if C4 (1) /= 5 or else C4 (2) /= 15 or else C4 (3) /= 25 or else C4 (4) /= 35 then
         Put_Line ("FAIL ADA-2 Ada->Import Vec4");
         raise Program_Error;
      end if;
      RC := C_Verify_Exports;
      if RC /= 0 then
         Put_Line ("FAIL ADA-2 C->Export rc=" & Integer'Image (RC));
         raise Program_Error;
      end if;
   end Test_Ada2;

   procedure Test_Ada3 is
      type Disp_Node is array (0 .. 3) of Long_Integer;
      Node1 : Disp_Node := (0, 0, 0, 0);
      Node2 : Disp_Node := (0, 0, 0, 0);
      Orig  : Raw_Ptr;
      Cur   : Raw_Ptr;
      Bogus : constant Raw_Ptr := I64_To_Ptr (16#1234_5678#);
   begin
      Orig := Display_Get;
      Display_Push (Addr_To_Ptr (Node1 (0)'Address), Addr_To_Ptr (Orig'Address), Addr_To_Ptr (Cur'Address));
      Display_Push (Addr_To_Ptr (Node2 (0)'Address), Addr_To_Ptr (Orig'Address), Addr_To_Ptr (Cur'Address));
      -- Normal pop to Node1 leaves Node1 at head
      Display_Pop_To (Addr_To_Ptr (Node1 (0)'Address));
      if Ptr_To_I64 (Display_Get) /= Ptr_To_I64 (Addr_To_Ptr (Node1 (0)'Address)) then
         Put_Line ("FAIL ADA-3 normal pop");
         raise Program_Error;
      end if;
      -- Pop to a target NOT on the list must stop at 0 and store 0, NOT Bogus!
      Display_Pop_To (Bogus);
      Cur := Display_Get;
      if Ptr_To_I64 (Cur) /= 0 then
         Put_Line ("FAIL ADA-3 stale saved stored");
         raise Program_Error;
      end if;
      -- Restore original (already 0 in normal execution)
      if Ptr_To_I64 (Orig) /= 0 then
         Display_Pop_To (Orig);
      end if;
   end Test_Ada3;

   procedure Test_Ada5 is
      Z32  : constant Float := Neg_F32 (0.0);
      Z64  : constant Long_Float := Neg_F64 (0.0);
      AZ32 : constant Float := abs Z32;
      AZ64 : constant Long_Float := abs Z64;
      N32  : constant Float := abs (Neg_F32 (3.25));
      N64  : constant Long_Float := abs (Neg_F64 (6.75));
   begin
      -- Confirm inputs actually have the negative-zero sign bit set
      if F32_To_I32 (Z32) = 0 then
         Put_Line ("FAIL ADA-5 input f32 -0.0 missing sign bit");
         raise Program_Error;
      end if;
      if F64_To_I64 (Z64) = 0 then
         Put_Line ("FAIL ADA-5 input f64 -0.0 missing sign bit");
         raise Program_Error;
      end if;
      -- abs(-0.0) MUST clear the sign bit to +0.0 (all-zero bits)
      if F32_To_I32 (AZ32) /= 0 then
         Put_Line ("FAIL ADA-5 abs(-0.0f) kept sign bit");
         raise Program_Error;
      end if;
      if F64_To_I64 (AZ64) /= 0 then
         Put_Line ("FAIL ADA-5 abs(-0.0d) kept sign bit");
         raise Program_Error;
      end if;
      if N32 /= 3.25 or else N64 /= 6.75 then
         Put_Line ("FAIL ADA-5 abs(-val)");
         raise Program_Error;
      end if;
   end Test_Ada5;

   procedure Test_Ada6 is
      F    : Big_Seq_IO.File_Type;
      WBuf : Big_Buf;
      RBuf : Big_Buf;
   begin
      for I in Big_Buf'Range loop
         WBuf (I) := I * 3 - 7;
      end loop;
      Big_Seq_IO.Create (F, Big_Seq_IO.Out_File, "");
      Big_Seq_IO.Write (F, WBuf);
      Big_Seq_IO.Reset (F, Big_Seq_IO.In_File);
      Big_Seq_IO.Read (F, RBuf);
      Big_Seq_IO.Close (F);
      for I in Big_Buf'Range loop
         if RBuf (I) /= WBuf (I) then
            Put_Line ("FAIL ADA-6 Big_Seq_IO mismatch at" & Integer'Image (I));
            raise Program_Error;
         end if;
      end loop;
   end Test_Ada6;

begin
   Test_Ada2;
   Test_Ada3;
   Test_Ada5;
   Test_Ada6;
   Put_Line ("PREREL_49_OK");
end Test_49_Prerel_Fixes;
