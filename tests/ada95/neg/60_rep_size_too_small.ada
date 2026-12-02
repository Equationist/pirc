-- Neg 60: 'Size representation clause too small for type (RM 13.3(55))
procedure Neg_60_Rep_Size_Too_Small is
   type Byte_Range is range 0 .. 255;
   for Byte_Range'Size use 4;
begin
   null;
end Neg_60_Rep_Size_Too_Small;
