package body W2_Rbr_Root is
   type Mem_Stream is new Ada.Streams.Root_Stream_Type with record
      Buf  : Ada.Streams.Stream_Element_Array (1 .. 512) := (others => 0);
      WPos : Ada.Streams.Stream_Element_Offset := 0;
      RPos : Ada.Streams.Stream_Element_Offset := 0;
   end record;

   procedure Read
     (Stream : in out Mem_Stream;
      Item   : out Ada.Streams.Stream_Element_Array;
      Last   : out Ada.Streams.Stream_Element_Offset);

   procedure Write
     (Stream : in out Mem_Stream;
      Item   : in Ada.Streams.Stream_Element_Array);

   procedure Read
     (Stream : in out Mem_Stream;
      Item   : out Ada.Streams.Stream_Element_Array;
      Last   : out Ada.Streams.Stream_Element_Offset)
   is
      use Ada.Streams;
      Avail : constant Stream_Element_Offset := Stream.WPos - Stream.RPos;
      Cnt   : Stream_Element_Offset := Item'Length;
   begin
      if Cnt > Avail then
         Cnt := Avail;
      end if;
      if Cnt > 0 then
         Item (Item'First .. Item'First + Cnt - 1) :=
           Stream.Buf (Stream.RPos + 1 .. Stream.RPos + Cnt);
         Stream.RPos := Stream.RPos + Cnt;
         Last := Item'First + Cnt - 1;
      else
         Last := Item'First - 1;
      end if;
   end Read;

   procedure Write
     (Stream : in out Mem_Stream;
      Item   : in Ada.Streams.Stream_Element_Array)
   is
      use Ada.Streams;
   begin
      if Item'Length > 0 then
         Stream.Buf (Stream.WPos + 1 .. Stream.WPos + Item'Length) := Item;
         Stream.WPos := Stream.WPos + Item'Length;
      end if;
   end Write;

   function Sum_Val (X : Root) return Integer is
   begin
      return X.Id;
   end Sum_Val;

   function Class_Stream_Roundtrip (X : Root'Class) return Integer is
      S : aliased Mem_Stream;
   begin
      Root'Class'Output (S'Access, X);
      declare
         Y : constant Root'Class := Root'Class'Input (S'Access);
      begin
         return Sum_Val (Y);
      end;
   end Class_Stream_Roundtrip;

   procedure Copy_Class_Object (X : Root'Class) is
      Local_Copy : Root'Class := X;
   begin
      if Sum_Val (Local_Copy) < 0 then
         null;
      end if;
   end Copy_Class_Object;

   procedure Custom_Write
     (S : access Ada.Streams.Root_Stream_Type'Class;
      V : in Custom_Rec)
   is
   begin
      Custom_Write_Hits := Custom_Write_Hits + 1;
      Integer'Write (S, V.Val + 100);
   end Custom_Write;

   procedure Custom_Read
     (S : access Ada.Streams.Root_Stream_Type'Class;
      V : out Custom_Rec)
   is
      Raw : Integer := 0;
   begin
      Custom_Read_Hits := Custom_Read_Hits + 1;
      Integer'Read (S, Raw);
      V.Val := Raw - 100;
   end Custom_Read;

   function Test_Default_Output_Calls_Write (V : Integer) return Integer is
      S   : aliased Mem_Stream;
      Obj : constant Custom_Rec := (Val => V);
      Out_Obj : Custom_Rec;
   begin
      Custom_Rec'Output (S'Access, Obj);
      Out_Obj := Custom_Rec'Input (S'Access);
      return Out_Obj.Val;
   end Test_Default_Output_Calls_Write;

   function Get_Global_Lim return Lim_Rec is
   begin
      return Global_Lim;
   end Get_Global_Lim;

   function Get_Bad_Local_Lim return Lim_Rec is
      Local : Lim_Rec;
   begin
      return Local;
   end Get_Bad_Local_Lim;

   function Get_Global_TLim return Tag_Lim is
   begin
      return Global_TLim;
   end Get_Global_TLim;

   protected body Prot_Box is
      procedure Set (V : Integer) is
      begin
         Data := V;
      end Set;
      function Get return Integer is
      begin
         return Data;
      end Get;
   end Prot_Box;

   function Get_Global_Prot return Prot_Box is
   begin
      return Global_Prot;
   end Get_Global_Prot;

   procedure Adjust (Obj : in out Tracked) is
   begin
      Self_Adj_Hits := Self_Adj_Hits + 1;
      Obj.V := Obj.V + 1;
   end Adjust;

   procedure Finalize (Obj : in out Tracked) is
   begin
      if Obj.V >= 0 then
         Self_Fin_Hits := Self_Fin_Hits + 1;
      end if;
   end Finalize;

   function C_Exported_Adder (Base : Integer) return Integer is
      Acc : Integer := Base;
      procedure Bump (D : Integer) is
      begin
         Acc := Acc + D + Base;
      end Bump;
   begin
      Bump (5);
      return Acc;
   end C_Exported_Adder;
end W2_Rbr_Root;
