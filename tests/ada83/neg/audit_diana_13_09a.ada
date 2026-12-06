-- A83-13-09(A): null-range choice with out-of-base-range bounds in case statement (RM83 4.9(10), 5.4(4)-(5))
procedure Audit_Diana_13_09a is
   type T is range 1 .. 10;
   X : T := 1;
begin
   case X is
      when 100_000 .. 50_000 => null;
      when others => null;
   end case;
end Audit_Diana_13_09a;
