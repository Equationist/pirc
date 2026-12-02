-- ISO/IEC 8652:1995 13.7
package System is
   pragma Preelaborate (System);

   type Name is (PIR_Generic);
   System_Name : constant Name := PIR_Generic;

   Min_Int               : constant := -(2**63);
   Max_Int               : constant := 2**63 - 1;
   Max_Binary_Modulus    : constant := 2**64;
   Max_Nonbinary_Modulus : constant := 2**63 - 1;
   Max_Base_Digits       : constant := 15;
   Max_Digits            : constant := 15;
   Max_Mantissa          : constant := 63;
   Fine_Delta            : constant := 2.0**(-63);
   Tick                  : constant := 1.0E-9;

   Storage_Unit : constant := 8;
   Word_Size    : constant := 64;
   Memory_Size  : constant := 2**63 - 1;

   type Address is private;
   Null_Address : constant Address;

   function "<"  (Left, Right : Address) return Boolean;
   function "<=" (Left, Right : Address) return Boolean;
   function ">"  (Left, Right : Address) return Boolean;
   function ">=" (Left, Right : Address) return Boolean;
   function "="  (Left, Right : Address) return Boolean;

   type Bit_Order is (High_Order_First, Low_Order_First);
   Default_Bit_Order : constant Bit_Order := Low_Order_First;

   subtype Any_Priority       is Integer range 0 .. 31;
   subtype Priority           is Any_Priority range 0 .. 30;
   subtype Interrupt_Priority is Any_Priority range 31 .. 31;
   Default_Priority           : constant Priority := 15;

private
   type Address is mod 2**64;
   Null_Address : constant Address := 0;
end System;
