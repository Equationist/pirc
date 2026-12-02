-- Neg multi: Circular with clause between package specs (RM 10.1.4(3))
with Circ_B;
package Circ_A is
   X : Integer := 1;
end Circ_A;
