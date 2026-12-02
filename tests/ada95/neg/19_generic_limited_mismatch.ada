-- RM 12.5.1(6): limited actual cannot match non-limited formal private type
procedure Neg_19_Generic_Limited_Mismatch is
   generic
      type T is private;
   package Box is
      V : T;
   end Box;

   type Lim is limited record
      X : Integer := 0;
   end record;

   package Bad_Box is new Box (Lim);
begin
   null;
end Neg_19_Generic_Limited_Mismatch;
