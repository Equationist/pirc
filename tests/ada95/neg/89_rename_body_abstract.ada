-- RM 8.5.4(8): Renaming-as-body cannot rename an abstract subprogram
procedure Neg_89_Rename_Body_Abstract is
   package P is
      type T is abstract tagged null record;
      procedure Abs_Op (X : T) is abstract;
      procedure Impl (X : T);
   end P;
   package body P is
      procedure Impl (X : T) renames Abs_Op;
   end P;
begin
   null;
end Neg_89_Rename_Body_Abstract;
