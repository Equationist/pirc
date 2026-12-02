-- ISO/IEC 8652:1995 13.7.1
package System.Storage_Elements is
   pragma Preelaborate (System.Storage_Elements);

   type Storage_Offset is range -(2**62) .. (2**62 - 1);
   subtype Storage_Count is Storage_Offset range 0 .. Storage_Offset'Last;
   type Storage_Element is mod 2**8;
   type Storage_Array is array (Storage_Offset range <>) of aliased Storage_Element;

   function "+" (Left : Address; Right : Storage_Offset) return Address;
   function "+" (Left : Storage_Offset; Right : Address) return Address;
   function "-" (Left : Address; Right : Storage_Offset) return Address;
   function "-" (Left, Right : Address) return Storage_Offset;
   function "mod" (Left : Address; Right : Storage_Offset) return Storage_Offset;

   type Integer_Address is mod 2**64;
   function To_Address (Value : Integer_Address) return Address;
   function To_Integer (Value : Address) return Integer_Address;
end System.Storage_Elements;
