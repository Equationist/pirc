-- Neg multi: Pure unit cannot with non-pure unit (RM 10.2.1(17))
with Impure_Pkg;
package Bad_Pure is
   pragma Pure;
   C : constant Integer := 1;
end Bad_Pure;
