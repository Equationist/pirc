separate (Adv_Sep_Rec_Parent)
procedure Child is
begin
   Got_Con := X'Constrained;
   X := (D => New_D, A => (1 .. New_D => 99));
end Child;
