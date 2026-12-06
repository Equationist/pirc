with System;
package W2_1106_Lib is
   N   : Integer := 4;
   type Int_Arr is array (Integer range <>) of Integer;
   Buf : Int_Arr (1 .. 10) := (10, 20, 30, 40, 50, 60, 70, 80, 90, 100);
   Ov  : Int_Arr (1 .. N);
   for Ov use at Buf'Address;
end W2_1106_Lib;
