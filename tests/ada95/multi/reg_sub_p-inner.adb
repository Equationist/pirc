separate (Reg_Sub_P)
package body Inner is
   Zero_Err : exception;

   function Divide (A, B : Integer) return Integer is
   begin
      if B = 0 then
         raise Zero_Err;
      end if;
      return A / B;
   exception
      when Zero_Err =>
         return -1;
   end Divide;
end Inner;
