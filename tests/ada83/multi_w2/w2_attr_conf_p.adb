package body W2_Attr_Conf_P is
   function Id (A : Integer) return Integer is
   begin
      return A + 1;
   end Id;

   function Bounds_Check
     (Lo : Integer := Integer'First;
      Hi : Integer := Integer'Last;
      K  : Integer := Id (A => 7)) return Integer is
   begin
      if Lo = Integer'First and then Hi = Integer'Last then
         return K;
      end if;
      return -1;
   end Bounds_Check;
end W2_Attr_Conf_P;
