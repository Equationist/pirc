-- Neg 56: Unknown attribute designator (RM 4.1.4)
procedure Neg_56_Unknown_Attribute is
   X : Integer := Integer'Nonexistent_Attr;
begin
   null;
end Neg_56_Unknown_Attribute;
