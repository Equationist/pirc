-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 Core Runtime Specification (replaces ada_rt.c).
-- Backed by Ada_Rt_Sys (PIR PAL + platform-independent PIR primitives).
-- Directly exports C-ABI @__ada_* symbols via pragma Export.

with Ada_Rt_Sys; use Ada_Rt_Sys;

package Ada_Rt_Core is

   -- Calendar (Ada 83 TIME = nanoseconds since 1901-01-01 UTC)
   function Clock_Ns return Long_Integer;
   pragma Export (C, Clock_Ns, "__ada_clock_ns");

   function Cal_Time_Of (Year : Integer; Month : Integer; Day : Integer; Sec_Ticks : Long_Integer) return Long_Integer;
   pragma Export (C, Cal_Time_Of, "__ada_cal_time_of");

   procedure Cal_Split (Date_Ticks : Long_Integer; Y_Out : Long_Integer; M_Out : Long_Integer; D_Out : Long_Integer; S_Out : Long_Integer);
   pragma Export (C, Cal_Split, "__ada_cal_split");

   function Cal_Add (T : Long_Integer; D : Long_Integer) return Long_Integer;
   pragma Export (C, Cal_Add, "__ada_cal_add");

   function Cal_Sub_Dur (T : Long_Integer; D : Long_Integer) return Long_Integer;
   pragma Export (C, Cal_Sub_Dur, "__ada_cal_sub_dur");

   function Cal_Sub_Time (T1 : Long_Integer; T2 : Long_Integer) return Long_Integer;
   pragma Export (C, Cal_Sub_Time, "__ada_cal_sub_time");

   function Cal_Year (Date_Ns : Long_Integer) return Integer;
   pragma Export (C, Cal_Year, "__ada_cal_year");

   function Cal_Month (Date_Ns : Long_Integer) return Integer;
   pragma Export (C, Cal_Month, "__ada_cal_month");

   function Cal_Day (Date_Ns : Long_Integer) return Integer;
   pragma Export (C, Cal_Day, "__ada_cal_day");

   function Cal_Seconds (Date_Ns : Long_Integer) return Long_Integer;
   pragma Export (C, Cal_Seconds, "__ada_cal_seconds");

   -- 'Image and 'Value
   function Cstr_Len (S : Long_Integer) return Integer;
   pragma Export (C, Cstr_Len, "__ada_cstr_len");

   -- Internal Ada-ABI helpers shared across runtime units (avoids PIR ptr/i64 extern collision)
   function Cstr_Len_Addr (S : Long_Integer) return Integer;
   function Ss_Alloc_Addr (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer;
   function Once_Begin (State_Addr : Long_Integer) return Boolean;
   procedure Once_Done (State_Addr : Long_Integer);
   function Abs_U64 (V : Long_Integer) return Long_Integer;
   function Upper_Byte (C : Integer) return Integer;
   function Digit_Val (C : Integer) return Integer;
   function Fpow_Pos_F64 (Base : Long_Float; Ue_In : Long_Integer) return Long_Float;
   procedure Try_Apply_Signed_U64
     (Q_Lo : Long_Integer; Q_Hi : Long_Integer; Neg : Boolean;
      Out_Val : out Long_Integer; Ok : out Boolean);
   function Format_I64_Base
     (Buf : Long_Integer; Cap : Integer; Val : Long_Integer;
      Base : Integer; Leading_Space : Boolean) return Integer;
   function Lookup_Enum_Name
     (Ptr_A : Long_Integer; Len : Integer; Tbl : Long_Integer; Cnt : Integer) return Integer;

   function Img_I64 (Val : Long_Integer; Buf : Long_Integer) return Integer;
   pragma Export (C, Img_I64, "__ada_img_i64");

   function Img_Char (C : U8_Byte; Buf : Long_Integer) return Integer;
   pragma Export (C, Img_Char, "__ada_img_char");

   function Val_Char (Ptr_A : Long_Integer; Len : Integer) return U8_Byte;
   pragma Export (C, Val_Char, "__ada_val_char");

   function Val_Enum (Ptr_A : Long_Integer; Len : Integer; Tbl : Long_Integer; Cnt : Integer) return Integer;
   pragma Export (C, Val_Enum, "__ada_val_enum");

   function Val_I64 (Ptr_A : Long_Integer; Len : Integer) return Long_Integer;
   pragma Export (C, Val_I64, "__ada_val_i64");

   -- Exponentiation & Rounding
   function Ipow_I64 (Base : Long_Integer; Exp : Integer; Checked : Integer) return Long_Integer;
   pragma Export (C, Ipow_I64, "__ada_ipow_i64");

   function Ipow_I32 (Base : Integer; Exp : Integer; Checked : Integer) return Integer;
   pragma Export (C, Ipow_I32, "__ada_ipow_i32");

   function Fpow_F64 (Base : Long_Float; Exp : Integer) return Long_Float;
   pragma Export (C, Fpow_F64, "__ada_fpow_f64");

   function Fpow_F32 (Base : Float; Exp : Integer) return Float;
   pragma Export (C, Fpow_F32, "__ada_fpow_f32");

   function F64_To_I64_Round (X : Long_Float; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer;
   pragma Export (C, F64_To_I64_Round, "__ada_f64_to_i64_round");

   -- Heap & Storage Pools
   function Alloc (Bytes : Long_Integer) return Long_Integer;
   pragma Export (C, Alloc, "__ada_alloc");

   function Alloc_Aligned (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer;
   pragma Export (C, Alloc_Aligned, "__ada_alloc_aligned");

   procedure Free (P : Long_Integer);
   pragma Export (C, Free, "__ada_free");

   function Pool_Alloc (Used_P : Long_Integer; Limit : Long_Integer; Bytes : Long_Integer) return Long_Integer;
   pragma Export (C, Pool_Alloc, "__ada_pool_alloc");

   function Pool_Alloc_Aligned (Used_P : Long_Integer; Limit : Long_Integer; Bytes : Long_Integer; Align : Long_Integer) return Long_Integer;
   pragma Export (C, Pool_Alloc_Aligned, "__ada_pool_alloc_aligned");

   procedure Pool_Free (Used_P : Long_Integer; P : Long_Integer);
   pragma Export (C, Pool_Free, "__ada_pool_free");

   -- Stack Overflow Handler
   function Install_Stack_Overflow_Handler return Long_Integer;
   pragma Export (C, Install_Stack_Overflow_Handler, "__ada_install_stack_overflow_handler");

   procedure Uninstall_Stack_Overflow_Handler (Alt_Buf : Long_Integer);
   pragma Export (C, Uninstall_Stack_Overflow_Handler, "__ada_uninstall_stack_overflow_handler");

   -- Secondary Stack
   procedure Ss_Destroy;
   pragma Export (C, Ss_Destroy, "__ada_ss_destroy");

   procedure Ss_Tls_Dtor (Val : Long_Integer);
   pragma Export (C, Ss_Tls_Dtor, "__ada_ss_tls_dtor_cb");

   function Ss_Mark return Long_Integer;
   pragma Export (C, Ss_Mark, "__ada_ss_mark");

   function Ss_Alloc (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer;
   pragma Export (C, Ss_Alloc, "__ada_ss_alloc");

   procedure Ss_Release (Mark : Long_Integer);
   pragma Export (C, Ss_Release, "__ada_ss_release");

   -- Dynamic 'Width & Fixed-Point Attributes / Exact Multiply-Divide
   function Int_Width (Lo : Long_Integer; Hi : Long_Integer) return Integer;
   pragma Export (C, Int_Width, "__ada_int_width");

   function Enum_Width (Tbl : Long_Integer; Cnt : Integer; Lo : Long_Integer; Hi : Long_Integer) return Integer;
   pragma Export (C, Enum_Width, "__ada_enum_width");

   function Fixed_Mantissa (Lo : Long_Integer; Hi : Long_Integer; Base_Small : Long_Float; Sub_Small : Long_Float) return Integer;
   pragma Export (C, Fixed_Mantissa, "__ada_fixed_mantissa");

   function Fixed_Large_Ticks (Lo : Long_Integer; Hi : Long_Integer; Base_Small : Long_Float; Sub_Small : Long_Float) return Long_Integer;
   pragma Export (C, Fixed_Large_Ticks, "__ada_fixed_large_ticks");

   function Fixed_Fore (Lo : Long_Integer; Hi : Long_Integer; Base_Small : Long_Float) return Integer;
   pragma Export (C, Fixed_Fore, "__ada_fixed_fore");

   function Fixed_Fore_Rat (Lo : Long_Integer; Hi : Long_Integer; Sm_Num : Long_Integer; Sm_Den : Long_Integer) return Integer;
   pragma Export (C, Fixed_Fore_Rat, "__ada_fixed_fore_rat");

   function Fixed_Mul_I64 (A : Long_Integer; B : Long_Integer; Snum : Long_Integer; Sden : Long_Integer; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer;
   pragma Export (C, Fixed_Mul_I64, "__ada_fixed_mul_i64");

   function Fixed_Div_I64 (A : Long_Integer; B : Long_Integer; Snum : Long_Integer; Sden : Long_Integer; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer;
   pragma Export (C, Fixed_Div_I64, "__ada_fixed_div_i64");

   function Fixed_Mul_Rat_I64
     (A : Long_Integer; B : Long_Integer; F1 : Long_Integer; F2 : Long_Integer;
      G1 : Long_Integer; G2 : Long_Integer; Lo : Long_Integer; Hi : Long_Integer;
      Chk : Integer) return Long_Integer;
   pragma Export (C, Fixed_Mul_Rat_I64, "__ada_fixed_mul_rat_i64");

   function Fixed_Div_Rat_I64
     (A : Long_Integer; B : Long_Integer; F1 : Long_Integer; F2 : Long_Integer;
      G1 : Long_Integer; G2 : Long_Integer; Lo : Long_Integer; Hi : Long_Integer;
      Chk : Integer) return Long_Integer;
   pragma Export (C, Fixed_Div_Rat_I64, "__ada_fixed_div_rat_i64");

end Ada_Rt_Core;
