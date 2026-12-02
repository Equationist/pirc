-- RM 3.7(18): Extension of tagged type with inherited discriminants cannot add new discriminant part
procedure Neg_74_Indef_Ext_Discrim_Part_Of is
   package P is
      type Base (D : Integer) is tagged record
         X : Integer := D;
      end record;
      type Ext (E : Integer) is new Base with record
         Y : Integer := E;
      end record;
   end P;
begin
   null;
end Neg_74_Indef_Ext_Discrim_Part_Of;
