-- Adversarial regression: 07_4_private_limited / BUG-074-09
procedure S10_Anon_Arr_Premature is
   package P is
      type T is private;
      V : array (1 .. 3) of T;
   private
      type T is new Integer;
   end P;
begin
   null;
end S10_Anon_Arr_Premature;
