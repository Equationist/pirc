-- Adversarial regression: 03_8_access / 03_8-BUG-04
procedure Bug04_Premature_Inc is
   type T;
   type P is access T;
   X : T;
   subtype S is T;
   type A is array (1 .. 2) of T;
   procedure Foo (V : T);
   N : Integer := T'Size;
   type T is new Integer;
   procedure Foo (V : T) is
   begin
      null;
   end Foo;
begin
   null;
end Bug04_Premature_Inc;
