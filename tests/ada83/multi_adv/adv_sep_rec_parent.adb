procedure Adv_Sep_Rec_Parent (X : in out Rec; Got_Con : out Boolean; New_D : Natural) is
   procedure Child is separate;
begin
   Child;
end Adv_Sep_Rec_Parent;
