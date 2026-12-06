with Text_IO; use Text_IO;
with W2_Attr_Conf_P;
procedure W2_Attr_Conf_Main is
begin
   Put_Line ("ATTR_CONF=" & Integer'Image (W2_Attr_Conf_P.Bounds_Check));
end W2_Attr_Conf_Main;
