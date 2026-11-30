-- Adversarial regression: 11_1_4_exc_handling / EXC-03
procedure Repro_Bug3 is
   E : exception;
begin
   null;
exception
   when E'Size => null;
end Repro_Bug3;
