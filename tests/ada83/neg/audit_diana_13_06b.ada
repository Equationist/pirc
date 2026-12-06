-- A83-13-06(B): record 'Size smaller than variant arm minimum bits (RM83 13.2(6))
procedure Audit_Diana_13_06b is
   type R (B : Boolean := False) is record
      case B is
         when False => null;
         when True  => Big : Long_Float;
      end case;
   end record;
   for R'Size use 1;
begin
   null;
end Audit_Diana_13_06b;
