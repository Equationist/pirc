-- A83-06-08: renaming "=" cannot rename simple-name alias of "=" (RM83 6.7(4) / ACVC 83 B67004A)
procedure Audit_Diana_06_08 is
   package Pack is
      type T is limited private;
      function "=" (X, Y : T) return Boolean;
   private
      type T is range 1 .. 10;
   end Pack;
   package body Pack is
      function "=" (X, Y : T) return Boolean is begin return True; end "=";
   end Pack;
   use Pack;
begin
   declare
      function Equal (X, Y : T) return Boolean renames Pack."=";
      function "=" (X, Y : T) return Boolean renames Equal;
   begin
      null;
   end;
end Audit_Diana_06_08;
