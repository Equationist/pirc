-- [M20] Explicit "=" on non-limited type cannot be declared in subprogram inside package body (LRM 6.7(4)).
procedure N86_R2_Eq_Nonlimited_Body_Subp is
   package P is
      type Lim is limited private;
      type Arr is array (1 .. 2) of Lim;
      procedure Helper;
   private
      type Lim is new Integer;
   end P;
   package body P is
      procedure Helper is
         function "=" (A, B : Arr) return Boolean is
         begin
            return True;
         end "=";
      begin
         null;
      end Helper;
   end P;
begin
   null;
end N86_R2_Eq_Nonlimited_Body_Subp;
