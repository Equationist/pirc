-- Neg 70: Dereference of access to incomplete type before completion (RM 3.10.1(8))
procedure Neg_70_Taft_Deref_Before_Complete is
   type Rec;
   type Rec_Ptr is access Rec;
   P : Rec_Ptr;
   X : Integer := P.all'Size;
   type Rec is record
      V : Integer := 0;
   end record;
begin
   null;
end Neg_70_Taft_Deref_Before_Complete;
