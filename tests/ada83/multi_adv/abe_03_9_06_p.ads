-- ABE regression (03_9_elab_06): spec instantiates own generic with body in body
package Abe_03_9_06_P is
   generic
   package G is
      V : Integer := 1;
   end G;
   package Inst is new G;
end Abe_03_9_06_P;
