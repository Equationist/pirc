with Ada.Text_IO; use Ada.Text_IO;

procedure Test_08_Generics_Ada95 is
   generic
      type Elem is private;
      with function Combine (A, B : Elem) return Elem is <>;
   package Accumulator is
      procedure Init (V : Elem);
      procedure Add  (V : Elem);
      function Get return Elem;
   end Accumulator;

   package body Accumulator is
      State : Elem;
      procedure Init (V : Elem) is
      begin
         State := V;
      end Init;
      procedure Add (V : Elem) is
      begin
         State := Combine (State, V);
      end Add;
      function Get return Elem is
      begin
         return State;
      end Get;
   end Accumulator;

   generic
      type M is mod <>;
   function Mod_Inc (X : M) return M;

   function Mod_Inc (X : M) return M is
   begin
      return X + 1;
   end Mod_Inc;

   generic
      with package Acc is new Accumulator (<>);
   package Acc_Helper is
      procedure Add_Twice (V : Acc.Elem);
   end Acc_Helper;

   package body Acc_Helper is
      procedure Add_Twice (V : Acc.Elem) is
      begin
         Acc.Add (V);
         Acc.Add (V);
      end Add_Twice;
   end Acc_Helper;

   type Nibble is mod 16;
   function Inc_Nibble is new Mod_Inc (Nibble);

   function Plus (A, B : Integer) return Integer is
   begin
      return A + B;
   end Plus;

   package Int_Acc is new Accumulator (Integer, Plus);
   package Int_Help is new Acc_Helper (Int_Acc);
begin
   Int_Acc.Init (10);
   Int_Help.Add_Twice (7);
   Put_Line ("ACC=" & Integer'Image (Int_Acc.Get));
   Put_Line ("MOD_INC=" & Nibble'Image (Inc_Nibble (15)));
end Test_08_Generics_Ada95;
