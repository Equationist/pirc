with Ada.Text_IO; use Ada.Text_IO;
with Ada.Unchecked_Deallocation;

procedure Test_05_Access_General_Subp is
   type Int_Ptr is access all Integer;
   type Const_Int_Ptr is access constant Integer;
   type Heap_Ptr is access Integer;
   procedure Free_Int is new Ada.Unchecked_Deallocation (Integer, Heap_Ptr);

   type Unary_Fn is access function (X : Integer) return Integer;

   function Double (X : Integer) return Integer is
   begin
      return X * 2;
   end Double;

   function Apply (F : Unary_Fn; V : Integer) return Integer is
   begin
      return F (V);
   end Apply;

   X : aliased Integer := 15;
   C : aliased constant Integer := 99;
   P : Int_Ptr := X'Access;
   CP : Const_Int_Ptr := C'Access;
   HP : Heap_Ptr := new Integer'(77);
   Base : Integer := 100;

   function Add_Base (V : Integer) return Integer is
   begin
      return V + Base;
   end Add_Base;

   F1 : Unary_Fn := Double'Access;
   F2 : Unary_Fn := Add_Base'Access;
begin
   P.all := P.all + 5;
   Put_Line ("ALIASED=" & Integer'Image (X));
   Put_Line ("CONST_ACC=" & Integer'Image (CP.all));
   Put_Line ("HEAP=" & Integer'Image (HP.all));
   Free_Int (HP);
   Put_Line ("F1=" & Integer'Image (Apply (F1, 21)));
   Put_Line ("F2=" & Integer'Image (Apply (F2, 23)));
   Base := 200;
   Put_Line ("F2_UPD=" & Integer'Image (Apply (F2, 23)));
end Test_05_Access_General_Subp;
