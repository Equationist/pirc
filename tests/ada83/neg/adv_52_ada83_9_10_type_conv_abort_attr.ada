-- Adversarial regression: 09_8_11_prio_abort_attr / ADA83-9.10-TYPE-CONV-ABORT-ATTR
procedure Repro4 is
   task type TT;
   type DT is new TT;
   X : DT;
   B : Boolean;
   task body TT is
   begin
      null;
   end TT;
begin
   B := TT(X)'Callable;
   B := TT(X)'Terminated;
   abort TT(X);
end Repro4;
