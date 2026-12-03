with Ada.Finalization;
with Ada.Streams;

package W2_Rbr_Root is
   -- Cross-unit tagged root (NOT controlled itself; child in separate unit adds controlled part)
   type Root is tagged record
      Id : Integer := 0;
   end record;
   function Sum_Val (X : Root) return Integer;

   -- Stream round-trip compiled WITHOUT with-ing any child extension unit!
   function Class_Stream_Roundtrip (X : Root'Class) return Integer;
   -- Copy + destroy Root'Class in a unit that does NOT know about child controlled extensions!
   procedure Copy_Class_Object (X : Root'Class);

   -- Default T'Output / T'Input calling user-defined T'Write / T'Read
   type Custom_Rec is record
      Val : Integer := 0;
   end record;
   procedure Custom_Write
     (S : access Ada.Streams.Root_Stream_Type'Class;
      V : in Custom_Rec);
   procedure Custom_Read
     (S : access Ada.Streams.Root_Stream_Type'Class;
      V : out Custom_Rec);
   for Custom_Rec'Write use Custom_Write;
   for Custom_Rec'Read use Custom_Read;
   Custom_Write_Hits : Integer := 0;
   Custom_Read_Hits  : Integer := 0;
   function Test_Default_Output_Calls_Write (V : Integer) return Integer;

   -- Return-by-Reference (RM 6.5(11-20))
   type Lim_Rec is limited record
      Tag_Num : Integer := 42;
   end record;
   Global_Lim : Lim_Rec;
   function Get_Global_Lim return Lim_Rec;
   function Get_Bad_Local_Lim return Lim_Rec;

   type Tag_Lim is tagged limited record
      Val : Integer := 99;
   end record;
   function Get_Global_TLim return Tag_Lim;
   Global_TLim : Tag_Lim;

   protected type Prot_Box is
      procedure Set (V : Integer);
      function Get return Integer;
   private
      Data : Integer := 77;
   end Prot_Box;
   Global_Prot : Prot_Box;
   function Get_Global_Prot return Prot_Box;

   -- Controlled self-assignment (RM 7.6(17)) & disc-array deep copy before Adjust
   Self_Fin_Hits : Integer := 0;
   Self_Adj_Hits : Integer := 0;
   type Tracked is new Ada.Finalization.Controlled with record
      V : Integer := 0;
   end record;
   procedure Adjust (Obj : in out Tracked);
   procedure Finalize (Obj : in out Tracked);

   subtype Small_Len is Natural range 0 .. 16;
   type Int_Arr is array (Positive range <>) of Integer;
   type Disc_Holder (Len : Small_Len := 2) is record
      A : Int_Arr (1 .. Len) := (others => 0);
      T : Tracked;
   end record;

   -- Library-level pragma Export (C, ...) with nested capturing subprogram
   function C_Exported_Adder (Base : Integer) return Integer;
   pragma Export (C, C_Exported_Adder, "w2_c_exported_adder");

   -- Cross-unit controlled tracking counters (updated by W2_Rbr_Ext)
   Ext_Adj_Hits : Integer := 0;
   Ext_Fin_Hits : Integer := 0;
end W2_Rbr_Root;
