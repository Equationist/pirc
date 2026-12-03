-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Core Runtime C-ABI contract:
-- heap/secondary-stack, 'Image/'Value, exponentiation, Calendar/Real_Time,
-- Ada.Tags registry, Ada.Finalization scope chains, and Command_Line.

package Ada95_Rt_Core is

   -- Internal Ada-ABI helpers shared across runtime units (avoids PIR ptr/i64 extern collision)
   function Alloc_Addr (Bytes : Long_Integer) return Long_Integer;
   procedure Free_Addr (P : Long_Integer);
   function Ss_Alloc_Addr (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer;
   function Cstr_Len_Addr (S : Long_Integer) return Integer;
   function Img_I64_Addr (Val : Long_Integer; Buf : Long_Integer) return Integer;
   function Img_U64_Addr (Val : Long_Integer; Buf : Long_Integer) return Integer;
   function Img_F64_Prec_Addr (Val : Long_Float; Digs : Integer; Buf : Long_Integer) return Integer;
   function Img_Fixed_Addr (Val : Long_Float; Aft : Integer; Buf : Long_Integer) return Integer;
   function Val_F64_Addr (Ptr_A : Long_Integer; Len : Integer) return Long_Float;

   -- Heap & Secondary Stack
   function Alloc (Bytes : Long_Integer) return Long_Integer;
   pragma Export (C, Alloc, "__ada_alloc");

   function Alloc_Aligned (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer;
   pragma Export (C, Alloc_Aligned, "__ada_alloc_aligned");

   procedure Free (P : Long_Integer);
   pragma Export (C, Free, "__ada_free");

   function Ss_Mark return Long_Integer;
   pragma Export (C, Ss_Mark, "__ada_ss_mark");

   function Ss_Alloc (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer;
   pragma Export (C, Ss_Alloc, "__ada_ss_alloc");

   procedure Ss_Release (Mark : Long_Integer);
   pragma Export (C, Ss_Release, "__ada_ss_release");

   -- 'Image, 'Value, 'Width, and C-string length
   function Cstr_Len (S : Long_Integer) return Integer;
   pragma Export (C, Cstr_Len, "__ada_cstr_len");

   function Cstr_Nlen (S : Long_Integer; Max_Len : Long_Integer) return Long_Integer;
   pragma Export (C, Cstr_Nlen, "__ada_cstr_nlen");

   function Img_I64 (Val : Long_Integer; Buf : Long_Integer) return Integer;
   pragma Export (C, Img_I64, "__ada_img_i64");

   function Img_U64 (Val : Long_Integer; Buf : Long_Integer) return Integer;
   pragma Export (C, Img_U64, "__ada_img_u64");

   function Img_F64 (Val : Long_Float; Buf : Long_Integer) return Integer;
   pragma Export (C, Img_F64, "__ada_img_f64");

   function Img_F64_Prec (Val : Long_Float; Digs : Integer; Buf : Long_Integer) return Integer;
   pragma Export (C, Img_F64_Prec, "__ada_img_f64_prec");

   function Img_Fixed (Val : Long_Float; Aft : Integer; Buf : Long_Integer) return Integer;
   pragma Export (C, Img_Fixed, "__ada_img_fixed");

   function Img_Char (C : Integer; Buf : Long_Integer) return Integer;
   pragma Export (C, Img_Char, "__ada_img_char");

   function Val_Char (Ptr_A : Long_Integer; Len : Integer) return Integer;
   pragma Export (C, Val_Char, "__ada_val_char");

   function Val_I64 (Ptr_A : Long_Integer; Len : Integer) return Long_Integer;
   pragma Export (C, Val_I64, "__ada_val_i64");

   function Val_F64 (Ptr_A : Long_Integer; Len : Integer) return Long_Float;
   pragma Export (C, Val_F64, "__ada_val_f64");

   function Val_Enum (Ptr_A : Long_Integer; Len : Integer; Tbl : Long_Integer; Cnt : Integer) return Integer;
   pragma Export (C, Val_Enum, "__ada_val_enum");

   -- Exponentiation & rounding
   function Ipow_I64 (Base : Long_Integer; Exp : Integer; Checked : Integer) return Long_Integer;
   pragma Export (C, Ipow_I64, "__ada_ipow_i64");

   function Mpow_U64 (Base : Long_Integer; Exp : Integer; Modulus : Long_Integer) return Long_Integer;
   pragma Export (C, Mpow_U64, "__ada_mpow_u64");

   function Fpow_F64 (Base : Long_Float; Exp : Integer) return Long_Float;
   pragma Export (C, Fpow_F64, "__ada_fpow_f64");

   function F64_To_I64_Round (X : Long_Float; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer;
   pragma Export (C, F64_To_I64_Round, "__ada_f64_to_i64_round");

   -- Calendar & Real_Time (nanoseconds)
   function Clock_Ns return Long_Integer;
   pragma Export (C, Clock_Ns, "__ada_clock_ns");

   function Mono_Clock_Ns return Long_Integer;
   pragma Export (C, Mono_Clock_Ns, "__ada_mono_clock_ns");

   function Cal_Time_Of (Year, Month, Day : Integer; Sec_Ns : Long_Integer) return Long_Integer;
   pragma Export (C, Cal_Time_Of, "__ada_cal_time_of");

   procedure Cal_Split (Date_Ns : Long_Integer; Y_Out, M_Out, D_Out, S_Out : Long_Integer);
   pragma Export (C, Cal_Split, "__ada_cal_split");

   -- Ada.Finalization per-scope LIFO finalization chains (RM 7.6.1)
   function Fin_Enter return Long_Integer;
   pragma Export (C, Fin_Enter, "__ada_fin_enter");

   procedure Fin_Register (Scope_Mark : Long_Integer; Obj_Ptr : Long_Integer; Fin_Fn : Long_Integer);
   pragma Export (C, Fin_Register, "__ada_fin_register");

   procedure Fin_Unregister (Obj_Ptr : Long_Integer);
   pragma Export (C, Fin_Unregister, "__ada_fin_unregister");

   procedure Fin_Leave (Scope_Mark : Long_Integer);
   pragma Export (C, Fin_Leave, "__ada_fin_leave");

   -- Ada.Exceptions formatting
   function Exc_Info (Occ : Long_Integer; Buf : Long_Integer) return Integer;
   pragma Export (C, Exc_Info, "__ada_exc_info");

   function Exc_Info_Ss (Occ : Long_Integer; Out_Len : Long_Integer) return Long_Integer;
   pragma Export (C, Exc_Info_Ss, "__ada_exc_info_ss");

   -- Ada.Numerics random number generator (xorshift64*)
   procedure Rand_Reset (Gen : Long_Integer; Seed : Integer; Has_Seed : Integer);
   pragma Export (C, Rand_Reset, "__ada_rand_reset");

   function Rand_Next_U64 (Gen : Long_Integer) return Long_Integer;
   pragma Export (C, Rand_Next_U64, "__ada_rand_next_u64");

   function Rand_Next_F64 (Gen : Long_Integer) return Long_Float;
   pragma Export (C, Rand_Next_F64, "__ada_rand_next_f64");

   -- Ada.Tags external-tag registry (RM 3.9 Internal_Tag)
   procedure Tag_Register (Tag_Ptr : Long_Integer);
   pragma Export (C, Tag_Register, "__ada_tag_register");

   function Tag_Lookup_External (Ext_Ptr : Long_Integer; Ext_Len : Integer) return Long_Integer;
   pragma Export (C, Tag_Lookup_External, "__ada_tag_lookup_external");

   -- Ada.Command_Line
   function Cmd_Arg_Count return Integer;
   pragma Export (C, Cmd_Arg_Count, "__ada_cmd_arg_count");

   function Cmd_Arg_Ptr (Idx : Integer) return Long_Integer;
   pragma Export (C, Cmd_Arg_Ptr, "__ada_cmd_arg_ptr");

   procedure Cmd_Set_Exit_Status (Code : Integer);
   pragma Export (C, Cmd_Set_Exit_Status, "__ada_cmd_set_exit_status");

   function Cmd_Get_Exit_Status return Integer;
   pragma Export (C, Cmd_Get_Exit_Status, "__ada_cmd_get_exit_status");

end Ada95_Rt_Core;
