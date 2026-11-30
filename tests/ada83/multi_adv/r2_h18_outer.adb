with R2_H18_Helper;
package body R2_H18_Outer is
   Local_Exc : exception;
   package Body_Inst is new R2_H18_Helper (Base * 10);
   task Worker is
      entry Get (X : out Integer);
   end Worker;
   task body Worker is
   begin
      accept Get (X : out Integer) do
         X := Base + 1;
      end Get;
   end Worker;

   package body Inner_G is
      procedure Raise_Outer_Exc is
      begin
         raise Local_Exc;
      end Raise_Outer_Exc;

      function Query_All return Integer is
         W : Integer := 0;
      begin
         Worker.Get (W);
         return Body_Inst.Get + W + Delta_V;
      end Query_All;
   end Inner_G;
end R2_H18_Outer;
