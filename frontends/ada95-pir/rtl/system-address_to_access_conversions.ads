-- ISO/IEC 8652:1995 13.7.2
generic
   type Object (<>) is limited private;
package System.Address_To_Access_Conversions is
   pragma Preelaborate (System.Address_To_Access_Conversions);

   type Object_Pointer is access all Object;
   function To_Pointer (Value : Address) return Object_Pointer;
   function To_Address (Value : Object_Pointer) return Address;
   pragma Convention (Intrinsic, To_Pointer);
   pragma Convention (Intrinsic, To_Address);
end System.Address_To_Access_Conversions;
