-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 Chapter 14 I/O Runtime Specification (replaces ada_io.c).
-- Implements Text_IO, Sequential_IO, Direct_IO, and Low_Level_IO on top of
-- the shared PIR PAL (Ada_Rt_Sys) and Ada_Rt_Core.
-- Directly exports C-ABI @__ada_* symbols via pragma Export.

with Ada_Rt_Sys; use Ada_Rt_Sys;

package Ada_Rt_Io is

   procedure Raise_Data_Error;
   pragma Export (C, Raise_Data_Error, "__ada_raise_data_error");

   procedure Cleanup_Temps;
   pragma Export (C, Cleanup_Temps, "__ada_io_atexit_cb");

   -- File management
   procedure Tio_Create
     (F_Ptr : Long_Integer; Mode : Integer;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer);
   pragma Export (C, Tio_Create, "__ada_tio_create");

   procedure Tio_Open
     (F_Ptr : Long_Integer; Mode : Integer;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer);
   pragma Export (C, Tio_Open, "__ada_tio_open");

   procedure Tio_Close (F_Ptr : Long_Integer);
   pragma Export (C, Tio_Close, "__ada_tio_close");

   procedure Tio_Delete (F_Ptr : Long_Integer);
   pragma Export (C, Tio_Delete, "__ada_tio_delete");

   procedure Tio_Reset (F_Ptr : Long_Integer);
   pragma Export (C, Tio_Reset, "__ada_tio_reset");

   procedure Tio_Reset_Mode (F_Ptr : Long_Integer; New_Mode : Integer);
   pragma Export (C, Tio_Reset_Mode, "__ada_tio_reset_mode");

   function Tio_Is_Open (F_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Tio_Is_Open, "__ada_tio_is_open");

   function Tio_Mode (F_Ptr : Long_Integer) return U8_Byte;
   pragma Export (C, Tio_Mode, "__ada_tio_mode");

   function Tio_Name (F_Ptr : Long_Integer; Len_Out : Long_Integer) return Long_Integer;
   pragma Export (C, Tio_Name, "__ada_tio_name");

   function Tio_Form (F_Ptr : Long_Integer; Len_Out : Long_Integer) return Long_Integer;
   pragma Export (C, Tio_Form, "__ada_tio_form");

   -- Default files
   function Tio_Standard_Input return Integer;
   pragma Export (C, Tio_Standard_Input, "__ada_tio_standard_input");

   function Tio_Standard_Output return Integer;
   pragma Export (C, Tio_Standard_Output, "__ada_tio_standard_output");

   function Tio_Current_Input return Integer;
   pragma Export (C, Tio_Current_Input, "__ada_tio_current_input");

   function Tio_Current_Output return Integer;
   pragma Export (C, Tio_Current_Output, "__ada_tio_current_output");

   procedure Tio_Set_Input (F_Ptr : Long_Integer);
   pragma Export (C, Tio_Set_Input, "__ada_tio_set_input");

   procedure Tio_Set_Output (F_Ptr : Long_Integer);
   pragma Export (C, Tio_Set_Output, "__ada_tio_set_output");

   -- Line/page length & column/line/page control
   procedure Tio_Set_Line_Length (F_Ptr : Long_Integer; To : Integer);
   pragma Export (C, Tio_Set_Line_Length, "__ada_tio_set_line_length");

   procedure Tio_Set_Page_Length (F_Ptr : Long_Integer; To : Integer);
   pragma Export (C, Tio_Set_Page_Length, "__ada_tio_set_page_length");

   function Tio_Line_Length (F_Ptr : Long_Integer) return Integer;
   pragma Export (C, Tio_Line_Length, "__ada_tio_line_length");

   function Tio_Page_Length (F_Ptr : Long_Integer) return Integer;
   pragma Export (C, Tio_Page_Length, "__ada_tio_page_length");

   function Tio_Col (F_Ptr : Long_Integer) return Integer;
   pragma Export (C, Tio_Col, "__ada_tio_col");

   function Tio_Line (F_Ptr : Long_Integer) return Integer;
   pragma Export (C, Tio_Line, "__ada_tio_line");

   function Tio_Page (F_Ptr : Long_Integer) return Integer;
   pragma Export (C, Tio_Page, "__ada_tio_page");

   procedure Tio_New_Line (F_Ptr : Long_Integer; Spacing : Integer);
   pragma Export (C, Tio_New_Line, "__ada_tio_new_line");

   procedure Tio_New_Page (F_Ptr : Long_Integer);
   pragma Export (C, Tio_New_Page, "__ada_tio_new_page");

   procedure Tio_Skip_Line (F_Ptr : Long_Integer; Spacing : Integer);
   pragma Export (C, Tio_Skip_Line, "__ada_tio_skip_line");

   procedure Tio_Skip_Page (F_Ptr : Long_Integer);
   pragma Export (C, Tio_Skip_Page, "__ada_tio_skip_page");

   function Tio_End_Of_Line (F_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Tio_End_Of_Line, "__ada_tio_end_of_line");

   function Tio_End_Of_Page (F_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Tio_End_Of_Page, "__ada_tio_end_of_page");

   function Tio_End_Of_File (F_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Tio_End_Of_File, "__ada_tio_end_of_file");

   procedure Tio_Set_Col (F_Ptr : Long_Integer; To : Integer);
   pragma Export (C, Tio_Set_Col, "__ada_tio_set_col");

   procedure Tio_Set_Line (F_Ptr : Long_Integer; To : Integer);
   pragma Export (C, Tio_Set_Line, "__ada_tio_set_line");

   -- Character & string I/O
   procedure Tio_Put_Char (F_Ptr : Long_Integer; C : U8_Byte);
   pragma Export (C, Tio_Put_Char, "__ada_tio_put_char");

   procedure Tio_Put_Str (F_Ptr : Long_Integer; Ptr_A : Long_Integer; Len : Integer);
   pragma Export (C, Tio_Put_Str, "__ada_tio_put_str");

   procedure Tio_Put_Line (F_Ptr : Long_Integer; Ptr_A : Long_Integer; Len : Integer);
   pragma Export (C, Tio_Put_Line, "__ada_tio_put_line");

   function Tio_Get_Char (F_Ptr : Long_Integer) return U8_Byte;
   pragma Export (C, Tio_Get_Char, "__ada_tio_get_char");

   procedure Tio_Get_Str (F_Ptr : Long_Integer; Ptr_A : Long_Integer; Len : Integer);
   pragma Export (C, Tio_Get_Str, "__ada_tio_get_str");

   procedure Tio_Get_Line
     (F_Ptr : Long_Integer; Ptr_A : Long_Integer;
      First : Integer; Len : Integer; Last_Out : Long_Integer);
   pragma Export (C, Tio_Get_Line, "__ada_tio_get_line");

   -- Integer_IO / Float_IO / Fixed_IO / Enumeration_IO
   procedure Tio_Put_I64
     (F_Ptr : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer);
   pragma Export (C, Tio_Put_I64, "__ada_tio_put_i64");

   procedure Tio_Put_I64_Str
     (Dst : Long_Integer; Dst_Len : Integer; Val : Long_Integer; Base : Integer);
   pragma Export (C, Tio_Put_I64_Str, "__ada_tio_put_i64_str");

   function Tio_Get_I64 (F_Ptr : Long_Integer; Width : Integer) return Long_Integer;
   pragma Export (C, Tio_Get_I64, "__ada_tio_get_i64");

   function Tio_Get_I64_Str
     (Src : Long_Integer; First : Integer; Len : Integer; Last_Out : Long_Integer)
      return Long_Integer;
   pragma Export (C, Tio_Get_I64_Str, "__ada_tio_get_i64_str");

   procedure Tio_Put_F64
     (F_Ptr : Long_Integer; Val : Long_Float;
      Fore : Integer; Aft : Integer; Exp_Digits : Integer);
   pragma Export (C, Tio_Put_F64, "__ada_tio_put_f64");

   procedure Tio_Put_F64_Str
     (Dst : Long_Integer; Dst_Len : Integer; Val : Long_Float;
      Aft : Integer; Exp_Digits : Integer);
   pragma Export (C, Tio_Put_F64_Str, "__ada_tio_put_f64_str");

   function Tio_Get_F64 (F_Ptr : Long_Integer; Width : Integer) return Long_Float;
   pragma Export (C, Tio_Get_F64, "__ada_tio_get_f64");

   function Tio_Get_F64_Str
     (Src : Long_Integer; First : Integer; Len : Integer; Last_Out : Long_Integer)
      return Long_Float;
   pragma Export (C, Tio_Get_F64_Str, "__ada_tio_get_f64_str");

   procedure Tio_Put_Fix64
     (F_Ptr : Long_Integer; Ticks : Long_Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Fore : Integer; Aft : Integer; Exp_Digits : Integer);
   pragma Export (C, Tio_Put_Fix64, "__ada_tio_put_fix64");

   procedure Tio_Put_Fix64_Str
     (Dst : Long_Integer; Dst_Len : Integer; Ticks : Long_Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Aft : Integer; Exp_Digits : Integer);
   pragma Export (C, Tio_Put_Fix64_Str, "__ada_tio_put_fix64_str");

   function Tio_Get_Fix64
     (F_Ptr : Long_Integer; Width : Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Lo : Long_Integer; Hi : Long_Integer) return Long_Integer;
   pragma Export (C, Tio_Get_Fix64, "__ada_tio_get_fix64");

   function Tio_Get_Fix64_Str
     (Src : Long_Integer; First : Integer; Len : Integer; Last_Out : Long_Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Lo : Long_Integer; Hi : Long_Integer) return Long_Integer;
   pragma Export (C, Tio_Get_Fix64_Str, "__ada_tio_get_fix64_str");

   procedure Tio_Put_Enum
     (F_Ptr : Long_Integer; Lit : Long_Integer; Width : Integer; Lower_Case : Integer);
   pragma Export (C, Tio_Put_Enum, "__ada_tio_put_enum");

   procedure Tio_Put_Enum_Str
     (Dst : Long_Integer; Dst_Len : Integer; Lit : Long_Integer; Lower_Case : Integer);
   pragma Export (C, Tio_Put_Enum_Str, "__ada_tio_put_enum_str");

   function Tio_Get_Enum
     (F_Ptr : Long_Integer; Tbl : Long_Integer; Count : Integer; Is_Char_Type : Integer)
      return Integer;
   pragma Export (C, Tio_Get_Enum, "__ada_tio_get_enum");

   function Tio_Get_Enum_Str
     (Src : Long_Integer; First : Integer; Len : Integer;
      Tbl : Long_Integer; Count : Integer; Last_Out : Long_Integer; Is_Char_Type : Integer)
      return Integer;
   pragma Export (C, Tio_Get_Enum_Str, "__ada_tio_get_enum_str");

   -- Sequential_IO / Direct_IO / Low_Level_IO
   procedure Bio_Create
     (F_Ptr : Long_Integer; Kind : Integer; Mode : Integer;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer; Elem_Sz : Long_Integer);
   pragma Export (C, Bio_Create, "__ada_bio_create");

   procedure Bio_Open
     (F_Ptr : Long_Integer; Kind : Integer; Mode : Integer;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer; Elem_Sz : Long_Integer);
   pragma Export (C, Bio_Open, "__ada_bio_open");

   procedure Seq_Read (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer);
   pragma Export (C, Seq_Read, "__ada_seq_read");

   procedure Seq_Write (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer);
   pragma Export (C, Seq_Write, "__ada_seq_write");

   procedure Seq_Read_Framed (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer);
   pragma Export (C, Seq_Read_Framed, "__ada_seq_read_framed");

   procedure Seq_Write_Framed (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer);
   pragma Export (C, Seq_Write_Framed, "__ada_seq_write_framed");

   procedure Seq_Read_Framed_Nd
     (F_Ptr : Long_Integer; Item : Long_Integer;
      Ndims : Integer; Lens : Long_Integer; Elem_Sz : Long_Integer);
   pragma Export (C, Seq_Read_Framed_Nd, "__ada_seq_read_framed_nd");

   procedure Seq_Write_Framed_Nd
     (F_Ptr : Long_Integer; Item : Long_Integer;
      Ndims : Integer; Lens : Long_Integer; Elem_Sz : Long_Integer);
   pragma Export (C, Seq_Write_Framed_Nd, "__ada_seq_write_framed_nd");

   function Seq_Eof (F_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Seq_Eof, "__ada_seq_eof");

   procedure Dir_Read
     (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer;
      From_Pos : Long_Integer; Has_Pos : Integer);
   pragma Export (C, Dir_Read, "__ada_dir_read");

   procedure Dir_Write
     (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer;
      To_Pos : Long_Integer; Has_Pos : Integer);
   pragma Export (C, Dir_Write, "__ada_dir_write");

   procedure Dir_Set_Index (F_Ptr : Long_Integer; To_Pos : Long_Integer);
   pragma Export (C, Dir_Set_Index, "__ada_dir_set_index");

   function Dir_Index (F_Ptr : Long_Integer) return Integer;
   pragma Export (C, Dir_Index, "__ada_dir_index");

   function Dir_Size (F_Ptr : Long_Integer) return Integer;
   pragma Export (C, Dir_Size, "__ada_dir_size");

   function Dir_Eof (F_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Dir_Eof, "__ada_dir_eof");

   procedure Llio_Send (Dev : Integer; Data : Long_Integer);
   pragma Export (C, Llio_Send, "__ada_llio_send");

   procedure Llio_Recv (Dev : Integer; Data : Long_Integer);
   pragma Export (C, Llio_Recv, "__ada_llio_recv");

end Ada_Rt_Io;
