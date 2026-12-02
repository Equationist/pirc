-- Neg 09: Protected function modifying protected component (RM 9.5.1(2))
procedure Neg_09_Prot_Func_Modify is
   protected P is
      function Bad return Integer;
   private
      X : Integer := 0;
   end P;
   protected body P is
      function Bad return Integer is
      begin
         X := 1;
         return X;
      end Bad;
   end P;
begin
   null;
end Neg_09_Prot_Func_Modify;
