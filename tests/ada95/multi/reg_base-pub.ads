package Reg_Base.Pub is
   function Secret_Plus (X : Integer) return Integer;
   function Combined return Integer;
private
   Pub_Offset : constant Integer := Secret_Bias + 23;
end Reg_Base.Pub;
