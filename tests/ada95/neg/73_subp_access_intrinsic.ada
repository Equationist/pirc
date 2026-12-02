-- RM 3.10.2(32), 6.3.1(13): Cannot take 'Access of Intrinsic operator
procedure Neg_73_Subp_Access_Intrinsic is
   type Bin_Op is access function (L, R : Integer) return Integer;
   F : Bin_Op := "+"'Access;
begin
   null;
end Neg_73_Subp_Access_Intrinsic;
