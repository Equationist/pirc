-- A83-01-06: constrained fixed-point subtype before for T'Small is a forcing occurrence (RM83 13.1(6))
procedure Audit_Diana_01_06 is
   type Dec1 is delta 0.1 range -1000.0 .. 1000.0;
   subtype Pre_Sub is Dec1 range -10.0 .. 10.0;
   for Dec1'Small use 0.1;
begin
   null;
end Audit_Diana_01_06;
