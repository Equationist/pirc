-- Adversarial regression: 09_5_entries_rendezvous / BUG-09_5-02
procedure Bug_Accept_Fam_No_Idx is
   task T is
      entry Fam (1 .. 3) (X : Integer);
   end T;
   task body T is
   begin
      accept Fam (X : Integer) do
         null;
      end Fam;
   end T;
begin
   null;
end Bug_Accept_Fam_No_Idx;
