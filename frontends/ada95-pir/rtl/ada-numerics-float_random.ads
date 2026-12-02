-- ISO/IEC 8652:1995 A.5.2
package Ada.Numerics.Float_Random is
   type Generator is limited private;

   subtype Uniformly_Distributed is Float range 0.0 .. 1.0;

   function Random (Gen : Generator) return Uniformly_Distributed;

   procedure Reset
     (Gen       : in Generator;
      Initiator : in Integer);

   procedure Reset (Gen : in Generator);

   type State is private;

   procedure Save
     (Gen      : in  Generator;
      To_State : out State);

   procedure Reset
     (Gen        : in Generator;
      From_State : in State);

   Max_Image_Width : constant := 32;

   function Image (Of_State    : State)  return String;
   function Value (Coded_State : String) return State;

private
   type Generator is limited record
      S0 : Long_Integer := 0;
      S1 : Long_Integer := 0;
   end record;

   type State is record
      S0 : Long_Integer := 0;
      S1 : Long_Integer := 0;
   end record;
end Ada.Numerics.Float_Random;
