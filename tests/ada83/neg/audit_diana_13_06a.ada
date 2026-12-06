-- A83-13-06(A): record 'Size smaller than discriminant minimum bits (RM83 13.2(6))
procedure Audit_Diana_13_06a is
   type R (D : Integer := 0) is record
      null;
   end record;
   for R'Size use 1;
begin
   null;
end Audit_Diana_13_06a;
