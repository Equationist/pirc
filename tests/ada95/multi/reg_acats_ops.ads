-- Library-level operational items (stream attributes on partial view before
-- completion, prefix evaluation of T'Input(S)'Size) and user Storage_Pool.
with Ada.Streams;
with System;
with System.Storage_Pools;
with System.Storage_Elements;

package Reg_Acats_Ops is
   use Ada.Streams;
   use System.Storage_Pools;
   use System.Storage_Elements;

   type Dummy_Stream is new Root_Stream_Type with null record;
   procedure Read
     (Stream : in out Dummy_Stream;
      Item   : out Stream_Element_Array;
      Last   : out Stream_Element_Offset);
   procedure Write
     (Stream : in out Dummy_Stream;
      Item   : in Stream_Element_Array);

   type Priv_T is tagged private;
   procedure S_Write  (S : access Root_Stream_Type'Class; Item : Priv_T);
   function  S_Input  (S : access Root_Stream_Type'Class) return Priv_T;
   procedure S_Read   (S : access Root_Stream_Type'Class; Item : out Priv_T);
   procedure S_Output (S : access Root_Stream_Type'Class; Item : Priv_T);

   for Priv_T'Write use S_Write;
   for Priv_T'Input use S_Input;

   function Get_Summary return Integer;

   type Counted_Pool is new Root_Storage_Pool with record
      Buf       : Storage_Array (1 .. 4096);
      Next_Off  : Storage_Offset := 1;
      Alloc_Cnt : Integer := 0;
      Free_Cnt  : Integer := 0;
   end record;

   procedure Allocate
     (Pool                     : in out Counted_Pool;
      Storage_Address          : out System.Address;
      Size_In_Storage_Elements : in Storage_Count;
      Alignment                : in Storage_Count);

   procedure Deallocate
     (Pool                     : in out Counted_Pool;
      Storage_Address          : in System.Address;
      Size_In_Storage_Elements : in Storage_Count;
      Alignment                : in Storage_Count);

   function Storage_Size (Pool : Counted_Pool) return Storage_Count;

   My_Pool : Counted_Pool;
   type Int_Ptr is access Integer;
   for Int_Ptr'Storage_Pool use My_Pool;

private
   for Priv_T'Read use S_Read;
   for Priv_T'Output use S_Output;
   for Priv_T'External_Tag use "REG_ACATS_PRIV_TAG";

   type Priv_T is tagged record
      V : Integer := 7;
   end record;
end Reg_Acats_Ops;
