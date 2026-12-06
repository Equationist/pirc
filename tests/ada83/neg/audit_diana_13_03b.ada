-- A83-13-03(B): reading out parameter in Storage_Size clause (RM83 6.2(5))
procedure Audit_Diana_13_03b is
   procedure P2 (N : out Integer) is
      type A is access Integer;
      for A'Storage_Size use N;
   begin
      N := 1024;
   end P2;
begin
   null;
end Audit_Diana_13_03b;
