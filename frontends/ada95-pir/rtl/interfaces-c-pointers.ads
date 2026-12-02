-- ISO/IEC 8652:1995 B.3.2
generic
   type Index is (<>);
   type Element is private;
   type Element_Array is array (Index range <>) of aliased Element;
   Default_Terminator : Element;
package Interfaces.C.Pointers is
   pragma Preelaborate (Interfaces.C.Pointers);

   type Pointer is access all Element;

   function Value
     (Ref        : in Pointer;
      Terminator : in Element := Default_Terminator) return Element_Array;

   function Value
     (Ref    : in Pointer;
      Length : in Interfaces.C.ptrdiff_t) return Element_Array;

   Pointer_Error : exception;

   function "+" (Left : in Pointer;                Right : in Interfaces.C.ptrdiff_t) return Pointer;
   function "+" (Left : in Interfaces.C.ptrdiff_t; Right : in Pointer)                return Pointer;
   function "-" (Left : in Pointer;                Right : in Interfaces.C.ptrdiff_t) return Pointer;
   function "-" (Left : in Pointer;                Right : in Pointer)                return Interfaces.C.ptrdiff_t;

   procedure Increment (Ref : in out Pointer);
   procedure Decrement (Ref : in out Pointer);

   pragma Convention (Intrinsic, "+");
   pragma Convention (Intrinsic, "-");
   pragma Convention (Intrinsic, Increment);
   pragma Convention (Intrinsic, Decrement);

   function Virtual_Length
     (Ref        : in Pointer;
      Terminator : in Element := Default_Terminator) return Interfaces.C.ptrdiff_t;

   procedure Copy_Terminated_Array
     (Source     : in Pointer;
      Target     : in Pointer;
      Limit      : in Interfaces.C.ptrdiff_t := Interfaces.C.ptrdiff_t'Last;
      Terminator : in Element                := Default_Terminator);

   procedure Copy_Array
     (Source : in Pointer;
      Target : in Pointer;
      Length : in Interfaces.C.ptrdiff_t);
end Interfaces.C.Pointers;
