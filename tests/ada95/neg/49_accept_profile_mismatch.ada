-- Neg 49: Accept statement parameter profile mismatch with entry (RM 9.5.2(15))
procedure Neg_49_Accept_Profile_Mismatch is
   task T is
      entry Put (X : in Integer);
   end T;
   task body T is
   begin
      accept Put (X : out Integer) do
         X := 1;
      end Put;
   end T;
begin
   null;
end Neg_49_Accept_Profile_Mismatch;
