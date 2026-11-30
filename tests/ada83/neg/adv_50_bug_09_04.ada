-- Adversarial regression: 09_1_3_task_activation / BUG-09-04
procedure Bug4 is
   task type TT is
      entry E (Param : TT);
   end TT;
   task body TT is
      X : TT;
      subtype S is TT;
      type A is access TT;
   begin
      accept E (Param : TT);
   end TT;
begin
   null;
end Bug4;
