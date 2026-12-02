with Ada.Text_IO;  use Ada.Text_IO;
with Interfaces.C; use Interfaces.C;

procedure Test_14_Rep_Clauses_And_C_Interop is
   type Header is record
      Kind : Interfaces.Unsigned_8;
      Flag : Interfaces.Unsigned_8;
      Code : Interfaces.Unsigned_16;
      Data : Interfaces.Unsigned_32;
   end record;

   for Header use record
      Kind at 0 range 0 .. 7;
      Flag at 1 range 0 .. 7;
      Code at 2 range 0 .. 15;
      Data at 4 range 0 .. 31;
   end record;
   for Header'Size use 64;
   for Header'Alignment use 4;

   function C_Abs (X : int) return int;
   pragma Import (C, C_Abs, "abs");

   H : Header := (Kind => 7, Flag => 1, Code => 512, Data => 123456);
begin
   Put_Line ("POS_CODE=" & Integer'Image (H.Code'Position));
   Put_Line ("POS_DATA=" & Integer'Image (H.Data'Position));
   Put_Line ("HDR_SZ=" & Integer'Image (Header'Size));
   Put_Line ("HDR_VAL=" & Integer'Image (Integer (H.Kind) + Integer (H.Code) + Integer (H.Data)));
   Put_Line ("C_ABS=" & Integer'Image (Integer (C_Abs (-987))));
end Test_14_Rep_Clauses_And_C_Interop;
