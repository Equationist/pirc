-- A83-13-09(B): null-range choice with out-of-base-range bounds in variant part (RM83 4.9(10), 3.7.3(3))
procedure Audit_Diana_13_09b is
   type T is range 1 .. 10;
   type R (D : T := 1) is record
      case D is
         when 100_000 .. 50_000 => null;
         when others => null;
      end case;
   end record;
begin
   null;
end Audit_Diana_13_09b;
