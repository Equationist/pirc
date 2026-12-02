-- Neg 39: Non-abstract function cannot return an abstract type (RM 3.9.3(3))
procedure Neg_39_Func_Ret_Abstract is
   package P is
      type T is abstract tagged null record;
      function Make return T;
   end P;
   package body P is
      function Make return T is
      begin
         raise Program_Error;
      end Make;
   end P;
begin
   null;
end Neg_39_Func_Ret_Abstract;
