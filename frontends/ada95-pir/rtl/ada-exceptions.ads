-- ISO/IEC 8652:1995 11.4.1
package Ada.Exceptions is
   pragma Preelaborate (Ada.Exceptions);

   type Exception_Id is private;
   Null_Id : constant Exception_Id;

   function Exception_Name (Id : Exception_Id) return String;

   type Exception_Occurrence is limited private;
   type Exception_Occurrence_Access is access all Exception_Occurrence;
   Null_Occurrence : constant Exception_Occurrence;

   procedure Raise_Exception (E : in Exception_Id; Message : in String := "");
   function Exception_Message (X : Exception_Occurrence) return String;
   procedure Reraise_Occurrence (X : in Exception_Occurrence);

   function Exception_Identity (X : Exception_Occurrence) return Exception_Id;
   function Exception_Name (X : Exception_Occurrence) return String;
   function Exception_Information (X : Exception_Occurrence) return String;

   procedure Save_Occurrence
     (Target : out Exception_Occurrence;
      Source : in  Exception_Occurrence);
   function Save_Occurrence
     (Source : Exception_Occurrence) return Exception_Occurrence_Access;

private
   type Exception_Id is new Long_Integer;
   Null_Id : constant Exception_Id := 0;

   type Exc_Msg_Buf is array (1 .. 256) of Character;
   type Exception_Occurrence is record
      Id      : Exception_Id := Null_Id;
      Msg_Len : Integer := 0;
      Pad     : Integer := 0;
      Msg     : Exc_Msg_Buf := (others => ASCII.NUL);
   end record;

   Null_Occurrence : constant Exception_Occurrence :=
     (Id => Null_Id, Msg_Len => 0, Pad => 0, Msg => (others => ASCII.NUL));
end Ada.Exceptions;
