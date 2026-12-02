-- Neg 47: Protected function cannot call protected procedure (RM 9.5.1(2))
procedure Neg_47_Prot_Func_Calls_Proc is
   protected Obj is
      procedure Bump;
      function Get return Integer;
   private
      Val : Integer := 0;
   end Obj;

   protected body Obj is
      procedure Bump is
      begin
         Val := Val + 1;
      end Bump;
      function Get return Integer is
      begin
         Bump;
         return Val;
      end Get;
   end Obj;
begin
   null;
end Neg_47_Prot_Func_Calls_Proc;
