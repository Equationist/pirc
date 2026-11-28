-- W9.2: Deferred implicit dereference of access-to-private-array (LRM 7.4.2(7))
-- Must be rejected cleanly without QUIT("BAD ATTRIBUTE").
procedure N64_P6_Acc_Deref_Blocked_Crash is
   package Outer is
      type Arr is private;
      package Inner is
         type Acc is access Arr;
         V : Acc;
      end Inner;
   private
      type Arr is array (1 .. 5) of Integer;
      X : Integer := (Inner.V)(1);
      Y : Integer := Inner.V (1);
      Z : Integer := Inner.V'First;
   end Outer;
begin
   null;
end N64_P6_Acc_Deref_Blocked_Crash;
