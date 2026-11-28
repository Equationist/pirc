-- W9.9: Attribute renaming with T'Base prefix must check parameter/return profile (LRM 8.5(7)).
procedure N73_P6_TBase_Attr_Renaming_Profile is
   subtype Small is Integer range 1 .. 10;
   function Bad (X : Boolean) return Float renames Small'Base'Succ;
begin
   null;
end N73_P6_TBase_Attr_Renaming_Profile;
