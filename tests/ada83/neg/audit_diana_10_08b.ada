-- A83-10-08(B): unconstrained String actual with allocator new T inside short-circuit expression (RM83 12.3.2(4))
procedure Audit_Diana_10_08b is
   generic type T is private; package G is type Acc is access T; procedure P; end G;
   package body G is
      procedure P is
         B : Boolean := False and then (new T /= null);
      begin
         if B then null; end if;
      end P;
   end G;
   package Inst is new G (String);
begin
   Inst.P;
end Audit_Diana_10_08b;
