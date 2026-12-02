package body Reg_Base.Pub is
   function Secret_Plus (X : Integer) return Integer is
   begin
      return X + Pub_Offset;
   end Secret_Plus;

   function Combined return Integer is
   begin
      return Global_Counter + Secret_Bias + Pub_Offset;
   end Combined;
end Reg_Base.Pub;
