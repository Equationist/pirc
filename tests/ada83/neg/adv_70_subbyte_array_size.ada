-- Follow-up audit (LRM 13.1(10)/13.2(5)): reject unsupported sub-byte array 'Size clauses
procedure Adv_70_Subbyte_Array_Size is
   type E4 is (E_A, E_B, E_C);
   for E4 use (E_A => 2, E_B => 7, E_C => 13);
   for E4'Size use 4;
   type PA4 is array (0 .. 7) of E4;
   pragma Pack (PA4);
   for PA4'Size use 32;
begin
   null;
end Adv_70_Subbyte_Array_Size;
