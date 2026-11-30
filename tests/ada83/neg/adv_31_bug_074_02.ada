-- Adversarial regression: 07_4_private_limited / BUG-074-02
procedure S04_Use_Unconstr is
   package P is
      type T is private;
   private
      type T is array (Integer range <>) of Integer;
   end P;
   X : P.T;
begin
   null;
end S04_Use_Unconstr;
