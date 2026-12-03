-- Tight-loop ATC regression test (ada95-pir specific; no delay inside loops):
-- Verifies nested while-in-for and large-for-in-small-for abort cleanly via
-- atomic @__ada_atc_active polling without hanging.

with Ada.Text_IO; use Ada.Text_IO;

procedure Audit_A4_Atc_Tight_Loop is
   Keep    : Boolean := True;
   pragma Volatile (Keep);
   Sum     : Long_Long_Integer := 0;
   pragma Volatile (Sum);
   Aborted : Boolean := False;
   OK      : Boolean := True;
begin
   Aborted := False;
   select
      delay 0.05;
      Aborted := True;
   then abort
      for I in 1 .. 10 loop
         while Keep loop
            Sum := Sum + 1;
         end loop;
      end loop;
   end select;
   if not Aborted then
      Put_Line ("FAIL: nested while-in-for tight loop did not abort");
      OK := False;
   end if;

   Aborted := False;
   select
      delay 0.05;
      Aborted := True;
   then abort
      for I in 1 .. 2 loop
         for J in 1 .. 2_000_000_000 loop
            Sum := Sum + Long_Long_Integer (I + J);
         end loop;
      end loop;
   end select;
   if not Aborted then
      Put_Line ("FAIL: large-for-in-small-for tight loop did not abort");
      OK := False;
   end if;

   -- Exact 2**32 x 2**32 -> wraps mod 2**64 to 0 without checked mul_ovf_s.i64!
   declare
      type Mat is array (Long_Long_Integer range <>, Long_Long_Integer range <>) of Integer;
      N : Long_Long_Integer := 2**32;
      pragma Volatile (N);
      Caught : Boolean := False;
   begin
      begin
         declare
            M : Mat (1 .. N, 1 .. N);
         begin
            M (1, 1) := 1;
         end;
      exception
         when Storage_Error =>
            Caught := True;
      end;
      if not Caught then
         Put_Line ("FAIL: 2**32 x 2**32 array did not raise Storage_Error");
         OK := False;
      end if;
   end;

   if OK then
      Put_Line ("PASS: audit_a4_atc_tight_loop");
   end if;
end Audit_A4_Atc_Tight_Loop;
