-- Negative test (LRM 10.5(11)): self-elaborate cycle via subunit in single-file mode
package N77_Pkg is
   procedure Run;
end N77_Pkg;

package body N77_Pkg is
   procedure Sub is separate;
   procedure Run is
   begin
      Sub;
   end Run;
end N77_Pkg;

with N77_Pkg;
pragma Elaborate (N77_Pkg);
separate (N77_Pkg)
procedure Sub is
begin
   null;
end Sub;

with N77_Pkg;
procedure N77_P2_Self_Elaborate_Single_File is
begin
   N77_Pkg.Run;
end N77_P2_Self_Elaborate_Single_File;
