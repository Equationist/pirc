-- RM 3.9.1(3): type extension cannot be declared at deeper accessibility level than parent
procedure Neg_17_Nested_Tagged_Ext is
   package P is
      type Root is tagged record
         A : Integer := 0;
      end record;
   end P;

   procedure Inner is
      type Bad_Ext is new P.Root with record
         B : Integer := 0;
      end record;
      X : Bad_Ext;
   begin
      X.A := 1;
   end Inner;
begin
   Inner;
end Neg_17_Nested_Tagged_Ext;
