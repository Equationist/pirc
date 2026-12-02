-- ISO/IEC 8652:1995 B.3
package Interfaces.C is
   pragma Pure (Interfaces.C);

   CHAR_BIT  : constant := 8;
   SCHAR_MIN : constant := -128;
   SCHAR_MAX : constant := 127;
   UCHAR_MAX : constant := 255;

   type int            is new Integer;
   type short          is new Short_Integer;
   type long           is new Long_Integer;
   type signed_char    is range -128 .. 127;
   type unsigned       is mod 2**32;
   type unsigned_short is mod 2**16;
   type unsigned_long  is mod 2**64;
   type unsigned_char  is mod 2**8;
   subtype plain_char  is signed_char;
   type size_t         is mod 2**64;
   type ptrdiff_t      is new Long_Integer;
   type C_float        is new Float;
   type double         is new Long_Float;
   type long_double    is new Long_Float;

   type char is new Character;
   nul : constant char := char'First;

   type char_array is array (size_t range <>) of aliased char;

   function To_C   (Item : Character) return char;
   function To_Ada (Item : char) return Character;
   function To_C   (Item : String; Append_Nul : Boolean := True) return char_array;
   function To_Ada (Item : char_array; Trim_Nul : Boolean := True) return String;

   procedure To_C
     (Item       : in  String;
      Target     : out char_array;
      Count      : out size_t;
      Append_Nul : in  Boolean := True);

   procedure To_Ada
     (Item     : in  char_array;
      Target   : out String;
      Count    : out Natural;
      Trim_Nul : in  Boolean := True);

   function Is_Nul_Terminated (Item : char_array) return Boolean;
   function Length (Item : char_array) return size_t;

   type wchar_t is new Wide_Character;
   wide_nul : constant wchar_t := wchar_t'First;

   function To_C   (Item : in Wide_Character) return wchar_t;
   function To_Ada (Item : in wchar_t) return Wide_Character;

   type wchar_array is array (size_t range <>) of aliased wchar_t;

   function Is_Nul_Terminated (Item : in wchar_array) return Boolean;
   function Length (Item : in wchar_array) return size_t;

   function To_C
     (Item       : in Wide_String;
      Append_Nul : in Boolean := True) return wchar_array;

   function To_Ada
     (Item     : in wchar_array;
      Trim_Nul : in Boolean := True) return Wide_String;

   procedure To_C
     (Item       : in  Wide_String;
      Target     : out wchar_array;
      Count      : out size_t;
      Append_Nul : in  Boolean := True);

   procedure To_Ada
     (Item     : in  wchar_array;
      Target   : out Wide_String;
      Count    : out Natural;
      Trim_Nul : in  Boolean := True);

   Terminator_Error : exception;
end Interfaces.C;
