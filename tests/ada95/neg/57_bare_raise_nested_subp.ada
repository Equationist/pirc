-- Neg 57: Bare raise inside nested subprogram within exception handler (RM 11.3(3))
procedure Neg_57_Bare_Raise_Nested_Subp is
   E : exception;
begin
   raise E;
exception
   when E =>
      declare
         procedure Rethrow is
         begin
            raise;
         end Rethrow;
      begin
         Rethrow;
      end;
end Neg_57_Bare_Raise_Nested_Subp;
