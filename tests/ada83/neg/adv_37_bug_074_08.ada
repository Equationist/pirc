-- Adversarial regression: 07_4_private_limited / BUG-074-08
procedure S45_Dup_Deferred_Const is
   package P is
      type T is private;
      C : constant T;
      C : constant T;
   private
      type T is new Integer;
      C : constant T := 1;
   end P;
begin
   null;
end S45_Dup_Deferred_Const;
