-- Neg 67: Non-abstract private extension failing to override inherited abstract primitive (RM 3.9.3(4))
procedure Neg_67_Priv_Ext_Missing_Abstract is
   package P is
      type Root is abstract tagged null record;
      procedure Op (X : Root) is abstract;

      type Child is new Root with private;
   private
      type Child is new Root with record
         V : Integer := 0;
      end record;
   end P;
begin
   null;
end Neg_67_Priv_Ext_Missing_Abstract;
