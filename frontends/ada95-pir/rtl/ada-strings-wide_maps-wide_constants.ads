-- ISO/IEC 8652:1995 A.4.7
package Ada.Strings.Wide_Maps.Wide_Constants is
   pragma Preelaborate (Ada.Strings.Wide_Maps.Wide_Constants);

   Control_Set           : constant Wide_Character_Set;
   Graphic_Set           : constant Wide_Character_Set;
   Letter_Set            : constant Wide_Character_Set;
   Lower_Set             : constant Wide_Character_Set;
   Upper_Set             : constant Wide_Character_Set;
   Basic_Set             : constant Wide_Character_Set;
   Decimal_Digit_Set     : constant Wide_Character_Set;
   Hexadecimal_Digit_Set : constant Wide_Character_Set;
   Alphanumeric_Set      : constant Wide_Character_Set;
   Special_Set           : constant Wide_Character_Set;
   ISO_646_Set           : constant Wide_Character_Set;
   Character_Set         : constant Wide_Character_Set;

   Lower_Case_Map        : constant Wide_Character_Mapping;
   Upper_Case_Map        : constant Wide_Character_Mapping;
   Basic_Map             : constant Wide_Character_Mapping;

private
   Control_Set           : constant Wide_Character_Set := (Data => 1);
   Graphic_Set           : constant Wide_Character_Set := (Data => 2);
   Letter_Set            : constant Wide_Character_Set := (Data => 3);
   Lower_Set             : constant Wide_Character_Set := (Data => 4);
   Upper_Set             : constant Wide_Character_Set := (Data => 5);
   Basic_Set             : constant Wide_Character_Set := (Data => 6);
   Decimal_Digit_Set     : constant Wide_Character_Set := (Data => 7);
   Hexadecimal_Digit_Set : constant Wide_Character_Set := (Data => 8);
   Alphanumeric_Set      : constant Wide_Character_Set := (Data => 9);
   Special_Set           : constant Wide_Character_Set := (Data => 10);
   ISO_646_Set           : constant Wide_Character_Set := (Data => 11);
   Character_Set         : constant Wide_Character_Set := (Data => 12);

   Lower_Case_Map        : constant Wide_Character_Mapping := (Data => 1);
   Upper_Case_Map        : constant Wide_Character_Mapping := (Data => 2);
   Basic_Map             : constant Wide_Character_Mapping := (Data => 3);
end Ada.Strings.Wide_Maps.Wide_Constants;
