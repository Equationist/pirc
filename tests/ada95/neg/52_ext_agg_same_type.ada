-- Neg 52: Extension aggregate ancestor must be proper ancestor (RM 4.3.2(5))
procedure Neg_52_Ext_Agg_Same_Type is
   type Base is tagged record
      X : Integer;
   end record;
   type Ext is new Base with record
      Y : Integer;
   end record;
   E1 : Ext := (X => 1, Y => 2);
   E2 : Ext := (E1 with null record);
begin
   null;
end Neg_52_Ext_Agg_Same_Type;
