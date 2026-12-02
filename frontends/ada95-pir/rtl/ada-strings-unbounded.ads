-- ISO/IEC 8652:1995 A.4.5
with Ada.Finalization;

package Ada.Strings.Unbounded is
   pragma Preelaborate (Ada.Strings.Unbounded);

   type Unbounded_String is private;
   Null_Unbounded_String : constant Unbounded_String;

   function Length (Source : in Unbounded_String) return Natural;
   function To_Unbounded_String (Source : in String) return Unbounded_String;
   function To_Unbounded_String (Length : in Natural) return Unbounded_String;
   function To_String (Source : in Unbounded_String) return String;

   procedure Append (Source : in out Unbounded_String; New_Item : in Unbounded_String);
   procedure Append (Source : in out Unbounded_String; New_Item : in String);
   procedure Append (Source : in out Unbounded_String; New_Item : in Character);

   function "&" (Left, Right : in Unbounded_String) return Unbounded_String;
   function "&" (Left : in Unbounded_String; Right : in String) return Unbounded_String;
   function "&" (Left : in String; Right : in Unbounded_String) return Unbounded_String;
   function "&" (Left : in Unbounded_String; Right : in Character) return Unbounded_String;
   function "&" (Left : in Character; Right : in Unbounded_String) return Unbounded_String;

   function Element (Source : in Unbounded_String; Index : in Positive) return Character;
   procedure Replace_Element (Source : in out Unbounded_String; Index : in Positive; By : in Character);
   function Slice (Source : in Unbounded_String; Low : in Positive; High : in Natural) return String;

   function "="  (Left, Right : in Unbounded_String) return Boolean;
   function "="  (Left : in Unbounded_String; Right : in String) return Boolean;
   function "="  (Left : in String; Right : in Unbounded_String) return Boolean;
   function "<"  (Left, Right : in Unbounded_String) return Boolean;
   function "<=" (Left, Right : in Unbounded_String) return Boolean;
   function ">"  (Left, Right : in Unbounded_String) return Boolean;
   function ">=" (Left, Right : in Unbounded_String) return Boolean;

private
   type String_Access is access all String;
   type Unbounded_String is new Ada.Finalization.Controlled with record
      Data : Long_Integer := 0;
      Len  : Natural := 0;
      Cap  : Natural := 0;
   end record;
   procedure Initialize (Object : in out Unbounded_String);
   procedure Adjust     (Object : in out Unbounded_String);
   procedure Finalize   (Object : in out Unbounded_String);

   Null_Unbounded_String : constant Unbounded_String :=
     (Ada.Finalization.Controlled with Data => 0, Len => 0, Cap => 0);
end Ada.Strings.Unbounded;
