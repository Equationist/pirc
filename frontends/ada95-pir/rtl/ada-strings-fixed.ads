-- ISO/IEC 8652:1995 A.4.3
package Ada.Strings.Fixed is
   pragma Preelaborate (Ada.Strings.Fixed);

   procedure Move
     (Source  : in  String;
      Target  : out String;
      Drop    : in  Truncation := Error;
      Justify : in  Alignment  := Left;
      Pad     : in  Character  := Space);

   function Index
     (Source  : in String;
      Pattern : in String;
      Going   : in Direction := Forward) return Natural;

   function Count (Source : in String; Pattern : in String) return Natural;

   function Trim (Source : in String; Side : in Trim_End) return String;
   function Head (Source : in String; Count : in Natural; Pad : in Character := Space) return String;
   function Tail (Source : in String; Count : in Natural; Pad : in Character := Space) return String;
   function "*" (Left : in Natural; Right : in Character) return String;
   function "*" (Left : in Natural; Right : in String) return String;
end Ada.Strings.Fixed;
