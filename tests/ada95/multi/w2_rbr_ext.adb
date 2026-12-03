package body W2_Rbr_Ext is
   procedure Adjust (Obj : in out Ext_Ctrl) is
   begin
      if Obj.K >= 0 then
         W2_Rbr_Root.Ext_Adj_Hits := W2_Rbr_Root.Ext_Adj_Hits + 1;
      end if;
   end Adjust;

   procedure Finalize (Obj : in out Ext_Ctrl) is
   begin
      if Obj.K >= 0 then
         W2_Rbr_Root.Ext_Fin_Hits := W2_Rbr_Root.Ext_Fin_Hits + 1;
      end if;
   end Finalize;

   function Sum_Val (X : Ext) return Integer is
   begin
      return X.Id + X.Extra + X.C.K;
   end Sum_Val;

   procedure Ext_Write
     (S : access Ada.Streams.Root_Stream_Type'Class;
      V : in Ext)
   is
   begin
      Ext_Stream_W_Hits := Ext_Stream_W_Hits + 1;
      Integer'Write (S, V.Id);
      Integer'Write (S, V.Extra);
      Integer'Write (S, V.C.K);
   end Ext_Write;

   procedure Ext_Read
     (S : access Ada.Streams.Root_Stream_Type'Class;
      V : out Ext)
   is
   begin
      Ext_Stream_R_Hits := Ext_Stream_R_Hits + 1;
      Integer'Read (S, V.Id);
      Integer'Read (S, V.Extra);
      Integer'Read (S, V.C.K);
   end Ext_Read;
end W2_Rbr_Ext;
