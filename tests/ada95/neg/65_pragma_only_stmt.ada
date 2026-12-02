-- Neg 65: Pragma-only sequence of statements without any statement (RM 5.1(2))
procedure Neg_65_Pragma_Only_Stmt is
begin
   pragma Optimize (Time);
end Neg_65_Pragma_Only_Stmt;
