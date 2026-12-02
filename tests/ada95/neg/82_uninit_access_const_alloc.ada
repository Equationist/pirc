-- RM 4.8(5): Uninitialized allocator not allowed for access-to-constant type
procedure Neg_82_Uninit_Access_Const_Alloc is
   type Const_Int_Acc is access constant Integer;
   P : Const_Int_Acc := new Integer;
begin
   null;
end Neg_82_Uninit_Access_Const_Alloc;
