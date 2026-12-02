-- ISO/IEC 8652:1995 7.6
package Ada.Finalization is
   pragma Preelaborate (Ada.Finalization);

   type Controlled is abstract tagged private;
   procedure Initialize (Object : in out Controlled);
   procedure Adjust     (Object : in out Controlled);
   procedure Finalize   (Object : in out Controlled);

   type Limited_Controlled is abstract tagged limited private;
   procedure Initialize (Object : in out Limited_Controlled);
   procedure Finalize   (Object : in out Limited_Controlled);

private
   type Controlled is abstract tagged null record;
   type Limited_Controlled is abstract tagged limited null record;
end Ada.Finalization;
