package W2_Attr_Conf_P is
   function Id (A : Integer) return Integer;
   function Bounds_Check
     (Lo : Integer := Integer'First;
      Hi : Integer := Integer'Last;
      K  : Integer := Id (A => 7)) return Integer;
end W2_Attr_Conf_P;
