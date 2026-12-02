-- Neg 37: Formal access-to-subprogram profile mismatch (RM 12.5.4(5))
procedure Neg_37_Generic_Formal_Acc_Subp is
   generic
      type Fn_Ptr is access function (X : Integer) return Integer;
   package G is
      V : Integer := 0;
   end G;

   type Bad_Ptr is access function (X : Float) return Integer;
   package Inst is new G (Bad_Ptr);
begin
   null;
end Neg_37_Generic_Formal_Acc_Subp;
