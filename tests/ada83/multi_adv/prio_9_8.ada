-- Illegal pragma Priority ignored (ADA83-9.8-ILLEGAL-PRAGMA-PRIORITY-APPLIED)
procedure Prio_9_8 is
   pragma Priority (2);
   pragma Priority (8);
   task T1 is
      pragma Priority (5, 6);
   end T1;
   task T2 is
      pragma Priority (1);
      pragma Priority (9);
   end T2;
   task body T1 is begin null; end T1;
   task body T2 is begin null; end T2;
begin
   null;
end Prio_9_8;
