package body R2_H24_P is
   generic
      K : Integer;
   function Add_K (X : Integer) return Integer;
   function Add_K (X : Integer) return Integer is separate;
   function Add_10 is new Add_K (10);
   function Run return Integer is
   begin
      return Add_10 (32);
   end Run;
end R2_H24_P;
