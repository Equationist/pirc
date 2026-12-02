-- Neg 59: Pure package cannot declare a variable (RM 10.2.1(17))
package Neg_59_Pure_Pkg_Variable is
   pragma Pure;
   X : Integer := 0;
end Neg_59_Pure_Pkg_Variable;
