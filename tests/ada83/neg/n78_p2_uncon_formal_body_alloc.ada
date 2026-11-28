-- Negative test (LRM 12.3.2(4)): unconstrained formal private type used in allocator inside generic body
procedure N78_P2_Uncon_Formal_Body_Alloc is
   type Uncon_Rec (D : Integer) is record
      Val : Integer;
   end record;

   generic
      type Item is private;
   package Gen is
      procedure Make;
   end Gen;

   package body Gen is
      type Ptr is access Item;
      procedure Make is
         P : Ptr;
      begin
         <<Lbl>>
         for I in 1 .. 1 loop
            P := new Item;
         end loop;
      end Make;
   end Gen;

   package Bad_Inst is new Gen (Item => Uncon_Rec);
begin
   Bad_Inst.Make;
end N78_P2_Uncon_Formal_Body_Alloc;
