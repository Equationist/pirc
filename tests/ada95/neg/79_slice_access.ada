-- RM 3.10(9): Array slice is not aliased even if array is aliased
procedure Neg_79_Slice_Access is
   type Arr is array (Positive range <>) of Integer;
   type Arr_Acc is access all Arr;
   A : aliased Arr (1 .. 5) := (others => 0);
   P : Arr_Acc := A (1 .. 3)'Access;
begin
   null;
end Neg_79_Slice_Access;
