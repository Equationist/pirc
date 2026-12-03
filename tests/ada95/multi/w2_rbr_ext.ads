with Ada.Finalization;
with Ada.Streams;
with W2_Rbr_Root;

package W2_Rbr_Ext is
   type Ext_Ctrl is new Ada.Finalization.Controlled with record
      K : Integer := 0;
   end record;
   procedure Adjust (Obj : in out Ext_Ctrl);
   procedure Finalize (Obj : in out Ext_Ctrl);

   -- Separate-unit extension of non-controlled Root, adding custom stream ops & controlled component
   type Ext is new W2_Rbr_Root.Root with record
      Extra : Integer := 0;
      C     : Ext_Ctrl;
   end record;
   function Sum_Val (X : Ext) return Integer;

   procedure Ext_Write
     (S : access Ada.Streams.Root_Stream_Type'Class;
      V : in Ext);
   procedure Ext_Read
     (S : access Ada.Streams.Root_Stream_Type'Class;
      V : out Ext);
   for Ext'Write use Ext_Write;
   for Ext'Read use Ext_Read;

   Ext_Stream_W_Hits : Integer := 0;
   Ext_Stream_R_Hits : Integer := 0;
end W2_Rbr_Ext;
