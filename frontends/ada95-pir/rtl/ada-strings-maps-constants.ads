-- ISO/IEC 8652:1995 A.4.6
package Ada.Strings.Maps.Constants is
   pragma Preelaborate (Ada.Strings.Maps.Constants);

   Control_Set           : constant Character_Set;
   Graphic_Set           : constant Character_Set;
   Letter_Set            : constant Character_Set;
   Lower_Set             : constant Character_Set;
   Upper_Set             : constant Character_Set;
   Basic_Set             : constant Character_Set;
   Decimal_Digit_Set     : constant Character_Set;
   Hexadecimal_Digit_Set : constant Character_Set;
   Alphanumeric_Set      : constant Character_Set;
   Special_Set           : constant Character_Set;
   ISO_646_Set           : constant Character_Set;

   Lower_Case_Map        : constant Character_Mapping;
   Upper_Case_Map        : constant Character_Mapping;
   Basic_Map             : constant Character_Mapping;

private
   Control_Set : constant Character_Set :=
     (Character'Val (0)   .. Character'Val (31)  => True,
      Character'Val (127) .. Character'Val (159) => True,
      others                                     => False);

   Graphic_Set : constant Character_Set :=
     (Character'Val (32)  .. Character'Val (126) => True,
      Character'Val (160) .. Character'Val (255) => True,
      others                                     => False);

   Lower_Set : constant Character_Set :=
     ('a' .. 'z'                                 => True,
      Character'Val (223) .. Character'Val (246) => True,
      Character'Val (248) .. Character'Val (255) => True,
      others                                     => False);

   Upper_Set : constant Character_Set :=
     ('A' .. 'Z'                                 => True,
      Character'Val (192) .. Character'Val (214) => True,
      Character'Val (216) .. Character'Val (222) => True,
      others                                     => False);

   Letter_Set : constant Character_Set :=
     ('A' .. 'Z'                                 => True,
      'a' .. 'z'                                 => True,
      Character'Val (192) .. Character'Val (214) => True,
      Character'Val (216) .. Character'Val (246) => True,
      Character'Val (248) .. Character'Val (255) => True,
      others                                     => False);

   Basic_Set : constant Character_Set :=
     ('A' .. 'Z'          => True,
      'a' .. 'z'          => True,
      Character'Val (198) => True,
      Character'Val (208) => True,
      Character'Val (222) => True,
      Character'Val (223) => True,
      Character'Val (230) => True,
      Character'Val (240) => True,
      Character'Val (254) => True,
      others              => False);

   Decimal_Digit_Set : constant Character_Set :=
     ('0' .. '9' => True,
      others     => False);

   Hexadecimal_Digit_Set : constant Character_Set :=
     ('0' .. '9' => True,
      'A' .. 'F' => True,
      'a' .. 'f' => True,
      others     => False);

   Alphanumeric_Set : constant Character_Set :=
     ('0' .. '9'                                 => True,
      'A' .. 'Z'                                 => True,
      'a' .. 'z'                                 => True,
      Character'Val (192) .. Character'Val (214) => True,
      Character'Val (216) .. Character'Val (246) => True,
      Character'Val (248) .. Character'Val (255) => True,
      others                                     => False);

   Special_Set : constant Character_Set :=
     (Character'Val (32)  .. Character'Val (47)  => True,
      Character'Val (58)  .. Character'Val (64)  => True,
      Character'Val (91)  .. Character'Val (96)  => True,
      Character'Val (123) .. Character'Val (126) => True,
      Character'Val (160) .. Character'Val (191) => True,
      Character'Val (215)                        => True,
      Character'Val (247)                        => True,
      others                                     => False);

   ISO_646_Set : constant Character_Set :=
     (Character'Val (0) .. Character'Val (127) => True,
      others                                   => False);

   Lower_Case_Map : constant Character_Mapping := (others => ASCII.NUL);
   Upper_Case_Map : constant Character_Mapping := (others => ASCII.NUL);
   Basic_Map      : constant Character_Mapping := (others => ASCII.NUL);
end Ada.Strings.Maps.Constants;
