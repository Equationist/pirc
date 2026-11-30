-- [M15] Reading an OUT parameter in a record component default is illegal in Ada 83 (LRM 6.2(5)).
procedure N83_R2_Out_Read_In_Defaults is
   procedure P (X : out Integer) is
      type R is record
         F : Integer := X;
      end record;
      V : R;
   begin
      X := 1;
   end P;
begin
   null;
end N83_R2_Out_Read_In_Defaults;
