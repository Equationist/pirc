package body Reg_Acats_Ops is
   W_Cnt, R_Cnt, O_Cnt, I_Cnt : Integer := 0;

   procedure Read
     (Stream : in out Dummy_Stream;
      Item   : out Stream_Element_Array;
      Last   : out Stream_Element_Offset) is
   begin
      Last := Item'Last;
   end Read;

   procedure Write
     (Stream : in out Dummy_Stream;
      Item   : in Stream_Element_Array) is
   begin
      null;
   end Write;

   procedure S_Write (S : access Root_Stream_Type'Class; Item : Priv_T) is
   begin
      W_Cnt := W_Cnt + 1;
   end S_Write;

   function S_Input (S : access Root_Stream_Type'Class) return Priv_T is
   begin
      I_Cnt := I_Cnt + 1;
      return (V => 99);
   end S_Input;

   procedure S_Read (S : access Root_Stream_Type'Class; Item : out Priv_T) is
   begin
      R_Cnt := R_Cnt + 1;
      Item := (V => 42);
   end S_Read;

   procedure S_Output (S : access Root_Stream_Type'Class; Item : Priv_T) is
   begin
      O_Cnt := O_Cnt + 1;
   end S_Output;

   function Get_Summary return Integer is
   begin
      return W_Cnt * 1000 + R_Cnt * 100 + O_Cnt * 10 + I_Cnt;
   end Get_Summary;

   procedure Allocate
     (Pool                     : in out Counted_Pool;
      Storage_Address          : out System.Address;
      Size_In_Storage_Elements : in Storage_Count;
      Alignment                : in Storage_Count)
   is
      Aln   : constant Storage_Offset := Storage_Offset'Max (1, Alignment);
      Rem_O : constant Storage_Offset := (Pool.Next_Off - 1) mod Aln;
   begin
      if Rem_O /= 0 then
         Pool.Next_Off := Pool.Next_Off + (Aln - Rem_O);
      end if;
      Storage_Address := Pool.Buf (Pool.Next_Off)'Address;
      Pool.Next_Off := Pool.Next_Off + Storage_Offset'Max (1, Size_In_Storage_Elements);
      Pool.Alloc_Cnt := Pool.Alloc_Cnt + 1;
   end Allocate;

   procedure Deallocate
     (Pool                     : in out Counted_Pool;
      Storage_Address          : in System.Address;
      Size_In_Storage_Elements : in Storage_Count;
      Alignment                : in Storage_Count) is
   begin
      Pool.Free_Cnt := Pool.Free_Cnt + 1;
   end Deallocate;

   function Storage_Size (Pool : Counted_Pool) return Storage_Count is
   begin
      return Pool.Buf'Length;
   end Storage_Size;
end Reg_Acats_Ops;
