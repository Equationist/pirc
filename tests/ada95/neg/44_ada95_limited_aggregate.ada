-- Neg 44: Limited type aggregate is illegal in Ada 95 (RM 4.3(3), 7.5(2))
procedure Neg_44_Ada95_Limited_Aggregate is
   type Lim is limited record
      X : Integer;
   end record;
   L : Lim := (X => 1);
begin
   null;
end Neg_44_Ada95_Limited_Aggregate;
