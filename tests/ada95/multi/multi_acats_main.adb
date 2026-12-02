with Ada.Text_IO;
with Ada.Unchecked_Deallocation;
with Reg_Acats_Ops;

procedure Multi_Acats_Main is
   use Ada.Text_IO;
   use Reg_Acats_Ops;

   procedure Free_Int is new Ada.Unchecked_Deallocation (Integer, Int_Ptr);

   DS : aliased Dummy_Stream;
   X  : Priv_T;
   Sz : Integer;
   P  : Int_Ptr := new Integer'(77);
   V  : constant Integer := P.all;
begin
   Priv_T'Write (DS'Access, X);
   Priv_T'Read (DS'Access, X);
   Priv_T'Output (DS'Access, X);
   Sz := Priv_T'Input (DS'Access)'Size;
   if Get_Summary = 1111
     and then Priv_T'External_Tag = "REG_ACATS_PRIV_TAG"
     and then Sz > 0
   then
      Put_Line ("M1_PRIV_STREAM_OK");
   else
      Put_Line ("M1_PRIV_STREAM_FAIL");
   end if;

   Free_Int (P);
   if V = 77 and then P = null
     and then My_Pool.Alloc_Cnt = 1
     and then My_Pool.Free_Cnt = 1
     and then Int_Ptr'Storage_Size = 4096
   then
      Put_Line ("M2_STORAGE_POOL_OK");
   else
      Put_Line ("M2_STORAGE_POOL_FAIL");
   end if;
end Multi_Acats_Main;
