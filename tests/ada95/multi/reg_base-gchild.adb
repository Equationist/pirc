package body Reg_Base.Gchild is
   function Scale_Secret (X : Integer) return Integer is
   begin
      return (X + Secret_Bias) * Factor;
   end Scale_Secret;
end Reg_Base.Gchild;
