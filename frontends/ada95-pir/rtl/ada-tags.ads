-- ISO/IEC 8652:1995 3.9
package Ada.Tags is
   pragma Preelaborate (Ada.Tags);

   type Tag is private;

   function Expanded_Name (T : Tag) return String;
   function External_Tag  (T : Tag) return String;
   function Internal_Tag  (External : String) return Tag;

   Tag_Error : exception;

private
   type Tag is new Long_Integer;
end Ada.Tags;
