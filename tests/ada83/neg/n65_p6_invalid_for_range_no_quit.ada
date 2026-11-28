-- W9.3: Invalid for-loop discrete ranges must emit error, not QUIT(...).
procedure N65_P6_Invalid_For_Range_No_Quit is
   function F (X : Integer) return Integer is
   begin
      return X;
   end F;
begin
   for I in 1 loop
      null;
   end loop;
   for J in F (1) loop
      null;
   end loop;
end N65_P6_Invalid_For_Range_No_Quit;
