-- RM 3.9.3(5): Abstract primitive for visibly non-abstract tagged type in private part
procedure Neg_76_Priv_Part_Abstract_Prim is
   package P is
      type T is tagged private;
   private
      type T is tagged null record;
      procedure Bad (X : T) is abstract;
   end P;
begin
   null;
end Neg_76_Priv_Part_Abstract_Prim;
