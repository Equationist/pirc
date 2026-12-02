-- Neg multi: Body-only public child subprogram cannot with private sibling (RM 10.1.2(8))
with Priv_Parent.Secret;
procedure Priv_Parent.Bad_Proc is
   X : Integer := Priv_Parent.Secret.Hidden;
begin
   null;
end Priv_Parent.Bad_Proc;
