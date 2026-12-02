-- ISO/IEC 8652:1995 A.4.7
package Ada.Strings.Wide_Maps is
   pragma Preelaborate (Ada.Strings.Wide_Maps);

   type Wide_Character_Set is private;

   Null_Set : constant Wide_Character_Set;

   type Wide_Character_Range is record
      Low  : Wide_Character;
      High : Wide_Character;
   end record;

   type Wide_Character_Ranges is
     array (Positive range <>) of Wide_Character_Range;

   function To_Set    (Ranges : in Wide_Character_Ranges) return Wide_Character_Set;
   function To_Set    (Span   : in Wide_Character_Range)  return Wide_Character_Set;
   function To_Ranges (Set    : in Wide_Character_Set)    return Wide_Character_Ranges;

   function "="   (Left, Right : in Wide_Character_Set) return Boolean;
   function "not" (Right : in Wide_Character_Set)       return Wide_Character_Set;
   function "and" (Left, Right : in Wide_Character_Set) return Wide_Character_Set;
   function "or"  (Left, Right : in Wide_Character_Set) return Wide_Character_Set;
   function "xor" (Left, Right : in Wide_Character_Set) return Wide_Character_Set;
   function "-"   (Left, Right : in Wide_Character_Set) return Wide_Character_Set;

   function Is_In
     (Element : in Wide_Character;
      Set     : in Wide_Character_Set) return Boolean;

   function Is_Subset
     (Elements : in Wide_Character_Set;
      Set      : in Wide_Character_Set) return Boolean;

   function "<="
     (Left  : in Wide_Character_Set;
      Right : in Wide_Character_Set) return Boolean
     renames Is_Subset;

   subtype Wide_Character_Sequence is Wide_String;

   function To_Set      (Sequence  : in Wide_Character_Sequence) return Wide_Character_Set;
   function To_Set      (Singleton : in Wide_Character)          return Wide_Character_Set;
   function To_Sequence (Set       : in Wide_Character_Set)      return Wide_Character_Sequence;

   type Wide_Character_Mapping is private;

   function Value
     (Map     : in Wide_Character_Mapping;
      Element : in Wide_Character) return Wide_Character;

   Identity : constant Wide_Character_Mapping;

   function To_Mapping
     (From, To : in Wide_Character_Sequence) return Wide_Character_Mapping;

   function To_Domain (Map : in Wide_Character_Mapping) return Wide_Character_Sequence;
   function To_Range  (Map : in Wide_Character_Mapping) return Wide_Character_Sequence;

   type Wide_Character_Mapping_Function is
     access function (From : in Wide_Character) return Wide_Character;

private
   type Wide_Character_Set is record
      Data : Long_Integer := 0;
   end record;
   Null_Set : constant Wide_Character_Set := (Data => 0);

   type Wide_Character_Mapping is record
      Data : Long_Integer := 0;
   end record;
   Identity : constant Wide_Character_Mapping := (Data => 0);
end Ada.Strings.Wide_Maps;
