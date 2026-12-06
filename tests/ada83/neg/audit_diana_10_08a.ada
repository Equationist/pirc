-- A83-10-08(A): unconstrained String actual via nested generic instantiation declaring V : U (RM83 12.3.2(4))
procedure Audit_Diana_10_08a is
   generic type U is private; package Inner is V : U; end Inner;
   generic type T is private; package Outer is package I is new Inner (T); end Outer;
   package P is new Outer (String);
begin
   null;
end Audit_Diana_10_08a;
