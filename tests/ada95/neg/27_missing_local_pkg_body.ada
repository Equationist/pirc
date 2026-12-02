-- Neg 27: Local package requiring a body is missing its body (RM 7.2(4), b73001a)
procedure Neg_27_Missing_Local_Pkg_Body is
   package P is
      procedure Do_Work;
   end P;
begin
   P.Do_Work;
end Neg_27_Missing_Local_Pkg_Body;
