-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 I/O Runtime C-ABI contract (Text_IO, Sequential_IO, Direct_IO).

package Ada95_Rt_IO is

   -- Standard output / Text_IO core primitives
   procedure Put_Char (File : Long_Integer; C : Integer);
   pragma Export (C, Put_Char, "__ada_tio_put_char");

   procedure Put_Str (File : Long_Integer; Buf : Long_Integer; Len : Long_Integer);
   pragma Export (C, Put_Str, "__ada_tio_put_str");

   procedure Put_Line (File : Long_Integer; Buf : Long_Integer; Len : Long_Integer);
   pragma Export (C, Put_Line, "__ada_tio_put_line");

   procedure New_Line (File : Long_Integer; Spacing : Integer);
   pragma Export (C, New_Line, "__ada_tio_new_line");

   procedure Flush (File : Long_Integer);
   pragma Export (C, Flush, "__ada_tio_flush");

   function Get_Char (File : Long_Integer) return Integer;
   pragma Export (C, Get_Char, "__ada_tio_get_char");

   function Get_Line (File : Long_Integer; Buf : Long_Integer; Max_Len : Long_Integer) return Long_Integer;
   pragma Export (C, Get_Line, "__ada_tio_get_line");

   procedure Skip_Line (File : Long_Integer; Spacing : Integer);
   pragma Export (C, Skip_Line, "__ada_tio_skip_line");

   function End_Of_Line (File : Long_Integer) return Integer;
   pragma Export (C, End_Of_Line, "__ada_tio_eol");

   function End_Of_File (File : Long_Integer) return Integer;
   pragma Export (C, End_Of_File, "__ada_tio_eof");

   procedure Put_Int (File : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer);
   pragma Export (C, Put_Int, "__ada_tio_put_int");

   procedure Put_Uint (File : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer);
   pragma Export (C, Put_Uint, "__ada_tio_put_uint");

   procedure Put_Float (File : Long_Integer; Val : Long_Float; Fore : Integer; Aft : Integer; Exp : Integer);
   pragma Export (C, Put_Float, "__ada_tio_put_float");

   function Get_Int (File : Long_Integer; Width : Integer) return Long_Integer;
   pragma Export (C, Get_Int, "__ada_tio_get_int");

   function Get_Float (File : Long_Integer; Width : Integer) return Long_Float;
   pragma Export (C, Get_Float, "__ada_tio_get_float");

   -- String-buffer Put/Get helpers (Text_IO Integer_IO/Modular_IO/Float_IO/Fixed_IO)
   procedure Put_Int_Str (Buf : Long_Integer; Len : Integer; Val : Long_Integer; Base : Integer);
   pragma Export (C, Put_Int_Str, "__ada_tio_put_int_str");

   procedure Put_Uint_Str (Buf : Long_Integer; Len : Integer; Val : Long_Integer; Base : Integer);
   pragma Export (C, Put_Uint_Str, "__ada_tio_put_uint_str");

   procedure Put_Float_Str (Buf : Long_Integer; Len : Integer; Val : Long_Float; Aft : Integer; Exp : Integer);
   pragma Export (C, Put_Float_Str, "__ada_tio_put_float_str");

   function Get_Int_Str (Buf : Long_Integer; Len : Integer; Last_Out : Long_Integer) return Long_Integer;
   pragma Export (C, Get_Int_Str, "__ada_tio_get_int_str");

   function Get_Float_Str (Buf : Long_Integer; Len : Integer; Last_Out : Long_Integer) return Long_Float;
   pragma Export (C, Get_Float_Str, "__ada_tio_get_float_str");

   -- Column, Line, Page positioning & queries
   procedure Set_Col (File : Long_Integer; To : Long_Integer);
   pragma Export (C, Set_Col, "__ada_tio_set_col");

   procedure Set_Line (File : Long_Integer; To : Long_Integer);
   pragma Export (C, Set_Line, "__ada_tio_set_line");

   function Col (File : Long_Integer) return Long_Integer;
   pragma Export (C, Col, "__ada_tio_col");

   function Line (File : Long_Integer) return Long_Integer;
   pragma Export (C, Line, "__ada_tio_line");

   function Page (File : Long_Integer) return Long_Integer;
   pragma Export (C, Page, "__ada_tio_page");

   -- File management (mode: 0=In, 1=Out, 2=Append)
   function File_Create (Mode : Integer; Name : Long_Integer; Name_Len : Integer) return Long_Integer;
   pragma Export (C, File_Create, "__ada_tio_create");

   function File_Open (Mode : Integer; Name : Long_Integer; Name_Len : Integer) return Long_Integer;
   pragma Export (C, File_Open, "__ada_tio_open");

   procedure File_Close (File : Long_Integer);
   pragma Export (C, File_Close, "__ada_tio_close");

   procedure File_Delete (File : Long_Integer);
   pragma Export (C, File_Delete, "__ada_tio_delete");

   procedure File_Reset (File : Long_Integer; Mode : Integer);
   pragma Export (C, File_Reset, "__ada_tio_reset");

   function File_Is_Open (File : Long_Integer) return Integer;
   pragma Export (C, File_Is_Open, "__ada_tio_is_open");

   function File_Mode (File : Long_Integer) return Integer;
   pragma Export (C, File_Mode, "__ada_tio_mode");

   function File_Name (File : Long_Integer) return Long_Integer;
   pragma Export (C, File_Name, "__ada_tio_name");

   function File_Form (File : Long_Integer) return Long_Integer;
   pragma Export (C, File_Form, "__ada_tio_form");

   function Std_Input return Long_Integer;
   pragma Export (C, Std_Input, "__ada_tio_std_in");

   function Std_Output return Long_Integer;
   pragma Export (C, Std_Output, "__ada_tio_std_out");

   function Std_Error return Long_Integer;
   pragma Export (C, Std_Error, "__ada_tio_std_err");

   function Cur_Input return Long_Integer;
   pragma Export (C, Cur_Input, "__ada_tio_cur_in");

   function Cur_Output return Long_Integer;
   pragma Export (C, Cur_Output, "__ada_tio_cur_out");

   function Cur_Error return Long_Integer;
   pragma Export (C, Cur_Error, "__ada_tio_cur_err");

   procedure Set_Input (File : Long_Integer);
   pragma Export (C, Set_Input, "__ada_tio_set_in");

   procedure Set_Output (File : Long_Integer);
   pragma Export (C, Set_Output, "__ada_tio_set_out");

   procedure Set_Error (File : Long_Integer);
   pragma Export (C, Set_Error, "__ada_tio_set_err");

   -- Sequential & Direct Binary I/O
   function Bin_Create (Mode : Integer; Name : Long_Integer; Name_Len : Integer; Elem_Sz : Long_Integer) return Long_Integer;
   pragma Export (C, Bin_Create, "__ada_bio_create");

   function Bin_Open (Mode : Integer; Name : Long_Integer; Name_Len : Integer; Elem_Sz : Long_Integer) return Long_Integer;
   pragma Export (C, Bin_Open, "__ada_bio_open");

   procedure Bin_Close (File : Long_Integer);
   pragma Export (C, Bin_Close, "__ada_bio_close");

   procedure Bin_Delete (File : Long_Integer);
   pragma Export (C, Bin_Delete, "__ada_bio_delete");

   procedure Bin_Read (File : Long_Integer; Dst : Long_Integer; Elem_Sz : Long_Integer; At_Idx : Long_Integer);
   pragma Export (C, Bin_Read, "__ada_bio_read");

   procedure Bin_Write (File : Long_Integer; Src : Long_Integer; Elem_Sz : Long_Integer; At_Idx : Long_Integer);
   pragma Export (C, Bin_Write, "__ada_bio_write");

   function Bin_Eof (File : Long_Integer) return Integer;
   pragma Export (C, Bin_Eof, "__ada_bio_eof");

   function Bin_Size (File : Long_Integer) return Long_Integer;
   pragma Export (C, Bin_Size, "__ada_bio_size");

   function Bin_Index (File : Long_Integer) return Long_Integer;
   pragma Export (C, Bin_Index, "__ada_bio_index");

   procedure Bin_Set_Index (File : Long_Integer; Idx : Long_Integer);
   pragma Export (C, Bin_Set_Index, "__ada_bio_set_index");

   function Bin_Is_Open (File : Long_Integer) return Integer;
   pragma Export (C, Bin_Is_Open, "__ada_bio_is_open");

   procedure Bin_Reset (File : Long_Integer; Mode : Integer);
   pragma Export (C, Bin_Reset, "__ada_bio_reset");

   function Bin_Mode (File : Long_Integer) return Integer;
   pragma Export (C, Bin_Mode, "__ada_bio_mode");

   function Bin_Name (File : Long_Integer) return Long_Integer;
   pragma Export (C, Bin_Name, "__ada_bio_name");

   function Bin_Form (File : Long_Integer) return Long_Integer;
   pragma Export (C, Bin_Form, "__ada_bio_form");

end Ada95_Rt_IO;
