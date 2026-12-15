-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Stage-0 Ada 83 compiler (ada_s0) written in the Ada bootstrap subset.
-- Compiles Ada 83 programs & multi-unit packages into valid PIR v1.0.0 HIR.
-- Usage: ada_s0 [-I <dir>]... [-c] [--target=<triple>] <input.adb|.ads|.a> [-o <out.pir>]

with Ada.Text_IO;
use Ada.Text_IO;

procedure Ada_S0 is

   -- =========================================================================
   -- C Standard Library Externs
   -- =========================================================================

   function C_Fopen (Path : String; Mode : String) return Address;
   pragma Import (C, C_Fopen, "fopen");

   function C_Fopen_Buf (Path : in out Unsigned_8; Mode : String) return Address;
   pragma Import (C, C_Fopen_Buf, "fopen");

   function C_Fclose (Fp : Address) return Integer;
   pragma Import (C, C_Fclose, "fclose");

   function C_Fread (Buf : in out Unsigned_8; Sz : Long_Integer; Count : Long_Integer; Fp : Address) return Long_Integer;
   pragma Import (C, C_Fread, "fread");

   function C_Fwrite (Buf : in out Unsigned_8; Sz : Long_Integer; Count : Long_Integer; Fp : Address) return Long_Integer;
   pragma Import (C, C_Fwrite, "fwrite");

   function C_Putchar (Ch : Integer) return Integer;
   pragma Import (C, C_Putchar, "putchar");

   procedure C_Exit (Code : Integer);
   pragma Import (C, C_Exit, "exit");

   -- =========================================================================
   -- Token Kind Constants
   -- =========================================================================

   TK_EOF       : constant Integer := 0;
   TK_IDENT     : constant Integer := 1;
   TK_INT       : constant Integer := 2;
   TK_STR       : constant Integer := 3;
   TK_CHAR      : constant Integer := 4;
   TK_FLOAT     : constant Integer := 5;

   -- Keywords
   TK_WITH      : constant Integer := 10;
   TK_USE       : constant Integer := 11;
   TK_PRAGMA    : constant Integer := 12;
   TK_PROCEDURE : constant Integer := 13;
   TK_FUNCTION  : constant Integer := 14;
   TK_IS        : constant Integer := 15;
   TK_BEGIN     : constant Integer := 16;
   TK_END       : constant Integer := 17;
   TK_RETURN    : constant Integer := 18;
   TK_TYPE      : constant Integer := 19;
   TK_SUBTYPE   : constant Integer := 20;
   TK_RECORD    : constant Integer := 21;
   TK_ARRAY     : constant Integer := 22;
   TK_OF        : constant Integer := 23;
   TK_ACCESS    : constant Integer := 24;
   TK_CONSTANT  : constant Integer := 25;
   TK_IN        : constant Integer := 26;
   TK_OUT       : constant Integer := 27;
   TK_RANGE     : constant Integer := 28;
   TK_NEW       : constant Integer := 29;
   TK_IF        : constant Integer := 30;
   TK_THEN      : constant Integer := 31;
   TK_ELSIF     : constant Integer := 32;
   TK_ELSE      : constant Integer := 33;
   TK_WHILE     : constant Integer := 34;
   TK_FOR       : constant Integer := 35;
   TK_REVERSE   : constant Integer := 36;
   TK_LOOP      : constant Integer := 37;
   TK_CASE      : constant Integer := 38;
   TK_WHEN      : constant Integer := 39;
   TK_OTHERS    : constant Integer := 40;
   TK_EXIT      : constant Integer := 41;
   TK_NULL      : constant Integer := 42;
   TK_DECLARE   : constant Integer := 43;
   TK_AND       : constant Integer := 44;
   TK_OR        : constant Integer := 45;
   TK_XOR       : constant Integer := 46;
   TK_NOT       : constant Integer := 47;
   TK_MOD       : constant Integer := 48;
   TK_REM       : constant Integer := 49;
   TK_TRUE      : constant Integer := 50;
   TK_FALSE     : constant Integer := 51;
   TK_PACKAGE   : constant Integer := 52;
   TK_BODY      : constant Integer := 53;
   TK_PRIVATE   : constant Integer := 54;
   TK_LIMITED   : constant Integer := 55;
   TK_GENERIC   : constant Integer := 56;
   TK_SEPARATE  : constant Integer := 57;
   TK_RENAMES   : constant Integer := 58;
   TK_EXCEPTION : constant Integer := 59;
   TK_RAISE     : constant Integer := 90;
   TK_ABS       : constant Integer := 91;
   TK_ALL       : constant Integer := 92;
   TK_AT        : constant Integer := 93;
   TK_DELTA     : constant Integer := 94;
   TK_DIGITS    : constant Integer := 95;
   TK_DO        : constant Integer := 96;
   TK_ENTRY     : constant Integer := 97;
   TK_GOTO      : constant Integer := 98;
   TK_SELECT    : constant Integer := 99;
   TK_ACCEPT    : constant Integer := 100;
   TK_DELAY     : constant Integer := 101;
   TK_ABORT     : constant Integer := 102;
   TK_TASK      : constant Integer := 103;
   TK_TERMINATE : constant Integer := 104;

   -- Punctuators & Operators
   TK_LPAREN    : constant Integer := 60;
   TK_RPAREN    : constant Integer := 61;
   TK_LBRACK    : constant Integer := 62;
   TK_RBRACK    : constant Integer := 63;
   TK_SEMI      : constant Integer := 64;
   TK_COLON     : constant Integer := 65;
   TK_COMMA     : constant Integer := 66;
   TK_DOT       : constant Integer := 67;
   TK_DOTDOT    : constant Integer := 68;
   TK_ASSIGN    : constant Integer := 69;
   TK_ARROW     : constant Integer := 70;
   TK_PIPE      : constant Integer := 71;
   TK_PLUS      : constant Integer := 72;
   TK_MINUS     : constant Integer := 73;
   TK_STAR      : constant Integer := 74;
   TK_SLASH     : constant Integer := 75;
   TK_AMP       : constant Integer := 76;
   TK_EQ        : constant Integer := 77;
   TK_NE        : constant Integer := 78;
   TK_LT        : constant Integer := 79;
   TK_LE        : constant Integer := 80;
   TK_GT        : constant Integer := 81;
   TK_GE        : constant Integer := 82;
   TK_TICK      : constant Integer := 83;
   TK_POW       : constant Integer := 84;
   TK_BOX       : constant Integer := 85;
   TK_LTLT      : constant Integer := 86;
   TK_GTGT      : constant Integer := 87;

   -- =========================================================================
   -- Type & Symbol Kind Constants
   -- =========================================================================

   TYK_VOID     : constant Integer := 0;
   TYK_BOOL     : constant Integer := 1;
   TYK_I8       : constant Integer := 2;
   TYK_U8       : constant Integer := 3;
   TYK_I16      : constant Integer := 4;
   TYK_U16      : constant Integer := 5;
   TYK_I32      : constant Integer := 6;
   TYK_U32      : constant Integer := 7;
   TYK_I64      : constant Integer := 8;
   TYK_U64      : constant Integer := 9;
   TYK_PTR      : constant Integer := 10;
   TYK_UARRAY   : constant Integer := 11;
   TYK_ENUM     : constant Integer := 12;
   TYK_RECORD   : constant Integer := 13;
   TYK_ARRAY    : constant Integer := 14;
   TYK_F32      : constant Integer := 15;
   TYK_F64      : constant Integer := 16;

   -- Predefined type IDs
   TID_VOID     : constant Integer := 0;
   TID_BOOL     : constant Integer := 1;
   TID_I8       : constant Integer := 2;
   TID_U8       : constant Integer := 3;
   TID_I16      : constant Integer := 4;
   TID_U16      : constant Integer := 5;
   TID_I32      : constant Integer := 6;
   TID_U32      : constant Integer := 7;
   TID_I64      : constant Integer := 8;
   TID_U64      : constant Integer := 9;
   TID_PTR      : constant Integer := 10;
   TID_STR      : constant Integer := 11;
   TID_F32      : constant Integer := 12;
   TID_F64      : constant Integer := 13;
   TID_NAT      : constant Integer := 14;
   TID_POS      : constant Integer := 15;

   -- Symbol kinds
   SK_GLOBAL    : constant Integer := 1;
   SK_LOCAL     : constant Integer := 2;
   SK_PARAM     : constant Integer := 3;
   SK_CONST     : constant Integer := 4;
   SK_FUNC      : constant Integer := 5;
   SK_TYPE      : constant Integer := 6;
   SK_PKG       : constant Integer := 7;
   SK_EXC       : constant Integer := 8;
   SK_RENAME    : constant Integer := 9;
   SK_GEN       : constant Integer := 10;
   SK_CONST_F64 : constant Integer := 11;
   SK_FRAME_VAR : constant Integer := 12;
   SK_GLOB_REN  : constant Integer := 13;

   -- Builtin package kinds
   BPKG_NONE    : constant Integer := 0;
   BPKG_TEXTIO  : constant Integer := 1;
   BPKG_ASCII   : constant Integer := 2;
   BPKG_SYSTEM  : constant Integer := 3;
   BPKG_INTIO   : constant Integer := 4;
   BPKG_ENUMIO  : constant Integer := 5;
   BPKG_FLTIO   : constant Integer := 6;
   BPKG_CAL     : constant Integer := 7;
   BPKG_IOEXC   : constant Integer := 8;
   BPKG_DIRIO   : constant Integer := 9;

   -- Special function ops
   SOP_NONE     : constant Integer := 0;
   SOP_UNCONV   : constant Integer := 1;
   SOP_UNDEALL  : constant Integer := 2;
   SOP_OP_EQ    : constant Integer := 3;
   SOP_OP_NE    : constant Integer := 4;
   SOP_OP_LT    : constant Integer := 5;
   SOP_OP_LE    : constant Integer := 6;
   SOP_OP_GT    : constant Integer := 7;
   SOP_OP_GE    : constant Integer := 8;

   -- Output buffer selectors
   BUF_TYPES    : constant Integer := 0;
   BUF_DATA     : constant Integer := 1;
   BUF_EXT      : constant Integer := 2;
   BUF_FUNC     : constant Integer := 3;
   BUF_ALLOC    : constant Integer := 4;
   BUF_BODY     : constant Integer := 5;

   -- =========================================================================
   -- Data Structures
   -- =========================================================================

   type Token_Rec is record
      Kind : Integer;
      Off  : Integer;
      Len  : Integer;
      Ival : Long_Integer;
      Line : Integer;
   end record;

   type Type_Rec is record
      Kind        : Integer;
      Name_Off    : Integer;
      Name_Len    : Integer;
      Pir_Off     : Integer;
      Pir_Len     : Integer;
      Size        : Integer;
      Align       : Integer;
      Elem_Ty     : Integer;
      Arr_Lo      : Integer;
      Arr_Len     : Integer;
      Arr_Lo2     : Integer;
      Arr_Len2    : Integer;
      Field_Start : Integer;
      Field_Count : Integer;
      Disc_Count  : Integer;
      Range_Lo    : Long_Integer;
      Range_Hi    : Long_Integer;
      Enum_Start  : Integer;
      Enum_Count  : Integer;
      Emitted     : Boolean;
   end record;

   type Field_Rec is record
      Name_Off   : Integer;
      Name_Len   : Integer;
      Ty_Id      : Integer;
      Idx        : Integer;
      Def_Tok    : Integer;
      Disc_Field : Integer;
      Disc_Lo    : Integer;
   end record;

   type Sym_Rec is record
      Name_Off  : Integer;
      Name_Len  : Integer;
      Link_Off  : Integer;
      Link_Len  : Integer;
      Kind      : Integer;
      Ty_Id     : Integer;
      Pkg_Id    : Integer;
      Is_Byref     : Boolean;
      Is_DynArr    : Boolean;
      Is_Body_Priv : Boolean;
      Reg_Id    : Integer;
      Frame_Dep : Integer;
      Frame_Fid : Integer;
      Const_Val : Long_Integer;
      Func_Id   : Integer;
      Init_Tok  : Integer;
   end record;

   type FParam_Rec is record
      Name_Off : Integer;
      Name_Len : Integer;
      Ty_Id    : Integer;
      Is_Byref : Boolean;
      Def_Tok  : Integer;
   end record;

   type Func_Rec is record
      Name_Off    : Integer;
      Name_Len    : Integer;
      Link_Off    : Integer;
      Link_Len    : Integer;
      Ret_Ty      : Integer;
      Pkg_Id      : Integer;
      Param_Start : Integer;
      Param_Count : Integer;
      Is_Extern   : Boolean;
      Is_Export   : Boolean;
      Is_Varargs  : Boolean;
      Has_Body    : Boolean;
      Has_Nested  : Boolean;
      Nest_Depth  : Integer;
      Def_Tok     : Integer;
      Inst_Id     : Integer;
      Special_Op  : Integer;
      Op_Src_Ty   : Integer;
      Op_Dst_Ty   : Integer;
      Emitted     : Boolean;
   end record;

   type Pkg_Rec is record
      Name_Off     : Integer;
      Name_Len     : Integer;
      Parent_Pkg   : Integer;
      Builtin_Kind : Integer;
      Spec_Done    : Boolean;
      Body_Done    : Boolean;
      Inst_Id      : Integer;
   end record;

   type Gen_Param_Rec is record
      Kind     : Integer; -- 1=type, 2=func/proc, 3=obj
      Name_Off : Integer;
      Name_Len : Integer;
      Def_Kind : Integer; -- 0=none, 1=box, 2=ident
      Def_Tok  : Integer;
   end record;

   type Gen_Rec is record
      Name_Off    : Integer;
      Name_Len    : Integer;
      Pkg_Id      : Integer;
      Is_Pkg      : Boolean;
      Is_Fn       : Boolean;
      Param_Start : Integer;
      Param_Count : Integer;
      Spec_Tok    : Integer;
      Body_Tok    : Integer;
   end record;

   type Inst_Bind_Rec is record
      Inst_Id   : Integer;
      Name_Off  : Integer;
      Name_Len  : Integer;
      Sym_Kind  : Integer;
      Ty_Id     : Integer;
      Func_Id   : Integer;
      Const_Val : Long_Integer;
   end record;

   type Elab_Rec is record
      Kind     : Integer; -- 1=global init, 2=pkg body begin stmts
      Sym_Id   : Integer;
      Expr_Tok : Integer;
      Pkg_Id   : Integer;
      Inst_Id  : Integer;
   end record;

   type Str_Lit_Rec is record
      Pool_Off : Integer;
      Pool_Len : Integer;
      Id       : Integer;
   end record;

   type Loop_Rec is record
      Exit_Blk : Integer;
      Name_Off : Integer;
      Name_Len : Integer;
      Exc_Base : Integer;
   end record;

   type Frame_Var_Rec is record
      Sym_Id    : Integer;
      Field_Idx : Integer;
      Ty_Id     : Integer;
      Is_Ptr    : Boolean;
   end record;

   -- =========================================================================
   -- Global Compiler State
   -- =========================================================================

   Src_Buf   : array (0 .. 524287) of Unsigned_8;
   Src_Len   : Integer := 0;

   Pool      : array (0 .. 4194303) of Unsigned_8;
   Pool_Len  : Integer := 0;

   Toks      : array (0 .. 1048575) of Token_Rec;
   Tok_Count : Integer := 0;
   T_Pos     : Integer := 0;

   Types      : array (0 .. 4095) of Type_Rec;
   Type_Count : Integer := 0;

   Fields      : array (0 .. 16383) of Field_Rec;
   Field_Count : Integer := 0;

   Syms      : array (0 .. 65535) of Sym_Rec;
   Sym_Count : Integer := 0;

   FParams      : array (0 .. 32767) of FParam_Rec;
   FParam_Count : Integer := 0;

   Funcs      : array (0 .. 16383) of Func_Rec;
   Func_Count : Integer := 0;

   Pkgs      : array (0 .. 511) of Pkg_Rec;
   Pkg_Count : Integer := 0;

   Gens      : array (0 .. 511) of Gen_Rec;
   Gen_Count : Integer := 0;

   Gen_Params      : array (0 .. 2047) of Gen_Param_Rec;
   Gen_Param_Count : Integer := 0;

   Inst_Binds      : array (0 .. 4095) of Inst_Bind_Rec;
   Inst_Bind_Count : Integer := 0;
   Next_Inst_Id    : Integer := 1;

   Elabs      : array (0 .. 4095) of Elab_Rec;
   Elab_Count : Integer := 0;

   Str_Lits      : array (0 .. 16383) of Str_Lit_Rec;
   Str_Lit_Count : Integer := 0;

   -- Search paths (-I) & loaded file path dedup table
   Inc_Dir_Off   : array (0 .. 31) of Integer;
   Inc_Dir_Len   : array (0 .. 31) of Integer;
   Inc_Dir_Count : Integer := 0;

   Loaded_Off    : array (0 .. 255) of Integer;
   Loaded_Len    : array (0 .. 255) of Integer;
   Loaded_Count  : Integer := 0;

   Path_Buf : array (0 .. 1023) of Unsigned_8;
   Path_Len : Integer := 0;

   -- Package & visibility scope stack
   Cur_Pkg       : Integer := 0;
   Cur_Inst      : Integer := -1;
   Use_Pkgs      : array (0 .. 1023) of Integer;
   Use_Base      : Integer := 0;
   Use_Count     : Integer := 0;
   Pkg_Use_Owner : array (0 .. 2047) of Integer;
   Pkg_Use_Tgt   : array (0 .. 2047) of Integer;
   Pkg_Use_Cnt   : Integer := 0;
   Cur_Func_Id   : Integer := -1;
   Cur_Nest_Dep  : Integer := 0;

   -- Output buffers
   Types_Buf : array (0 .. 524287) of Unsigned_8;
   Types_Len : Integer := 0;
   Data_Buf  : array (0 .. 2097151) of Unsigned_8;
   Data_Len  : Integer := 0;
   Ext_Buf   : array (0 .. 262143) of Unsigned_8;
   Ext_Len   : Integer := 0;
   Func_Buf  : array (0 .. 67108863) of Unsigned_8;
   Func_Len  : Integer := 0;
   Alloc_Buf : array (0 .. 524287) of Unsigned_8;
   Alloc_Len : Integer := 0;
   Body_Buf  : array (0 .. 4194303) of Unsigned_8;
   Body_Len  : Integer := 0;

   -- Emitter state
   Next_Reg       : Integer := 0;
   Next_Blk       : Integer := 1;
   Next_Exc_Id    : Integer := 1;
   Blk_Term       : Boolean := False;
   Cur_Ret_Ty     : Integer := 0;
   Cur_Sret_Reg   : Integer := -1;
   Cur_Target_Ty  : Integer := -1;
   Cur_Exc_Depth  : Integer := 0;
   Cur_Frame_Fid  : Integer := -1;
   Cur_Frame_Old  : Integer := -1;
   Cur_Frame_Dep  : Integer := 0;

   Has_Slice_Type : Boolean := False;
   Has_Printf     : Boolean := False;
   Has_Snprintf   : Boolean := False;
   Has_Putchar    : Boolean := False;
   Has_Strcmp     : Boolean := False;
   Has_Memcmp     : Boolean := False;
   Has_Memcpy     : Boolean := False;
   Has_Malloc     : Boolean := False;
   Has_Calloc     : Boolean := False;
   Has_Free       : Boolean := False;
   Has_Exit       : Boolean := False;
   Has_Strtol     : Boolean := False;
   Has_Setjmp     : Boolean := False;
   Has_Exc_Rt     : Boolean := False;
   Has_Disp_Rt    : Boolean := False;
   Has_Ipow       : Boolean := False;
   Has_Ada_Cmd_Rt : Boolean := False;
   Has_File_IO    : Boolean := False;
   Has_Strlen     : Boolean := False;
   In_Main_Func   : Boolean := False;
   Want_Void_Call : Boolean := False;
   In_With_Load   : Boolean := False;
   In_Pkg_Body_D  : Boolean := False;

   Loop_Stk       : array (0 .. 63) of Loop_Rec;
   Loop_Depth     : Integer := 0;

   Frame_Vars     : array (0 .. 2047) of Frame_Var_Rec;
   Frame_Var_Cnt  : Integer := 0;

   -- Frame builder state for enclosing subprogram with nested subprograms
   Cur_Frm_Slot  : Integer := -1;
   Cur_Frm_Base  : Integer := 0;
   Cur_Frm_Cnt   : Integer := 0;

   -- CLI options
   Compile_Only   : Boolean := False;
   Has_Target     : Boolean := False;
   Target_Off     : Integer := 0;
   Target_Len     : Integer := 0;
   Emitted_Main   : Boolean := False;
   Main_Body_Tok  : Integer := -1;
   Main_Sym_Base  : Integer := 0;

   -- =========================================================================
   -- Output Buffer Helpers
   -- =========================================================================

   procedure Buf_Put_Byte (Which : Integer; B : Unsigned_8) is
   begin
      case Which is
         when BUF_TYPES =>
            if Types_Len < 524287 then
               Types_Buf (Types_Len) := B;
               Types_Len := Types_Len + 1;
            end if;
         when BUF_DATA =>
            if Data_Len < 2097151 then
               Data_Buf (Data_Len) := B;
               Data_Len := Data_Len + 1;
            end if;
         when BUF_EXT =>
            if Ext_Len < 262143 then
               Ext_Buf (Ext_Len) := B;
               Ext_Len := Ext_Len + 1;
            end if;
         when BUF_FUNC =>
            if Func_Len < 67108863 then
               Func_Buf (Func_Len) := B;
               Func_Len := Func_Len + 1;
            end if;
         when BUF_ALLOC =>
            if Alloc_Len < 524287 then
               Alloc_Buf (Alloc_Len) := B;
               Alloc_Len := Alloc_Len + 1;
            end if;
         when BUF_BODY =>
            if Body_Len < 4194303 then
               Body_Buf (Body_Len) := B;
               Body_Len := Body_Len + 1;
            end if;
         when others =>
            null;
      end case;
   end Buf_Put_Byte;

   procedure Buf_Put_Str (Which : Integer; S : String) is
      N : Integer := Integer (Length (S));
   begin
      for I in 0 .. N - 1 loop
         Buf_Put_Byte (Which, S (I));
      end loop;
   end Buf_Put_Str;

   procedure Buf_Put_Pool (Which : Integer; Off : Integer; Len : Integer) is
   begin
      for I in 0 .. Len - 1 loop
         Buf_Put_Byte (Which, Pool (Off + I));
      end loop;
   end Buf_Put_Pool;

   procedure Buf_Put_Int (Which : Integer; Val : Long_Integer) is
      V   : Long_Integer := Val;
      Dig : array (0 .. 31) of Unsigned_8;
      Cnt : Integer := 0;
   begin
      if V < -9223372036854775807 then
         Buf_Put_Str (Which, "-9223372036854775808");
         return;
      end if;
      if V < 0 then
         Buf_Put_Byte (Which, 45); -- '-'
         V := -V;
      end if;
      if V = 0 then
         Buf_Put_Byte (Which, 48); -- '0'
         return;
      end if;
      while V > 0 loop
         Dig (Cnt) := Unsigned_8 (48 + (V mod 10));
         Cnt := Cnt + 1;
         V := V / 10;
      end loop;
      for I in reverse 0 .. Cnt - 1 loop
         Buf_Put_Byte (Which, Dig (I));
      end loop;
   end Buf_Put_Int;

   procedure Buf_Put_Reg (Which : Integer; R : Integer) is
   begin
      if R < 0 then
         Buf_Put_Str (Which, "%arg_");
         Buf_Put_Int (Which, Long_Integer (-(R + 1)));
      else
         Buf_Put_Str (Which, "%v");
         Buf_Put_Int (Which, Long_Integer (R));
      end if;
   end Buf_Put_Reg;

   procedure Buf_Put_Lbl (Which : Integer; B : Integer) is
   begin
      Buf_Put_Str (Which, "L");
      Buf_Put_Int (Which, Long_Integer (B));
   end Buf_Put_Lbl;

   procedure Emit_Label (B : Integer) is
   begin
      Buf_Put_Lbl (BUF_BODY, B);
      Buf_Put_Str (BUF_BODY, ":\n");
      Blk_Term := False;
   end Emit_Label;

   function Fresh_Reg return Integer is
      R : Integer := Next_Reg;
   begin
      Next_Reg := Next_Reg + 1;
      return R;
   end Fresh_Reg;

   function Fresh_Blk return Integer is
      B : Integer := Next_Blk;
   begin
      Next_Blk := Next_Blk + 1;
      return B;
   end Fresh_Blk;

   -- =========================================================================
   -- Character & String Pool Helpers
   -- =========================================================================

   function To_Lower (C : Unsigned_8) return Unsigned_8 is
   begin
      if C >= 65 and C <= 90 then
         return C + 32;
      end if;
      return C;
   end To_Lower;

   function Is_Alpha (C : Unsigned_8) return Boolean is
   begin
      return (C >= 65 and C <= 90) or (C >= 97 and C <= 122) or C = 95;
   end Is_Alpha;

   function Is_Digit (C : Unsigned_8) return Boolean is
   begin
      return C >= 48 and C <= 57;
   end Is_Digit;

   function Is_Alnum (C : Unsigned_8) return Boolean is
   begin
      return Is_Alpha (C) or Is_Digit (C);
   end Is_Alnum;

   function Hex_Val (C : Unsigned_8) return Integer is
   begin
      if C >= 48 and C <= 57 then return Integer (C) - 48; end if;
      if C >= 65 and C <= 70 then return Integer (C) - 55; end if;
      if C >= 97 and C <= 102 then return Integer (C) - 87; end if;
      return -1;
   end Hex_Val;

   procedure Pool_Put_Byte (B : Unsigned_8) is
   begin
      if Pool_Len < 4194303 then
         Pool (Pool_Len) := B;
         Pool_Len := Pool_Len + 1;
      end if;
   end Pool_Put_Byte;

   procedure Pool_Put_Str (S : String) is
      N : Integer := Integer (Length (S));
   begin
      for I in 0 .. N - 1 loop
         Pool_Put_Byte (S (I));
      end loop;
   end Pool_Put_Str;

   procedure Pool_Put_Int (Val : Long_Integer) is
      V   : Long_Integer := Val;
      Dig : array (0 .. 31) of Unsigned_8;
      Cnt : Integer := 0;
   begin
      if V < 0 then
         Pool_Put_Byte (45);
         V := -V;
      end if;
      if V = 0 then
         Pool_Put_Byte (48);
         return;
      end if;
      while V > 0 loop
         Dig (Cnt) := Unsigned_8 (48 + (V mod 10));
         Cnt := Cnt + 1;
         V := V / 10;
      end loop;
      for I in reverse 0 .. Cnt - 1 loop
         Pool_Put_Byte (Dig (I));
      end loop;
   end Pool_Put_Int;

   function Pool_Add_Str (S : String) return Integer is
      Start : Integer := Pool_Len;
   begin
      Pool_Put_Str (S);
      return Start;
   end Pool_Add_Str;

   function Pool_Add_Src (Off : Integer; Len : Integer) return Integer is
      Start : Integer := Pool_Len;
   begin
      for I in 0 .. Len - 1 loop
         Pool_Put_Byte (Src_Buf (Off + I));
      end loop;
      return Start;
   end Pool_Add_Src;

   function Pool_Eq_CI (Off1 : Integer; Len1 : Integer; Off2 : Integer; Len2 : Integer) return Boolean is
   begin
      if Len1 /= Len2 then
         return False;
      end if;
      for I in 0 .. Len1 - 1 loop
         if To_Lower (Pool (Off1 + I)) /= To_Lower (Pool (Off2 + I)) then
            return False;
         end if;
      end loop;
      return True;
   end Pool_Eq_CI;

   function Pool_Eq_Str_CI (Off : Integer; Len : Integer; S : String) return Boolean is
      N : Integer := Integer (Length (S));
   begin
      if Len /= N then
         return False;
      end if;
      for I in 0 .. N - 1 loop
         if To_Lower (Pool (Off + I)) /= To_Lower (S (I)) then
            return False;
         end if;
      end loop;
      return True;
   end Pool_Eq_Str_CI;

   function Pool_Eq_Exact (Off1 : Integer; Len1 : Integer; Off2 : Integer; Len2 : Integer) return Boolean is
   begin
      if Len1 /= Len2 then
         return False;
      end if;
      for I in 0 .. Len1 - 1 loop
         if Pool (Off1 + I) /= Pool (Off2 + I) then
            return False;
         end if;
      end loop;
      return True;
   end Pool_Eq_Exact;

   procedure Pool_Put_Sanitized (Off : Integer; Len : Integer) is
      C : Unsigned_8 := 0;
   begin
      for I in 0 .. Len - 1 loop
         C := To_Lower (Pool (Off + I));
         if Is_Alnum (C) then
            Pool_Put_Byte (C);
         elsif C = 43 then Pool_Put_Str ("op_plus");
         elsif C = 45 then Pool_Put_Str ("op_minus");
         elsif C = 42 then Pool_Put_Str ("op_mul");
         elsif C = 47 then Pool_Put_Str ("op_div");
         elsif C = 61 then Pool_Put_Str ("op_eq");
         elsif C = 60 then Pool_Put_Str ("op_lt");
         elsif C = 62 then Pool_Put_Str ("op_gt");
         elsif C = 38 then Pool_Put_Str ("op_cat");
         else Pool_Put_Byte (95);
         end if;
      end loop;
   end Pool_Put_Sanitized;

   procedure Make_Mangled_Name (Prefix : String; Pkg : Integer; NOff : Integer; NLen : Integer; Id : Integer;
                                Out_Off : out Integer; Out_Len : out Integer) is
   begin
      Out_Off := Pool_Len;
      Pool_Put_Str (Prefix);
      if Pkg > 0 then
         Pool_Put_Str ("p");
         Pool_Put_Int (Long_Integer (Pkg));
         Pool_Put_Str ("_");
      end if;
      Pool_Put_Sanitized (NOff, NLen);
      if Id >= 0 then
         Pool_Put_Str ("_");
         Pool_Put_Int (Long_Integer (Id));
      end if;
      Out_Len := Pool_Len - Out_Off;
   end Make_Mangled_Name;

   procedure Fatal_Error (Msg : String) is
   begin
      if T_Pos >= 0 and T_Pos < Tok_Count then
         WriteLn ("ada_s0 error (line ", Toks (T_Pos).Line, ", tok=", Toks (T_Pos).Kind, "): ", Msg);
      else
         WriteLn ("ada_s0 error: ", Msg);
      end if;
      C_Exit (1);
   end Fatal_Error;

   procedure Fatal_Ident_Error (Msg : String; NOff : Integer; NLen : Integer) is
      Dummy : Integer := 0;
   begin
      if T_Pos >= 0 and T_Pos < Tok_Count then
         Write ("ada_s0 error (line ", Toks (T_Pos).Line, ", tok=", Toks (T_Pos).Kind, "): ", Msg, " [");
      else
         Write ("ada_s0 error: ", Msg, " [");
      end if;
      for I in 0 .. NLen - 1 loop
         Dummy := C_Putchar (Integer (Pool (NOff + I)));
      end loop;
      WriteLn ("]");
      if Dummy < 0 then null; end if;
      C_Exit (1);
   end Fatal_Ident_Error;

   -- =========================================================================
   -- Lexer (Ada 83 complete)
   -- =========================================================================

   function Lookup_Keyword (Off : Integer; Len : Integer) return Integer is
   begin
      if Pool_Eq_Str_CI (Off, Len, "with") then return TK_WITH; end if;
      if Pool_Eq_Str_CI (Off, Len, "use") then return TK_USE; end if;
      if Pool_Eq_Str_CI (Off, Len, "pragma") then return TK_PRAGMA; end if;
      if Pool_Eq_Str_CI (Off, Len, "procedure") then return TK_PROCEDURE; end if;
      if Pool_Eq_Str_CI (Off, Len, "function") then return TK_FUNCTION; end if;
      if Pool_Eq_Str_CI (Off, Len, "is") then return TK_IS; end if;
      if Pool_Eq_Str_CI (Off, Len, "begin") then return TK_BEGIN; end if;
      if Pool_Eq_Str_CI (Off, Len, "end") then return TK_END; end if;
      if Pool_Eq_Str_CI (Off, Len, "return") then return TK_RETURN; end if;
      if Pool_Eq_Str_CI (Off, Len, "type") then return TK_TYPE; end if;
      if Pool_Eq_Str_CI (Off, Len, "subtype") then return TK_SUBTYPE; end if;
      if Pool_Eq_Str_CI (Off, Len, "record") then return TK_RECORD; end if;
      if Pool_Eq_Str_CI (Off, Len, "array") then return TK_ARRAY; end if;
      if Pool_Eq_Str_CI (Off, Len, "of") then return TK_OF; end if;
      if Pool_Eq_Str_CI (Off, Len, "access") then return TK_ACCESS; end if;
      if Pool_Eq_Str_CI (Off, Len, "constant") then return TK_CONSTANT; end if;
      if Pool_Eq_Str_CI (Off, Len, "in") then return TK_IN; end if;
      if Pool_Eq_Str_CI (Off, Len, "out") then return TK_OUT; end if;
      if Pool_Eq_Str_CI (Off, Len, "range") then return TK_RANGE; end if;
      if Pool_Eq_Str_CI (Off, Len, "new") then return TK_NEW; end if;
      if Pool_Eq_Str_CI (Off, Len, "if") then return TK_IF; end if;
      if Pool_Eq_Str_CI (Off, Len, "then") then return TK_THEN; end if;
      if Pool_Eq_Str_CI (Off, Len, "elsif") then return TK_ELSIF; end if;
      if Pool_Eq_Str_CI (Off, Len, "else") then return TK_ELSE; end if;
      if Pool_Eq_Str_CI (Off, Len, "while") then return TK_WHILE; end if;
      if Pool_Eq_Str_CI (Off, Len, "for") then return TK_FOR; end if;
      if Pool_Eq_Str_CI (Off, Len, "reverse") then return TK_REVERSE; end if;
      if Pool_Eq_Str_CI (Off, Len, "loop") then return TK_LOOP; end if;
      if Pool_Eq_Str_CI (Off, Len, "case") then return TK_CASE; end if;
      if Pool_Eq_Str_CI (Off, Len, "when") then return TK_WHEN; end if;
      if Pool_Eq_Str_CI (Off, Len, "others") then return TK_OTHERS; end if;
      if Pool_Eq_Str_CI (Off, Len, "exit") then return TK_EXIT; end if;
      if Pool_Eq_Str_CI (Off, Len, "null") then return TK_NULL; end if;
      if Pool_Eq_Str_CI (Off, Len, "declare") then return TK_DECLARE; end if;
      if Pool_Eq_Str_CI (Off, Len, "and") then return TK_AND; end if;
      if Pool_Eq_Str_CI (Off, Len, "or") then return TK_OR; end if;
      if Pool_Eq_Str_CI (Off, Len, "xor") then return TK_XOR; end if;
      if Pool_Eq_Str_CI (Off, Len, "not") then return TK_NOT; end if;
      if Pool_Eq_Str_CI (Off, Len, "mod") then return TK_MOD; end if;
      if Pool_Eq_Str_CI (Off, Len, "rem") then return TK_REM; end if;
      if Pool_Eq_Str_CI (Off, Len, "true") then return TK_TRUE; end if;
      if Pool_Eq_Str_CI (Off, Len, "false") then return TK_FALSE; end if;
      if Pool_Eq_Str_CI (Off, Len, "package") then return TK_PACKAGE; end if;
      if Pool_Eq_Str_CI (Off, Len, "body") then return TK_BODY; end if;
      if Pool_Eq_Str_CI (Off, Len, "private") then return TK_PRIVATE; end if;
      if Pool_Eq_Str_CI (Off, Len, "limited") then return TK_LIMITED; end if;
      if Pool_Eq_Str_CI (Off, Len, "generic") then return TK_GENERIC; end if;
      if Pool_Eq_Str_CI (Off, Len, "separate") then return TK_SEPARATE; end if;
      if Pool_Eq_Str_CI (Off, Len, "renames") then return TK_RENAMES; end if;
      if Pool_Eq_Str_CI (Off, Len, "exception") then return TK_EXCEPTION; end if;
      if Pool_Eq_Str_CI (Off, Len, "raise") then return TK_RAISE; end if;
      if Pool_Eq_Str_CI (Off, Len, "abs") then return TK_ABS; end if;
      if Pool_Eq_Str_CI (Off, Len, "all") then return TK_ALL; end if;
      if Pool_Eq_Str_CI (Off, Len, "at") then return TK_AT; end if;
      if Pool_Eq_Str_CI (Off, Len, "delta") then return TK_DELTA; end if;
      if Pool_Eq_Str_CI (Off, Len, "digits") then return TK_DIGITS; end if;
      if Pool_Eq_Str_CI (Off, Len, "do") then return TK_DO; end if;
      if Pool_Eq_Str_CI (Off, Len, "entry") then return TK_ENTRY; end if;
      if Pool_Eq_Str_CI (Off, Len, "goto") then return TK_GOTO; end if;
      if Pool_Eq_Str_CI (Off, Len, "select") then return TK_SELECT; end if;
      if Pool_Eq_Str_CI (Off, Len, "accept") then return TK_ACCEPT; end if;
      if Pool_Eq_Str_CI (Off, Len, "delay") then return TK_DELAY; end if;
      if Pool_Eq_Str_CI (Off, Len, "abort") then return TK_ABORT; end if;
      if Pool_Eq_Str_CI (Off, Len, "task") then return TK_TASK; end if;
      if Pool_Eq_Str_CI (Off, Len, "terminate") then return TK_TERMINATE; end if;
      return TK_IDENT;
   end Lookup_Keyword;

   procedure Add_Tok (K : Integer; Off : Integer; Len : Integer; Iv : Long_Integer; Ln : Integer) is
   begin
      if Tok_Count < 1048575 then
         Toks (Tok_Count).Kind := K;
         Toks (Tok_Count).Off  := Off;
         Toks (Tok_Count).Len  := Len;
         Toks (Tok_Count).Ival := Iv;
         Toks (Tok_Count).Line := Ln;
         Tok_Count := Tok_Count + 1;
      end if;
   end Add_Tok;

   -- Append lexed tokens from Src_Buf[0..Src_Len-1] into Toks, returning start token index
   function Lex_Append return Integer is
      Start_Tok : Integer := Tok_Count;
      Prev_K    : Integer := TK_EOF;
      I         : Integer := 0;
      Line      : Integer := 1;
      C         : Unsigned_8 := 0;
      C2        : Unsigned_8 := 0;
      Start     : Integer := 0;
      POff      : Integer := 0;
      PLen      : Integer := 0;
      Iv        : Long_Integer := 0;
      Base      : Long_Integer := 10;
      D         : Integer := 0;
      Exp_V     : Long_Integer := 0;
      Exp_Neg   : Boolean := False;
      Is_Flt    : Boolean := False;
      K         : Integer := 0;
   begin
      while I < Src_Len loop
         C := Src_Buf (I);

         -- Whitespace
         if C = 32 or C = 9 or C = 13 or C = 12 then
            I := I + 1;
         elsif C = 10 then
            Line := Line + 1;
            I := I + 1;

         -- Line comment --
         elsif C = 45 and I + 1 < Src_Len and Src_Buf (I + 1) = 45 then
            I := I + 2;
            while I < Src_Len and Src_Buf (I) /= 10 loop
               I := I + 1;
            end loop;

         -- Ada string literal "..." with "" escape
         elsif C = 34 then
            I := I + 1;
            POff := Pool_Len;
            while I < Src_Len loop
               if Src_Buf (I) = 34 then
                  if I + 1 < Src_Len and Src_Buf (I + 1) = 34 then
                     Pool_Put_Byte (34);
                     I := I + 2;
                  else
                     I := I + 1;
                     exit;
                  end if;
               else
                  Pool_Put_Byte (Src_Buf (I));
                  I := I + 1;
               end if;
            end loop;
            Add_Tok (TK_STR, POff, Pool_Len - POff, 0, Line);
            Prev_K := TK_STR;

         -- Tick (') vs Ada char literal ('x')
         elsif C = 39 then
            if Prev_K /= TK_IDENT and Prev_K /= TK_RPAREN and Prev_K /= TK_RBRACK
               and Prev_K /= TK_ALL and Prev_K /= TK_STR
               and I + 2 < Src_Len and Src_Buf (I + 2) = 39
            then
               Iv := Long_Integer (Src_Buf (I + 1));
               I := I + 3;
               Add_Tok (TK_CHAR, 0, 0, Iv, Line);
               Prev_K := TK_CHAR;
            else
               I := I + 1;
               Add_Tok (TK_TICK, 0, 0, 0, Line);
               Prev_K := TK_TICK;
            end if;

         -- Numeric literal (integer, Ada based base#digits#, 0x..., float)
         elsif Is_Digit (C) then
            Start := I;
            Iv := 0;
            Is_Flt := False;
            if C = 48 and I + 1 < Src_Len and (Src_Buf (I + 1) = 120 or Src_Buf (I + 1) = 88) then
               I := I + 2;
               while I < Src_Len loop
                  C2 := Src_Buf (I);
                  if C2 = 95 then
                     I := I + 1;
                  else
                     D := Hex_Val (C2);
                     if D >= 0 then
                        Iv := Iv * 16 + Long_Integer (D);
                        I := I + 1;
                     else
                        exit;
                     end if;
                  end if;
               end loop;
               Add_Tok (TK_INT, 0, 0, Iv, Line);
               Prev_K := TK_INT;
            else
               while I < Src_Len and (Is_Digit (Src_Buf (I)) or Src_Buf (I) = 95) loop
                  if Src_Buf (I) /= 95 then
                     D := Integer (Src_Buf (I)) - 48;
                     if Iv < 922337203685477580 or (Iv = 922337203685477580 and D <= 7) then
                        Iv := Iv * 10 + Long_Integer (D);
                     end if;
                  end if;
                  I := I + 1;
               end loop;

               -- Ada based literal: base#digits#
               if I < Src_Len and Src_Buf (I) = 35 then -- '#'
                  Base := Iv;
                  if Base < 2 or Base > 16 then Base := 10; end if;
                  I := I + 1;
                  Iv := 0;
                  while I < Src_Len and Src_Buf (I) /= 35 loop
                     C2 := Src_Buf (I);
                     if C2 = 95 then
                        I := I + 1;
                     elsif C2 = 46 then
                        Is_Flt := True;
                        I := I + 1;
                     else
                        D := Hex_Val (C2);
                        if D >= 0 and not Is_Flt then
                           if Iv <= 576460752303423487 then
                              Iv := Iv * Base + Long_Integer (D);
                           end if;
                        end if;
                        I := I + 1;
                     end if;
                  end loop;
                  if I < Src_Len and Src_Buf (I) = 35 then
                     I := I + 1;
                  end if;
                  -- Optional exponent on based literal
                  if I < Src_Len and (Src_Buf (I) = 69 or Src_Buf (I) = 101) then
                     I := I + 1;
                     Exp_Neg := False;
                     if I < Src_Len and Src_Buf (I) = 43 then I := I + 1;
                     elsif I < Src_Len and Src_Buf (I) = 45 then Exp_Neg := True; I := I + 1;
                     end if;
                     Exp_V := 0;
                     while I < Src_Len and (Is_Digit (Src_Buf (I)) or Src_Buf (I) = 95) loop
                        if Src_Buf (I) /= 95 then
                           Exp_V := Exp_V * 10 + Long_Integer (Src_Buf (I) - 48);
                        end if;
                        I := I + 1;
                     end loop;
                     if not Is_Flt and not Exp_Neg then
                        while Exp_V > 0 loop
                           Iv := Iv * Base;
                           Exp_V := Exp_V - 1;
                        end loop;
                     end if;
                  end if;
                  if Is_Flt then
                     POff := Pool_Add_Str ("0.0");
                     Add_Tok (TK_FLOAT, POff, 3, 0, Line);
                     Prev_K := TK_FLOAT;
                  else
                     Add_Tok (TK_INT, 0, 0, Iv, Line);
                     Prev_K := TK_INT;
                  end if;

               -- Float literal: digits.digits[E[+-]exp]
               elsif I + 1 < Src_Len and Src_Buf (I) = 46 and Src_Buf (I + 1) /= 46 then
                  Is_Flt := True;
                  I := I + 1;
                  while I < Src_Len and (Is_Digit (Src_Buf (I)) or Src_Buf (I) = 95) loop
                     I := I + 1;
                  end loop;
                  if I < Src_Len and (Src_Buf (I) = 69 or Src_Buf (I) = 101) then
                     I := I + 1;
                     if I < Src_Len and (Src_Buf (I) = 43 or Src_Buf (I) = 45) then
                        I := I + 1;
                     end if;
                     while I < Src_Len and (Is_Digit (Src_Buf (I)) or Src_Buf (I) = 95) loop
                        I := I + 1;
                     end loop;
                  end if;
                  POff := Pool_Len;
                  for J in Start .. I - 1 loop
                     if Src_Buf (J) /= 95 then
                        Pool_Put_Byte (Src_Buf (J));
                     end if;
                  end loop;
                  Add_Tok (TK_FLOAT, POff, Pool_Len - POff, 0, Line);
                  Prev_K := TK_FLOAT;

               -- Integer with exponent: 1E6
               elsif I < Src_Len and (Src_Buf (I) = 69 or Src_Buf (I) = 101) then
                  I := I + 1;
                  Exp_Neg := False;
                  if I < Src_Len and Src_Buf (I) = 43 then I := I + 1;
                  elsif I < Src_Len and Src_Buf (I) = 45 then Exp_Neg := True; I := I + 1;
                  end if;
                  Exp_V := 0;
                  while I < Src_Len and (Is_Digit (Src_Buf (I)) or Src_Buf (I) = 95) loop
                     if Src_Buf (I) /= 95 then
                        Exp_V := Exp_V * 10 + Long_Integer (Src_Buf (I) - 48);
                     end if;
                     I := I + 1;
                  end loop;
                  if Exp_Neg then
                     POff := Pool_Len;
                     for J in Start .. I - 1 loop
                        if Src_Buf (J) /= 95 then
                           Pool_Put_Byte (Src_Buf (J));
                        end if;
                     end loop;
                     Add_Tok (TK_FLOAT, POff, Pool_Len - POff, 0, Line);
                     Prev_K := TK_FLOAT;
                  else
                     while Exp_V > 0 loop
                        Iv := Iv * 10;
                        Exp_V := Exp_V - 1;
                     end loop;
                     Add_Tok (TK_INT, 0, 0, Iv, Line);
                     Prev_K := TK_INT;
                  end if;
               else
                  Add_Tok (TK_INT, 0, 0, Iv, Line);
                  Prev_K := TK_INT;
               end if;
            end if;

         -- Identifier or keyword
         elsif Is_Alpha (C) then
            Start := I;
            while I < Src_Len and Is_Alnum (Src_Buf (I)) loop
               I := I + 1;
            end loop;
            PLen := I - Start;
            POff := Pool_Add_Src (Start, PLen);
            K := Lookup_Keyword (POff, PLen);
            Add_Tok (K, POff, PLen, 0, Line);
            Prev_K := K;

         -- Multi-character & single-character operators/punctuators
         else
            if I + 1 < Src_Len then
               C2 := Src_Buf (I + 1);
            else
               C2 := 0;
            end if;

            if C = 58 and C2 = 61 then       -- :=
               Add_Tok (TK_ASSIGN, 0, 0, 0, Line); I := I + 2; Prev_K := TK_ASSIGN;
            elsif C = 61 and C2 = 62 then    -- =>
               Add_Tok (TK_ARROW, 0, 0, 0, Line); I := I + 2; Prev_K := TK_ARROW;
            elsif C = 47 and C2 = 61 then    -- /=
               Add_Tok (TK_NE, 0, 0, 0, Line); I := I + 2; Prev_K := TK_NE;
            elsif C = 60 and C2 = 61 then    -- <=
               Add_Tok (TK_LE, 0, 0, 0, Line); I := I + 2; Prev_K := TK_LE;
            elsif C = 62 and C2 = 61 then    -- >=
               Add_Tok (TK_GE, 0, 0, 0, Line); I := I + 2; Prev_K := TK_GE;
            elsif C = 46 and C2 = 46 then    -- ..
               Add_Tok (TK_DOTDOT, 0, 0, 0, Line); I := I + 2; Prev_K := TK_DOTDOT;
            elsif C = 42 and C2 = 42 then    -- **
               Add_Tok (TK_POW, 0, 0, 0, Line); I := I + 2; Prev_K := TK_POW;
            elsif C = 60 and C2 = 62 then    -- <>
               Add_Tok (TK_BOX, 0, 0, 0, Line); I := I + 2; Prev_K := TK_BOX;
            elsif C = 60 and C2 = 60 then    -- <<
               Add_Tok (TK_LTLT, 0, 0, 0, Line); I := I + 2; Prev_K := TK_LTLT;
            elsif C = 62 and C2 = 62 then    -- >>
               Add_Tok (TK_GTGT, 0, 0, 0, Line); I := I + 2; Prev_K := TK_GTGT;
            else
               case C is
                  when 40  => Add_Tok (TK_LPAREN, 0, 0, 0, Line); Prev_K := TK_LPAREN;
                  when 41  => Add_Tok (TK_RPAREN, 0, 0, 0, Line); Prev_K := TK_RPAREN;
                  when 91  => Add_Tok (TK_LBRACK, 0, 0, 0, Line); Prev_K := TK_LBRACK;
                  when 93  => Add_Tok (TK_RBRACK, 0, 0, 0, Line); Prev_K := TK_RBRACK;
                  when 59  => Add_Tok (TK_SEMI,   0, 0, 0, Line); Prev_K := TK_SEMI;
                  when 58  => Add_Tok (TK_COLON,  0, 0, 0, Line); Prev_K := TK_COLON;
                  when 44  => Add_Tok (TK_COMMA,  0, 0, 0, Line); Prev_K := TK_COMMA;
                  when 46  => Add_Tok (TK_DOT,    0, 0, 0, Line); Prev_K := TK_DOT;
                  when 124 => Add_Tok (TK_PIPE,   0, 0, 0, Line); Prev_K := TK_PIPE;
                  when 43  => Add_Tok (TK_PLUS,   0, 0, 0, Line); Prev_K := TK_PLUS;
                  when 45  => Add_Tok (TK_MINUS,  0, 0, 0, Line); Prev_K := TK_MINUS;
                  when 42  => Add_Tok (TK_STAR,   0, 0, 0, Line); Prev_K := TK_STAR;
                  when 47  => Add_Tok (TK_SLASH,  0, 0, 0, Line); Prev_K := TK_SLASH;
                  when 38  => Add_Tok (TK_AMP,    0, 0, 0, Line); Prev_K := TK_AMP;
                  when 61  => Add_Tok (TK_EQ,     0, 0, 0, Line); Prev_K := TK_EQ;
                  when 60  => Add_Tok (TK_LT,     0, 0, 0, Line); Prev_K := TK_LT;
                  when 62  => Add_Tok (TK_GT,     0, 0, 0, Line); Prev_K := TK_GT;
                  when others => null;
               end case;
               I := I + 1;
            end if;
         end if;
      end loop;
      Add_Tok (TK_EOF, 0, 0, 0, Line);
      return Start_Tok;
   end Lex_Append;

   -- =========================================================================
   -- Token Stream Navigation
   -- =========================================================================

   function Peek_Kind (Offset : Integer) return Integer is
      Idx : Integer := T_Pos + Offset;
   begin
      if Idx < 0 or Idx >= Tok_Count then
         return TK_EOF;
      end if;
      return Toks (Idx).Kind;
   end Peek_Kind;

   procedure Expect (K : Integer) is
   begin
      if Peek_Kind (0) /= K then
         WriteLn ("ada_s0: parse error at line ", Toks (T_Pos).Line,
                  " expected tok=", K, " got=", Peek_Kind (0));
         C_Exit (1);
      end if;
      T_Pos := T_Pos + 1;
   end Expect;

   function Match (K : Integer) return Boolean is
   begin
      if Peek_Kind (0) = K then
         T_Pos := T_Pos + 1;
         return True;
      end if;
      return False;
   end Match;

   -- =========================================================================
   -- Type, Package & Symbol Table Helpers
   -- =========================================================================

   function Add_Pkg (NOff : Integer; NLen : Integer; Parent : Integer; BKind : Integer) return Integer is
      Id : Integer := Pkg_Count;
   begin
      Pkgs (Id).Name_Off     := NOff;
      Pkgs (Id).Name_Len     := NLen;
      Pkgs (Id).Parent_Pkg   := Parent;
      Pkgs (Id).Builtin_Kind := BKind;
      Pkgs (Id).Spec_Done    := False;
      Pkgs (Id).Body_Done    := False;
      Pkgs (Id).Inst_Id      := -1;
      Pkg_Count := Pkg_Count + 1;
      return Id;
   end Add_Pkg;

   function Find_Pkg (NOff : Integer; NLen : Integer; Parent : Integer) return Integer is
   begin
      for I in 1 .. Pkg_Count - 1 loop
         if Pkgs (I).Parent_Pkg = Parent
            and Pool_Eq_CI (Pkgs (I).Name_Off, Pkgs (I).Name_Len, NOff, NLen)
         then
            return I;
         end if;
      end loop;
      return -1;
   end Find_Pkg;

   function Add_Type (K : Integer; NOff : Integer; NLen : Integer; Sz : Integer; Al : Integer) return Integer is
      Id : Integer := Type_Count;
   begin
      Types (Id).Kind        := K;
      Types (Id).Name_Off    := NOff;
      Types (Id).Name_Len    := NLen;
      Types (Id).Pir_Off     := 0;
      Types (Id).Pir_Len     := 0;
      Types (Id).Size        := Sz;
      Types (Id).Align       := Al;
      Types (Id).Elem_Ty     := 0;
      Types (Id).Arr_Lo      := 0;
      Types (Id).Arr_Len     := 0;
      Types (Id).Arr_Lo2     := 0;
      Types (Id).Arr_Len2    := 0;
      Types (Id).Field_Start := 0;
      Types (Id).Field_Count := 0;
      Types (Id).Disc_Count  := 0;
      Types (Id).Range_Lo    := 0;
      Types (Id).Range_Hi    := 0;
      Types (Id).Enum_Start  := 0;
      Types (Id).Enum_Count  := 0;
      Types (Id).Emitted     := False;
      Type_Count := Type_Count + 1;
      return Id;
   end Add_Type;

   function Add_Sym (NOff : Integer; NLen : Integer; K : Integer; Ty : Integer) return Integer is
      Id : Integer := Sym_Count;
   begin
      Syms (Id).Name_Off  := NOff;
      Syms (Id).Name_Len  := NLen;
      Syms (Id).Link_Off  := 0;
      Syms (Id).Link_Len  := 0;
      Syms (Id).Kind      := K;
      Syms (Id).Ty_Id     := Ty;
      Syms (Id).Pkg_Id    := Cur_Pkg;
      Syms (Id).Is_Byref     := False;
      Syms (Id).Is_DynArr    := False;
      Syms (Id).Is_Body_Priv := In_Pkg_Body_D and (Cur_Pkg > 0)
                                and K /= SK_LOCAL and K /= SK_PARAM and K /= SK_RENAME and K /= SK_FRAME_VAR;
      Syms (Id).Reg_Id    := 0;
      Syms (Id).Frame_Dep := 0;
      Syms (Id).Frame_Fid := -1;
      Syms (Id).Const_Val := 0;
      Syms (Id).Func_Id   := -1;
      Syms (Id).Init_Tok  := -1;
      Sym_Count := Sym_Count + 1;
      return Id;
   end Add_Sym;

   procedure Add_Pkg_Use (Owner : Integer; Tgt : Integer) is
   begin
      if Tgt <= 0 or Owner = Tgt then
         return;
      end if;
      for I in 0 .. Pkg_Use_Cnt - 1 loop
         if Pkg_Use_Owner (I) = Owner and Pkg_Use_Tgt (I) = Tgt then
            return;
         end if;
      end loop;
      if Pkg_Use_Cnt < 2048 then
         Pkg_Use_Owner (Pkg_Use_Cnt) := Owner;
         Pkg_Use_Tgt   (Pkg_Use_Cnt) := Tgt;
         Pkg_Use_Cnt := Pkg_Use_Cnt + 1;
      end if;
   end Add_Pkg_Use;

   function Is_Pkg_Used (Pid : Integer) return Boolean is
   begin
      if Pid = 0 or Pid = Cur_Pkg then
         return True;
      end if;
      for I in reverse Use_Base .. Use_Count - 1 loop
         if Use_Pkgs (I) = Pid then
            return True;
         end if;
      end loop;
      for I in 0 .. Pkg_Use_Cnt - 1 loop
         if Pkg_Use_Owner (I) = Cur_Pkg and Pkg_Use_Tgt (I) = Pid then
            return True;
         end if;
      end loop;
      return False;
   end Is_Pkg_Used;

   function Lookup_Sym_In_Pkg (Pid : Integer; NOff : Integer; NLen : Integer) return Integer is
   begin
      for I in reverse 0 .. Sym_Count - 1 loop
         if Syms (I).Pkg_Id = Pid and Pool_Eq_CI (Syms (I).Name_Off, Syms (I).Name_Len, NOff, NLen) then
            return I;
         end if;
      end loop;
      return -1;
   end Lookup_Sym_In_Pkg;

   function Lookup_Sym (NOff : Integer; NLen : Integer) return Integer is
      K : Integer := 0;
   begin
      -- Pass 1: local variables / parameters / local renames / enclosing frame vars
      for I in reverse 0 .. Sym_Count - 1 loop
         K := Syms (I).Kind;
         if (K = SK_LOCAL or K = SK_PARAM or K = SK_RENAME or K = SK_FRAME_VAR)
            and not Syms (I).Is_Body_Priv
            and Pool_Eq_CI (Syms (I).Name_Off, Syms (I).Name_Len, NOff, NLen)
         then
            return I;
         end if;
      end loop;
      -- Pass 2: current package (including its body-private declarations!)
      if Cur_Pkg > 0 then
         for I in reverse 0 .. Sym_Count - 1 loop
            if Syms (I).Pkg_Id = Cur_Pkg
               and Pool_Eq_CI (Syms (I).Name_Off, Syms (I).Name_Len, NOff, NLen)
            then
               return I;
            end if;
         end loop;
      end if;
      -- Pass 3: used packages (public spec symbols only) and standard/top-level (Pkg 0)
      for I in reverse 0 .. Sym_Count - 1 loop
         if not Syms (I).Is_Body_Priv
            and (Syms (I).Pkg_Id = 0 or Is_Pkg_Used (Syms (I).Pkg_Id))
            and Pool_Eq_CI (Syms (I).Name_Off, Syms (I).Name_Len, NOff, NLen)
         then
            return I;
         end if;
      end loop;
      -- Pass 4: fallback for packages in any loaded unit
      for I in reverse 0 .. Sym_Count - 1 loop
         if Syms (I).Kind = SK_PKG
            and Pool_Eq_CI (Syms (I).Name_Off, Syms (I).Name_Len, NOff, NLen)
         then
            return I;
         end if;
      end loop;
      return -1;
   end Lookup_Sym;

   function Lookup_Sym_Of_Kind (Pid : Integer; NOff : Integer; NLen : Integer; Want_K : Integer) return Integer is
   begin
      for I in reverse 0 .. Sym_Count - 1 loop
         if Syms (I).Kind = Want_K and Pool_Eq_CI (Syms (I).Name_Off, Syms (I).Name_Len, NOff, NLen) then
            if Pid >= 0 then
               if Syms (I).Pkg_Id = Pid then
                  return I;
               end if;
            elsif Syms (I).Pkg_Id = Cur_Pkg or Syms (I).Pkg_Id = 0 or Is_Pkg_Used (Syms (I).Pkg_Id) then
               return I;
            end if;
         end if;
      end loop;
      return -1;
   end Lookup_Sym_Of_Kind;

   procedure Register_Builtin_Type (Name : String; Ty_Id : Integer) is
      Off : Integer := Pool_Add_Str (Name);
      Sid : Integer := Add_Sym (Off, Integer (Length (Name)), SK_TYPE, Ty_Id);
   begin
      Syms (Sid).Pkg_Id := 0;
   end Register_Builtin_Type;

   procedure Register_Ascii_Const (Pkg : Integer; Name : String; Val : Long_Integer) is
      Off : Integer := Pool_Add_Str (Name);
      Sid : Integer := Add_Sym (Off, Integer (Length (Name)), SK_CONST, TID_U8);
   begin
      Syms (Sid).Pkg_Id    := Pkg;
      Syms (Sid).Const_Val := Val;
   end Register_Ascii_Const;

   procedure Register_Std_Exc (Name : String) is
      Off : Integer := Pool_Add_Str (Name);
      Sid : Integer := Add_Sym (Off, Integer (Length (Name)), SK_EXC, TID_I32);
   begin
      Syms (Sid).Pkg_Id    := 0;
      Syms (Sid).Const_Val := Long_Integer (Next_Exc_Id);
      Next_Exc_Id := Next_Exc_Id + 1;
   end Register_Std_Exc;

   procedure Init_Types is
      Dummy    : Integer := 0;
      P_Off    : Integer := 0;
      P_Id     : Integer := 0;
      Sid      : Integer := 0;
   begin
      Type_Count  := 0;
      Sym_Count   := 0;
      Pkg_Count   := 0;
      Func_Count  := 0;
      Field_Count := 0;
      FParam_Count := 0;
      Gen_Count   := 0;
      Gen_Param_Count := 0;
      Inst_Bind_Count := 0;
      Elab_Count  := 0;
      Use_Base    := 0;
      Use_Count   := 0;
      Pkg_Use_Cnt := 0;
      Cur_Pkg     := 0;
      Next_Exc_Id := 1;

      -- Package 0 = Standard / Root
      P_Off := Pool_Add_Str ("standard");
      Dummy := Add_Pkg (P_Off, 8, 0, BPKG_NONE);

      Dummy := Add_Type (TYK_VOID,   0, 0, 0, 1);  -- 0: TID_VOID
      Dummy := Add_Type (TYK_BOOL,   0, 0, 1, 1);  -- 1: TID_BOOL
      Types (TID_BOOL).Range_Lo := 0;
      Types (TID_BOOL).Range_Hi := 1;
      Dummy := Add_Type (TYK_I8,     0, 0, 1, 1);  -- 2: TID_I8
      Types (TID_I8).Range_Lo := -128;
      Types (TID_I8).Range_Hi := 127;
      Dummy := Add_Type (TYK_U8,     0, 0, 1, 1);  -- 3: TID_U8
      Types (TID_U8).Range_Lo := 0;
      Types (TID_U8).Range_Hi := 255;
      Dummy := Add_Type (TYK_I16,    0, 0, 2, 2);  -- 4: TID_I16
      Types (TID_I16).Range_Lo := -32768;
      Types (TID_I16).Range_Hi := 32767;
      Dummy := Add_Type (TYK_U16,    0, 0, 2, 2);  -- 5: TID_U16
      Types (TID_U16).Range_Lo := 0;
      Types (TID_U16).Range_Hi := 65535;
      Dummy := Add_Type (TYK_I32,    0, 0, 4, 4);  -- 6: TID_I32
      Types (TID_I32).Range_Lo := -2147483648;
      Types (TID_I32).Range_Hi := 2147483647;
      Dummy := Add_Type (TYK_U32,    0, 0, 4, 4);  -- 7: TID_U32
      Types (TID_U32).Range_Lo := 0;
      Types (TID_U32).Range_Hi := 4294967295;
      Dummy := Add_Type (TYK_I64,    0, 0, 8, 8);  -- 8: TID_I64
      Types (TID_I64).Range_Lo := -9223372036854775807 - 1;
      Types (TID_I64).Range_Hi := 9223372036854775807;
      Dummy := Add_Type (TYK_U64,    0, 0, 8, 8);  -- 9: TID_U64
      Types (TID_U64).Range_Lo := 0;
      Types (TID_U64).Range_Hi := 9223372036854775807;
      Dummy := Add_Type (TYK_PTR,    0, 0, 8, 8);  -- 10: TID_PTR
      Dummy := Add_Type (TYK_UARRAY, 0, 0, 24, 8); -- 11: TID_STR (fat slice of u8)
      Types (TID_STR).Elem_Ty := TID_U8;
      Dummy := Add_Type (TYK_F32,    0, 0, 4, 4);  -- 12: TID_F32
      Dummy := Add_Type (TYK_F64,    0, 0, 8, 8);  -- 13: TID_F64
      Dummy := Add_Type (TYK_I32,    0, 0, 4, 4);  -- 14: TID_NAT
      Types (TID_NAT).Range_Lo := 0;
      Types (TID_NAT).Range_Hi := 2147483647;
      Dummy := Add_Type (TYK_I32,    0, 0, 4, 4);  -- 15: TID_POS
      Types (TID_POS).Range_Lo := 1;
      Types (TID_POS).Range_Hi := 2147483647;

      Register_Builtin_Type ("boolean",             TID_BOOL);
      Register_Builtin_Type ("character",           TID_U8);
      Register_Builtin_Type ("byte",                TID_U8);
      Register_Builtin_Type ("unsigned_8",          TID_U8);
      Register_Builtin_Type ("short_short_integer", TID_I8);
      Register_Builtin_Type ("short_integer",       TID_I16);
      Register_Builtin_Type ("unsigned_16",         TID_U16);
      Register_Builtin_Type ("integer",             TID_I32);
      Register_Builtin_Type ("natural",             TID_NAT);
      Register_Builtin_Type ("positive",            TID_POS);
      Register_Builtin_Type ("unsigned_32",         TID_U32);
      Register_Builtin_Type ("long_integer",        TID_I64);
      Register_Builtin_Type ("unsigned_64",         TID_U64);
      Register_Builtin_Type ("address",             TID_PTR);
      Register_Builtin_Type ("string",              TID_STR);
      Register_Builtin_Type ("float",               TID_F32);
      Register_Builtin_Type ("long_float",          TID_F64);
      Register_Builtin_Type ("duration",            TID_F64);

      -- Builtin package ASCII
      P_Off := Pool_Add_Str ("ascii");
      P_Id  := Add_Pkg (P_Off, 5, 0, BPKG_ASCII);
      Sid   := Add_Sym (P_Off, 5, SK_PKG, TID_VOID);
      Syms (Sid).Func_Id := P_Id;
      Register_Ascii_Const (P_Id, "nul", 0);
      Register_Ascii_Const (P_Id, "soh", 1);
      Register_Ascii_Const (P_Id, "stx", 2);
      Register_Ascii_Const (P_Id, "etx", 3);
      Register_Ascii_Const (P_Id, "eot", 4);
      Register_Ascii_Const (P_Id, "enq", 5);
      Register_Ascii_Const (P_Id, "ack", 6);
      Register_Ascii_Const (P_Id, "bel", 7);
      Register_Ascii_Const (P_Id, "bs",  8);
      Register_Ascii_Const (P_Id, "ht",  9);
      Register_Ascii_Const (P_Id, "lf",  10);
      Register_Ascii_Const (P_Id, "vt",  11);
      Register_Ascii_Const (P_Id, "ff",  12);
      Register_Ascii_Const (P_Id, "cr",  13);
      Register_Ascii_Const (P_Id, "esc", 27);
      Register_Ascii_Const (P_Id, "del", 127);

      -- Builtin package System
      P_Off := Pool_Add_Str ("system");
      P_Id  := Add_Pkg (P_Off, 6, 0, BPKG_SYSTEM);
      Sid   := Add_Sym (P_Off, 6, SK_PKG, TID_VOID);
      Syms (Sid).Func_Id := P_Id;
      P_Off := Pool_Add_Str ("address");
      Sid   := Add_Sym (P_Off, 7, SK_TYPE, TID_PTR);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("null_address");
      Sid   := Add_Sym (P_Off, 12, SK_CONST, TID_PTR);
      Syms (Sid).Pkg_Id := P_Id;
      Syms (Sid).Const_Val := 0;
      P_Off := Pool_Add_Str ("storage_unit");
      Sid   := Add_Sym (P_Off, 12, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := P_Id;
      Syms (Sid).Const_Val := 8;

      -- Builtin package Text_IO
      P_Off := Pool_Add_Str ("text_io");
      P_Id  := Add_Pkg (P_Off, 7, 0, BPKG_TEXTIO);
      Sid   := Add_Sym (P_Off, 7, SK_PKG, TID_VOID);
      Syms (Sid).Func_Id := P_Id;
      P_Off := Pool_Add_Str ("file_type");
      Sid   := Add_Sym (P_Off, 9, SK_TYPE, TID_PTR);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("file_mode");
      Sid   := Add_Sym (P_Off, 9, SK_TYPE, TID_I32);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("in_file");
      Sid   := Add_Sym (P_Off, 7, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 0;
      P_Off := Pool_Add_Str ("out_file");
      Sid   := Add_Sym (P_Off, 8, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 1;
      P_Off := Pool_Add_Str ("inout_file");
      Sid   := Add_Sym (P_Off, 10, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 2;
      P_Off := Pool_Add_Str ("count");
      Sid   := Add_Sym (P_Off, 5, SK_TYPE, TID_I32);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("positive_count");
      Sid   := Add_Sym (P_Off, 14, SK_TYPE, TID_I32);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("field");
      Sid   := Add_Sym (P_Off, 5, SK_TYPE, TID_I32);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("number_base");
      Sid   := Add_Sym (P_Off, 11, SK_TYPE, TID_I32);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("type_set");
      Sid   := Add_Sym (P_Off, 8, SK_TYPE, TID_I32);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("lower_case");
      Sid   := Add_Sym (P_Off, 10, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 0;
      P_Off := Pool_Add_Str ("upper_case");
      Sid   := Add_Sym (P_Off, 10, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 1;
      P_Off := Pool_Add_Str ("standard_output");
      Sid   := Add_Sym (P_Off, 15, SK_CONST, TID_PTR);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("standard_error");
      Sid   := Add_Sym (P_Off, 14, SK_CONST, TID_PTR);
      Syms (Sid).Pkg_Id := P_Id;
      P_Off := Pool_Add_Str ("standard_input");
      Sid   := Add_Sym (P_Off, 14, SK_CONST, TID_PTR);
      Syms (Sid).Pkg_Id := P_Id;

      -- Builtin package Calendar
      P_Off := Pool_Add_Str ("calendar");
      P_Id  := Add_Pkg (P_Off, 8, 0, BPKG_CAL);
      Sid   := Add_Sym (P_Off, 8, SK_PKG, TID_VOID);
      Syms (Sid).Func_Id := P_Id;
      P_Off := Pool_Add_Str ("time");
      Sid   := Add_Sym (P_Off, 4, SK_TYPE, TID_F64);
      Syms (Sid).Pkg_Id := P_Id;

      -- Builtin package IO_Exceptions
      P_Off := Pool_Add_Str ("io_exceptions");
      P_Id  := Add_Pkg (P_Off, 13, 0, BPKG_IOEXC);
      Sid   := Add_Sym (P_Off, 13, SK_PKG, TID_VOID);
      Syms (Sid).Func_Id := P_Id;

      -- Builtin package Direct_IO & Sequential_IO
      P_Off := Pool_Add_Str ("direct_io");
      Sid   := Add_Pkg (P_Off, 9, 0, BPKG_DIRIO);
      Syms (Add_Sym (P_Off, 9, SK_PKG, TID_VOID)).Func_Id := Sid;
      P_Off := Pool_Add_Str ("sequential_io");
      Sid   := Add_Pkg (P_Off, 13, 0, BPKG_DIRIO);
      Syms (Add_Sym (P_Off, 13, SK_PKG, TID_VOID)).Func_Id := Sid;
      -- Global fallback file modes for Direct_IO/Sequential_IO
      P_Off := Pool_Add_Str ("inout_file");
      Sid   := Add_Sym (P_Off, 10, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := 0; Syms (Sid).Const_Val := 2;
      P_Off := Pool_Add_Str ("in_file");
      Sid   := Add_Sym (P_Off, 7, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := 0; Syms (Sid).Const_Val := 0;
      P_Off := Pool_Add_Str ("out_file");
      Sid   := Add_Sym (P_Off, 8, SK_CONST, TID_I32);
      Syms (Sid).Pkg_Id := 0; Syms (Sid).Const_Val := 1;

      -- Builtin standard exceptions (register IO exceptions in both Pkg 0 and IO_Exceptions!)
      Register_Std_Exc ("constraint_error");
      Register_Std_Exc ("numeric_error");
      Register_Std_Exc ("program_error");
      Register_Std_Exc ("storage_error");
      Register_Std_Exc ("tasking_error");
      Register_Std_Exc ("status_error");
      Sid := Add_Sym (Pool_Add_Str ("status_error"), 12, SK_EXC, TID_I32); Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 6;
      Register_Std_Exc ("mode_error");
      Sid := Add_Sym (Pool_Add_Str ("mode_error"), 10, SK_EXC, TID_I32); Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 7;
      Register_Std_Exc ("name_error");
      Sid := Add_Sym (Pool_Add_Str ("name_error"), 10, SK_EXC, TID_I32); Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 8;
      Register_Std_Exc ("use_error");
      Sid := Add_Sym (Pool_Add_Str ("use_error"), 9, SK_EXC, TID_I32); Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 9;
      Register_Std_Exc ("device_error");
      Sid := Add_Sym (Pool_Add_Str ("device_error"), 12, SK_EXC, TID_I32); Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 10;
      Register_Std_Exc ("end_error");
      Sid := Add_Sym (Pool_Add_Str ("end_error"), 9, SK_EXC, TID_I32); Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 11;
      Register_Std_Exc ("data_error");
      Sid := Add_Sym (Pool_Add_Str ("data_error"), 10, SK_EXC, TID_I32); Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 12;
      Register_Std_Exc ("layout_error");
      Sid := Add_Sym (Pool_Add_Str ("layout_error"), 12, SK_EXC, TID_I32); Syms (Sid).Pkg_Id := P_Id; Syms (Sid).Const_Val := 13;
   end Init_Types;

   -- =========================================================================
   -- Type Predicates & PIR Type Emission
   -- =========================================================================

   function Is_Agg_Type (Ty : Integer) return Boolean is
      K : Integer := Types (Ty).Kind;
   begin
      return K = TYK_RECORD or K = TYK_ARRAY or K = TYK_UARRAY;
   end Is_Agg_Type;

   function Is_Float_Type (Ty : Integer) return Boolean is
      K : Integer := Types (Ty).Kind;
   begin
      return K = TYK_F32 or K = TYK_F64;
   end Is_Float_Type;

   function Is_String_Type (Ty : Integer) return Boolean is
      K : Integer := Types (Ty).Kind;
   begin
      if K = TYK_UARRAY or K = TYK_ARRAY then
         return Types (Types (Ty).Elem_Ty).Kind = TYK_U8;
      end if;
      return False;
   end Is_String_Type;

   function Is_Unsigned_Type (Ty : Integer) return Boolean is
      K : Integer := Types (Ty).Kind;
   begin
      return K = TYK_BOOL or K = TYK_U8 or K = TYK_U16 or K = TYK_U32 or K = TYK_U64;
   end Is_Unsigned_Type;

   function Int_Bits (Ty : Integer) return Integer is
      K : Integer := Types (Ty).Kind;
   begin
      case K is
         when TYK_BOOL | TYK_I8 | TYK_U8    => return 8;
         when TYK_I16  | TYK_U16            => return 16;
         when TYK_I32  | TYK_U32 | TYK_ENUM => return 32;
         when TYK_I64  | TYK_U64            => return 64;
         when others                        => return 32;
      end case;
   end Int_Bits;

   function Is_Int_Like (Ty : Integer) return Boolean is
      K : Integer := Types (Ty).Kind;
   begin
      return K = TYK_BOOL or K = TYK_I8 or K = TYK_U8 or K = TYK_I16 or K = TYK_U16
             or K = TYK_I32 or K = TYK_U32 or K = TYK_I64 or K = TYK_U64 or K = TYK_ENUM;
   end Is_Int_Like;

   procedure Ensure_Slice_Type is
   begin
      Has_Slice_Type := True;
   end Ensure_Slice_Type;

   procedure Emit_Pir_Scalar_Type (Which : Integer; Ty : Integer) is
      K : Integer := Types (Ty).Kind;
   begin
      case K is
         when TYK_VOID => Buf_Put_Str (Which, "void");
         when TYK_BOOL | TYK_I8 | TYK_U8 => Buf_Put_Str (Which, "i8");
         when TYK_I16 | TYK_U16 => Buf_Put_Str (Which, "i16");
         when TYK_I32 | TYK_U32 | TYK_ENUM => Buf_Put_Str (Which, "i32");
         when TYK_I64 | TYK_U64 => Buf_Put_Str (Which, "i64");
         when TYK_F32 => Buf_Put_Str (Which, "f32");
         when TYK_F64 => Buf_Put_Str (Which, "f64");
         when others => Buf_Put_Str (Which, "ptr");
      end case;
   end Emit_Pir_Scalar_Type;

   procedure Emit_Pir_Full_Type (Which : Integer; Ty : Integer) is
      K : Integer := Types (Ty).Kind;
      Tot : Integer := 0;
   begin
      if K = TYK_RECORD then
         Buf_Put_Str (Which, "@");
         if Types (Ty).Pir_Len > 0 then
            Buf_Put_Pool (Which, Types (Ty).Pir_Off, Types (Ty).Pir_Len);
         else
            Buf_Put_Pool (Which, Types (Ty).Name_Off, Types (Ty).Name_Len);
         end if;
      elsif K = TYK_UARRAY then
         Ensure_Slice_Type;
         Buf_Put_Str (Which, "@__ada_slice");
      elsif K = TYK_ARRAY then
         Tot := Types (Ty).Arr_Len;
         if Types (Ty).Arr_Len2 > 0 then
            Tot := Tot * Types (Ty).Arr_Len2;
         end if;
         if Tot <= 0 then
            Tot := 1;
         end if;
         Buf_Put_Str (Which, "array(");
         Buf_Put_Int (Which, Long_Integer (Tot));
         Buf_Put_Str (Which, ", ");
         Emit_Pir_Full_Type (Which, Types (Ty).Elem_Ty);
         Buf_Put_Str (Which, ")");
      else
         Emit_Pir_Scalar_Type (Which, Ty);
      end if;
   end Emit_Pir_Full_Type;

   function Common_Num_Ty (A : Integer; B : Integer) return Integer is
      BA : Integer := Int_Bits (A);
      BB : Integer := Int_Bits (B);
      M  : Integer := BA;
   begin
      if Types (A).Kind = TYK_F64 or Types (B).Kind = TYK_F64 then
         return TID_F64;
      end if;
      if Types (A).Kind = TYK_F32 or Types (B).Kind = TYK_F32 then
         return TID_F32;
      end if;
      if BB > M then
         M := BB;
      end if;
      if M < 32 then
         M := 32;
      end if;
      if M = 64 then
         if Is_Unsigned_Type (A) and Is_Unsigned_Type (B) then
            return TID_U64;
         end if;
         return TID_I64;
      end if;
      if BA = 32 and BB = 32 and Is_Unsigned_Type (A) and Is_Unsigned_Type (B) then
         return TID_U32;
      end if;
      return TID_I32;
   end Common_Num_Ty;

   -- =========================================================================
   -- PIR Runtime Extern & Helper Emitters
   -- =========================================================================

   procedure Ensure_Printf is
   begin
      if not Has_Printf then
         Has_Printf := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @printf (%fmt: ptr, ...) : i32, cc \"c\"\n");
      end if;
   end Ensure_Printf;

   procedure Ensure_Snprintf is
   begin
      if not Has_Snprintf then
         Has_Snprintf := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @snprintf (%buf: ptr, %sz: i64, %fmt: ptr, ...) : i32, cc \"c\"\n");
      end if;
   end Ensure_Snprintf;

   procedure Ensure_Putchar is
   begin
      if not Has_Putchar then
         Has_Putchar := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @putchar (%c: i32) : i32, cc \"c\"\n");
      end if;
   end Ensure_Putchar;

   procedure Ensure_Strcmp is
   begin
      if not Has_Strcmp then
         Has_Strcmp := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @strcmp (%a: ptr, %b: ptr) : i32, cc \"c\"\n");
      end if;
   end Ensure_Strcmp;

   procedure Ensure_Memcmp is
   begin
      if not Has_Memcmp then
         Has_Memcmp := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc \"c\"\n");
      end if;
   end Ensure_Memcmp;

   procedure Ensure_Memcpy is
   begin
      if not Has_Memcpy then
         Has_Memcpy := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @memcpy (%dst: ptr, %src: ptr, %n: i64) : ptr, cc \"c\"\n");
      end if;
   end Ensure_Memcpy;

   procedure Ensure_Malloc is
   begin
      if not Has_Malloc then
         Has_Malloc := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @malloc (%sz: i64) : ptr, cc \"c\"\n");
      end if;
   end Ensure_Malloc;

   procedure Ensure_Calloc is
   begin
      if not Has_Calloc then
         Has_Calloc := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @calloc (%cnt: i64, %sz: i64) : ptr, cc \"c\"\n");
      end if;
   end Ensure_Calloc;

   procedure Ensure_Free is
   begin
      if not Has_Free then
         Has_Free := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @free (%p: ptr) : void, cc \"c\"\n");
      end if;
   end Ensure_Free;

   procedure Ensure_Exit is
   begin
      if not Has_Exit then
         Has_Exit := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @exit (%code: i32) : void, cc \"c\"\n");
      end if;
   end Ensure_Exit;

   procedure Ensure_Strtol is
   begin
      if not Has_Strtol then
         Has_Strtol := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @strtol (%s: ptr, %endp: ptr, %base: i32) : i64, cc \"c\"\n");
      end if;
   end Ensure_Strtol;

   procedure Ensure_Exc_Rt is
   begin
      if not Has_Setjmp then
         Has_Setjmp := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @_setjmp (%buf: ptr) : i32, cc \"c\"\n");
         Buf_Put_Str (BUF_EXT, ".proc extern @_longjmp (%buf: ptr, %val: i32) : void, cc \"c\"\n");
      end if;
      if not Has_Exc_Rt then
         Has_Exc_Rt := True;
         Buf_Put_Str (BUF_DATA, ".data @__ada_exc_stk, array(64, ptr), align 8\n    .zero\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".data @__ada_exc_sp, i32, align 4\n    .i32 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".data @__ada_exc_cur, i32, align 4\n    .i32 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__ada_exc_msg, align 1\n");
         Buf_Put_Str (BUF_DATA, "    .bytes \"Unhandled Ada exception (%d)\\n\", 0\n.enddata\n");
      end if;
   end Ensure_Exc_Rt;

   procedure Ensure_Disp_Rt is
   begin
      if not Has_Disp_Rt then
         Has_Disp_Rt := True;
         Buf_Put_Str (BUF_DATA, ".data @__ada_disp, array(16, ptr), align 8\n    .zero\n.enddata\n");
      end if;
   end Ensure_Disp_Rt;

   procedure Ensure_Ipow is
   begin
      Has_Ipow := True;
   end Ensure_Ipow;

   procedure Ensure_Strlen is
   begin
      if not Has_Strlen then
         Has_Strlen := True;
         Buf_Put_Str (BUF_EXT, ".proc extern @strlen (%s: ptr) : i64, cc \"c\"\n");
      end if;
   end Ensure_Strlen;

   procedure Ensure_File_IO is
   begin
      if not Has_File_IO then
         Has_File_IO := True;
         Ensure_Slice_Type;
         Ensure_Printf;
         Ensure_Snprintf;
         Ensure_Putchar;
         Ensure_Memcpy;
         Ensure_Malloc;
         Ensure_Free;
         Ensure_Exc_Rt;
         Ensure_Exit;
         Buf_Put_Str (BUF_EXT, ".proc extern @fopen (%p: ptr, %m: ptr) : ptr, cc \"c\"\n");
         Buf_Put_Str (BUF_EXT, ".proc extern @fclose (%f: ptr) : i32, cc \"c\"\n");
         Buf_Put_Str (BUF_EXT, ".proc extern @fread (%b: ptr, %s: i64, %n: i64, %f: ptr) : i64, cc \"c\"\n");
         Buf_Put_Str (BUF_EXT, ".proc extern @fwrite (%b: ptr, %s: i64, %n: i64, %f: ptr) : i64, cc \"c\"\n");
         Buf_Put_Str (BUF_EXT, ".proc extern @fseek (%f: ptr, %off: i64, %w: i32) : i32, cc \"c\"\n");
         Buf_Put_Str (BUF_EXT, ".proc extern @fgetc (%f: ptr) : i32, cc \"c\"\n");
         Buf_Put_Str (BUF_EXT, ".proc extern @ungetc (%c: i32, %f: ptr) : i32, cc \"c\"\n");
         Buf_Put_Str (BUF_EXT, ".proc extern @fputc (%c: i32, %f: ptr) : i32, cc \"c\"\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__fio_rb, align 1\n    .bytes \"rb\", 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__fio_wb, align 1\n    .bytes \"wb\", 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__fio_rpb, align 1\n    .bytes \"r+b\", 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__fio_wpb, align 1\n    .bytes \"w+b\", 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__fio_fms, align 1\n    .bytes \"%.*s\", 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__fio_fmd, align 1\n    .bytes \"%lld\", 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__fio_fmw, align 1\n    .bytes \"%*lld\", 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".rodata @__fio_fme, align 1\n    .bytes \"%.16e\", 0\n.enddata\n");
      end if;
   end Ensure_File_IO;

   function Intern_Str_Lit (POff : Integer; PLen : Integer) return Integer is
      Id : Integer := 0;
      Ch : Unsigned_8 := 0;
   begin
      for I in 0 .. Str_Lit_Count - 1 loop
         if Pool_Eq_Exact (Str_Lits (I).Pool_Off, Str_Lits (I).Pool_Len, POff, PLen) then
            return Str_Lits (I).Id;
         end if;
      end loop;
      Id := Str_Lit_Count;
      Str_Lits (Id).Pool_Off := POff;
      Str_Lits (Id).Pool_Len := PLen;
      Str_Lits (Id).Id       := Id;
      Str_Lit_Count := Str_Lit_Count + 1;

      Buf_Put_Str (BUF_DATA, ".rodata @__str_");
      Buf_Put_Int (BUF_DATA, Long_Integer (Id));
      Buf_Put_Str (BUF_DATA, ", align 1\n    .bytes \"");
      for I in 0 .. PLen - 1 loop
         Ch := Pool (POff + I);
         if Ch = 10 then
            Buf_Put_Str (BUF_DATA, "\\n");
         elsif Ch = 13 then
            Buf_Put_Str (BUF_DATA, "\\r");
         elsif Ch = 9 then
            Buf_Put_Str (BUF_DATA, "\\t");
         elsif Ch = 92 then
            Buf_Put_Str (BUF_DATA, "\\\\");
         elsif Ch = 34 then
            Buf_Put_Str (BUF_DATA, "\\\"");
         elsif Ch < 32 or Ch >= 127 then
            -- Emit as byte outside string literal? Safer: close string, emit byte, reopen!
            Buf_Put_Str (BUF_DATA, "\", ");
            Buf_Put_Int (BUF_DATA, Long_Integer (Ch));
            Buf_Put_Str (BUF_DATA, ", \"");
         else
            Buf_Put_Byte (BUF_DATA, Ch);
         end if;
      end loop;
      Buf_Put_Str (BUF_DATA, "\", 0\n.enddata\n");
      return Id;
   end Intern_Str_Lit;

   function Intern_Const_Str (S : String) return Integer is
      Off : Integer := Pool_Add_Str (S);
   begin
      return Intern_Str_Lit (Off, Integer (Length (S)));
   end Intern_Const_Str;

   function Intern_Upper_Str (POff : Integer; PLen : Integer) return Integer is
      UOff : Integer := Pool_Len;
      C    : Unsigned_8 := 0;
   begin
      for I in 0 .. PLen - 1 loop
         C := Pool (POff + I);
         if C >= 97 and C <= 122 then
            C := C - 32;
         end if;
         Pool_Put_Byte (C);
      end loop;
      return Intern_Str_Lit (UOff, PLen);
   end Intern_Upper_Str;

   -- =========================================================================
   -- Forward Declarations for Mutual Recursion
   -- =========================================================================

   function Eval_Const_Expr return Long_Integer;
   procedure Emit_Expr (Out_Reg : out Integer; Out_Ty : out Integer);
   procedure Emit_Stmt;
   procedure Parse_Decl_Item (In_Spec : Boolean; Is_Local : Boolean);
   procedure Compile_Unit_From_Tok (Start_Tok : Integer);
   procedure Load_Unit_By_Name (NOff : Integer; NLen : Integer; Need_Body : Boolean);

   -- =========================================================================
   -- Qualified Name Resolution Helper
   -- =========================================================================

   -- Resolves [Pkg.]*Name starting at T_Pos, advancing T_Pos past the resolved symbol name.
   -- Returns Sym_Id (-1 if not found), and Out_Pkg = owning pkg (-1 if unqualified).
   procedure Resolve_Qual_Sym (Out_Sid : out Integer; Out_Pkg : out Integer; Out_NOff : out Integer; Out_NLen : out Integer) is
      Sid  : Integer := -1;
      Pid  : Integer := -1;
      NOff : Integer := Toks (T_Pos).Off;
      NLen : Integer := Toks (T_Pos).Len;
   begin
      if Peek_Kind (0) /= TK_IDENT then
         Out_Sid  := -1;
         Out_Pkg  := -1;
         Out_NOff := 0;
         Out_NLen := 0;
         return;
      end if;

      -- Skip "Standard." prefix
      if Pool_Eq_Str_CI (NOff, NLen, "standard") and Peek_Kind (1) = TK_DOT then
         T_Pos := T_Pos + 2;
         NOff  := Toks (T_Pos).Off;
         NLen  := Toks (T_Pos).Len;
      end if;

      -- Skip "Ada." prefix for Ada.Text_IO etc.
      if Pool_Eq_Str_CI (NOff, NLen, "ada") and Peek_Kind (1) = TK_DOT then
         T_Pos := T_Pos + 2;
         NOff  := Toks (T_Pos).Off;
         NLen  := Toks (T_Pos).Len;
      end if;

      Sid := Lookup_Sym (NOff, NLen);
      T_Pos := T_Pos + 1;

      -- Walk package qualifiers: Pkg.SubPkg.Item
      while Sid >= 0 and Syms (Sid).Kind = SK_PKG and Peek_Kind (0) = TK_DOT loop
         Pid := Syms (Sid).Func_Id;
         T_Pos := T_Pos + 1;
         if Peek_Kind (0) = TK_IDENT or Peek_Kind (0) = TK_STR then
            NOff := Toks (T_Pos).Off;
            NLen := Toks (T_Pos).Len;
            T_Pos := T_Pos + 1;
            Sid := Lookup_Sym_In_Pkg (Pid, NOff, NLen);
         else
            Sid := -1;
            exit;
         end if;
      end loop;

      Out_Sid  := Sid;
      Out_Pkg  := Pid;
      Out_NOff := NOff;
      Out_NLen := NLen;
   end Resolve_Qual_Sym;

   -- =========================================================================
   -- Constant Integer Expression Evaluator
   -- =========================================================================

   function Eval_Const_Atom return Long_Integer is
      K      : Integer := Peek_Kind (0);
      Iv     : Long_Integer := 0;
      Sid    : Integer := -1;
      Pid    : Integer := -1;
      NOff   : Integer := 0;
      NLen   : Integer := 0;
      AOff   : Integer := 0;
      ALen   : Integer := 0;
      Ty     : Integer := TID_I32;
      Arg_V  : Long_Integer := 0;
      Exp_V  : Long_Integer := 0;
      Res    : Long_Integer := 1;
      Base_V : Long_Integer := 0;
   begin
      if K = TK_MINUS then
         T_Pos := T_Pos + 1;
         return -Eval_Const_Atom;
      elsif K = TK_PLUS then
         T_Pos := T_Pos + 1;
         return Eval_Const_Atom;
      elsif K = TK_ABS then
         T_Pos := T_Pos + 1;
         Iv := Eval_Const_Atom;
         if Iv < 0 then return -Iv; end if;
         return Iv;
      elsif K = TK_LPAREN then
         T_Pos := T_Pos + 1;
         Iv := Eval_Const_Expr;
         Expect (TK_RPAREN);
      elsif K = TK_INT or K = TK_CHAR then
         Iv := Toks (T_Pos).Ival;
         T_Pos := T_Pos + 1;
      elsif K = TK_TRUE then
         T_Pos := T_Pos + 1;
         Iv := 1;
      elsif K = TK_FALSE then
         T_Pos := T_Pos + 1;
         Iv := 0;
      elsif K = TK_NULL then
         T_Pos := T_Pos + 1;
         Iv := 0;
      elsif K = TK_IDENT then
         Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
         if Sid >= 0 and Syms (Sid).Kind = SK_TYPE and Peek_Kind (0) = TK_TICK then
            Ty := Syms (Sid).Ty_Id;
            T_Pos := T_Pos + 1;
            if Match (TK_LPAREN) then
               Iv := Eval_Const_Expr;
               Expect (TK_RPAREN);
            else
               AOff := Toks (T_Pos).Off;
               ALen := Toks (T_Pos).Len;
               Expect (TK_IDENT);
               if Pool_Eq_Str_CI (AOff, ALen, "first") then
                  Iv := Types (Ty).Range_Lo;
               elsif Pool_Eq_Str_CI (AOff, ALen, "last") then
                  Iv := Types (Ty).Range_Hi;
               elsif Pool_Eq_Str_CI (AOff, ALen, "size") then
                  Iv := Long_Integer (Types (Ty).Size * 8);
               elsif Pool_Eq_Str_CI (AOff, ALen, "pos") or Pool_Eq_Str_CI (AOff, ALen, "val") then
                  Expect (TK_LPAREN);
                  Iv := Eval_Const_Expr;
                  Expect (TK_RPAREN);
               elsif Pool_Eq_Str_CI (AOff, ALen, "succ") then
                  Expect (TK_LPAREN);
                  Iv := Eval_Const_Expr + 1;
                  Expect (TK_RPAREN);
               elsif Pool_Eq_Str_CI (AOff, ALen, "pred") then
                  Expect (TK_LPAREN);
                  Iv := Eval_Const_Expr - 1;
                  Expect (TK_RPAREN);
               else
                  if Match (TK_LPAREN) then
                     Arg_V := Eval_Const_Expr;
                     Expect (TK_RPAREN);
                     Iv := Arg_V;
                  end if;
               end if;
            end if;
         elsif Sid >= 0 and Syms (Sid).Kind = SK_TYPE and Match (TK_LPAREN) then
            Iv := Eval_Const_Expr;
            Expect (TK_RPAREN);
         elsif Sid >= 0 and Syms (Sid).Kind = SK_CONST then
            Iv := Syms (Sid).Const_Val;
         elsif Sid >= 0 and Peek_Kind (0) = TK_TICK then
            Ty := Syms (Sid).Ty_Id;
            T_Pos := T_Pos + 1;
            AOff := Toks (T_Pos).Off;
            ALen := Toks (T_Pos).Len;
            Expect (TK_IDENT);
            if Pool_Eq_Str_CI (AOff, ALen, "first") then
               if Types (Ty).Kind = TYK_ARRAY then Iv := Long_Integer (Types (Ty).Arr_Lo);
               else Iv := Types (Ty).Range_Lo; end if;
            elsif Pool_Eq_Str_CI (AOff, ALen, "last") then
               if Types (Ty).Kind = TYK_ARRAY then Iv := Long_Integer (Types (Ty).Arr_Lo + Types (Ty).Arr_Len - 1);
               else Iv := Types (Ty).Range_Hi; end if;
            elsif Pool_Eq_Str_CI (AOff, ALen, "length") then
               if Types (Ty).Kind = TYK_ARRAY then Iv := Long_Integer (Types (Ty).Arr_Len); end if;
            elsif Pool_Eq_Str_CI (AOff, ALen, "size") then
               Iv := Long_Integer (Types (Ty).Size * 8);
            end if;
         else
            Iv := 0;
         end if;
      end if;

      -- Optional ** power
      if Match (TK_POW) then
         Exp_V  := Eval_Const_Atom;
         Base_V := Iv;
         Res    := 1;
         while Exp_V > 0 loop
            Res := Res * Base_V;
            Exp_V := Exp_V - 1;
         end loop;
         return Res;
      end if;
      return Iv;
   end Eval_Const_Atom;

   function Eval_Const_Term return Long_Integer is
      V : Long_Integer := Eval_Const_Atom;
      R : Long_Integer := 0;
   begin
      while Peek_Kind (0) = TK_STAR or Peek_Kind (0) = TK_SLASH
            or Peek_Kind (0) = TK_MOD or Peek_Kind (0) = TK_REM loop
         if Peek_Kind (0) = TK_STAR then
            T_Pos := T_Pos + 1;
            R := Eval_Const_Atom;
            V := V * R;
         elsif Peek_Kind (0) = TK_SLASH then
            T_Pos := T_Pos + 1;
            R := Eval_Const_Atom;
            if R /= 0 then V := V / R; end if;
         else
            T_Pos := T_Pos + 1;
            R := Eval_Const_Atom;
            if R /= 0 then V := V mod R; end if;
         end if;
      end loop;
      return V;
   end Eval_Const_Term;

   function Eval_Const_Expr return Long_Integer is
      V : Long_Integer := Eval_Const_Term;
      R : Long_Integer := 0;
   begin
      while Peek_Kind (0) = TK_PLUS or Peek_Kind (0) = TK_MINUS loop
         if Peek_Kind (0) = TK_PLUS then
            T_Pos := T_Pos + 1;
            R := Eval_Const_Term;
            V := V + R;
         else
            T_Pos := T_Pos + 1;
            R := Eval_Const_Term;
            V := V - R;
         end if;
      end loop;
      return V;
   end Eval_Const_Expr;

   -- =========================================================================
   -- Type Parsing (supports constrained/unconstrained/2D arrays, ranges, subtypes)
   -- =========================================================================

   function Align_Up (V : Integer; A : Integer) return Integer is
      Rem_V : Integer := 0;
   begin
      if A <= 1 then
         return V;
      end if;
      Rem_V := V mod A;
      if Rem_V = 0 then
         return V;
      end if;
      return V + (A - Rem_V);
   end Align_Up;

   -- Skip to ';' at paren depth 0
   procedure Skip_To_Semi_Balanced is
      D : Integer := 0;
   begin
      while Peek_Kind (0) /= TK_EOF loop
         if Peek_Kind (0) = TK_LPAREN then D := D + 1;
         elsif Peek_Kind (0) = TK_RPAREN then
            if D > 0 then D := D - 1; end if;
         elsif Peek_Kind (0) = TK_SEMI and D = 0 then
            exit;
         end if;
         T_Pos := T_Pos + 1;
      end loop;
   end Skip_To_Semi_Balanced;

   -- Skip balanced parentheses starting at '('
   procedure Skip_Balanced_Parens is
      D : Integer := 0;
   begin
      if Peek_Kind (0) /= TK_LPAREN then
         return;
      end if;
      T_Pos := T_Pos + 1;
      D := 1;
      while D > 0 and Peek_Kind (0) /= TK_EOF loop
         if Peek_Kind (0) = TK_LPAREN then D := D + 1;
         elsif Peek_Kind (0) = TK_RPAREN then D := D - 1;
         end if;
         T_Pos := T_Pos + 1;
      end loop;
   end Skip_Balanced_Parens;

   -- Check if tokens starting at current T_Pos form a static integer range `Lo .. Hi`
   -- Returns True if static range, False if unconstrained (`<>`) or dynamic!
   procedure Parse_Index_Bound (Is_Uncon : out Boolean; Is_Dyn : out Boolean;
                                Lo_V : out Long_Integer; Hi_V : out Long_Integer;
                                Lo_Tok : out Integer; Hi_Tok : out Integer) is
      Saved : Integer := T_Pos;
      Sid   : Integer := -1;
      Pid   : Integer := -1;
      NOff  : Integer := 0;
      NLen  : Integer := 0;
      Idx_Ty : Integer := -1;
      Has_Range_Kw : Boolean := False;
      J     : Integer := 0;
      Depth : Integer := 0;
      Found_DD : Boolean := False;
      Found_Box : Boolean := False;
      Is_Const_Tok : Boolean := True;
      K     : Integer := 0;
   begin
      Is_Uncon := False;
      Is_Dyn   := False;
      Lo_V     := 1;
      Hi_V     := 0;
      Lo_Tok   := -1;
      Hi_Tok   := -1;

      -- Check for `Type_Name range <>` or `Type_Name range Lo .. Hi` or bare `Type_Name`
      if Peek_Kind (0) = TK_IDENT then
         Saved := T_Pos;
         Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
         if Sid >= 0 and Syms (Sid).Kind = SK_TYPE then
            Idx_Ty := Syms (Sid).Ty_Id;
            if Match (TK_RANGE) then
               Has_Range_Kw := True;
               if Match (TK_BOX) then
                  Is_Uncon := True;
                  return;
               end if;
            elsif Peek_Kind (0) = TK_COMMA or Peek_Kind (0) = TK_RPAREN then
               -- Bare discrete type name as index subtype: e.g. array (LINE_NBR) of TREE
               Lo_V := Types (Idx_Ty).Range_Lo;
               Hi_V := Types (Idx_Ty).Range_Hi;
               return;
            else
               -- Maybe T'First .. T'Last
               T_Pos := Saved;
            end if;
         else
            T_Pos := Saved;
         end if;
      end if;

      -- Scan ahead to see if <> or dynamic expressions appear before ',' or ')'
      J := T_Pos;
      Depth := 0;
      while J < Tok_Count loop
         K := Toks (J).Kind;
         if K = TK_LPAREN then Depth := Depth + 1;
         elsif K = TK_RPAREN then
            if Depth = 0 then exit; end if;
            Depth := Depth - 1;
         elsif K = TK_COMMA and Depth = 0 then
            exit;
         elsif K = TK_BOX and Depth = 0 then
            Found_Box := True;
            exit;
         elsif K = TK_DOTDOT and Depth = 0 then
            Found_DD := True;
         elsif K = TK_IDENT then
            -- Check if this identifier (even inside Natural(L) / Integer(N)!) is non-constant
            Sid := Lookup_Sym (Toks (J).Off, Toks (J).Len);
            if Sid < 0 then
               Is_Const_Tok := False;
            elsif Syms (Sid).Kind /= SK_CONST and Syms (Sid).Kind /= SK_TYPE and Syms (Sid).Kind /= SK_PKG then
               Is_Const_Tok := False;
            end if;
         end if;
         J := J + 1;
      end loop;

      if Found_Box then
         while Peek_Kind (0) /= TK_COMMA and Peek_Kind (0) /= TK_RPAREN and Peek_Kind (0) /= TK_EOF loop
            T_Pos := T_Pos + 1;
         end loop;
         Is_Uncon := True;
         return;
      end if;

      if not Found_DD then
         -- Might be A'Range
         Lo_Tok := T_Pos;
         while Peek_Kind (0) /= TK_COMMA and Peek_Kind (0) /= TK_RPAREN and Peek_Kind (0) /= TK_EOF loop
            T_Pos := T_Pos + 1;
         end loop;
         Is_Dyn := True;
         return;
      end if;

      if not Is_Const_Tok then
         Is_Dyn := True;
         Lo_Tok := T_Pos;
         Depth := 0;
         while Peek_Kind (0) /= TK_EOF loop
            if Peek_Kind (0) = TK_LPAREN then Depth := Depth + 1;
            elsif Peek_Kind (0) = TK_RPAREN then
               if Depth = 0 then exit; end if;
               Depth := Depth - 1;
            elsif Peek_Kind (0) = TK_DOTDOT and Depth = 0 then
               T_Pos := T_Pos + 1;
               Hi_Tok := T_Pos;
               exit;
            end if;
            T_Pos := T_Pos + 1;
         end loop;
         Depth := 0;
         while Peek_Kind (0) /= TK_EOF loop
            if Peek_Kind (0) = TK_LPAREN then Depth := Depth + 1;
            elsif Peek_Kind (0) = TK_RPAREN then
               if Depth = 0 then exit; end if;
               Depth := Depth - 1;
            elsif Peek_Kind (0) = TK_COMMA and Depth = 0 then
               exit;
            end if;
            T_Pos := T_Pos + 1;
         end loop;
         return;
      end if;

      Lo_V := Eval_Const_Expr;
      Expect (TK_DOTDOT);
      Hi_V := Eval_Const_Expr;
      if Has_Range_Kw then
         null;
      end if;
   end Parse_Index_Bound;

   -- Last record discriminant constraint token parsed by Parse_Type_Ref_Full (-1 if none)
   Last_Disc_Tok : Integer := -1;

   -- Parse a type reference (with optional subtype constraint like String(1..16) or Shape(Circle))
   function Parse_Type_Ref_Full (Out_Is_Dyn : out Boolean; Out_Lo_Tok : out Integer; Out_Hi_Tok : out Integer) return Integer is
      K        : Integer := Peek_Kind (0);
      Lo1, Hi1 : Long_Integer := 0;
      Lo2, Hi2 : Long_Integer := 0;
      Is_Unc1, Is_Dyn1 : Boolean := False;
      Is_Unc2, Is_Dyn2 : Boolean := False;
      LT1, HT1, LT2, HT2 : Integer := -1;
      Has_Dim2 : Boolean := False;
      El       : Integer := TID_I32;
      Tid      : Integer := TID_I32;
      Sid      : Integer := -1;
      Pid      : Integer := -1;
      NOff     : Integer := 0;
      NLen     : Integer := 0;
      Alen1, Alen2, Tot : Integer := 0;
   begin
      Out_Is_Dyn := False;
      Out_Lo_Tok := -1;
      Out_Hi_Tok := -1;
      Last_Disc_Tok := -1;

      if K = TK_ARRAY then
         T_Pos := T_Pos + 1;
         Expect (TK_LPAREN);
         Parse_Index_Bound (Is_Unc1, Is_Dyn1, Lo1, Hi1, LT1, HT1);
         if Match (TK_COMMA) then
            Has_Dim2 := True;
            Parse_Index_Bound (Is_Unc2, Is_Dyn2, Lo2, Hi2, LT2, HT2);
            while Match (TK_COMMA) loop
               Parse_Index_Bound (Is_Unc2, Is_Dyn2, Lo2, Hi2, LT2, HT2);
            end loop;
         end if;
         Expect (TK_RPAREN);
         Expect (TK_OF);
         El := Parse_Type_Ref_Full (Is_Dyn2, LT2, HT2);
         if Is_Unc1 then
            Tid := Add_Type (TYK_UARRAY, 0, 0, 24, 8);
            Types (Tid).Elem_Ty := El;
            return Tid;
         elsif Is_Dyn1 then
            Out_Is_Dyn := True;
            Out_Lo_Tok := LT1;
            Out_Hi_Tok := HT1;
            Tid := Add_Type (TYK_UARRAY, 0, 0, 24, 8);
            Types (Tid).Elem_Ty := El;
            return Tid;
         else
            Alen1 := Integer (Hi1 - Lo1 + 1);
            if Alen1 < 0 then Alen1 := 0; end if;
            Alen2 := 0;
            Tot := Alen1;
            if Has_Dim2 then
               Alen2 := Integer (Hi2 - Lo2 + 1);
               if Alen2 < 0 then Alen2 := 0; end if;
               Tot := Alen1 * Alen2;
            end if;
            Tid := Add_Type (TYK_ARRAY, 0, 0, Types (El).Size * Tot, Types (El).Align);
            Types (Tid).Elem_Ty  := El;
            Types (Tid).Arr_Lo   := Integer (Lo1);
            Types (Tid).Arr_Len  := Alen1;
            Types (Tid).Arr_Lo2  := Integer (Lo2);
            Types (Tid).Arr_Len2 := Alen2;
            return Tid;
         end if;

      elsif K = TK_ACCESS then
         T_Pos := T_Pos + 1;
         if Match (TK_ALL) or Match (TK_CONSTANT) then
            null;
         end if;
         El := Parse_Type_Ref_Full (Is_Dyn1, LT1, HT1);
         Tid := Add_Type (TYK_PTR, 0, 0, 8, 8);
         Types (Tid).Elem_Ty := El;
         return Tid;

      elsif K = TK_IDENT then
         Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
         if Sid >= 0 and Syms (Sid).Kind = SK_TYPE then
            Tid := Syms (Sid).Ty_Id;
         else
            Tid := TID_I32;
         end if;

         -- Optional range constraint: Integer range 1 .. 10
         if Match (TK_RANGE) then
            Lo1 := Eval_Const_Expr;
            Expect (TK_DOTDOT);
            Hi1 := Eval_Const_Expr;
            Alen1 := Add_Type (Types (Tid).Kind, Types (Tid).Name_Off, Types (Tid).Name_Len,
                               Types (Tid).Size, Types (Tid).Align);
            Types (Alen1).Range_Lo := Lo1;
            Types (Alen1).Range_Hi := Hi1;
            Types (Alen1).Elem_Ty  := Types (Tid).Elem_Ty;
            return Alen1;
         end if;

         -- Optional index or discriminant constraint: String (1 .. 16) or Int_Vec (-3 .. 3) or Shape (Circle)
         if Peek_Kind (0) = TK_LPAREN then
            if Types (Tid).Kind = TYK_UARRAY then
               Expect (TK_LPAREN);
               Parse_Index_Bound (Is_Unc1, Is_Dyn1, Lo1, Hi1, LT1, HT1);
               Expect (TK_RPAREN);
               if Is_Dyn1 then
                  Out_Is_Dyn := True;
                  Out_Lo_Tok := LT1;
                  Out_Hi_Tok := HT1;
                  return Tid;
               elsif not Is_Unc1 then
                  Alen1 := Integer (Hi1 - Lo1 + 1);
                  if Alen1 < 0 then Alen1 := 0; end if;
                  El := Types (Tid).Elem_Ty;
                  Alen2 := Add_Type (TYK_ARRAY, 0, 0, Types (El).Size * Alen1, Types (El).Align);
                  Types (Alen2).Elem_Ty := El;
                  Types (Alen2).Arr_Lo  := Integer (Lo1);
                  Types (Alen2).Arr_Len := Alen1;
                  return Alen2;
               end if;
            else
               -- Discriminant constraint on record: Shape (Circle)
               if Types (Tid).Kind = TYK_RECORD and Types (Tid).Disc_Count > 0 then
                  Last_Disc_Tok := T_Pos + 1;
               end if;
               Skip_Balanced_Parens;
            end if;
         end if;

         return Tid;
      end if;

      Fatal_Error ("expected type name");
      return TID_I32;
   end Parse_Type_Ref_Full;

   function Parse_Type_Ref return Integer is
      Is_D : Boolean := False;
      LT, HT : Integer := -1;
   begin
      return Parse_Type_Ref_Full (Is_D, LT, HT);
   end Parse_Type_Ref;

   -- =========================================================================
   -- Coercion, Memory & Slice Helpers
   -- =========================================================================

   procedure Emit_Coerce (Src_Reg : Integer; Src_Ty : Integer; Dst_Ty : Integer; Out_Reg : out Integer) is
      SK : Integer := Types (Src_Ty).Kind;
      DK : Integer := Types (Dst_Ty).Kind;
      SB : Integer := Int_Bits (Src_Ty);
      DB : Integer := Int_Bits (Dst_Ty);
      R  : Integer := 0;
   begin
      if Src_Ty = Dst_Ty or Is_Agg_Type (Src_Ty) or Is_Agg_Type (Dst_Ty) then
         Out_Reg := Src_Reg;
         return;
      end if;

      -- Check if PIR scalar representation is identical
      if ((SK = TYK_BOOL or SK = TYK_I8 or SK = TYK_U8) and (DK = TYK_BOOL or DK = TYK_I8 or DK = TYK_U8))
         or ((SK = TYK_I16 or SK = TYK_U16) and (DK = TYK_I16 or DK = TYK_U16))
         or ((SK = TYK_I32 or SK = TYK_U32 or SK = TYK_ENUM) and (DK = TYK_I32 or DK = TYK_U32 or DK = TYK_ENUM))
         or ((SK = TYK_I64 or SK = TYK_U64) and (DK = TYK_I64 or DK = TYK_U64))
         or (SK = TYK_PTR and DK = TYK_PTR)
         or (SK = TYK_F32 and DK = TYK_F32)
         or (SK = TYK_F64 and DK = TYK_F64)
      then
         Out_Reg := Src_Reg;
         return;
      end if;

      -- Float <-> Float
      if SK = TYK_F32 and DK = TYK_F64 then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = fpext.f64 ");
         Buf_Put_Reg (BUF_BODY, Src_Reg);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         return;
      elsif SK = TYK_F64 and DK = TYK_F32 then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = fptrunc.f32 ");
         Buf_Put_Reg (BUF_BODY, Src_Reg);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         return;
      end if;

      -- Int -> Float
      if Is_Int_Like (Src_Ty) and Is_Float_Type (Dst_Ty) then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         if Is_Unsigned_Type (Src_Ty) then
            Buf_Put_Str (BUF_BODY, " = uitofp.");
         else
            Buf_Put_Str (BUF_BODY, " = sitofp.");
         end if;
         Emit_Pir_Scalar_Type (BUF_BODY, Dst_Ty);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, Src_Reg);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         return;
      end if;

      -- Float -> Int
      if Is_Float_Type (Src_Ty) and Is_Int_Like (Dst_Ty) then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = fptosi.");
         Emit_Pir_Scalar_Type (BUF_BODY, Dst_Ty);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, Src_Reg);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         return;
      end if;

      -- Int -> Bool
      if DK = TYK_BOOL and Is_Int_Like (Src_Ty) then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = cmp_ne.");
         Emit_Pir_Scalar_Type (BUF_BODY, Src_Ty);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, Src_Reg);
         Buf_Put_Str (BUF_BODY, ", 0\n");
         Out_Reg := R;
         return;
      end if;

      -- Int -> Int
      if Is_Int_Like (Src_Ty) and Is_Int_Like (Dst_Ty) then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         if DB > SB then
            if Is_Unsigned_Type (Src_Ty) then
               Buf_Put_Str (BUF_BODY, " = zext.");
            else
               Buf_Put_Str (BUF_BODY, " = sext.");
            end if;
         else
            Buf_Put_Str (BUF_BODY, " = trunc.");
         end if;
         Emit_Pir_Scalar_Type (BUF_BODY, Dst_Ty);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, Src_Reg);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         return;
      end if;

      -- Ptr -> Int
      if SK = TYK_PTR and Is_Int_Like (Dst_Ty) then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = ptrtoint.");
         Emit_Pir_Scalar_Type (BUF_BODY, Dst_Ty);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, Src_Reg);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         return;
      end if;

      -- Int -> Ptr
      if Is_Int_Like (Src_Ty) and DK = TYK_PTR then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = inttoptr.ptr ");
         Buf_Put_Reg (BUF_BODY, Src_Reg);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         return;
      end if;

      Out_Reg := Src_Reg;
   end Emit_Coerce;

   procedure Emit_Load (Addr_Reg : Integer; Ty : Integer; Out_Reg : out Integer) is
      R : Integer := 0;
   begin
      if Is_Agg_Type (Ty) then
         Out_Reg := Addr_Reg;
         return;
      end if;
      R := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, R);
      Buf_Put_Str (BUF_BODY, " = load.");
      Emit_Pir_Scalar_Type (BUF_BODY, Ty);
      Buf_Put_Str (BUF_BODY, " ");
      Buf_Put_Reg (BUF_BODY, Addr_Reg);
      Buf_Put_Str (BUF_BODY, ", align ");
      Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Align));
      Buf_Put_Str (BUF_BODY, "\n");
      Out_Reg := R;
   end Emit_Load;

   function Emit_Alloca (Ty : Integer) return Integer is
      Slot : Integer := Fresh_Reg;
   begin
      Buf_Put_Str (BUF_ALLOC, "    ");
      Buf_Put_Reg (BUF_ALLOC, Slot);
      Buf_Put_Str (BUF_ALLOC, " = alloca ");
      Emit_Pir_Full_Type (BUF_ALLOC, Ty);
      Buf_Put_Str (BUF_ALLOC, ", align ");
      Buf_Put_Int (BUF_ALLOC, Long_Integer (Types (Ty).Align));
      Buf_Put_Str (BUF_ALLOC, "\n");
      return Slot;
   end Emit_Alloca;

   -- Build an @__ada_slice descriptor in Slot from (Ptr_R, First_R:i64, Last_R:i64)
   procedure Emit_Make_Slice (Slot : Integer; Ptr_R : Integer; First_R : Integer; Last_R : Integer) is
      F0, F1, F2 : Integer := 0;
   begin
      Ensure_Slice_Type;
      F0 := Fresh_Reg;
      F1 := Fresh_Reg;
      F2 := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, F0);
      Buf_Put_Str (BUF_BODY, " = field_ptr @__ada_slice, ");
      Buf_Put_Reg (BUF_BODY, Slot);
      Buf_Put_Str (BUF_BODY, ", 0\n    store.ptr ");
      Buf_Put_Reg (BUF_BODY, Ptr_R);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, F0);
      Buf_Put_Str (BUF_BODY, ", align 8\n    ");
      Buf_Put_Reg (BUF_BODY, F1);
      Buf_Put_Str (BUF_BODY, " = field_ptr @__ada_slice, ");
      Buf_Put_Reg (BUF_BODY, Slot);
      Buf_Put_Str (BUF_BODY, ", 1\n    store.i64 ");
      Buf_Put_Reg (BUF_BODY, First_R);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, F1);
      Buf_Put_Str (BUF_BODY, ", align 8\n    ");
      Buf_Put_Reg (BUF_BODY, F2);
      Buf_Put_Str (BUF_BODY, " = field_ptr @__ada_slice, ");
      Buf_Put_Reg (BUF_BODY, Slot);
      Buf_Put_Str (BUF_BODY, ", 2\n    store.i64 ");
      Buf_Put_Reg (BUF_BODY, Last_R);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, F2);
      Buf_Put_Str (BUF_BODY, ", align 8\n");
   end Emit_Make_Slice;

   -- Unpack @__ada_slice into (Ptr_R, First_R:i64, Last_R:i64)
   procedure Emit_Unpack_Slice (Slice_Addr : Integer; Ptr_R : out Integer; First_R : out Integer; Last_R : out Integer) is
      F0, F1, F2 : Integer := 0;
   begin
      Ensure_Slice_Type;
      F0 := Fresh_Reg; Ptr_R := Fresh_Reg;
      F1 := Fresh_Reg; First_R := Fresh_Reg;
      F2 := Fresh_Reg; Last_R := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, F0);
      Buf_Put_Str (BUF_BODY, " = field_ptr @__ada_slice, ");
      Buf_Put_Reg (BUF_BODY, Slice_Addr);
      Buf_Put_Str (BUF_BODY, ", 0\n    ");
      Buf_Put_Reg (BUF_BODY, Ptr_R);
      Buf_Put_Str (BUF_BODY, " = load.ptr ");
      Buf_Put_Reg (BUF_BODY, F0);
      Buf_Put_Str (BUF_BODY, ", align 8\n    ");
      Buf_Put_Reg (BUF_BODY, F1);
      Buf_Put_Str (BUF_BODY, " = field_ptr @__ada_slice, ");
      Buf_Put_Reg (BUF_BODY, Slice_Addr);
      Buf_Put_Str (BUF_BODY, ", 1\n    ");
      Buf_Put_Reg (BUF_BODY, First_R);
      Buf_Put_Str (BUF_BODY, " = load.i64 ");
      Buf_Put_Reg (BUF_BODY, F1);
      Buf_Put_Str (BUF_BODY, ", align 8\n    ");
      Buf_Put_Reg (BUF_BODY, F2);
      Buf_Put_Str (BUF_BODY, " = field_ptr @__ada_slice, ");
      Buf_Put_Reg (BUF_BODY, Slice_Addr);
      Buf_Put_Str (BUF_BODY, ", 2\n    ");
      Buf_Put_Reg (BUF_BODY, Last_R);
      Buf_Put_Str (BUF_BODY, " = load.i64 ");
      Buf_Put_Reg (BUF_BODY, F2);
      Buf_Put_Str (BUF_BODY, ", align 8\n");
   end Emit_Unpack_Slice;

   -- Get (Ptr_R, First_R:i64, Last_R:i64, Len_R:i64) from either TYK_ARRAY or TYK_UARRAY
   procedure Emit_Array_Parts (Addr_R : Integer; Ty : Integer;
                               Ptr_R : out Integer; First_R : out Integer;
                               Last_R : out Integer; Len_R : out Integer) is
      Diff_R, Raw_L, Zero_R, Cmp_R : Integer := 0;
   begin
      if Types (Ty).Kind = TYK_ARRAY then
         Ptr_R   := Addr_R;
         First_R := Fresh_Reg;
         Last_R  := Fresh_Reg;
         Len_R   := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, First_R);
         Buf_Put_Str (BUF_BODY, " = const.i64 ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Lo));
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, Last_R);
         Buf_Put_Str (BUF_BODY, " = const.i64 ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Lo + Types (Ty).Arr_Len - 1));
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, Len_R);
         Buf_Put_Str (BUF_BODY, " = const.i64 ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Len));
         Buf_Put_Str (BUF_BODY, "\n");
      else
         Emit_Unpack_Slice (Addr_R, Ptr_R, First_R, Last_R);
         Diff_R := Fresh_Reg;
         Raw_L  := Fresh_Reg;
         Zero_R := Fresh_Reg;
         Cmp_R  := Fresh_Reg;
         Len_R  := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Diff_R);
         Buf_Put_Str (BUF_BODY, " = sub.i64 ");
         Buf_Put_Reg (BUF_BODY, Last_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, First_R);
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, Raw_L);
         Buf_Put_Str (BUF_BODY, " = add.i64 ");
         Buf_Put_Reg (BUF_BODY, Diff_R);
         Buf_Put_Str (BUF_BODY, ", 1\n    ");
         Buf_Put_Reg (BUF_BODY, Zero_R);
         Buf_Put_Str (BUF_BODY, " = const.i64 0\n    ");
         Buf_Put_Reg (BUF_BODY, Cmp_R);
         Buf_Put_Str (BUF_BODY, " = cmp_gt_s.i64 ");
         Buf_Put_Reg (BUF_BODY, Raw_L);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Zero_R);
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, Len_R);
         Buf_Put_Str (BUF_BODY, " = select.i64 ");
         Buf_Put_Reg (BUF_BODY, Cmp_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Raw_L);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Zero_R);
         Buf_Put_Str (BUF_BODY, "\n");
      end if;
   end Emit_Array_Parts;

   -- Copy array/slice elements from Src into Dst's buffer (runtime byte length)
   procedure Emit_Slice_Elem_Copy (Dst_Addr : Integer; Dst_Ty : Integer; Src_Addr : Integer; Src_Ty : Integer) is
      DP, DF, DL, DLen : Integer := 0;
      SP, SF, SL, SLen : Integer := 0;
      Esz, NB, Ign : Integer := 0;
      Elem_T : Integer := Types (Dst_Ty).Elem_Ty;
   begin
      Ensure_Memcpy;
      Emit_Array_Parts (Dst_Addr, Dst_Ty, DP, DF, DL, DLen);
      Emit_Array_Parts (Src_Addr, Src_Ty, SP, SF, SL, SLen);
      Esz := Types (Elem_T).Size;
      if Esz <= 0 then Esz := 1; end if;
      if Esz = 1 then
         NB := SLen;
      else
         NB := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, NB);
         Buf_Put_Str (BUF_BODY, " = mul.i64 ");
         Buf_Put_Reg (BUF_BODY, SLen);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Esz));
         Buf_Put_Str (BUF_BODY, "\n");
      end if;
      Ign := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Ign);
      Buf_Put_Str (BUF_BODY, " = call @memcpy(");
      Buf_Put_Reg (BUF_BODY, DP);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, SP);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, NB);
      Buf_Put_Str (BUF_BODY, ")\n");
   end Emit_Slice_Elem_Copy;

   procedure Emit_Elem_Ptr_Reg (Elem_T : Integer; Base_R : Integer; Idx_R : Integer; Out_R : out Integer) is
      Off_R : Integer := 0;
   begin
      if Types (Elem_T).Kind = TYK_ARRAY then
         Off_R := Fresh_Reg;
         Out_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Off_R);
         Buf_Put_Str (BUF_BODY, " = mul.i64 "); Buf_Put_Reg (BUF_BODY, Idx_R);
         Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Int (BUF_BODY, Long_Integer (Types (Elem_T).Size));
         Buf_Put_Str (BUF_BODY, "\n    "); Buf_Put_Reg (BUF_BODY, Out_R);
         Buf_Put_Str (BUF_BODY, " = elem_ptr i8, "); Buf_Put_Reg (BUF_BODY, Base_R);
         Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, Off_R); Buf_Put_Str (BUF_BODY, "\n");
      else
         Out_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Out_R);
         Buf_Put_Str (BUF_BODY, " = elem_ptr "); Emit_Pir_Full_Type (BUF_BODY, Elem_T);
         Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, Base_R);
         Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, Idx_R); Buf_Put_Str (BUF_BODY, "\n");
      end if;
   end Emit_Elem_Ptr_Reg;

   procedure Emit_Elem_Ptr_Const (Elem_T : Integer; Base_R : Integer; Idx_V : Long_Integer; Out_R : out Integer) is
   begin
      Out_R := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Out_R);
      if Types (Elem_T).Kind = TYK_ARRAY then
         Buf_Put_Str (BUF_BODY, " = elem_ptr i8, "); Buf_Put_Reg (BUF_BODY, Base_R);
         Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Int (BUF_BODY, Idx_V * Long_Integer (Types (Elem_T).Size));
         Buf_Put_Str (BUF_BODY, "\n");
      else
         Buf_Put_Str (BUF_BODY, " = elem_ptr "); Emit_Pir_Full_Type (BUF_BODY, Elem_T);
         Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, Base_R);
         Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Int (BUF_BODY, Idx_V); Buf_Put_Str (BUF_BODY, "\n");
      end if;
   end Emit_Elem_Ptr_Const;

   procedure Emit_Store (Addr_Reg : Integer; Dst_Ty : Integer; Val_Reg : Integer; Val_Ty : Integer) is
      CR : Integer := 0;
      SP, SF, SL, SLen : Integer := 0;
   begin
      -- Constrained array <- unconstrained slice (copy elements into static array)
      if Types (Dst_Ty).Kind = TYK_ARRAY and Types (Val_Ty).Kind = TYK_UARRAY then
         Emit_Slice_Elem_Copy (Addr_Reg, Dst_Ty, Val_Reg, Val_Ty);
         return;
      end if;

      -- Unconstrained slice descriptor <- constrained array
      if Types (Dst_Ty).Kind = TYK_UARRAY and Types (Val_Ty).Kind = TYK_ARRAY then
         Emit_Array_Parts (Val_Reg, Val_Ty, SP, SF, SL, SLen);
         Emit_Make_Slice (Addr_Reg, SP, SF, SL);
         return;
      end if;

      if Is_Agg_Type (Dst_Ty) then
         if Types (Dst_Ty).Size > 0 then
            Buf_Put_Str (BUF_BODY, "    memcpy ");
            Buf_Put_Reg (BUF_BODY, Addr_Reg);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Val_Reg);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Dst_Ty).Size));
            Buf_Put_Str (BUF_BODY, ", align ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Dst_Ty).Align));
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
         return;
      end if;

      Emit_Coerce (Val_Reg, Val_Ty, Dst_Ty, CR);
      Buf_Put_Str (BUF_BODY, "    store.");
      Emit_Pir_Scalar_Type (BUF_BODY, Dst_Ty);
      Buf_Put_Str (BUF_BODY, " ");
      Buf_Put_Reg (BUF_BODY, CR);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Addr_Reg);
      Buf_Put_Str (BUF_BODY, ", align ");
      Buf_Put_Int (BUF_BODY, Long_Integer (Types (Dst_Ty).Align));
      Buf_Put_Str (BUF_BODY, "\n");
   end Emit_Store;

   procedure Emit_Zero_Init (Slot : Integer; Ty : Integer) is
      K     : Integer := Types (Ty).Kind;
      F_St  : Integer := Types (Ty).Field_Start;
      F_Cnt : Integer := Types (Ty).Field_Count;
      Saved : Integer := 0;
      Saved_Tgt : Integer := 0;
      FR, FT, FPtr : Integer := 0;
   begin
      if Is_Agg_Type (Ty) then
         if Types (Ty).Size > 0 then
            Buf_Put_Str (BUF_BODY, "    memset ");
            Buf_Put_Reg (BUF_BODY, Slot);
            Buf_Put_Str (BUF_BODY, ", 0, ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Size));
            Buf_Put_Str (BUF_BODY, ", align ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Align));
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
         -- Apply default field initializers for records
         if K = TYK_RECORD then
            for I in 0 .. F_Cnt - 1 loop
               if Fields (F_St + I).Def_Tok >= 0 and Fields (F_St + I).Disc_Field < 0 then
                  Saved := T_Pos;
                  Saved_Tgt := Cur_Target_Ty;
                  T_Pos := Fields (F_St + I).Def_Tok;
                  Cur_Target_Ty := Fields (F_St + I).Ty_Id;
                  Emit_Expr (FR, FT);
                  T_Pos := Saved;
                  Cur_Target_Ty := Saved_Tgt;
                  FPtr := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, FPtr);
                  Buf_Put_Str (BUF_BODY, " = field_ptr ");
                  Emit_Pir_Full_Type (BUF_BODY, Ty);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Slot);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_St + I).Idx));
                  Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Store (FPtr, Fields (F_St + I).Ty_Id, FR, FT);
               end if;
            end loop;
         end if;
      elsif K = TYK_PTR then
         Buf_Put_Str (BUF_BODY, "    store.ptr null, ");
         Buf_Put_Reg (BUF_BODY, Slot);
         Buf_Put_Str (BUF_BODY, ", align 8\n");
      elsif K = TYK_F32 then
         Buf_Put_Str (BUF_BODY, "    store.f32 0.0, ");
         Buf_Put_Reg (BUF_BODY, Slot);
         Buf_Put_Str (BUF_BODY, ", align 4\n");
      elsif K = TYK_F64 then
         Buf_Put_Str (BUF_BODY, "    store.f64 0.0, ");
         Buf_Put_Reg (BUF_BODY, Slot);
         Buf_Put_Str (BUF_BODY, ", align 8\n");
      else
         Buf_Put_Str (BUF_BODY, "    store.");
         Emit_Pir_Scalar_Type (BUF_BODY, Ty);
         Buf_Put_Str (BUF_BODY, " 0, ");
         Buf_Put_Reg (BUF_BODY, Slot);
         Buf_Put_Str (BUF_BODY, ", align ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Align));
         Buf_Put_Str (BUF_BODY, "\n");
      end if;
   end Emit_Zero_Init;

   -- Emit string literal as @__ada_slice in a fresh stack slot
   procedure Emit_Str_Lit_Slice (POff : Integer; PLen : Integer; Out_Reg : out Integer) is
      Str_Id : Integer := Intern_Str_Lit (POff, PLen);
      Slot   : Integer := Emit_Alloca (TID_STR);
      PR, FR, LR : Integer := 0;
   begin
      PR := Fresh_Reg;
      FR := Fresh_Reg;
      LR := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, PR);
      Buf_Put_Str (BUF_BODY, " = addr @__str_");
      Buf_Put_Int (BUF_BODY, Long_Integer (Str_Id));
      Buf_Put_Str (BUF_BODY, "\n    ");
      Buf_Put_Reg (BUF_BODY, FR);
      Buf_Put_Str (BUF_BODY, " = const.i64 1\n    ");
      Buf_Put_Reg (BUF_BODY, LR);
      Buf_Put_Str (BUF_BODY, " = const.i64 ");
      Buf_Put_Int (BUF_BODY, Long_Integer (PLen));
      Buf_Put_Str (BUF_BODY, "\n");
      Emit_Make_Slice (Slot, PR, FR, LR);
      Out_Reg := Slot;
   end Emit_Str_Lit_Slice;

   -- =========================================================================
   -- Exception Runtime Emission Helpers
   -- =========================================================================

   procedure Emit_Exc_Pop is
      Sp_Addr, Sp_Val, New_Sp : Integer := 0;
   begin
      Ensure_Exc_Rt;
      Sp_Addr := Fresh_Reg;
      Sp_Val  := Fresh_Reg;
      New_Sp  := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Sp_Addr);
      Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_sp\n    ");
      Buf_Put_Reg (BUF_BODY, Sp_Val);
      Buf_Put_Str (BUF_BODY, " = load.i32 ");
      Buf_Put_Reg (BUF_BODY, Sp_Addr);
      Buf_Put_Str (BUF_BODY, ", align 4\n    ");
      Buf_Put_Reg (BUF_BODY, New_Sp);
      Buf_Put_Str (BUF_BODY, " = sub.i32 ");
      Buf_Put_Reg (BUF_BODY, Sp_Val);
      Buf_Put_Str (BUF_BODY, ", 1\n    store.i32 ");
      Buf_Put_Reg (BUF_BODY, New_Sp);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Sp_Addr);
      Buf_Put_Str (BUF_BODY, ", align 4\n");
   end Emit_Exc_Pop;

   procedure Emit_Raise_Id (Exc_Id : Integer) is
      Cur_A, Sp_A, Sp_V, Has_H, Idx_V, Idx64, Stk_A, Slot_A, Jb_P : Integer := 0;
      H_Blk, U_Blk, Msg_A, Cur_V : Integer := 0;
   begin
      Ensure_Exc_Rt;
      Ensure_Printf;
      Ensure_Exit;

      if Exc_Id > 0 then
         Cur_A := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Cur_A);
         Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_cur\n    store.i32 ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Exc_Id));
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Cur_A);
         Buf_Put_Str (BUF_BODY, ", align 4\n");
      end if;

      Sp_A  := Fresh_Reg;
      Sp_V  := Fresh_Reg;
      Has_H := Fresh_Reg;
      H_Blk := Fresh_Blk;
      U_Blk := Fresh_Blk;

      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Sp_A);
      Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_sp\n    ");
      Buf_Put_Reg (BUF_BODY, Sp_V);
      Buf_Put_Str (BUF_BODY, " = load.i32 ");
      Buf_Put_Reg (BUF_BODY, Sp_A);
      Buf_Put_Str (BUF_BODY, ", align 4\n    ");
      Buf_Put_Reg (BUF_BODY, Has_H);
      Buf_Put_Str (BUF_BODY, " = cmp_gt_s.i32 ");
      Buf_Put_Reg (BUF_BODY, Sp_V);
      Buf_Put_Str (BUF_BODY, ", 0\n    br ");
      Buf_Put_Reg (BUF_BODY, Has_H);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, H_Blk);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, U_Blk);
      Buf_Put_Str (BUF_BODY, "\n");

      Emit_Label (H_Blk);
      Idx_V  := Fresh_Reg;
      Idx64  := Fresh_Reg;
      Stk_A  := Fresh_Reg;
      Slot_A := Fresh_Reg;
      Jb_P   := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Idx_V);
      Buf_Put_Str (BUF_BODY, " = sub.i32 ");
      Buf_Put_Reg (BUF_BODY, Sp_V);
      Buf_Put_Str (BUF_BODY, ", 1\n    store.i32 ");
      Buf_Put_Reg (BUF_BODY, Idx_V);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Sp_A);
      Buf_Put_Str (BUF_BODY, ", align 4\n    ");
      Buf_Put_Reg (BUF_BODY, Idx64);
      Buf_Put_Str (BUF_BODY, " = sext.i64 ");
      Buf_Put_Reg (BUF_BODY, Idx_V);
      Buf_Put_Str (BUF_BODY, "\n    ");
      Buf_Put_Reg (BUF_BODY, Stk_A);
      Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_stk\n    ");
      Buf_Put_Reg (BUF_BODY, Slot_A);
      Buf_Put_Str (BUF_BODY, " = elem_ptr ptr, ");
      Buf_Put_Reg (BUF_BODY, Stk_A);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Idx64);
      Buf_Put_Str (BUF_BODY, "\n    ");
      Buf_Put_Reg (BUF_BODY, Jb_P);
      Buf_Put_Str (BUF_BODY, " = load.ptr ");
      Buf_Put_Reg (BUF_BODY, Slot_A);
      Buf_Put_Str (BUF_BODY, ", align 8\n    call @_longjmp(");
      Buf_Put_Reg (BUF_BODY, Jb_P);
      Buf_Put_Str (BUF_BODY, ", 1)\n    unreachable\n");

      Emit_Label (U_Blk);
      Msg_A := Fresh_Reg;
      Cur_A := Fresh_Reg;
      Cur_V := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Msg_A);
      Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_msg\n    ");
      Buf_Put_Reg (BUF_BODY, Cur_A);
      Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_cur\n    ");
      Buf_Put_Reg (BUF_BODY, Cur_V);
      Buf_Put_Str (BUF_BODY, " = load.i32 ");
      Buf_Put_Reg (BUF_BODY, Cur_A);
      Buf_Put_Str (BUF_BODY, ", align 4\n    call @printf(");
      Buf_Put_Reg (BUF_BODY, Msg_A);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Cur_V);
      Buf_Put_Str (BUF_BODY, ")\n    call @exit(1)\n    unreachable\n");
      Blk_Term := True;
   end Emit_Raise_Id;

   procedure Emit_Frame_Restore is
      Disp_A, Slot_A : Integer := 0;
   begin
      if Cur_Frame_Fid >= 0 and Cur_Frame_Old >= 0 then
         Ensure_Disp_Rt;
         Disp_A := Fresh_Reg;
         Slot_A := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Disp_A);
         Buf_Put_Str (BUF_BODY, " = addr @__ada_disp\n    ");
         Buf_Put_Reg (BUF_BODY, Slot_A);
         Buf_Put_Str (BUF_BODY, " = elem_ptr ptr, ");
         Buf_Put_Reg (BUF_BODY, Disp_A);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Cur_Frame_Dep));
         Buf_Put_Str (BUF_BODY, "\n    store.ptr ");
         Buf_Put_Reg (BUF_BODY, Cur_Frame_Old);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Slot_A);
         Buf_Put_Str (BUF_BODY, ", align 8\n");
      end if;
   end Emit_Frame_Restore;

   -- =========================================================================
   -- Builtin I/O Helpers (Write/WriteLn & Text_IO / Int_IO)
   -- =========================================================================

   procedure Emit_Print_Val (Arg_R : Integer; Arg_T : Integer; Is_Char : Boolean) is
      K      : Integer := Types (Arg_T).Kind;
      CR     : Integer := 0;
      Fmt_Id : Integer := 0;
      Fmt_R  : Integer := 0;
      T_Id, F_Id, TR, FR, Sel_R : Integer := 0;
      SP, SF, SL, SLen, Len32 : Integer := 0;
   begin
      Ensure_Printf;
      if Is_Char then
         Ensure_Putchar;
         Emit_Coerce (Arg_R, Arg_T, TID_I32, CR);
         Buf_Put_Str (BUF_BODY, "    call @putchar(");
         Buf_Put_Reg (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, ")\n");
      elsif Is_String_Type (Arg_T) then
         Emit_Array_Parts (Arg_R, Arg_T, SP, SF, SL, SLen);
         Emit_Coerce (SLen, TID_I64, TID_I32, Len32);
         Fmt_Id := Intern_Const_Str ("%.*s");
         Fmt_R  := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, " = addr @__str_");
         Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
         Buf_Put_Str (BUF_BODY, "\n    call @printf(");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Len32);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, SP);
         Buf_Put_Str (BUF_BODY, ")\n");
      elsif K = TYK_BOOL then
         T_Id := Intern_Const_Str ("True");
         F_Id := Intern_Const_Str ("False");
         TR := Fresh_Reg; FR := Fresh_Reg; Sel_R := Fresh_Reg;
         Fmt_Id := Intern_Const_Str ("%s");
         Fmt_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, TR);
         Buf_Put_Str (BUF_BODY, " = addr @__str_");
         Buf_Put_Int (BUF_BODY, Long_Integer (T_Id));
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, FR);
         Buf_Put_Str (BUF_BODY, " = addr @__str_");
         Buf_Put_Int (BUF_BODY, Long_Integer (F_Id));
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, Sel_R);
         Buf_Put_Str (BUF_BODY, " = select.ptr ");
         Buf_Put_Reg (BUF_BODY, Arg_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, TR);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, FR);
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, " = addr @__str_");
         Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
         Buf_Put_Str (BUF_BODY, "\n    call @printf(");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Sel_R);
         Buf_Put_Str (BUF_BODY, ")\n");
      elsif K = TYK_F32 or K = TYK_F64 then
         Emit_Coerce (Arg_R, Arg_T, TID_F64, CR);
         Fmt_Id := Intern_Const_Str ("%g");
         Fmt_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, " = addr @__str_");
         Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
         Buf_Put_Str (BUF_BODY, "\n    call @printf(");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, ")\n");
      elsif K = TYK_I64 or K = TYK_U64 then
         if K = TYK_I64 then
            Emit_Coerce (Arg_R, Arg_T, TID_I64, CR);
            Fmt_Id := Intern_Const_Str ("%lld");
         else
            Emit_Coerce (Arg_R, Arg_T, TID_U64, CR);
            Fmt_Id := Intern_Const_Str ("%llu");
         end if;
         Fmt_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, " = addr @__str_");
         Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
         Buf_Put_Str (BUF_BODY, "\n    call @printf(");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, ")\n");
      elsif K = TYK_PTR then
         Fmt_Id := Intern_Const_Str ("%p");
         Fmt_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, " = addr @__str_");
         Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
         Buf_Put_Str (BUF_BODY, "\n    call @printf(");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Arg_R);
         Buf_Put_Str (BUF_BODY, ")\n");
      else
         if Is_Unsigned_Type (Arg_T) then
            Emit_Coerce (Arg_R, Arg_T, TID_U32, CR);
            Fmt_Id := Intern_Const_Str ("%u");
         else
            Emit_Coerce (Arg_R, Arg_T, TID_I32, CR);
            Fmt_Id := Intern_Const_Str ("%d");
         end if;
         Fmt_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, " = addr @__str_");
         Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
         Buf_Put_Str (BUF_BODY, "\n    call @printf(");
         Buf_Put_Reg (BUF_BODY, Fmt_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, ")\n");
      end if;
   end Emit_Print_Val;

   procedure Emit_Write_Call (Newline : Boolean) is
      Arg_R, Arg_T : Integer := 0;
   begin
      if Match (TK_LPAREN) then
         if Peek_Kind (0) /= TK_RPAREN then
            loop
               Emit_Expr (Arg_R, Arg_T);
               Emit_Print_Val (Arg_R, Arg_T, False);
               exit when not Match (TK_COMMA);
            end loop;
         end if;
         Expect (TK_RPAREN);
      end if;
      if Newline then
         Ensure_Putchar;
         Buf_Put_Str (BUF_BODY, "    call @putchar(10)\n");
      end if;
   end Emit_Write_Call;

   procedure Emit_Builtin_Pkg_Call (BKind : Integer; MOff : Integer; MLen : Integer;
                                    Out_Reg : out Integer; Out_Ty : out Integer) is
      Arg_Toks : array (0 .. 15) of Integer;
      Arg_NOff : array (0 .. 15) of Integer;
      Arg_NLen : array (0 .. 15) of Integer;
      Nargs    : Integer := 0;
      Depth, Saved_End : Integer := 0;
      R0, T0, R1, T1, R2, T2, R3, T3, CR, Tmp_S, Sl_R, F_R, W_R : Integer := 0;
      Is_Create : Integer := 0;
      Esz : Integer := 0;
   begin
      Out_Reg := 0;
      Out_Ty  := TID_VOID;

      if BKind = BPKG_CAL then
         if Peek_Kind (0) = TK_LPAREN then Skip_Balanced_Parens; end if;
         R0 := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R0);
         Buf_Put_Str (BUF_BODY, " = const.f64 0.0\n");
         Out_Reg := R0; Out_Ty := TID_F64;
         return;
      end if;

      for I in 0 .. 15 loop
         Arg_Toks (I) := -1; Arg_NOff (I) := 0; Arg_NLen (I) := 0;
      end loop;
      if Match (TK_LPAREN) then
         if Peek_Kind (0) /= TK_RPAREN then
            loop
               if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then
                  Arg_NOff (Nargs) := Toks (T_Pos).Off;
                  Arg_NLen (Nargs) := Toks (T_Pos).Len;
                  T_Pos := T_Pos + 2;
               end if;
               Arg_Toks (Nargs) := T_Pos;
               Depth := 0;
               while Peek_Kind (0) /= TK_EOF loop
                  if Peek_Kind (0) = TK_LPAREN then Depth := Depth + 1;
                  elsif Peek_Kind (0) = TK_RPAREN then
                     if Depth = 0 then exit; end if;
                     Depth := Depth - 1;
                  elsif Peek_Kind (0) = TK_COMMA and Depth = 0 then exit;
                  end if;
                  T_Pos := T_Pos + 1;
               end loop;
               Nargs := Nargs + 1;
               exit when not Match (TK_COMMA);
            end loop;
         end if;
         Expect (TK_RPAREN);
      end if;
      Saved_End := T_Pos;

      -- OPEN / CREATE (File, Mode, Name [, Form])
      if Pool_Eq_Str_CI (MOff, MLen, "open") or Pool_Eq_Str_CI (MOff, MLen, "create") then
         Ensure_File_IO;
         if Pool_Eq_Str_CI (MOff, MLen, "create") then Is_Create := 1; else Is_Create := 0; end if;
         if Nargs >= 3 then
            T_Pos := Arg_Toks (0); Emit_Lval (R0, T0);
            T_Pos := Arg_Toks (1); Emit_Expr (R1, T1); Emit_Coerce (R1, T1, TID_I32, CR);
            T_Pos := Arg_Toks (2); Emit_Expr (R2, T2);
            Sl_R := Emit_Alloca (TID_STR);
            Emit_Store (Sl_R, TID_STR, R2, T2);
            Buf_Put_Str (BUF_BODY, "    call @__ada_fio_open(");
            Buf_Put_Reg (BUF_BODY, R0);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, CR);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Sl_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Is_Create));
            Buf_Put_Str (BUF_BODY, ")\n");
         end if;
         T_Pos := Saved_End;
         return;
      end if;

      -- CLOSE (File)
      if Pool_Eq_Str_CI (MOff, MLen, "close") then
         Ensure_File_IO;
         if Nargs >= 1 then
            T_Pos := Arg_Toks (0); Emit_Lval (R0, T0);
            Buf_Put_Str (BUF_BODY, "    call @__ada_fio_close(");
            Buf_Put_Reg (BUF_BODY, R0);
            Buf_Put_Str (BUF_BODY, ")\n");
         end if;
         T_Pos := Saved_End;
         return;
      end if;

      -- IS_OPEN (File) -> Boolean
      if Pool_Eq_Str_CI (MOff, MLen, "is_open") then
         Ensure_File_IO;
         if Nargs >= 1 then
            T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
            Out_Reg := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Out_Reg);
            Buf_Put_Str (BUF_BODY, " = call @__ada_fio_is_open(");
            Buf_Put_Reg (BUF_BODY, R0);
            Buf_Put_Str (BUF_BODY, ")\n");
         else
            Out_Reg := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Out_Reg); Buf_Put_Str (BUF_BODY, " = const.i8 0\n");
         end if;
         Out_Ty := TID_BOOL; T_Pos := Saved_End; return;
      end if;

      -- END_OF_FILE (File) -> Boolean
      if Pool_Eq_Str_CI (MOff, MLen, "end_of_file") then
         Ensure_File_IO;
         if Nargs >= 1 then
            T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
            Out_Reg := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Out_Reg);
            Buf_Put_Str (BUF_BODY, " = call @__ada_fio_eof(");
            Buf_Put_Reg (BUF_BODY, R0);
            Buf_Put_Str (BUF_BODY, ")\n");
         else
            Out_Reg := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Out_Reg); Buf_Put_Str (BUF_BODY, " = const.i8 1\n");
         end if;
         Out_Ty := TID_BOOL; T_Pos := Saved_End; return;
      end if;

      -- END_OF_LINE (File) -> Boolean
      if Pool_Eq_Str_CI (MOff, MLen, "end_of_line") then
         Ensure_File_IO;
         if Nargs >= 1 then
            T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
            Out_Reg := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Out_Reg);
            Buf_Put_Str (BUF_BODY, " = call @__ada_fio_eol(");
            Buf_Put_Reg (BUF_BODY, R0);
            Buf_Put_Str (BUF_BODY, ")\n");
         else
            Out_Reg := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Out_Reg); Buf_Put_Str (BUF_BODY, " = const.i8 1\n");
         end if;
         Out_Ty := TID_BOOL; T_Pos := Saved_End; return;
      end if;

      -- SKIP_LINE (File [, Spacing])
      if Pool_Eq_Str_CI (MOff, MLen, "skip_line") then
         Ensure_File_IO;
         if Nargs >= 1 then
            T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
            if Types (T0).Kind = TYK_PTR then
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_skip_line(");
               Buf_Put_Reg (BUF_BODY, R0);
               Buf_Put_Str (BUF_BODY, ")\n");
            end if;
         end if;
         T_Pos := Saved_End; return;
      end if;

      -- NEW_LINE ([File [, Spacing]])
      if Pool_Eq_Str_CI (MOff, MLen, "new_line") then
         if Nargs >= 1 then
            T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
            if Types (T0).Kind = TYK_PTR then
               Ensure_File_IO;
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_char(");
               Buf_Put_Reg (BUF_BODY, R0);
               Buf_Put_Str (BUF_BODY, ", 10)\n");
               T_Pos := Saved_End; return;
            end if;
         end if;
         Ensure_Putchar;
         Buf_Put_Str (BUF_BODY, "    call @putchar(10)\n");
         T_Pos := Saved_End; return;
      end if;

      -- GET (File, Item) (Character or Integer/Subrange)
      if Pool_Eq_Str_CI (MOff, MLen, "get") then
         Ensure_File_IO;
         if Nargs >= 2 then
            T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
            T_Pos := Arg_Toks (1); Emit_Lval (R1, T1);
            if Types (T1).Kind = TYK_U8 then
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_get_char(");
               Buf_Put_Reg (BUF_BODY, R0);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, R1);
               Buf_Put_Str (BUF_BODY, ")\n");
            else
               Tmp_S := Emit_Alloca (TID_I32);
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_get_int(");
               Buf_Put_Reg (BUF_BODY, R0);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, Tmp_S);
               Buf_Put_Str (BUF_BODY, ")\n");
               Emit_Load (Tmp_S, TID_I32, R2);
               Emit_Store (R1, T1, R2, TID_I32);
            end if;
         end if;
         T_Pos := Saved_End; return;
      end if;

      -- GET_LINE (File, Item, Last)
      if Pool_Eq_Str_CI (MOff, MLen, "get_line") then
         Ensure_File_IO;
         if Nargs >= 3 then
            T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
            T_Pos := Arg_Toks (1); Emit_Lval (R1, T1);
            Sl_R  := Emit_Alloca (TID_STR);
            Emit_Store (Sl_R, TID_STR, R1, T1);
            T_Pos := Arg_Toks (2); Emit_Lval (R2, T2);
            Tmp_S := Emit_Alloca (TID_I32);
            Buf_Put_Str (BUF_BODY, "    call @__ada_fio_get_line(");
            Buf_Put_Reg (BUF_BODY, R0);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Sl_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Tmp_S);
            Buf_Put_Str (BUF_BODY, ")\n");
            Emit_Load (Tmp_S, TID_I32, R3);
            Emit_Store (R2, T2, R3, TID_I32);
         end if;
         T_Pos := Saved_End; return;
      end if;

      -- READ (File, Item [, From => Idx]) / WRITE (File, Item [, To => Idx]) (Direct_IO / Sequential_IO)
      if Pool_Eq_Str_CI (MOff, MLen, "read") or Pool_Eq_Str_CI (MOff, MLen, "write") then
         Ensure_File_IO;
         if Nargs >= 2 then
            T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
            T_Pos := Arg_Toks (1); Emit_Lval (R1, T1);
            Esz := Types (T1).Size;
            if Esz <= 0 then Esz := 4; end if;
            if Nargs >= 3 then
               T_Pos := Arg_Toks (2); Emit_Expr (R2, T2);
               Emit_Coerce (R2, T2, TID_I64, CR);
            else
               CR := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, CR); Buf_Put_Str (BUF_BODY, " = const.i64 0\n");
            end if;
            if Pool_Eq_Str_CI (MOff, MLen, "read") then
               Buf_Put_Str (BUF_BODY, "    call @__ada_dio_read(");
            else
               Buf_Put_Str (BUF_BODY, "    call @__ada_dio_write(");
            end if;
            Buf_Put_Reg (BUF_BODY, R0);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, R1);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Esz));
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, CR);
            Buf_Put_Str (BUF_BODY, ")\n");
         end if;
         T_Pos := Saved_End; return;
      end if;

      -- PUT / PUT_LINE ([File,] Item [, Width => W]) and Float_IO.Put (To => Buf, Item => Val, ...)
      if Pool_Eq_Str_CI (MOff, MLen, "put") or Pool_Eq_Str_CI (MOff, MLen, "put_line") then
         if Nargs = 0 then
            T_Pos := Saved_End; return;
         end if;
         -- Float_IO.Put (Buf, Val, Aft => ..., Exp => ...)
         if BKind = BPKG_FLTIO and Nargs >= 2 then
            Ensure_File_IO;
            T_Pos := Arg_Toks (0); Emit_Lval (R0, T0);
            Sl_R  := Emit_Alloca (TID_STR);
            Emit_Store (Sl_R, TID_STR, R0, T0);
            T_Pos := Arg_Toks (1); Emit_Expr (R1, T1);
            Emit_Coerce (R1, T1, TID_F64, CR);
            Buf_Put_Str (BUF_BODY, "    call @__ada_flt_put_str(");
            Buf_Put_Reg (BUF_BODY, Sl_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, CR);
            Buf_Put_Str (BUF_BODY, ")\n");
            T_Pos := Saved_End; return;
         end if;

         -- Check if arg 0 is FILE_TYPE (ptr)
         T_Pos := Arg_Toks (0); Emit_Expr (R0, T0);
         if Types (T0).Kind = TYK_PTR and Nargs >= 2 then
            Ensure_File_IO;
            F_R := R0;
            T_Pos := Arg_Toks (1); Emit_Expr (R1, T1);
            W_R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, W_R); Buf_Put_Str (BUF_BODY, " = const.i32 0\n");
            if Nargs >= 3 and (Arg_NLen (2) = 0 or Pool_Eq_Str_CI (Arg_NOff (2), Arg_NLen (2), "width")) then
               T_Pos := Arg_Toks (2); Emit_Expr (R2, T2); Emit_Coerce (R2, T2, TID_I32, W_R);
            end if;
            if Is_String_Type (T1) then
               Sl_R := Emit_Alloca (TID_STR);
               Emit_Store (Sl_R, TID_STR, R1, T1);
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_str(");
               Buf_Put_Reg (BUF_BODY, F_R);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, Sl_R);
               if Pool_Eq_Str_CI (MOff, MLen, "put_line") then Buf_Put_Str (BUF_BODY, ", 1)\n");
               else Buf_Put_Str (BUF_BODY, ", 0)\n"); end if;
            elsif Types (T1).Kind = TYK_U8 then
               Emit_Coerce (R1, T1, TID_I32, CR);
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_char(");
               Buf_Put_Reg (BUF_BODY, F_R);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, CR);
               Buf_Put_Str (BUF_BODY, ")\n");
            else
               Emit_Coerce (R1, T1, TID_I64, CR);
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_int(");
               Buf_Put_Reg (BUF_BODY, F_R);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, CR);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, W_R);
               Buf_Put_Str (BUF_BODY, ")\n");
            end if;
            T_Pos := Saved_End; return;
         end if;

         -- Stdout Put / Put_Line (arg 0 is Item!)
         Emit_Print_Val (R0, T0, (BKind = BPKG_TEXTIO and Types (T0).Kind = TYK_U8));
         if Pool_Eq_Str_CI (MOff, MLen, "put_line") then
            Ensure_Putchar;
            Buf_Put_Str (BUF_BODY, "    call @putchar(10)\n");
         end if;
         T_Pos := Saved_End; return;
      end if;

      -- Fallback for col / line / size / index / set_output / set_col
      if Pool_Eq_Str_CI (MOff, MLen, "col") or Pool_Eq_Str_CI (MOff, MLen, "line")
         or Pool_Eq_Str_CI (MOff, MLen, "size") or Pool_Eq_Str_CI (MOff, MLen, "index")
      then
         Out_Reg := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Out_Reg); Buf_Put_Str (BUF_BODY, " = const.i32 0\n");
         Out_Ty := TID_I32;
      end if;
      T_Pos := Saved_End;
   end Emit_Builtin_Pkg_Call;

   -- =========================================================================
   -- Overload Resolution & Function Calls
   -- =========================================================================

   function Types_Compat_Score (Arg_Ty : Integer; Param_Ty : Integer) return Integer is
      AK : Integer := Types (Arg_Ty).Kind;
      PK : Integer := Types (Param_Ty).Kind;
   begin
      if Arg_Ty = Param_Ty then
         return 100;
      end if;
      if AK = PK then
         if AK = TYK_UARRAY or AK = TYK_ARRAY then
            if Types (Arg_Ty).Elem_Ty = Types (Param_Ty).Elem_Ty then
               return 90;
            end if;
            return 10;
         end if;
         if AK = TYK_RECORD then
            return 0;
         end if;
         return 80;
      end if;
      if AK = TYK_ARRAY and PK = TYK_UARRAY then
         if Types (Arg_Ty).Elem_Ty = Types (Param_Ty).Elem_Ty then
            return 85;
         end if;
      end if;
      if AK = TYK_UARRAY and PK = TYK_ARRAY then
         if Types (Arg_Ty).Elem_Ty = Types (Param_Ty).Elem_Ty then
            return 85;
         end if;
      end if;
      if Is_Int_Like (Arg_Ty) and Is_Int_Like (Param_Ty) then
         if AK = TYK_ENUM or PK = TYK_ENUM then
            return 5;
         end if;
         return 50;
      end if;
      if Is_Float_Type (Arg_Ty) and Is_Float_Type (Param_Ty) then
         return 60;
      end if;
      return 0;
   end Types_Compat_Score;

   -- Find best matching overload for (Pkg_Filter, Name, Nargs, Arg_Tys, Arg_Names)
   function Resolve_Overload (Pkg_Filter : Integer; NOff : Integer; NLen : Integer;
                              Nargs : Integer;
                              Arg_Tys : array (0 .. 31) of Integer;
                              Arg_NOff : array (0 .. 31) of Integer;
                              Arg_NLen : array (0 .. 31) of Integer) return Integer is
      Best_Fid   : Integer := -1;
      Best_Score : Integer := -1;
      P_St, P_Cnt, Score, Slot : Integer := 0;
      Ok         : Boolean := True;
      Filled     : array (0 .. 31) of Boolean;
      K          : Integer := 0;
   begin
      for Fid in reverse 0 .. Func_Count - 1 loop
         if Pool_Eq_CI (Funcs (Fid).Name_Off, Funcs (Fid).Name_Len, NOff, NLen) then
            if (Pkg_Filter >= 0 and Funcs (Fid).Pkg_Id = Pkg_Filter)
               or (Pkg_Filter < 0 and (Funcs (Fid).Pkg_Id = Cur_Pkg or Funcs (Fid).Pkg_Id = 0 or Is_Pkg_Used (Funcs (Fid).Pkg_Id)))
            then
               P_St  := Funcs (Fid).Param_Start;
               P_Cnt := Funcs (Fid).Param_Count;
               if Nargs <= P_Cnt or Funcs (Fid).Is_Varargs then
                  Ok := True;
                  Score := 0;
                  for P in 0 .. P_Cnt - 1 loop
                     Filled (P) := False;
                  end loop;
                  for A in 0 .. Nargs - 1 loop
                     if Arg_NLen (A) > 0 then
                        Slot := -1;
                        for P in 0 .. P_Cnt - 1 loop
                           if Pool_Eq_CI (FParams (P_St + P).Name_Off, FParams (P_St + P).Name_Len,
                                          Arg_NOff (A), Arg_NLen (A))
                           then
                              Slot := P;
                              exit;
                           end if;
                        end loop;
                        if Slot < 0 then
                           Ok := False;
                           exit;
                        end if;
                     else
                        Slot := A;
                     end if;
                     if Slot < P_Cnt then
                        Filled (Slot) := True;
                        if Arg_Tys (A) >= 0 then
                           K := Types_Compat_Score (Arg_Tys (A), FParams (P_St + Slot).Ty_Id);
                           if K = 0 then
                              Ok := False;
                              exit;
                           end if;
                           Score := Score + K;
                        else
                           Score := Score + 10;
                        end if;
                     end if;
                  end loop;
                  if Ok then
                     for P in 0 .. P_Cnt - 1 loop
                        if not Filled (P) and FParams (P_St + P).Def_Tok < 0 then
                           Ok := False;
                           exit;
                        end if;
                     end loop;
                  end if;
                  if Ok then
                     if Funcs (Fid).Pkg_Id = Cur_Pkg then
                        Score := Score + 2;
                     end if;
                     if Funcs (Fid).Has_Body or Funcs (Fid).Is_Extern or Funcs (Fid).Special_Op > 0 then
                        Score := Score + 1;
                     end if;
                     if Want_Void_Call then
                        if Funcs (Fid).Ret_Ty = TID_VOID then
                           Score := Score + 50;
                        end if;
                     else
                        if Funcs (Fid).Ret_Ty /= TID_VOID then
                           Score := Score + 20;
                           if Cur_Target_Ty >= 0 and Cur_Target_Ty /= TID_VOID then
                              if Funcs (Fid).Ret_Ty = Cur_Target_Ty then
                                 Score := Score + 100;
                              elsif Types_Compat_Score (Funcs (Fid).Ret_Ty, Cur_Target_Ty) > 0 then
                                 Score := Score + 50;
                              end if;
                           end if;
                        end if;
                     end if;
                     if Score > Best_Score then
                        Best_Score := Score;
                        Best_Fid   := Fid;
                     end if;
                  end if;
               end if;
            end if;
         end if;
      end loop;
      return Best_Fid;
   end Resolve_Overload;

   -- Quick binary operator lookup for user-defined operator functions
   function Find_Unop_Func (Op_Str : String; LT : Integer) return Integer is
      Off : Integer := Pool_Add_Str (Op_Str);
      Len : Integer := Integer (Length (Op_Str));
      Best_Fid : Integer := -1;
      Best_Sc  : Integer := 0;
      P_St, Sc1 : Integer := 0;
   begin
      for Fid in reverse 0 .. Func_Count - 1 loop
         if Funcs (Fid).Param_Count = 1
            and Pool_Eq_CI (Funcs (Fid).Name_Off, Funcs (Fid).Name_Len, Off, Len)
            and (Funcs (Fid).Pkg_Id = Cur_Pkg or Funcs (Fid).Pkg_Id = 0 or Is_Pkg_Used (Funcs (Fid).Pkg_Id))
         then
            P_St := Funcs (Fid).Param_Start;
            Sc1  := Types_Compat_Score (LT, FParams (P_St).Ty_Id);
            if Sc1 > 0 then
               if Cur_Target_Ty >= 0 and Cur_Target_Ty /= TID_VOID then
                  if Funcs (Fid).Ret_Ty = Cur_Target_Ty then Sc1 := Sc1 + 100;
                  elsif Types_Compat_Score (Funcs (Fid).Ret_Ty, Cur_Target_Ty) > 0 then Sc1 := Sc1 + 50; end if;
               end if;
               if Sc1 > Best_Sc then
                  Best_Sc  := Sc1;
                  Best_Fid := Fid;
               end if;
            end if;
         end if;
      end loop;
      return Best_Fid;
   end Find_Unop_Func;

   function Find_Binop_Func (Op_Str : String; LT : Integer; RT : Integer) return Integer is
      Off : Integer := Pool_Add_Str (Op_Str);
      Len : Integer := Integer (Length (Op_Str));
      Best_Fid : Integer := -1;
      Best_Sc  : Integer := 0;
      P_St, Sc1, Sc2, Tot : Integer := 0;
   begin
      for Fid in reverse 0 .. Func_Count - 1 loop
         if Funcs (Fid).Param_Count = 2
            and Pool_Eq_CI (Funcs (Fid).Name_Off, Funcs (Fid).Name_Len, Off, Len)
            and (Funcs (Fid).Pkg_Id = Cur_Pkg or Funcs (Fid).Pkg_Id = 0 or Is_Pkg_Used (Funcs (Fid).Pkg_Id))
         then
            P_St := Funcs (Fid).Param_Start;
            Sc1  := Types_Compat_Score (LT, FParams (P_St).Ty_Id);
            Sc2  := Types_Compat_Score (RT, FParams (P_St + 1).Ty_Id);
            if Sc1 > 0 and Sc2 > 0 then
               Tot := Sc1 + Sc2;
               if Cur_Target_Ty >= 0 and Cur_Target_Ty /= TID_VOID then
                  if Funcs (Fid).Ret_Ty = Cur_Target_Ty then Tot := Tot + 100;
                  elsif Types_Compat_Score (Funcs (Fid).Ret_Ty, Cur_Target_Ty) > 0 then Tot := Tot + 50; end if;
               end if;
               if Tot > Best_Sc then
                  Best_Sc  := Tot;
                  Best_Fid := Fid;
               end if;
            end if;
         end if;
      end loop;
      return Best_Fid;
   end Find_Binop_Func;

   -- =========================================================================
   -- LValue & Postfix Selector Emission
   -- =========================================================================

   -- Emit address of an lvalue starting at current token (also supports slice detection!)
   procedure Emit_Lval_Ex (Out_Addr : out Integer; Out_Ty : out Integer; Out_Is_Slice : out Boolean) is
      Sid    : Integer := -1;
      Pid    : Integer := -1;
      NOff, NLen : Integer := 0;
      Addr_R : Integer := 0;
      Cur_Ty : Integer := TID_I32;
      Idx_R, Idx_T, Idx2_R, Idx2_T, Idx64, Idx2_64 : Integer := 0;
      Lo_R, Lo_T, Hi_R, Hi_T, Lo64, Hi64 : Integer := 0;
      Adj_R, Adj2_R, Mul_R, Sum_R, Elem_R, P_R : Integer := 0;
      SP, SF, SL, SLen, Sl_Slot : Integer := 0;
      F_Off, F_Len, F_Start, F_Cnt : Integer := 0;
      Found  : Boolean := False;
      Disp_A, Disp_Slot, Frm_P : Integer := 0;
      Saved  : Integer := 0;
      Is_Sl  : Boolean := False;
      Val_Is_Ptr : Boolean := False;
   begin
      Out_Is_Slice := False;
      if Peek_Kind (0) /= TK_IDENT then
         Fatal_Error ("expected lvalue identifier");
      end if;
      Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
      if Sid < 0 then
         Fatal_Ident_Error ("undefined identifier in lvalue", NOff, NLen);
      end if;

      -- Enclosing subprogram name qualification: `Subp_Name.Local_Var` (e.g. WALK_STM.H shadowing inner declare H!)
      if Sid >= 0 and Syms (Sid).Kind = SK_FUNC and Peek_Kind (0) = TK_DOT
         and Peek_Kind (1) = TK_IDENT
         and Lookup_Sym (Toks (T_Pos + 1).Off, Toks (T_Pos + 1).Len) >= 0
      then
         Saved := Syms (Sid).Func_Id;
         T_Pos := T_Pos + 1;
         NOff  := Toks (T_Pos).Off;
         NLen  := Toks (T_Pos).Len;
         T_Pos := T_Pos + 1;
         Sid   := -1;
         -- Search FORWARD so the enclosing subprogram's parameter/outer local wins over inner declare-block shadows!
         for I in 0 .. Sym_Count - 1 loop
            if Pool_Eq_CI (Syms (I).Name_Off, Syms (I).Name_Len, NOff, NLen) then
               if (Syms (I).Kind = SK_FRAME_VAR and Syms (I).Frame_Fid = Saved)
                  or Syms (I).Kind = SK_PARAM
               then
                  Sid := I;
                  exit;
               end if;
            end if;
         end loop;
         if Sid < 0 then
            for I in 0 .. Sym_Count - 1 loop
               if (Syms (I).Kind = SK_LOCAL or Syms (I).Kind = SK_FRAME_VAR)
                  and Pool_Eq_CI (Syms (I).Name_Off, Syms (I).Name_Len, NOff, NLen)
               then
                  Sid := I;
                  exit;
               end if;
            end loop;
         end if;
         if Sid < 0 then
            Sid := Lookup_Sym (NOff, NLen);
         end if;
      end if;

      Cur_Ty := Syms (Sid).Ty_Id;
      if Syms (Sid).Kind = SK_TYPE and Match (TK_LPAREN) then
         -- Ada view conversion as lvalue (e.g. SEQ_TYPE(DEFSET) passed to in-out parameter)
         Emit_Lval_Ex (Addr_R, Saved, Out_Is_Slice);
         Expect (TK_RPAREN);
      elsif Syms (Sid).Kind = SK_FUNC then
         Emit_Named_Call (Pid, NOff, NLen, Syms (Sid).Func_Id, Addr_R, Cur_Ty);
         Val_Is_Ptr := True;
      elsif Syms (Sid).Kind = SK_GLOBAL then
         Addr_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Addr_R);
         Buf_Put_Str (BUF_BODY, " = addr @");
         if Syms (Sid).Link_Len > 0 then
            Buf_Put_Pool (BUF_BODY, Syms (Sid).Link_Off, Syms (Sid).Link_Len);
         else
            Buf_Put_Str (BUF_BODY, "g_");
            Buf_Put_Pool (BUF_BODY, Syms (Sid).Name_Off, Syms (Sid).Name_Len);
         end if;
         Buf_Put_Str (BUF_BODY, "\n");
         if Syms (Sid).Is_DynArr then
            Out_Is_Slice := True;
         end if;
      elsif Syms (Sid).Kind = SK_GLOB_REN then
         P_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, P_R);
         Buf_Put_Str (BUF_BODY, " = addr @");
         Buf_Put_Pool (BUF_BODY, Syms (Sid).Link_Off, Syms (Sid).Link_Len);
         Buf_Put_Str (BUF_BODY, "\n");
         Emit_Load (P_R, TID_PTR, Addr_R);
      elsif Syms (Sid).Kind = SK_RENAME then
         -- Rename stores pointer to target in Reg_Id
         Emit_Load (Syms (Sid).Reg_Id, TID_PTR, Addr_R);
      elsif Syms (Sid).Kind = SK_FRAME_VAR then
         Ensure_Disp_Rt;
         Disp_A    := Fresh_Reg;
         Disp_Slot := Fresh_Reg;
         Frm_P     := Fresh_Reg;
         Addr_R    := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Disp_A);
         Buf_Put_Str (BUF_BODY, " = addr @__ada_disp\n    ");
         Buf_Put_Reg (BUF_BODY, Disp_Slot);
         Buf_Put_Str (BUF_BODY, " = elem_ptr ptr, ");
         Buf_Put_Reg (BUF_BODY, Disp_A);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Syms (Sid).Frame_Dep));
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, Frm_P);
         Buf_Put_Str (BUF_BODY, " = load.ptr ");
         Buf_Put_Reg (BUF_BODY, Disp_Slot);
         Buf_Put_Str (BUF_BODY, ", align 8\n    ");
         Buf_Put_Reg (BUF_BODY, Addr_R);
         Buf_Put_Str (BUF_BODY, " = field_ptr @__frame_");
         Buf_Put_Int (BUF_BODY, Long_Integer (Syms (Sid).Frame_Fid));
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Frm_P);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Syms (Sid).Reg_Id));
         Buf_Put_Str (BUF_BODY, "\n");
         if Syms (Sid).Is_Byref then
            Emit_Load (Addr_R, TID_PTR, P_R);
            Addr_R := P_R;
         end if;
      else
         Addr_R := Syms (Sid).Reg_Id;
         if Syms (Sid).Is_DynArr then
            Out_Is_Slice := True;
         end if;
      end if;

      -- Postfix selectors: .field, .all, (idx), (idx1, idx2), (lo .. hi), [idx]
      loop
         if Peek_Kind (0) = TK_DOT then
            T_Pos := T_Pos + 1;
            if Match (TK_ALL) then
               if not Val_Is_Ptr then
                  Emit_Load (Addr_R, Cur_Ty, P_R);
                  Addr_R := P_R;
               end if;
               Val_Is_Ptr := False;
               if Types (Cur_Ty).Kind = TYK_PTR then
                  Cur_Ty := Types (Cur_Ty).Elem_Ty;
               end if;
               Out_Is_Slice := False;
            else
               F_Off := Toks (T_Pos).Off;
               F_Len := Toks (T_Pos).Len;
               Expect (TK_IDENT);
               if Types (Cur_Ty).Kind = TYK_PTR then
                  if not Val_Is_Ptr then
                     Emit_Load (Addr_R, Cur_Ty, P_R);
                     Addr_R := P_R;
                  end if;
                  Cur_Ty := Types (Cur_Ty).Elem_Ty;
               end if;
               Val_Is_Ptr := False;
               F_Start := Types (Cur_Ty).Field_Start;
               F_Cnt   := Types (Cur_Ty).Field_Count;
               Found   := False;
               for I in 0 .. F_Cnt - 1 loop
                  if Pool_Eq_CI (Fields (F_Start + I).Name_Off, Fields (F_Start + I).Name_Len, F_Off, F_Len) then
                     Elem_R := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, Elem_R);
                     Buf_Put_Str (BUF_BODY, " = field_ptr ");
                     Emit_Pir_Full_Type (BUF_BODY, Cur_Ty);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Reg (BUF_BODY, Addr_R);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_Start + I).Idx));
                     Buf_Put_Str (BUF_BODY, "\n");
                     Addr_R := Elem_R;
                     Cur_Ty := Fields (F_Start + I).Ty_Id;
                     Out_Is_Slice := (Fields (F_Start + I).Disc_Field >= 0);
                     Found  := True;
                     exit;
                  end if;
               end loop;
               if not Found then
                  Fatal_Ident_Error ("unknown record field", F_Off, F_Len);
               end if;
            end if;

         elsif Peek_Kind (0) = TK_LPAREN or Peek_Kind (0) = TK_LBRACK then
            -- Auto-deref access-to-array
            if Types (Cur_Ty).Kind = TYK_PTR and Types (Cur_Ty).Elem_Ty > 0 then
               if Types (Types (Cur_Ty).Elem_Ty).Kind = TYK_ARRAY or Types (Types (Cur_Ty).Elem_Ty).Kind = TYK_UARRAY then
                  Emit_Load (Addr_R, Cur_Ty, P_R);
                  Addr_R := P_R;
                  Cur_Ty := Types (Cur_Ty).Elem_Ty;
               end if;
            end if;

            if Peek_Kind (0) = TK_LBRACK then
               T_Pos := T_Pos + 1;
               Emit_Expr (Idx_R, Idx_T);
               Expect (TK_RBRACK);
               Is_Sl := False;
            else
               T_Pos := T_Pos + 1;
               Saved := T_Pos;
               Emit_Expr (Idx_R, Idx_T);
               if Match (TK_DOTDOT) then
                  -- Slice: A (Lo .. Hi)
                  Lo_R := Idx_R; Lo_T := Idx_T;
                  Emit_Expr (Hi_R, Hi_T);
                  Expect (TK_RPAREN);
                  Emit_Coerce (Lo_R, Lo_T, TID_I64, Lo64);
                  Emit_Coerce (Hi_R, Hi_T, TID_I64, Hi64);
                  Emit_Array_Parts (Addr_R, Cur_Ty, SP, SF, SL, SLen);
                  Adj_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Adj_R);
                  Buf_Put_Str (BUF_BODY, " = sub.i64 ");
                  Buf_Put_Reg (BUF_BODY, Lo64);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, SF);
                  Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Elem_Ptr_Reg (Types (Cur_Ty).Elem_Ty, SP, Adj_R, Elem_R);
                  Sl_Slot := Emit_Alloca (TID_STR);
                  Emit_Make_Slice (Sl_Slot, Elem_R, Lo64, Hi64);
                  Addr_R := Sl_Slot;
                  if Types (Cur_Ty).Kind = TYK_ARRAY then
                     -- Convert type to unconstrained array of same element
                     if Types (Types (Cur_Ty).Elem_Ty).Kind = TYK_U8 then
                        Cur_Ty := TID_STR;
                     else
                        F_Cnt := Add_Type (TYK_UARRAY, 0, 0, 24, 8);
                        Types (F_Cnt).Elem_Ty := Types (Cur_Ty).Elem_Ty;
                        Cur_Ty := F_Cnt;
                     end if;
                  end if;
                  Out_Is_Slice := True;
                  Is_Sl := True;
               elsif Match (TK_COMMA) then
                  -- 2D array index: M (R, C)
                  Emit_Expr (Idx2_R, Idx2_T);
                  Expect (TK_RPAREN);
                  Emit_Coerce (Idx_R, Idx_T, TID_I64, Idx64);
                  Emit_Coerce (Idx2_R, Idx2_T, TID_I64, Idx2_64);
                  Adj_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Adj_R);
                  Buf_Put_Str (BUF_BODY, " = sub.i64 ");
                  Buf_Put_Reg (BUF_BODY, Idx64);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Int (BUF_BODY, Long_Integer (Types (Cur_Ty).Arr_Lo));
                  Buf_Put_Str (BUF_BODY, "\n");
                  Mul_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Mul_R);
                  Buf_Put_Str (BUF_BODY, " = mul.i64 ");
                  Buf_Put_Reg (BUF_BODY, Adj_R);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Int (BUF_BODY, Long_Integer (Types (Cur_Ty).Arr_Len2));
                  Buf_Put_Str (BUF_BODY, "\n");
                  Adj2_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Adj2_R);
                  Buf_Put_Str (BUF_BODY, " = sub.i64 ");
                  Buf_Put_Reg (BUF_BODY, Idx2_64);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Int (BUF_BODY, Long_Integer (Types (Cur_Ty).Arr_Lo2));
                  Buf_Put_Str (BUF_BODY, "\n");
                  Sum_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Sum_R);
                  Buf_Put_Str (BUF_BODY, " = add.i64 ");
                  Buf_Put_Reg (BUF_BODY, Mul_R);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Adj2_R);
                  Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Elem_Ptr_Reg (Types (Cur_Ty).Elem_Ty, Addr_R, Sum_R, Elem_R);
                  Addr_R := Elem_R;
                  Cur_Ty := Types (Cur_Ty).Elem_Ty;
                  Out_Is_Slice := False;
                  Is_Sl := True;
               else
                  Expect (TK_RPAREN);
                  Is_Sl := False;
               end if;
            end if;

            if not Is_Sl then
               Emit_Coerce (Idx_R, Idx_T, TID_I64, Idx64);
               if Types (Cur_Ty).Kind = TYK_ARRAY then
                  if Types (Cur_Ty).Arr_Lo /= 0 then
                     Adj_R := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, Adj_R);
                     Buf_Put_Str (BUF_BODY, " = sub.i64 ");
                     Buf_Put_Reg (BUF_BODY, Idx64);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Types (Cur_Ty).Arr_Lo));
                     Buf_Put_Str (BUF_BODY, "\n");
                     Idx64 := Adj_R;
                  end if;
                  Emit_Elem_Ptr_Reg (Types (Cur_Ty).Elem_Ty, Addr_R, Idx64, Elem_R);
                  Addr_R := Elem_R;
                  Cur_Ty := Types (Cur_Ty).Elem_Ty;
                  Out_Is_Slice := False;
               elsif Types (Cur_Ty).Kind = TYK_UARRAY then
                  Emit_Unpack_Slice (Addr_R, SP, SF, SL);
                  Adj_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Adj_R);
                  Buf_Put_Str (BUF_BODY, " = sub.i64 ");
                  Buf_Put_Reg (BUF_BODY, Idx64);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, SF);
                  Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Elem_Ptr_Reg (Types (Cur_Ty).Elem_Ty, SP, Adj_R, Elem_R);
                  Addr_R := Elem_R;
                  Cur_Ty := Types (Cur_Ty).Elem_Ty;
                  Out_Is_Slice := False;
               elsif Types (Cur_Ty).Kind = TYK_PTR then
                  Emit_Load (Addr_R, Cur_Ty, P_R);
                  Elem_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Elem_R);
                  Buf_Put_Str (BUF_BODY, " = elem_ptr i8, ");
                  Buf_Put_Reg (BUF_BODY, P_R);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Idx64);
                  Buf_Put_Str (BUF_BODY, "\n");
                  Addr_R := Elem_R;
                  Cur_Ty := TID_U8;
                  Out_Is_Slice := False;
               end if;
            end if;
         else
            exit;
         end if;
      end loop;

      Out_Addr := Addr_R;
      Out_Ty   := Cur_Ty;
   end Emit_Lval_Ex;

   procedure Emit_Lval (Out_Addr : out Integer; Out_Ty : out Integer) is
      Ign : Boolean := False;
   begin
      Emit_Lval_Ex (Out_Addr, Out_Ty, Ign);
   end Emit_Lval;

   -- =========================================================================
   -- Aggregate Emission (Record & Array Positional/Named/Range/Others)
   -- =========================================================================

   procedure Emit_Aggregate (Tgt_Ty : Integer; Out_Reg : out Integer) is
      Slot    : Integer := Emit_Alloca (Tgt_Ty);
      K       : Integer := Types (Tgt_Ty).Kind;
      Pos_Idx : Integer := 0;
      F_St    : Integer := Types (Tgt_Ty).Field_Start;
      F_Cnt   : Integer := Types (Tgt_Ty).Field_Count;
      NOff, NLen, FIdx, FTy, FPtr, VR, VT : Integer := 0;
      Lo_V, Hi_V : Long_Integer := 0;
      Saved_Tgt  : Integer := Cur_Target_Ty;
      Is_Named   : Boolean := False;
      J, D       : Integer := 0;
      Elem_T     : Integer := Types (Tgt_Ty).Elem_Ty;
      Arr_Lo     : Integer := Types (Tgt_Ty).Arr_Lo;
      Arr_Len    : Integer := Types (Tgt_Ty).Arr_Len;
      U_Vals     : array (0 .. 31) of Integer;
      U_Tys      : array (0 .. 31) of Integer;
      U_Cnt      : Integer := 0;
      Esz, Buf_P, F_R, L_R : Integer := 0;
      D_LoR, D_LoT, D_HiR, D_HiT, D_Lo64, D_Hi64, D_Sub, D_Len, D_N, D_Idx, D_Cmp, D_Cur, D_Nxt : Integer := 0;
      B_H, B_B, B_E : Integer := 0;
   begin
      -- Unconstrained array / String aggregate: e.g. (1 => NL), ('a', 'b'), or dynamic (1 .. N => Val)
      if K = TYK_UARRAY then
         Ensure_Calloc;
         Expect (TK_LPAREN);
         Lo_V := 1;
         if Peek_Kind (0) /= TK_RPAREN then
            loop
               if Match (TK_OTHERS) then
                  Expect (TK_ARROW);
                  Cur_Target_Ty := Elem_T;
                  Emit_Expr (VR, VT);
                  Cur_Target_Ty := Saved_Tgt;
                  if U_Cnt = 0 then
                     U_Vals (0) := VR; U_Tys (0) := VT; U_Cnt := 1;
                  end if;
               else
                  Is_Named := False;
                  J := T_Pos; D := 0;
                  while J < Tok_Count loop
                     if Toks (J).Kind = TK_LPAREN then D := D + 1;
                     elsif Toks (J).Kind = TK_RPAREN then
                        if D = 0 then exit; end if;
                        D := D - 1;
                     elsif Toks (J).Kind = TK_COMMA and D = 0 then exit;
                     elsif Toks (J).Kind = TK_ARROW and D = 0 then Is_Named := True; exit;
                     end if;
                     J := J + 1;
                  end loop;
                  if Is_Named then
                     Emit_Expr (D_LoR, D_LoT);
                     if Match (TK_DOTDOT) then
                        Emit_Expr (D_HiR, D_HiT);
                     else
                        D_HiR := D_LoR; D_HiT := D_LoT;
                     end if;
                     Expect (TK_ARROW);
                     Cur_Target_Ty := Elem_T;
                     Emit_Expr (VR, VT);
                     Cur_Target_Ty := Saved_Tgt;
                     if U_Cnt = 0 and Peek_Kind (0) = TK_RPAREN then
                        Expect (TK_RPAREN);
                        Emit_Coerce (D_LoR, D_LoT, TID_I64, D_Lo64);
                        Emit_Coerce (D_HiR, D_HiT, TID_I64, D_Hi64);
                        Esz := Types (Elem_T).Size;
                        if Esz <= 0 then Esz := 1; end if;
                        D_Sub := Fresh_Reg; D_Len := Fresh_Reg; D_N := Fresh_Reg; Buf_P := Fresh_Reg;
                        Buf_Put_Str (BUF_BODY, "    ");
                        Buf_Put_Reg (BUF_BODY, D_Sub); Buf_Put_Str (BUF_BODY, " = sub.i64 ");
                        Buf_Put_Reg (BUF_BODY, D_Hi64); Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, D_Lo64);
                        Buf_Put_Str (BUF_BODY, "\n    ");
                        Buf_Put_Reg (BUF_BODY, D_Len); Buf_Put_Str (BUF_BODY, " = add.i64 ");
                        Buf_Put_Reg (BUF_BODY, D_Sub); Buf_Put_Str (BUF_BODY, ", 1\n    ");
                        D_Cmp := Fresh_Reg; D_Cur := Fresh_Reg;
                        Buf_Put_Reg (BUF_BODY, D_Cmp); Buf_Put_Str (BUF_BODY, " = cmp_lt_s.i64 ");
                        Buf_Put_Reg (BUF_BODY, D_Len); Buf_Put_Str (BUF_BODY, ", 0\n    ");
                        Buf_Put_Reg (BUF_BODY, D_Cur); Buf_Put_Str (BUF_BODY, " = select.i64 ");
                        Buf_Put_Reg (BUF_BODY, D_Cmp); Buf_Put_Str (BUF_BODY, ", 0, "); Buf_Put_Reg (BUF_BODY, D_Len);
                        Buf_Put_Str (BUF_BODY, "\n    ");
                        Buf_Put_Reg (BUF_BODY, D_N); Buf_Put_Str (BUF_BODY, " = add.i64 ");
                        Buf_Put_Reg (BUF_BODY, D_Cur); Buf_Put_Str (BUF_BODY, ", 1\n    ");
                        Buf_Put_Reg (BUF_BODY, Buf_P); Buf_Put_Str (BUF_BODY, " = call @calloc(");
                        Buf_Put_Reg (BUF_BODY, D_N); Buf_Put_Str (BUF_BODY, ", ");
                        Buf_Put_Int (BUF_BODY, Long_Integer (Esz)); Buf_Put_Str (BUF_BODY, ")\n");
                        D_Idx := Emit_Alloca (TID_I64);
                        Buf_Put_Str (BUF_BODY, "    store.i64 0, "); Buf_Put_Reg (BUF_BODY, D_Idx); Buf_Put_Str (BUF_BODY, ", align 8\n");
                        B_H := Fresh_Blk; B_B := Fresh_Blk; B_E := Fresh_Blk;
                        Buf_Put_Str (BUF_BODY, "    jmp "); Buf_Put_Lbl (BUF_BODY, B_H); Buf_Put_Str (BUF_BODY, "\n");
                        Emit_Label (B_H);
                        Emit_Load (D_Idx, TID_I64, F_R);
                        L_R := Fresh_Reg;
                        Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, L_R); Buf_Put_Str (BUF_BODY, " = cmp_lt_s.i64 ");
                        Buf_Put_Reg (BUF_BODY, F_R); Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, D_Cur);
                        Buf_Put_Str (BUF_BODY, "\n    br "); Buf_Put_Reg (BUF_BODY, L_R); Buf_Put_Str (BUF_BODY, ", ");
                        Buf_Put_Lbl (BUF_BODY, B_B); Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Lbl (BUF_BODY, B_E); Buf_Put_Str (BUF_BODY, "\n");
                        Emit_Label (B_B);
                        Emit_Elem_Ptr_Reg (Elem_T, Buf_P, F_R, FPtr);
                        Emit_Store (FPtr, Elem_T, VR, VT);
                        D_Nxt := Fresh_Reg;
                        Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, D_Nxt); Buf_Put_Str (BUF_BODY, " = add.i64 ");
                        Buf_Put_Reg (BUF_BODY, F_R); Buf_Put_Str (BUF_BODY, ", 1\n    store.i64 ");
                        Buf_Put_Reg (BUF_BODY, D_Nxt); Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, D_Idx);
                        Buf_Put_Str (BUF_BODY, ", align 8\n    jmp "); Buf_Put_Lbl (BUF_BODY, B_H); Buf_Put_Str (BUF_BODY, "\n");
                        Emit_Label (B_E);
                        Emit_Make_Slice (Slot, Buf_P, D_Lo64, D_Hi64);
                        Out_Reg := Slot;
                        return;
                     end if;
                     if U_Cnt < 32 then
                        U_Vals (U_Cnt) := VR; U_Tys (U_Cnt) := VT; U_Cnt := U_Cnt + 1;
                     end if;
                  else
                     Cur_Target_Ty := Elem_T;
                     Emit_Expr (VR, VT);
                     Cur_Target_Ty := Saved_Tgt;
                     if U_Cnt < 32 then
                        U_Vals (U_Cnt) := VR; U_Tys (U_Cnt) := VT; U_Cnt := U_Cnt + 1;
                     end if;
                  end if;
               end if;
               exit when not Match (TK_COMMA);
            end loop;
         end if;
         Expect (TK_RPAREN);
         Esz := Types (Elem_T).Size;
         if Esz <= 0 then Esz := 1; end if;
         Buf_P := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Buf_P);
         Buf_Put_Str (BUF_BODY, " = call @calloc(");
         Buf_Put_Int (BUF_BODY, Long_Integer (U_Cnt + 1));
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Esz));
         Buf_Put_Str (BUF_BODY, ")\n");
         for I in 0 .. U_Cnt - 1 loop
            Emit_Elem_Ptr_Const (Elem_T, Buf_P, Long_Integer (I), FPtr);
            Emit_Store (FPtr, Elem_T, U_Vals (I), U_Tys (I));
         end loop;
         F_R := Fresh_Reg; L_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, F_R);
         Buf_Put_Str (BUF_BODY, " = const.i64 1\n    ");
         Buf_Put_Reg (BUF_BODY, L_R);
         Buf_Put_Str (BUF_BODY, " = const.i64 ");
         Buf_Put_Int (BUF_BODY, Long_Integer (U_Cnt));
         Buf_Put_Str (BUF_BODY, "\n");
         Emit_Make_Slice (Slot, Buf_P, F_R, L_R);
         Out_Reg := Slot;
         return;
      end if;

      Emit_Zero_Init (Slot, Tgt_Ty);
      Expect (TK_LPAREN);

      if K = TYK_RECORD then
         Pos_Idx := 0;
         if Peek_Kind (0) /= TK_RPAREN then
            loop
               if Match (TK_OTHERS) then
                  Expect (TK_ARROW);
                  Emit_Expr (VR, VT);
               elsif Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then
                  NOff := Toks (T_Pos).Off;
                  NLen := Toks (T_Pos).Len;
                  T_Pos := T_Pos + 2;
                  FIdx := -1;
                  for I in 0 .. F_Cnt - 1 loop
                     if Pool_Eq_CI (Fields (F_St + I).Name_Off, Fields (F_St + I).Name_Len, NOff, NLen) then
                        FIdx := I;
                        exit;
                     end if;
                  end loop;
                  if FIdx >= 0 then
                     FTy := Fields (F_St + FIdx).Ty_Id;
                     Cur_Target_Ty := FTy;
                     Emit_Expr (VR, VT);
                     Cur_Target_Ty := Saved_Tgt;
                     FPtr := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, FPtr);
                     Buf_Put_Str (BUF_BODY, " = field_ptr ");
                     Emit_Pir_Full_Type (BUF_BODY, Tgt_Ty);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Reg (BUF_BODY, Slot);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_St + FIdx).Idx));
                     Buf_Put_Str (BUF_BODY, "\n");
                     Emit_Store (FPtr, FTy, VR, VT);
                  else
                     Emit_Expr (VR, VT);
                  end if;
               else
                  if Pos_Idx < F_Cnt then
                     FTy := Fields (F_St + Pos_Idx).Ty_Id;
                     Cur_Target_Ty := FTy;
                     Emit_Expr (VR, VT);
                     Cur_Target_Ty := Saved_Tgt;
                     FPtr := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, FPtr);
                     Buf_Put_Str (BUF_BODY, " = field_ptr ");
                     Emit_Pir_Full_Type (BUF_BODY, Tgt_Ty);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Reg (BUF_BODY, Slot);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_St + Pos_Idx).Idx));
                     Buf_Put_Str (BUF_BODY, "\n");
                     Emit_Store (FPtr, FTy, VR, VT);
                  else
                     Emit_Expr (VR, VT);
                  end if;
                  Pos_Idx := Pos_Idx + 1;
               end if;
               exit when not Match (TK_COMMA);
            end loop;
         end if;
         Expect (TK_RPAREN);
         Out_Reg := Slot;
         return;
      end if;

      -- Array aggregate
      if K = TYK_ARRAY then
         Pos_Idx := 0;
         if Peek_Kind (0) /= TK_RPAREN then
            loop
               if Match (TK_OTHERS) then
                  Expect (TK_ARROW);
                  Cur_Target_Ty := Elem_T;
                  Emit_Expr (VR, VT);
                  Cur_Target_Ty := Saved_Tgt;
                  -- Fill all remaining slots from Pos_Idx .. Arr_Len - 1
                  for I in Pos_Idx .. Arr_Len - 1 loop
                     Emit_Elem_Ptr_Const (Elem_T, Slot, Long_Integer (I), FPtr);
                     Emit_Store (FPtr, Elem_T, VR, VT);
                  end loop;
               else
                  -- Check if choice => expr
                  Is_Named := False;
                  J := T_Pos; D := 0;
                  while J < Tok_Count loop
                     if Toks (J).Kind = TK_LPAREN then D := D + 1;
                     elsif Toks (J).Kind = TK_RPAREN then
                        if D = 0 then exit; end if;
                        D := D - 1;
                     elsif Toks (J).Kind = TK_COMMA and D = 0 then exit;
                     elsif Toks (J).Kind = TK_ARROW and D = 0 then Is_Named := True; exit;
                     end if;
                     J := J + 1;
                  end loop;

                  if Is_Named then
                     Lo_V := Eval_Const_Expr;
                     Hi_V := Lo_V;
                     if Match (TK_DOTDOT) then
                        Hi_V := Eval_Const_Expr;
                     end if;
                     Expect (TK_ARROW);
                     Cur_Target_Ty := Elem_T;
                     Emit_Expr (VR, VT);
                     Cur_Target_Ty := Saved_Tgt;
                     for I in Integer (Lo_V) .. Integer (Hi_V) loop
                        FIdx := I - Arr_Lo;
                        if FIdx >= 0 and FIdx < Arr_Len then
                           Emit_Elem_Ptr_Const (Elem_T, Slot, Long_Integer (FIdx), FPtr);
                           Emit_Store (FPtr, Elem_T, VR, VT);
                        end if;
                     end loop;
                  else
                     Cur_Target_Ty := Elem_T;
                     Emit_Expr (VR, VT);
                     Cur_Target_Ty := Saved_Tgt;
                     if Pos_Idx < Arr_Len then
                        Emit_Elem_Ptr_Const (Elem_T, Slot, Long_Integer (Pos_Idx), FPtr);
                        Emit_Store (FPtr, Elem_T, VR, VT);
                     end if;
                     Pos_Idx := Pos_Idx + 1;
                  end if;
               end if;
               exit when not Match (TK_COMMA);
            end loop;
         end if;
         Expect (TK_RPAREN);
         Out_Reg := Slot;
         return;
      end if;

      Skip_Balanced_Parens;
      Out_Reg := Slot;
   end Emit_Aggregate;

   -- =========================================================================
   -- Function Call Emission (with Named/Default Params, Overloading & Sret)
   -- =========================================================================

   procedure Emit_Agg_Cmp (Op : Integer; LR : Integer; LT : Integer; RR : Integer; RT : Integer;
                           Out_Reg : out Integer);

   procedure Emit_Extern_Ada_Decl (Fid : Integer) is
      P_Start : Integer := Funcs (Fid).Param_Start;
      P_Cnt   : Integer := Funcs (Fid).Param_Count;
      Ret_T   : Integer := Funcs (Fid).Ret_Ty;
      Is_Sret : Boolean := Is_Agg_Type (Ret_T);
      Arg_Off : Integer := 0;
   begin
      if Funcs (Fid).Emitted then
         return;
      end if;
      Funcs (Fid).Emitted := True;
      Buf_Put_Str (BUF_EXT, ".proc extern @");
      Buf_Put_Pool (BUF_EXT, Funcs (Fid).Link_Off, Funcs (Fid).Link_Len);
      Buf_Put_Str (BUF_EXT, " (");
      if Is_Sret then
         Buf_Put_Str (BUF_EXT, "%p0: ptr");
         Arg_Off := 1;
      end if;
      for I in 0 .. P_Cnt - 1 loop
         if I > 0 or Is_Sret then
            Buf_Put_Str (BUF_EXT, ", ");
         end if;
         Buf_Put_Str (BUF_EXT, "%p");
         Buf_Put_Int (BUF_EXT, Long_Integer (I + Arg_Off));
         Buf_Put_Str (BUF_EXT, ": ");
         if FParams (P_Start + I).Is_Byref or Is_Agg_Type (FParams (P_Start + I).Ty_Id) then
            Buf_Put_Str (BUF_EXT, "ptr");
         else
            Emit_Pir_Scalar_Type (BUF_EXT, FParams (P_Start + I).Ty_Id);
         end if;
      end loop;
      Buf_Put_Str (BUF_EXT, ") : ");
      if Is_Sret then
         Buf_Put_Str (BUF_EXT, "void");
      else
         Emit_Pir_Scalar_Type (BUF_EXT, Ret_T);
      end if;
      Buf_Put_Str (BUF_EXT, ", cc \"internal\"\n");
   end Emit_Extern_Ada_Decl;

   procedure Emit_Func_Call_By_Id (Fid : Integer;
                                   Arg_Regs : array (0 .. 31) of Integer;
                                   Arg_Tys  : array (0 .. 31) of Integer;
                                   Arg_NOff : array (0 .. 31) of Integer;
                                   Arg_NLen : array (0 .. 31) of Integer;
                                   Nargs    : Integer;
                                   Out_Reg  : out Integer;
                                   Out_Ty   : out Integer) is
      Final_Regs : array (0 .. 31) of Integer;
      Filled     : array (0 .. 31) of Boolean;
      P_St       : Integer := Funcs (Fid).Param_Start;
      P_Cnt      : Integer := Funcs (Fid).Param_Count;
      Ret_T      : Integer := Funcs (Fid).Ret_Ty;
      Slot, Res_R, CR, Tmp_S, Saved_Pos, Saved_Tgt : Integer := 0;
      DR, DT, P0, F0, L0, N_Final : Integer := 0;
      Is_Sret    : Boolean := Is_Agg_Type (Ret_T) and not Funcs (Fid).Is_Extern;
   begin
      -- Special builtin ops (Unchecked_Conversion, Unchecked_Deallocation, Generic =, /=, <)
      if Funcs (Fid).Special_Op = SOP_UNCONV then
         Tmp_S := Emit_Alloca (TID_I64);
         Emit_Store (Tmp_S, Funcs (Fid).Op_Src_Ty, Arg_Regs (0), Arg_Tys (0));
         Emit_Load (Tmp_S, Funcs (Fid).Op_Dst_Ty, Out_Reg);
         Out_Ty := Funcs (Fid).Op_Dst_Ty;
         return;
      elsif Funcs (Fid).Special_Op = SOP_UNDEALL then
         Ensure_Free;
         Emit_Load (Arg_Regs (0), TID_PTR, P0);
         Buf_Put_Str (BUF_BODY, "    call @free(");
         Buf_Put_Reg (BUF_BODY, P0);
         Buf_Put_Str (BUF_BODY, ")\n    store.ptr null, ");
         Buf_Put_Reg (BUF_BODY, Arg_Regs (0));
         Buf_Put_Str (BUF_BODY, ", align 8\n");
         Out_Reg := 0;
         Out_Ty  := TID_VOID;
         return;
      elsif Funcs (Fid).Special_Op >= SOP_OP_EQ and Funcs (Fid).Special_Op <= SOP_OP_GE then
         -- Generic formal operator fallback (=, /=, <, <=, >, >=)
         if Is_Agg_Type (Arg_Tys (0)) or Is_Agg_Type (Arg_Tys (1)) then
            case Funcs (Fid).Special_Op is
               when SOP_OP_EQ => Emit_Agg_Cmp (TK_EQ, Arg_Regs (0), Arg_Tys (0), Arg_Regs (1), Arg_Tys (1), Out_Reg);
               when SOP_OP_NE => Emit_Agg_Cmp (TK_NE, Arg_Regs (0), Arg_Tys (0), Arg_Regs (1), Arg_Tys (1), Out_Reg);
               when SOP_OP_LT => Emit_Agg_Cmp (TK_LT, Arg_Regs (0), Arg_Tys (0), Arg_Regs (1), Arg_Tys (1), Out_Reg);
               when SOP_OP_LE => Emit_Agg_Cmp (TK_LE, Arg_Regs (0), Arg_Tys (0), Arg_Regs (1), Arg_Tys (1), Out_Reg);
               when SOP_OP_GT => Emit_Agg_Cmp (TK_GT, Arg_Regs (0), Arg_Tys (0), Arg_Regs (1), Arg_Tys (1), Out_Reg);
               when others    => Emit_Agg_Cmp (TK_GE, Arg_Regs (0), Arg_Tys (0), Arg_Regs (1), Arg_Tys (1), Out_Reg);
            end case;
            Out_Ty := TID_BOOL;
            return;
         end if;
         CR := Common_Num_Ty (Arg_Tys (0), Arg_Tys (1));
         Emit_Coerce (Arg_Regs (0), Arg_Tys (0), CR, P0);
         Emit_Coerce (Arg_Regs (1), Arg_Tys (1), CR, F0);
         Res_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Res_R);
         case Funcs (Fid).Special_Op is
            when SOP_OP_EQ => Buf_Put_Str (BUF_BODY, " = cmp_eq.");
            when SOP_OP_NE => Buf_Put_Str (BUF_BODY, " = cmp_ne.");
            when SOP_OP_LT => Buf_Put_Str (BUF_BODY, " = cmp_lt_s.");
            when SOP_OP_LE => Buf_Put_Str (BUF_BODY, " = cmp_le_s.");
            when SOP_OP_GT => Buf_Put_Str (BUF_BODY, " = cmp_gt_s.");
            when others    => Buf_Put_Str (BUF_BODY, " = cmp_ge_s.");
         end case;
         Emit_Pir_Scalar_Type (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, P0);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, F0);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := Res_R;
         Out_Ty  := TID_BOOL;
         return;
      end if;

      for I in 0 .. 31 loop
         Filled (I)     := False;
         Final_Regs (I) := 0;
      end loop;

      -- Place provided arguments into formal parameter slots
      for A in 0 .. Nargs - 1 loop
         if Arg_NLen (A) > 0 then
            Slot := -1;
            for P in 0 .. P_Cnt - 1 loop
               if Pool_Eq_CI (FParams (P_St + P).Name_Off, FParams (P_St + P).Name_Len,
                              Arg_NOff (A), Arg_NLen (A))
               then
                  Slot := P;
                  exit;
               end if;
            end loop;
            if Slot < 0 then Slot := A; end if;
         else
            Slot := A;
         end if;

         if Slot < P_Cnt then
            Filled (Slot) := True;
            if FParams (P_St + Slot).Is_Byref then
               Final_Regs (Slot) := Arg_Regs (A);
            elsif Funcs (Fid).Is_Extern and Types (FParams (P_St + Slot).Ty_Id).Kind = TYK_UARRAY then
               -- Pass raw C data pointer to extern C function
               Emit_Unpack_Slice (Arg_Regs (A), P0, F0, L0);
               Final_Regs (Slot) := P0;
            elsif Is_Agg_Type (FParams (P_St + Slot).Ty_Id) then
               Tmp_S := Emit_Alloca (FParams (P_St + Slot).Ty_Id);
               Emit_Store (Tmp_S, FParams (P_St + Slot).Ty_Id, Arg_Regs (A), Arg_Tys (A));
               Final_Regs (Slot) := Tmp_S;
            else
               Emit_Coerce (Arg_Regs (A), Arg_Tys (A), FParams (P_St + Slot).Ty_Id, CR);
               Final_Regs (Slot) := CR;
            end if;
         else
            Final_Regs (Slot) := Arg_Regs (A);
         end if;
      end loop;

      -- Fill omitted parameters from default expressions
      for P in 0 .. P_Cnt - 1 loop
         if not Filled (P) and FParams (P_St + P).Def_Tok >= 0 then
            Saved_Pos := T_Pos;
            Saved_Tgt := Cur_Target_Ty;
            T_Pos     := FParams (P_St + P).Def_Tok;
            Cur_Target_Ty := FParams (P_St + P).Ty_Id;
            Emit_Expr (DR, DT);
            T_Pos     := Saved_Pos;
            Cur_Target_Ty := Saved_Tgt;
            if Is_Agg_Type (FParams (P_St + P).Ty_Id) then
               Tmp_S := Emit_Alloca (FParams (P_St + P).Ty_Id);
               Emit_Store (Tmp_S, FParams (P_St + P).Ty_Id, DR, DT);
               Final_Regs (P) := Tmp_S;
            else
               Emit_Coerce (DR, DT, FParams (P_St + P).Ty_Id, CR);
               Final_Regs (P) := CR;
            end if;
         end if;
      end loop;

      N_Final := P_Cnt;
      if Nargs > N_Final then
         N_Final := Nargs;
      end if;

      -- Ensure body-less external Ada functions get an extern func declaration in PIR
      if not Funcs (Fid).Has_Body and not Funcs (Fid).Is_Extern and Funcs (Fid).Special_Op = SOP_NONE then
         Emit_Extern_Ada_Decl (Fid);
      end if;

      if Is_Sret then
         Res_R := Emit_Alloca (Ret_T);
         Buf_Put_Str (BUF_BODY, "    call @");
         Buf_Put_Pool (BUF_BODY, Funcs (Fid).Link_Off, Funcs (Fid).Link_Len);
         Buf_Put_Str (BUF_BODY, "(");
         Buf_Put_Reg (BUF_BODY, Res_R);
         for I in 0 .. N_Final - 1 loop
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Final_Regs (I));
         end loop;
         Buf_Put_Str (BUF_BODY, ")\n");
         Out_Reg := Res_R;
         Out_Ty  := Ret_T;
         return;
      end if;

      if Ret_T /= TID_VOID then
         Res_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Res_R);
         Buf_Put_Str (BUF_BODY, " = call @");
      else
         Buf_Put_Str (BUF_BODY, "    call @");
      end if;
      Buf_Put_Pool (BUF_BODY, Funcs (Fid).Link_Off, Funcs (Fid).Link_Len);
      Buf_Put_Str (BUF_BODY, "(");
      for I in 0 .. N_Final - 1 loop
         if I > 0 then
            Buf_Put_Str (BUF_BODY, ", ");
         end if;
         Buf_Put_Reg (BUF_BODY, Final_Regs (I));
      end loop;
      Buf_Put_Str (BUF_BODY, ")\n");
      Out_Reg := Res_R;
      Out_Ty  := Ret_T;
   end Emit_Func_Call_By_Id;

   -- Parse call arguments, resolve overload, and emit call
   procedure Emit_Named_Call (Pkg_Filter : Integer; NOff : Integer; NLen : Integer;
                              Default_Fid : Integer; Out_Reg : out Integer; Out_Ty : out Integer) is
      Arg_Toks : array (0 .. 31) of Integer;
      Arg_NOff : array (0 .. 31) of Integer;
      Arg_NLen : array (0 .. 31) of Integer;
      Arg_Regs : array (0 .. 31) of Integer;
      Arg_Tys  : array (0 .. 31) of Integer;
      Nargs    : Integer := 0;
      Fid      : Integer := Default_Fid;
      P_St, P_Cnt, Slot, Depth, Saved_End, Saved_Tgt : Integer := 0;
      Is_Ref   : Boolean := False;
      My_Want_Void : Boolean := Want_Void_Call;
      Cand_Cnt : Integer := 0;
      Pkg_Filter_Use : Integer := Pkg_Filter;
      NOff_Use : Integer := NOff;
      NLen_Use : Integer := NLen;
   begin
      Want_Void_Call := False;
      for I in 0 .. 31 loop
         Arg_NOff (I) := 0;
         Arg_NLen (I) := 0;
         Arg_Regs (I) := 0;
         Arg_Tys  (I) := -1;
      end loop;

      -- If Default_Fid is an alias (renaming or generic formal subprogram), search its real target overload set!
      if Default_Fid >= 0 and Funcs (Default_Fid).Special_Op = SOP_NONE
         and not Pool_Eq_CI (Funcs (Default_Fid).Name_Off, Funcs (Default_Fid).Name_Len, NOff, NLen)
      then
         Pkg_Filter_Use := Funcs (Default_Fid).Pkg_Id;
         NOff_Use := Funcs (Default_Fid).Name_Off;
         NLen_Use := Funcs (Default_Fid).Name_Len;
      else
         Pkg_Filter_Use := Pkg_Filter;
         NOff_Use := NOff;
         NLen_Use := NLen;
      end if;

      -- Count overloads with this name to see if we need multi-overload disambiguation
      for F in 0 .. Func_Count - 1 loop
         if Pool_Eq_CI (Funcs (F).Name_Off, Funcs (F).Name_Len, NOff_Use, NLen_Use) then
            if (Pkg_Filter_Use >= 0 and Funcs (F).Pkg_Id = Pkg_Filter_Use)
               or (Pkg_Filter_Use < 0 and (Funcs (F).Pkg_Id = Cur_Pkg or Funcs (F).Pkg_Id = 0 or Is_Pkg_Used (Funcs (F).Pkg_Id)))
            then
               Cand_Cnt := Cand_Cnt + 1;
            end if;
         end if;
      end loop;

      if Match (TK_LPAREN) then
         if Peek_Kind (0) /= TK_RPAREN then
            -- First scan argument start tokens & named param names
            loop
               if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then
                  Arg_NOff (Nargs) := Toks (T_Pos).Off;
                  Arg_NLen (Nargs) := Toks (T_Pos).Len;
                  T_Pos := T_Pos + 2;
               end if;
               Arg_Toks (Nargs) := T_Pos;
               Depth := 0;
               while Peek_Kind (0) /= TK_EOF loop
                  if Peek_Kind (0) = TK_LPAREN then Depth := Depth + 1;
                  elsif Peek_Kind (0) = TK_RPAREN then
                     if Depth = 0 then exit; end if;
                     Depth := Depth - 1;
                  elsif Peek_Kind (0) = TK_COMMA and Depth = 0 then
                     exit;
                  end if;
                  T_Pos := T_Pos + 1;
               end loop;
               Nargs := Nargs + 1;
               exit when not Match (TK_COMMA);
            end loop;
         end if;
         Expect (TK_RPAREN);
      end if;
      Saved_End := T_Pos;

      -- Preliminary resolve by arity & param names (handles 1-overload & arity-distinct cases cleanly)
      Fid := Resolve_Overload (Pkg_Filter_Use, NOff_Use, NLen_Use, Nargs, Arg_Tys, Arg_NOff, Arg_NLen);
      if Fid < 0 then
         Fid := Default_Fid;
      end if;

      -- Evaluate each argument
      Saved_Tgt := Cur_Target_Ty;
      for A in 0 .. Nargs - 1 loop
         T_Pos := Arg_Toks (A);
         -- Determine if this parameter is byref in matched Fid
         Is_Ref := False;
         Cur_Target_Ty := -1;
         if Fid >= 0 then
            P_St  := Funcs (Fid).Param_Start;
            P_Cnt := Funcs (Fid).Param_Count;
            if Arg_NLen (A) > 0 then
               Slot := -1;
               for P in 0 .. P_Cnt - 1 loop
                  if Pool_Eq_CI (FParams (P_St + P).Name_Off, FParams (P_St + P).Name_Len,
                                 Arg_NOff (A), Arg_NLen (A))
                  then
                     Slot := P;
                     exit;
                  end if;
               end loop;
            else
               Slot := A;
            end if;
            if Slot >= 0 and Slot < P_Cnt then
               Is_Ref := FParams (P_St + Slot).Is_Byref;
               Cur_Target_Ty := FParams (P_St + Slot).Ty_Id;
            end if;
         end if;

         if Is_Ref then
            Emit_Lval (Arg_Regs (A), Arg_Tys (A));
         else
            Emit_Expr (Arg_Regs (A), Arg_Tys (A));
         end if;
      end loop;
      Cur_Target_Ty := Saved_Tgt;
      T_Pos := Saved_End;

      -- Helper to handle fallback PUT/PUT_LINE/NEW_LINE (including file-target Arg 0!)
      -- Check if name is builtin Text_IO / Direct_IO op when no type-compatible user overload exists
      if Fid < 0 and (Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put")
                      or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line")
                      or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line"))
      then
         if Nargs >= 1 and Types (Arg_Tys (0)).Kind = TYK_PTR then
            Ensure_File_IO;
            if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_char(");
               Buf_Put_Reg (BUF_BODY, Arg_Regs (0));
               Buf_Put_Str (BUF_BODY, ", 10)\n");
            elsif Nargs >= 2 then
               if Is_String_Type (Arg_Tys (1)) then
                  Slot := Emit_Alloca (TID_STR);
                  Emit_Store (Slot, TID_STR, Arg_Regs (1), Arg_Tys (1));
                  Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_str(");
                  Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Slot);
                  if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line") then Buf_Put_Str (BUF_BODY, ", 1)\n");
                  else Buf_Put_Str (BUF_BODY, ", 0)\n"); end if;
               elsif Types (Arg_Tys (1)).Kind = TYK_U8 then
                  Emit_Coerce (Arg_Regs (1), Arg_Tys (1), TID_I32, Slot);
                  Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_char(");
                  Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Slot); Buf_Put_Str (BUF_BODY, ")\n");
               else
                  Emit_Coerce (Arg_Regs (1), Arg_Tys (1), TID_I64, Slot);
                  if Nargs >= 3 then Emit_Coerce (Arg_Regs (2), Arg_Tys (2), TID_I32, P_St);
                  else
                     P_St := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, P_St); Buf_Put_Str (BUF_BODY, " = const.i32 0\n");
                  end if;
                  Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_int(");
                  Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Slot); Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, P_St); Buf_Put_Str (BUF_BODY, ")\n");
               end if;
            end if;
            Out_Reg := 0; Out_Ty := TID_VOID;
            return;
         end if;
         if Nargs >= 1 and not Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
            Emit_Print_Val (Arg_Regs (0), Arg_Tys (0), Types (Arg_Tys (0)).Kind = TYK_U8);
         end if;
         if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line") or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
            Ensure_Putchar;
            Buf_Put_Str (BUF_BODY, "    call @putchar(10)\n");
         end if;
         Out_Reg := 0; Out_Ty := TID_VOID;
         return;
      end if;

      -- Re-resolve with actual argument types when overloaded!
      if Cand_Cnt > 1 then
         Want_Void_Call := My_Want_Void;
         Fid := Resolve_Overload (Pkg_Filter_Use, NOff_Use, NLen_Use, Nargs, Arg_Tys, Arg_NOff, Arg_NLen);
         Want_Void_Call := False;
         if Fid < 0 then
            if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put")
               or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line")
               or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line")
            then
               if Nargs >= 1 and Types (Arg_Tys (0)).Kind = TYK_PTR then
                  Ensure_File_IO;
                  if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
                     Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_char(");
                     Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", 10)\n");
                  elsif Nargs >= 2 then
                     if Is_String_Type (Arg_Tys (1)) then
                        Slot := Emit_Alloca (TID_STR);
                        Emit_Store (Slot, TID_STR, Arg_Regs (1), Arg_Tys (1));
                        Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_str(");
                        Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                        Buf_Put_Reg (BUF_BODY, Slot);
                        if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line") then Buf_Put_Str (BUF_BODY, ", 1)\n");
                        else Buf_Put_Str (BUF_BODY, ", 0)\n"); end if;
                     elsif Types (Arg_Tys (1)).Kind = TYK_U8 then
                        Emit_Coerce (Arg_Regs (1), Arg_Tys (1), TID_I32, Slot);
                        Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_char(");
                        Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                        Buf_Put_Reg (BUF_BODY, Slot); Buf_Put_Str (BUF_BODY, ")\n");
                     else
                        Emit_Coerce (Arg_Regs (1), Arg_Tys (1), TID_I64, Slot);
                        if Nargs >= 3 then Emit_Coerce (Arg_Regs (2), Arg_Tys (2), TID_I32, P_St);
                        else
                           P_St := Fresh_Reg;
                           Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, P_St); Buf_Put_Str (BUF_BODY, " = const.i32 0\n");
                        end if;
                        Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_int(");
                        Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                        Buf_Put_Reg (BUF_BODY, Slot); Buf_Put_Str (BUF_BODY, ", ");
                        Buf_Put_Reg (BUF_BODY, P_St); Buf_Put_Str (BUF_BODY, ")\n");
                     end if;
                  end if;
                  Out_Reg := 0; Out_Ty := TID_VOID;
                  return;
               end if;
               if Nargs >= 1 and not Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
                  Emit_Print_Val (Arg_Regs (0), Arg_Tys (0), Types (Arg_Tys (0)).Kind = TYK_U8);
               end if;
               if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line") or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
                  Ensure_Putchar;
                  Buf_Put_Str (BUF_BODY, "    call @putchar(10)\n");
               end if;
               Out_Reg := 0; Out_Ty := TID_VOID;
               return;
            end if;
            Fid := Default_Fid;
         end if;
      end if;

      -- Guard against local GET(FILE, out BYTE) intercepting TEXT_IO.GET(FILE, CHARACTER/INTEGER/SHORT)
      if Fid >= 0 and Nargs >= 2 and Pool_Eq_Str_CI (NOff_Use, NLen_Use, "get")
         and Types (Arg_Tys (0)).Kind = TYK_PTR
         and (Funcs (Fid).Param_Count < 2 or FParams (Funcs (Fid).Param_Start + 1).Ty_Id /= Arg_Tys (1))
      then
         Ensure_File_IO;
         if Arg_Tys (1) = TID_U8 then
            Buf_Put_Str (BUF_BODY, "    call @__ada_fio_get_char(");
            Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Arg_Regs (1)); Buf_Put_Str (BUF_BODY, ")\n");
         else
            Slot := Emit_Alloca (TID_I32);
            Buf_Put_Str (BUF_BODY, "    call @__ada_fio_get_int(");
            Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Slot); Buf_Put_Str (BUF_BODY, ")\n");
            Emit_Load (Slot, TID_I32, P_St);
            Emit_Store (Arg_Regs (1), Arg_Tys (1), P_St, TID_I32);
         end if;
         Out_Reg := 0; Out_Ty := TID_VOID;
         return;
      end if;

      -- Guard against passing FILE_TYPE or non-agg or wrong arity to USERPK PUT/PUT_LINE/NEW_LINE when Text_IO is in scope
      if Fid >= 0 and Nargs >= 1
         and (Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put") or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line")
              or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line"))
         and (Nargs > Funcs (Fid).Param_Count or Types_Compat_Score (Arg_Tys (0), FParams (Funcs (Fid).Param_Start).Ty_Id) = 0)
      then
         if Types (Arg_Tys (0)).Kind = TYK_PTR then
            Ensure_File_IO;
            if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
               Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_char(");
               Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", 10)\n");
            elsif Nargs >= 2 then
               if Is_String_Type (Arg_Tys (1)) then
                  Slot := Emit_Alloca (TID_STR);
                  Emit_Store (Slot, TID_STR, Arg_Regs (1), Arg_Tys (1));
                  Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_str(");
                  Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Slot);
                  if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line") then Buf_Put_Str (BUF_BODY, ", 1)\n");
                  else Buf_Put_Str (BUF_BODY, ", 0)\n"); end if;
               elsif Types (Arg_Tys (1)).Kind = TYK_U8 then
                  Emit_Coerce (Arg_Regs (1), Arg_Tys (1), TID_I32, Slot);
                  Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_char(");
                  Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Slot); Buf_Put_Str (BUF_BODY, ")\n");
               else
                  Emit_Coerce (Arg_Regs (1), Arg_Tys (1), TID_I64, Slot);
                  if Nargs >= 3 then Emit_Coerce (Arg_Regs (2), Arg_Tys (2), TID_I32, P_St);
                  else
                     P_St := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, P_St); Buf_Put_Str (BUF_BODY, " = const.i32 0\n");
                  end if;
                  Buf_Put_Str (BUF_BODY, "    call @__ada_fio_put_int(");
                  Buf_Put_Reg (BUF_BODY, Arg_Regs (0)); Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Slot); Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, P_St); Buf_Put_Str (BUF_BODY, ")\n");
               end if;
            end if;
            Out_Reg := 0; Out_Ty := TID_VOID;
            return;
         end if;
         if not Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
            Emit_Print_Val (Arg_Regs (0), Arg_Tys (0), Types (Arg_Tys (0)).Kind = TYK_U8);
         end if;
         if Pool_Eq_Str_CI (NOff_Use, NLen_Use, "put_line") or Pool_Eq_Str_CI (NOff_Use, NLen_Use, "new_line") then
            Ensure_Putchar;
            Buf_Put_Str (BUF_BODY, "    call @putchar(10)\n");
         end if;
         Out_Reg := 0; Out_Ty := TID_VOID;
         return;
      end if;

      if Fid < 0 then
         Fatal_Error ("cannot resolve subprogram call");
      end if;

      Emit_Func_Call_By_Id (Fid, Arg_Regs, Arg_Tys, Arg_NOff, Arg_NLen, Nargs, Out_Reg, Out_Ty);
   end Emit_Named_Call;

   -- =========================================================================
   -- Attribute Emission ('First, 'Last, 'Length, 'Pos, 'Val, 'Succ, 'Pred, 'Image, 'Value, 'Address, 'Size)
   -- =========================================================================

   procedure Emit_Type_Attr (Ty : Integer; Out_Reg : out Integer; Out_Ty : out Integer) is
      AOff : Integer := Toks (T_Pos).Off;
      ALen : Integer := Toks (T_Pos).Len;
      AR, ATy, BR, BTy, CR, R, Buf_S, Fmt_Id, Fmt_R, N_R, Z_R, F_R, L_R, Sl : Integer := 0;
      Is_Neg, B1, B2 : Integer := 0;
   begin
      Expect (TK_IDENT);
      if Pool_Eq_Str_CI (AOff, ALen, "first") then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.");
         if Types (Ty).Kind = TYK_ARRAY then
            Buf_Put_Str (BUF_BODY, "i32 ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Lo));
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := TID_I32;
         else
            Emit_Pir_Scalar_Type (BUF_BODY, Ty);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Int (BUF_BODY, Types (Ty).Range_Lo);
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := Ty;
         end if;
      elsif Pool_Eq_Str_CI (AOff, ALen, "last") then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.");
         if Types (Ty).Kind = TYK_ARRAY then
            Buf_Put_Str (BUF_BODY, "i32 ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Lo + Types (Ty).Arr_Len - 1));
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := TID_I32;
         else
            Emit_Pir_Scalar_Type (BUF_BODY, Ty);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Int (BUF_BODY, Types (Ty).Range_Hi);
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := Ty;
         end if;
      elsif Pool_Eq_Str_CI (AOff, ALen, "length") then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.i32 ");
         if Types (Ty).Kind = TYK_ARRAY then
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Len));
         else
            Buf_Put_Int (BUF_BODY, Types (Ty).Range_Hi - Types (Ty).Range_Lo + 1);
         end if;
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R; Out_Ty := TID_I32;
      elsif Pool_Eq_Str_CI (AOff, ALen, "size") then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.i32 ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Size * 8));
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R; Out_Ty := TID_I32;
      elsif Pool_Eq_Str_CI (AOff, ALen, "pos") then
         Expect (TK_LPAREN);
         Emit_Expr (AR, ATy);
         Expect (TK_RPAREN);
         Emit_Coerce (AR, ATy, TID_I32, CR);
         Out_Reg := CR; Out_Ty := TID_I32;
      elsif Pool_Eq_Str_CI (AOff, ALen, "val") then
         Expect (TK_LPAREN);
         Emit_Expr (AR, ATy);
         Expect (TK_RPAREN);
         Emit_Coerce (AR, ATy, Ty, CR);
         Out_Reg := CR; Out_Ty := Ty;
      elsif Pool_Eq_Str_CI (AOff, ALen, "succ") then
         Expect (TK_LPAREN);
         Emit_Expr (AR, ATy);
         Expect (TK_RPAREN);
         Emit_Coerce (AR, ATy, Ty, CR);
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = add.");
         Emit_Pir_Scalar_Type (BUF_BODY, Ty);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, ", 1\n");
         Out_Reg := R; Out_Ty := Ty;
      elsif Pool_Eq_Str_CI (AOff, ALen, "pred") then
         Expect (TK_LPAREN);
         Emit_Expr (AR, ATy);
         Expect (TK_RPAREN);
         Emit_Coerce (AR, ATy, Ty, CR);
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = sub.");
         Emit_Pir_Scalar_Type (BUF_BODY, Ty);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, ", 1\n");
         Out_Reg := R; Out_Ty := Ty;
      elsif Pool_Eq_Str_CI (AOff, ALen, "min") or Pool_Eq_Str_CI (AOff, ALen, "max") then
         Expect (TK_LPAREN);
         Emit_Expr (AR, ATy);
         Expect (TK_COMMA);
         Emit_Expr (BR, BTy);
         Expect (TK_RPAREN);
         CR := Common_Num_Ty (ATy, BTy);
         Emit_Coerce (AR, ATy, CR, B1);
         Emit_Coerce (BR, BTy, CR, B2);
         Is_Neg := Fresh_Reg;
         R      := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Is_Neg);
         if Pool_Eq_Str_CI (AOff, ALen, "min") then
            Buf_Put_Str (BUF_BODY, " = cmp_lt_s.");
         else
            Buf_Put_Str (BUF_BODY, " = cmp_gt_s.");
         end if;
         Emit_Pir_Scalar_Type (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, B1);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, B2);
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = select.");
         Emit_Pir_Scalar_Type (BUF_BODY, CR);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, Is_Neg);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, B1);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, B2);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R; Out_Ty := CR;
      elsif Pool_Eq_Str_CI (AOff, ALen, "image") then
         Expect (TK_LPAREN);
         Emit_Expr (AR, ATy);
         Expect (TK_RPAREN);
         if Types (Ty).Kind = TYK_BOOL then
            Emit_Coerce (AR, ATy, TID_BOOL, CR);
            Fmt_Id := Intern_Const_Str ("TRUE");
            Is_Neg := Intern_Const_Str ("FALSE");
            Fmt_R := Fresh_Reg; N_R := Fresh_Reg; Buf_S := Fresh_Reg; L_R := Fresh_Reg; F_R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Fmt_R); Buf_Put_Str (BUF_BODY, " = addr @__str_");
            Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id)); Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, N_R); Buf_Put_Str (BUF_BODY, " = addr @__str_");
            Buf_Put_Int (BUF_BODY, Long_Integer (Is_Neg)); Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, Buf_S); Buf_Put_Str (BUF_BODY, " = select.ptr ");
            Buf_Put_Reg (BUF_BODY, CR); Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, Fmt_R);
            Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, N_R); Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, L_R); Buf_Put_Str (BUF_BODY, " = select.i64 ");
            Buf_Put_Reg (BUF_BODY, CR); Buf_Put_Str (BUF_BODY, ", 4, 5\n    ");
            Buf_Put_Reg (BUF_BODY, F_R); Buf_Put_Str (BUF_BODY, " = const.i64 1\n");
            Sl := Emit_Alloca (TID_STR);
            Emit_Make_Slice (Sl, Buf_S, F_R, L_R);
            Out_Reg := Sl; Out_Ty := TID_STR;
         elsif Types (Ty).Kind = TYK_ENUM and Types (Ty).Enum_Count > 0 then
            Sl := Emit_Alloca (TID_STR);
            Emit_Coerce (AR, ATy, TID_I64, CR);
            B1 := Fresh_Blk; -- Def_B
            B2 := Fresh_Blk; -- End_B
            Z_R := Next_Blk; -- base block id for enum arms
            Next_Blk := Next_Blk + Types (Ty).Enum_Count;
            Buf_Put_Str (BUF_BODY, "    switch.i64 ");
            Buf_Put_Reg (BUF_BODY, CR);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Lbl (BUF_BODY, B1);
            Buf_Put_Str (BUF_BODY, "\n");
            for I in 0 .. Types (Ty).Enum_Count - 1 loop
               if Types (Ty).Enum_Start + I < Sym_Count
                  and Syms (Types (Ty).Enum_Start + I).Kind = SK_CONST
                  and Syms (Types (Ty).Enum_Start + I).Ty_Id = Ty
               then
                  Buf_Put_Str (BUF_BODY, "        .case ");
                  Buf_Put_Int (BUF_BODY, Syms (Types (Ty).Enum_Start + I).Const_Val);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Lbl (BUF_BODY, Z_R + I);
                  Buf_Put_Str (BUF_BODY, "\n");
               end if;
            end loop;
            Buf_Put_Str (BUF_BODY, "    .endswitch\n");
            for I in 0 .. Types (Ty).Enum_Count - 1 loop
               if Types (Ty).Enum_Start + I < Sym_Count
                  and Syms (Types (Ty).Enum_Start + I).Kind = SK_CONST
                  and Syms (Types (Ty).Enum_Start + I).Ty_Id = Ty
               then
                  Emit_Label (Z_R + I);
                  Fmt_Id := Intern_Upper_Str (Syms (Types (Ty).Enum_Start + I).Name_Off,
                                              Syms (Types (Ty).Enum_Start + I).Name_Len);
                  Buf_S := Fresh_Reg; F_R := Fresh_Reg; L_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Buf_S);
                  Buf_Put_Str (BUF_BODY, " = addr @__str_"); Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
                  Buf_Put_Str (BUF_BODY, "\n    "); Buf_Put_Reg (BUF_BODY, F_R);
                  Buf_Put_Str (BUF_BODY, " = const.i64 1\n    "); Buf_Put_Reg (BUF_BODY, L_R);
                  Buf_Put_Str (BUF_BODY, " = const.i64 ");
                  Buf_Put_Int (BUF_BODY, Long_Integer (Syms (Types (Ty).Enum_Start + I).Name_Len));
                  Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Make_Slice (Sl, Buf_S, F_R, L_R);
                  Buf_Put_Str (BUF_BODY, "    jmp "); Buf_Put_Lbl (BUF_BODY, B2); Buf_Put_Str (BUF_BODY, "\n");
               end if;
            end loop;
            Emit_Label (B1);
            Fmt_Id := Intern_Const_Str ("");
            Buf_S := Fresh_Reg; F_R := Fresh_Reg; L_R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Buf_S);
            Buf_Put_Str (BUF_BODY, " = addr @__str_"); Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
            Buf_Put_Str (BUF_BODY, "\n    "); Buf_Put_Reg (BUF_BODY, F_R);
            Buf_Put_Str (BUF_BODY, " = const.i64 1\n    "); Buf_Put_Reg (BUF_BODY, L_R);
            Buf_Put_Str (BUF_BODY, " = const.i64 0\n");
            Emit_Make_Slice (Sl, Buf_S, F_R, L_R);
            Buf_Put_Str (BUF_BODY, "    jmp "); Buf_Put_Lbl (BUF_BODY, B2); Buf_Put_Str (BUF_BODY, "\n");
            Emit_Label (B2);
            Out_Reg := Sl; Out_Ty := TID_STR;
         else
            Ensure_Malloc;
            Ensure_Snprintf;
            Buf_S := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Buf_S);
            Buf_Put_Str (BUF_BODY, " = call @malloc(32)\n");
            if Types (Ty).Kind = TYK_I64 or Types (Ty).Kind = TYK_U64 or Types (Ty).Kind = TYK_U32 then
               Emit_Coerce (AR, ATy, TID_I64, CR);
               Fmt_Id := Intern_Const_Str ("% lld");
            else
               Emit_Coerce (AR, ATy, TID_I32, CR);
               Fmt_Id := Intern_Const_Str ("% d");
            end if;
            Fmt_R := Fresh_Reg;
            N_R   := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Fmt_R);
            Buf_Put_Str (BUF_BODY, " = addr @__str_");
            Buf_Put_Int (BUF_BODY, Long_Integer (Fmt_Id));
            Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, N_R);
            Buf_Put_Str (BUF_BODY, " = call @snprintf(");
            Buf_Put_Reg (BUF_BODY, Buf_S);
            Buf_Put_Str (BUF_BODY, ", 32, ");
            Buf_Put_Reg (BUF_BODY, Fmt_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, CR);
            Buf_Put_Str (BUF_BODY, ")\n");
            Emit_Coerce (N_R, TID_I32, TID_I64, L_R);
            F_R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, F_R);
            Buf_Put_Str (BUF_BODY, " = const.i64 1\n");
            Sl := Emit_Alloca (TID_STR);
            Emit_Make_Slice (Sl, Buf_S, F_R, L_R);
            Out_Reg := Sl; Out_Ty := TID_STR;
         end if;
      elsif Pool_Eq_Str_CI (AOff, ALen, "value") then
         Expect (TK_LPAREN);
         Emit_Expr (AR, ATy);
         Expect (TK_RPAREN);
         Ensure_Strtol;
         Emit_Array_Parts (AR, ATy, Buf_S, F_R, L_R, N_R);
         Z_R := Fresh_Reg;
         R   := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Z_R);
         Buf_Put_Str (BUF_BODY, " = const.ptr null\n    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = call @strtol(");
         Buf_Put_Reg (BUF_BODY, Buf_S);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Z_R);
         Buf_Put_Str (BUF_BODY, ", 10)\n");
         Emit_Coerce (R, TID_I64, Ty, CR);
         Out_Reg := CR; Out_Ty := Ty;
      else
         if Peek_Kind (0) = TK_LPAREN then
            Skip_Balanced_Parens;
         end if;
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.i32 0\n");
         Out_Reg := R; Out_Ty := TID_I32;
      end if;
   end Emit_Type_Attr;

   procedure Emit_Obj_Attr (Addr_R : Integer; Ty : Integer; Out_Reg : out Integer; Out_Ty : out Integer) is
      AOff : Integer := Toks (T_Pos).Off;
      ALen : Integer := Toks (T_Pos).Len;
      SP, SF, SL, SLen, R : Integer := 0;
      Dim : Long_Integer := 1;
   begin
      Expect (TK_IDENT);
      if Match (TK_LPAREN) then
         Dim := Eval_Const_Expr;
         Expect (TK_RPAREN);
      end if;
      if Pool_Eq_Str_CI (AOff, ALen, "address") then
         Out_Reg := Addr_R;
         Out_Ty  := TID_PTR;
      elsif Pool_Eq_Str_CI (AOff, ALen, "first") then
         if Types (Ty).Kind = TYK_ARRAY and Dim = 2 then
            R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.i32 ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Lo2));
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := TID_I32;
         elsif Types (Ty).Kind = TYK_ARRAY or Types (Ty).Kind = TYK_UARRAY then
            Emit_Array_Parts (Addr_R, Ty, SP, SF, SL, SLen);
            Emit_Coerce (SF, TID_I64, TID_I32, R);
            Out_Reg := R; Out_Ty := TID_I32;
         else
            R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.i32 ");
            Buf_Put_Int (BUF_BODY, Types (Ty).Range_Lo);
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := TID_I32;
         end if;
      elsif Pool_Eq_Str_CI (AOff, ALen, "last") then
         if Types (Ty).Kind = TYK_ARRAY and Dim = 2 then
            R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.i32 ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Lo2 + Types (Ty).Arr_Len2 - 1));
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := TID_I32;
         elsif Types (Ty).Kind = TYK_ARRAY or Types (Ty).Kind = TYK_UARRAY then
            Emit_Array_Parts (Addr_R, Ty, SP, SF, SL, SLen);
            Emit_Coerce (SL, TID_I64, TID_I32, R);
            Out_Reg := R; Out_Ty := TID_I32;
         else
            R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.i32 ");
            Buf_Put_Int (BUF_BODY, Types (Ty).Range_Hi);
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := TID_I32;
         end if;
      elsif Pool_Eq_Str_CI (AOff, ALen, "length") then
         if Types (Ty).Kind = TYK_ARRAY and Dim = 2 then
            R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.i32 ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Arr_Len2));
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R; Out_Ty := TID_I32;
         elsif Types (Ty).Kind = TYK_ARRAY or Types (Ty).Kind = TYK_UARRAY then
            Emit_Array_Parts (Addr_R, Ty, SP, SF, SL, SLen);
            Emit_Coerce (SLen, TID_I64, TID_I32, R);
            Out_Reg := R; Out_Ty := TID_I32;
         else
            R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.i32 0\n");
            Out_Reg := R; Out_Ty := TID_I32;
         end if;
      elsif Pool_Eq_Str_CI (AOff, ALen, "size") then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.i32 ");
         Buf_Put_Int (BUF_BODY, Long_Integer (Types (Ty).Size * 8));
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R; Out_Ty := TID_I32;
      else
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.i32 0\n");
         Out_Reg := R; Out_Ty := TID_I32;
      end if;
   end Emit_Obj_Attr;

   -- =========================================================================
   -- Heap Allocator `new T`, `new T'(...)`, `new T(disc)`
   -- =========================================================================

   procedure Emit_New_Expr (Out_Reg : out Integer; Out_Ty : out Integer) is
      T        : Integer := TID_I32;
      Sid, Pid, NOff, NLen : Integer := 0;
      Ptr_R, Sz_R, Agg_R, Agg_T, FPtr, DR, DT : Integer := 0;
      Disc_Vals : array (0 .. 7) of Integer;
      Disc_Tys  : array (0 .. 7) of Integer;
      Disc_Cnt  : Integer := 0;
      F_St, F_Cnt, Df, Lo_V, Elem_T, Esz, Len_R, Sub_R, NBytes, Buf_P, Sl_Ptr, Lo_R, Hi_R : Integer := 0;
      Saved_Tgt : Integer := Cur_Target_Ty;
   begin
      Expect (TK_NEW);
      Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
      if Sid >= 0 and Syms (Sid).Kind = SK_TYPE then
         T := Syms (Sid).Ty_Id;
      end if;

      Ensure_Calloc;
      Sz_R := Types (T).Size;
      if Sz_R <= 0 then Sz_R := 8; end if;
      Ptr_R := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Ptr_R);
      Buf_Put_Str (BUF_BODY, " = call @calloc(1, ");
      Buf_Put_Int (BUF_BODY, Long_Integer (Sz_R));
      Buf_Put_Str (BUF_BODY, ")\n");

      if Match (TK_TICK) then
         -- Qualified allocator: new Node'(Val => 10, Next => Head)
         if Peek_Kind (0) = TK_LPAREN and Is_Agg_Type (T) then
            Emit_Aggregate (T, Agg_R);
            Emit_Store (Ptr_R, T, Agg_R, T);
         else
            Expect (TK_LPAREN);
            Cur_Target_Ty := T;
            Emit_Expr (Agg_R, Agg_T);
            Cur_Target_Ty := Saved_Tgt;
            Expect (TK_RPAREN);
            Emit_Store (Ptr_R, T, Agg_R, Agg_T);
         end if;
      else
         Emit_Zero_Init (Ptr_R, T);
         -- Discriminant constraint: new Str_Buf (C)
         if Match (TK_LPAREN) then
            if Peek_Kind (0) /= TK_RPAREN then
               loop
                  if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then
                     T_Pos := T_Pos + 2;
                  end if;
                  Emit_Expr (DR, DT);
                  if Disc_Cnt < 8 then
                     Disc_Vals (Disc_Cnt) := DR;
                     Disc_Tys  (Disc_Cnt) := DT;
                     Disc_Cnt := Disc_Cnt + 1;
                  end if;
                  exit when not Match (TK_COMMA);
               end loop;
            end if;
            Expect (TK_RPAREN);

            if Types (T).Kind = TYK_RECORD then
               F_St  := Types (T).Field_Start;
               F_Cnt := Types (T).Field_Count;
               -- Store discriminant values into leading discriminant fields
               for I in 0 .. Disc_Cnt - 1 loop
                  if I < F_Cnt then
                     FPtr := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, FPtr);
                     Buf_Put_Str (BUF_BODY, " = field_ptr ");
                     Emit_Pir_Full_Type (BUF_BODY, T);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Reg (BUF_BODY, Ptr_R);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_St + I).Idx));
                     Buf_Put_Str (BUF_BODY, "\n");
                     Emit_Store (FPtr, Fields (F_St + I).Ty_Id, Disc_Vals (I), Disc_Tys (I));
                  end if;
               end loop;

               -- Allocate any discriminant-dependent array fields (e.g. Data : String (1 .. Cap))
               for I in 0 .. F_Cnt - 1 loop
                  Df := Fields (F_St + I).Disc_Field;
                  if Df >= 0 and Df < Disc_Cnt then
                     Elem_T := Types (Fields (F_St + I).Ty_Id).Elem_Ty;
                     Esz    := Types (Elem_T).Size;
                     if Esz <= 0 then Esz := 1; end if;
                     Lo_V   := Fields (F_St + I).Disc_Lo;
                     Emit_Coerce (Disc_Vals (Df), Disc_Tys (Df), TID_I64, Hi_R);
                     Lo_R  := Fresh_Reg;
                     Sub_R := Fresh_Reg;
                     Len_R := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, Lo_R);
                     Buf_Put_Str (BUF_BODY, " = const.i64 ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Lo_V));
                     Buf_Put_Str (BUF_BODY, "\n    ");
                     Buf_Put_Reg (BUF_BODY, Sub_R);
                     Buf_Put_Str (BUF_BODY, " = sub.i64 ");
                     Buf_Put_Reg (BUF_BODY, Hi_R);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Reg (BUF_BODY, Lo_R);
                     Buf_Put_Str (BUF_BODY, "\n    ");
                     Buf_Put_Reg (BUF_BODY, Len_R);
                     Buf_Put_Str (BUF_BODY, " = add.i64 ");
                     Buf_Put_Reg (BUF_BODY, Sub_R);
                     Buf_Put_Str (BUF_BODY, ", 1\n");
                     NBytes := Fresh_Reg;
                     Buf_P  := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, NBytes);
                     Buf_Put_Str (BUF_BODY, " = add.i64 ");
                     Buf_Put_Reg (BUF_BODY, Len_R);
                     Buf_Put_Str (BUF_BODY, ", 1\n    ");
                     Buf_Put_Reg (BUF_BODY, Buf_P);
                     Buf_Put_Str (BUF_BODY, " = call @calloc(");
                     Buf_Put_Reg (BUF_BODY, NBytes);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Esz));
                     Buf_Put_Str (BUF_BODY, ")\n");
                     Sl_Ptr := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, Sl_Ptr);
                     Buf_Put_Str (BUF_BODY, " = field_ptr ");
                     Emit_Pir_Full_Type (BUF_BODY, T);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Reg (BUF_BODY, Ptr_R);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_St + I).Idx));
                     Buf_Put_Str (BUF_BODY, "\n");
                     Emit_Make_Slice (Sl_Ptr, Buf_P, Lo_R, Hi_R);
                  end if;
               end loop;
            end if;
         end if;
      end if;

      Out_Reg := Ptr_R;
      Out_Ty  := TID_PTR;
      -- Try to return pointer type matching T if possible
      if Cur_Target_Ty >= 0 and Types (Cur_Target_Ty).Kind = TYK_PTR then
         Out_Ty := Cur_Target_Ty;
      end if;
   end Emit_New_Expr;

   -- =========================================================================
   -- Expression Parser & Emitter
   -- =========================================================================

   -- Check if '(' at current T_Pos is a record/array aggregate rather than parenthesized expression
   function Looks_Like_Aggregate return Boolean is
      J : Integer := T_Pos + 1;
      D : Integer := 0;
   begin
      if Cur_Target_Ty < 0 or not Is_Agg_Type (Cur_Target_Ty) then
         return False;
      end if;
      while J < Tok_Count loop
         if Toks (J).Kind = TK_LPAREN then D := D + 1;
         elsif Toks (J).Kind = TK_RPAREN then
            if D = 0 then return False; end if;
            D := D - 1;
         elsif D = 0 and (Toks (J).Kind = TK_COMMA or Toks (J).Kind = TK_ARROW or Toks (J).Kind = TK_OTHERS) then
            return True;
         end if;
         J := J + 1;
      end loop;
      return False;
   end Looks_Like_Aggregate;

   -- Apply postfix .field / (idx) / (lo..hi) / 'Attr on an already-evaluated expression value
   procedure Emit_Postfix_On_Val (In_Reg : Integer; In_Ty : Integer; Out_Reg : out Integer; Out_Ty : out Integer) is
      Cur_R  : Integer := In_Reg;
      Cur_T  : Integer := In_Ty;
      Addr_R : Integer := In_Reg;
      F_Off, F_Len, F_St, F_Cnt, Elem_R, P_R : Integer := 0;
      Idx_R, Idx_T, Idx64, Hi_R, Hi_T, Hi64, Adj_R, SP, SF, SL, SLen, Sl_Slot : Integer := 0;
      Found  : Boolean := False;
   begin
      loop
         if Peek_Kind (0) = TK_TICK then
            T_Pos := T_Pos + 1;
            Emit_Obj_Attr (Cur_R, Cur_T, Cur_R, Cur_T);
         elsif Peek_Kind (0) = TK_DOT then
            T_Pos := T_Pos + 1;
            if Match (TK_ALL) then
               if Types (Cur_T).Kind = TYK_PTR then
                  Cur_T := Types (Cur_T).Elem_Ty;
                  Emit_Load (Cur_R, Cur_T, Cur_R);
               end if;
            else
               F_Off := Toks (T_Pos).Off;
               F_Len := Toks (T_Pos).Len;
               Expect (TK_IDENT);
               if Types (Cur_T).Kind = TYK_PTR then
                  Cur_T := Types (Cur_T).Elem_Ty;
               end if;
               F_St  := Types (Cur_T).Field_Start;
               F_Cnt := Types (Cur_T).Field_Count;
               Found := False;
               for I in 0 .. F_Cnt - 1 loop
                  if Pool_Eq_CI (Fields (F_St + I).Name_Off, Fields (F_St + I).Name_Len, F_Off, F_Len) then
                     Elem_R := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, Elem_R);
                     Buf_Put_Str (BUF_BODY, " = field_ptr ");
                     Emit_Pir_Full_Type (BUF_BODY, Cur_T);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Reg (BUF_BODY, Cur_R);
                     Buf_Put_Str (BUF_BODY, ", ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_St + I).Idx));
                     Buf_Put_Str (BUF_BODY, "\n");
                     Cur_T := Fields (F_St + I).Ty_Id;
                     Emit_Load (Elem_R, Cur_T, Cur_R);
                     Found := True;
                     exit;
                  end if;
               end loop;
               if not Found then
                  Fatal_Error ("unknown record field in postfix expr");
               end if;
            end if;
         elsif Peek_Kind (0) = TK_LPAREN and (Types (Cur_T).Kind = TYK_ARRAY or Types (Cur_T).Kind = TYK_UARRAY) then
            T_Pos := T_Pos + 1;
            Emit_Expr (Idx_R, Idx_T);
            if Match (TK_DOTDOT) then
               Emit_Expr (Hi_R, Hi_T);
               Expect (TK_RPAREN);
               Emit_Coerce (Idx_R, Idx_T, TID_I64, Idx64);
               Emit_Coerce (Hi_R, Hi_T, TID_I64, Hi64);
               Emit_Array_Parts (Cur_R, Cur_T, SP, SF, SL, SLen);
               Adj_R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Adj_R);
               Buf_Put_Str (BUF_BODY, " = sub.i64 ");
               Buf_Put_Reg (BUF_BODY, Idx64);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, SF);
               Buf_Put_Str (BUF_BODY, "\n");
               Emit_Elem_Ptr_Reg (Types (Cur_T).Elem_Ty, SP, Adj_R, Elem_R);
               Sl_Slot := Emit_Alloca (TID_STR);
               Emit_Make_Slice (Sl_Slot, Elem_R, Idx64, Hi64);
               Cur_R := Sl_Slot;
               if Types (Cur_T).Kind = TYK_ARRAY then
                  if Types (Types (Cur_T).Elem_Ty).Kind = TYK_U8 then Cur_T := TID_STR;
                  else
                     F_Cnt := Add_Type (TYK_UARRAY, 0, 0, 24, 8);
                     Types (F_Cnt).Elem_Ty := Types (Cur_T).Elem_Ty;
                     Cur_T := F_Cnt;
                  end if;
               end if;
            else
               Expect (TK_RPAREN);
               Emit_Coerce (Idx_R, Idx_T, TID_I64, Idx64);
               Emit_Array_Parts (Cur_R, Cur_T, SP, SF, SL, SLen);
               Adj_R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Adj_R);
               Buf_Put_Str (BUF_BODY, " = sub.i64 ");
               Buf_Put_Reg (BUF_BODY, Idx64);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, SF);
               Buf_Put_Str (BUF_BODY, "\n");
               Emit_Elem_Ptr_Reg (Types (Cur_T).Elem_Ty, SP, Adj_R, Elem_R);
               Cur_T := Types (Cur_T).Elem_Ty;
               Emit_Load (Elem_R, Cur_T, Cur_R);
            end if;
         else
            exit;
         end if;
      end loop;
      Out_Reg := Cur_R;
      Out_Ty  := Cur_T;
      if Addr_R < 0 or P_R < 0 then null; end if;
   end Emit_Postfix_On_Val;

   procedure Emit_Str_Concat (LR : Integer; LT : Integer; RR : Integer; RT : Integer;
                              Out_Reg : out Integer; Out_Ty : out Integer);

   procedure Emit_Primary (Out_Reg : out Integer; Out_Ty : out Integer) is
      K      : Integer := Peek_Kind (0);
      R      : Integer := 0;
      T      : Integer := TID_I32;
      Sid    : Integer := -1;
      Pid    : Integer := -1;
      Iv     : Long_Integer := 0;
      Addr_R : Integer := 0;
      CR     : Integer := 0;
      NOff   : Integer := 0;
      NLen   : Integer := 0;
      Saved  : Integer := 0;
      Saved_Tgt : Integer := 0;
   begin
      if K = TK_LPAREN then
         if Looks_Like_Aggregate then
            Emit_Aggregate (Cur_Target_Ty, Out_Reg);
            Out_Ty := Cur_Target_Ty;
            return;
         end if;
         T_Pos := T_Pos + 1;
         Emit_Expr (Out_Reg, Out_Ty);
         Expect (TK_RPAREN);
         Emit_Postfix_On_Val (Out_Reg, Out_Ty, Out_Reg, Out_Ty);
         return;
      elsif K = TK_NEW then
         Emit_New_Expr (Out_Reg, Out_Ty);
         return;
      elsif K = TK_INT then
         Iv := Toks (T_Pos).Ival;
         T_Pos := T_Pos + 1;
         R := Fresh_Reg;
         if Iv > 2147483647 or Iv < -2147483647 then
            T := TID_I64;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.i64 ");
         else
            T := TID_I32;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.i32 ");
         end if;
         Buf_Put_Int (BUF_BODY, Iv);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         Out_Ty  := T;
         return;
      elsif K = TK_FLOAT then
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.f64 ");
         Buf_Put_Pool (BUF_BODY, Toks (T_Pos).Off, Toks (T_Pos).Len);
         Buf_Put_Str (BUF_BODY, "\n");
         T_Pos := T_Pos + 1;
         Out_Reg := R;
         Out_Ty  := TID_F64;
         return;
      elsif K = TK_CHAR then
         Iv := Toks (T_Pos).Ival;
         T_Pos := T_Pos + 1;
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.i8 ");
         Buf_Put_Int (BUF_BODY, Iv);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := R;
         Out_Ty  := TID_U8;
         return;
      elsif K = TK_STR then
         if Peek_Kind (1) = TK_LPAREN then
            NOff := Toks (T_Pos).Off;
            NLen := Toks (T_Pos).Len;
            Sid  := Lookup_Sym_Of_Kind (-1, NOff, NLen, SK_FUNC);
            if Sid >= 0 then
               T_Pos := T_Pos + 1;
               Emit_Named_Call (-1, NOff, NLen, Syms (Sid).Func_Id, Out_Reg, Out_Ty);
               Emit_Postfix_On_Val (Out_Reg, Out_Ty, Out_Reg, Out_Ty);
               return;
            end if;
         end if;
         Emit_Str_Lit_Slice (Toks (T_Pos).Off, Toks (T_Pos).Len, R);
         T_Pos := T_Pos + 1;
         Emit_Postfix_On_Val (R, TID_STR, Out_Reg, Out_Ty);
         return;
      elsif K = TK_TRUE or K = TK_FALSE then
         T_Pos := T_Pos + 1;
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         if K = TK_TRUE then
            Buf_Put_Str (BUF_BODY, " = const.i8 1\n");
         else
            Buf_Put_Str (BUF_BODY, " = const.i8 0\n");
         end if;
         Out_Reg := R;
         Out_Ty  := TID_BOOL;
         return;
      elsif K = TK_NULL then
         T_Pos := T_Pos + 1;
         R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, " = const.ptr null\n");
         Out_Reg := R;
         Out_Ty  := TID_PTR;
         return;
      -- Builtin Standard."&"(A, B) / Standard."="(A, B) / etc.
      elsif K = TK_IDENT and Pool_Eq_Str_CI (Toks (T_Pos).Off, Toks (T_Pos).Len, "standard")
            and Peek_Kind (1) = TK_DOT and Peek_Kind (2) = TK_STR
      then
         NOff := Toks (T_Pos + 2).Off;
         NLen := Toks (T_Pos + 2).Len;
         T_Pos := T_Pos + 3;
         Expect (TK_LPAREN);
         Emit_Expr (R, T);
         Expect (TK_COMMA);
         Emit_Expr (Addr_R, CR);
         Expect (TK_RPAREN);
         if Pool_Eq_Str_CI (NOff, NLen, "&") then
            Emit_Str_Concat (R, T, Addr_R, CR, Out_Reg, Out_Ty);
         elsif Pool_Eq_Str_CI (NOff, NLen, "=") then
            if Is_Agg_Type (T) or Is_Agg_Type (CR) then
               Emit_Agg_Cmp (TK_EQ, R, T, Addr_R, CR, Out_Reg);
            else
               Saved := Common_Num_Ty (T, CR);
               Emit_Coerce (R, T, Saved, R);
               Emit_Coerce (Addr_R, CR, Saved, Addr_R);
               Out_Reg := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Out_Reg);
               Buf_Put_Str (BUF_BODY, " = cmp_eq.");
               Emit_Pir_Scalar_Type (BUF_BODY, Saved);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Reg (BUF_BODY, R);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, Addr_R);
               Buf_Put_Str (BUF_BODY, "\n");
            end if;
            Out_Ty := TID_BOOL;
         else
            Out_Reg := R; Out_Ty := T;
         end if;
         return;
      elsif K = TK_IDENT then
         Saved := T_Pos;
         NOff  := Toks (T_Pos).Off;
         NLen  := Toks (T_Pos).Len;

         -- Builtin Write / WriteLn (unqualified)
         if Peek_Kind (1) /= TK_DOT then
            if Pool_Eq_Str_CI (NOff, NLen, "writeln") then
               T_Pos := T_Pos + 1;
               Emit_Write_Call (True);
               Out_Reg := 0;
               Out_Ty  := TID_VOID;
               return;
            end if;
         end if;

         Resolve_Qual_Sym (Sid, Pid, NOff, NLen);

         -- Builtin package procedure/function call: Text_IO.Put, Int_IO.Put, Calendar.Clock, etc.
         if Pid >= 0 and Pkgs (Pid).Builtin_Kind > BPKG_NONE and Sid < 0 then
            Emit_Builtin_Pkg_Call (Pkgs (Pid).Builtin_Kind, NOff, NLen, Out_Reg, Out_Ty);
            return;
         end if;

         -- Also handle unqualified Text_IO / Direct_IO builtins
         if Sid < 0 and (Pool_Eq_Str_CI (NOff, NLen, "put") or Pool_Eq_Str_CI (NOff, NLen, "put_line")
                         or Pool_Eq_Str_CI (NOff, NLen, "new_line")
                         or Pool_Eq_Str_CI (NOff, NLen, "create") or Pool_Eq_Str_CI (NOff, NLen, "open")
                         or Pool_Eq_Str_CI (NOff, NLen, "close") or Pool_Eq_Str_CI (NOff, NLen, "read")
                         or Pool_Eq_Str_CI (NOff, NLen, "write") or Pool_Eq_Str_CI (NOff, NLen, "set_index")
                         or Pool_Eq_Str_CI (NOff, NLen, "set_col") or Pool_Eq_Str_CI (NOff, NLen, "col")
                         or Pool_Eq_Str_CI (NOff, NLen, "end_of_file") or Pool_Eq_Str_CI (NOff, NLen, "end_of_line")
                         or Pool_Eq_Str_CI (NOff, NLen, "is_open") or Pool_Eq_Str_CI (NOff, NLen, "set_output")
                         or Pool_Eq_Str_CI (NOff, NLen, "set_input") or Pool_Eq_Str_CI (NOff, NLen, "current_output")
                         or Pool_Eq_Str_CI (NOff, NLen, "get") or Pool_Eq_Str_CI (NOff, NLen, "get_line")
                         or Pool_Eq_Str_CI (NOff, NLen, "skip_line") or Pool_Eq_Str_CI (NOff, NLen, "size")
                         or Pool_Eq_Str_CI (NOff, NLen, "index")) then
            Emit_Builtin_Pkg_Call (BPKG_TEXTIO, NOff, NLen, Out_Reg, Out_Ty);
            return;
         end if;

         if Sid < 0 then
            Fatal_Ident_Error ("undefined identifier in expression", NOff, NLen);
         end if;

         -- Type attribute T'Attr, qualified expression T'(...), or type cast T(x)
         if Syms (Sid).Kind = SK_TYPE then
            T := Syms (Sid).Ty_Id;
            if Match (TK_TICK) then
               if Peek_Kind (0) = TK_LPAREN then
                  -- Qualified expression: Node'(...) or String'(...)
                  if Is_Agg_Type (T) and Types (T).Kind /= TYK_UARRAY then
                     Emit_Aggregate (T, Out_Reg);
                     Out_Ty := T;
                  else
                     Expect (TK_LPAREN);
                     Saved_Tgt := Cur_Target_Ty;
                     Cur_Target_Ty := T;
                     Emit_Expr (R, Addr_R);
                     Cur_Target_Ty := Saved_Tgt;
                     Expect (TK_RPAREN);
                     Emit_Coerce (R, Addr_R, T, CR);
                     Out_Reg := CR;
                     Out_Ty  := T;
                  end if;
               else
                  Emit_Type_Attr (T, Out_Reg, Out_Ty);
               end if;
               Emit_Postfix_On_Val (Out_Reg, Out_Ty, Out_Reg, Out_Ty);
               return;
            end if;
            Expect (TK_LPAREN);
            Emit_Expr (R, Addr_R);
            Expect (TK_RPAREN);
            Emit_Coerce (R, Addr_R, T, CR);
            Out_Reg := CR;
            Out_Ty  := T;
            Emit_Postfix_On_Val (Out_Reg, Out_Ty, Out_Reg, Out_Ty);
            return;
         end if;

         -- Constant or enum literal (if followed by '(', prefer overloaded SK_FUNC with same name!)
         if Syms (Sid).Kind = SK_CONST then
            if Peek_Kind (0) = TK_LPAREN then
               Saved := Lookup_Sym_Of_Kind (Pid, NOff, NLen, SK_FUNC);
               if Saved >= 0 then
                  Emit_Named_Call (Pid, NOff, NLen, Syms (Saved).Func_Id, Out_Reg, Out_Ty);
                  Emit_Postfix_On_Val (Out_Reg, Out_Ty, Out_Reg, Out_Ty);
                  return;
               end if;
            end if;
            if Syms (Sid).Ty_Id = TID_STR and Syms (Sid).Init_Tok >= 0 then
               Emit_Str_Lit_Slice (Toks (Syms (Sid).Init_Tok).Off, Toks (Syms (Sid).Init_Tok).Len, Out_Reg);
               Out_Ty := TID_STR;
               return;
            end if;
            R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            if Types (Syms (Sid).Ty_Id).Kind = TYK_PTR then
               Buf_Put_Str (BUF_BODY, " = const.ptr null\n");
            else
               Buf_Put_Str (BUF_BODY, " = const.");
               Emit_Pir_Scalar_Type (BUF_BODY, Syms (Sid).Ty_Id);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Int (BUF_BODY, Syms (Sid).Const_Val);
               Buf_Put_Str (BUF_BODY, "\n");
            end if;
            Out_Reg := R;
            Out_Ty  := Syms (Sid).Ty_Id;
            return;
         end if;

         if Syms (Sid).Kind = SK_CONST_F64 then
            R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, " = const.f64 ");
            Buf_Put_Pool (BUF_BODY, Toks (Syms (Sid).Init_Tok).Off, Toks (Syms (Sid).Init_Tok).Len);
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := R;
            Out_Ty  := TID_F64;
            return;
         end if;

         -- Function / procedure call (or Subp'Address, or enclosing-subprogram-qualified local: `Subp_Name.Local_Var`)
         if Syms (Sid).Kind = SK_FUNC then
            if Match (TK_TICK) then
               NOff := Toks (T_Pos).Off;
               NLen := Toks (T_Pos).Len;
               Expect (TK_IDENT);
               if Pool_Eq_Str_CI (NOff, NLen, "address") then
                  R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, R);
                  Buf_Put_Str (BUF_BODY, " = addr @");
                  Buf_Put_Pool (BUF_BODY, Funcs (Syms (Sid).Func_Id).Link_Off, Funcs (Syms (Sid).Func_Id).Link_Len);
                  Buf_Put_Str (BUF_BODY, "\n");
                  Out_Reg := R; Out_Ty := TID_PTR;
                  return;
               end if;
               R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, R); Buf_Put_Str (BUF_BODY, " = const.ptr null\n");
               Out_Reg := R; Out_Ty := TID_PTR;
               return;
            end if;
            if Peek_Kind (0) = TK_DOT and Peek_Kind (1) = TK_IDENT
               and Lookup_Sym (Toks (T_Pos + 1).Off, Toks (T_Pos + 1).Len) >= 0
               and (Types (Syms (Sid).Ty_Id).Kind /= TYK_RECORD or Funcs (Syms (Sid).Func_Id).Param_Count > 0)
            then
               T_Pos := Saved;
               Emit_Lval (Addr_R, T);
               if Match (TK_TICK) then
                  Emit_Obj_Attr (Addr_R, T, Out_Reg, Out_Ty);
                  return;
               end if;
               Emit_Load (Addr_R, T, R);
               Out_Reg := R; Out_Ty := T;
               return;
            end if;
            Emit_Named_Call (Pid, NOff, NLen, Syms (Sid).Func_Id, Out_Reg, Out_Ty);
            Emit_Postfix_On_Val (Out_Reg, Out_Ty, Out_Reg, Out_Ty);
            return;
         end if;

         -- Variable / parameter / global / rename lvalue
         T_Pos := Saved;
         Emit_Lval (Addr_R, T);
         if Match (TK_TICK) then
            Emit_Obj_Attr (Addr_R, T, Out_Reg, Out_Ty);
            return;
         end if;
         Emit_Load (Addr_R, T, R);
         Out_Reg := R;
         Out_Ty  := T;
         return;
      end if;

      Fatal_Error ("unexpected token in expression");
      Out_Reg := 0;
      Out_Ty  := TID_I32;
   end Emit_Primary;

   procedure Emit_User_Unop (Fid : Integer; R : Integer; T : Integer;
                             Out_Reg : out Integer; Out_Ty : out Integer) is
      Arg_R : array (0 .. 31) of Integer;
      Arg_T : array (0 .. 31) of Integer;
      Arg_O : array (0 .. 31) of Integer;
      Arg_L : array (0 .. 31) of Integer;
   begin
      for I in 0 .. 31 loop
         Arg_R (I) := 0; Arg_T (I) := 0; Arg_O (I) := 0; Arg_L (I) := 0;
      end loop;
      Arg_R (0) := R; Arg_T (0) := T;
      Emit_Func_Call_By_Id (Fid, Arg_R, Arg_T, Arg_O, Arg_L, 1, Out_Reg, Out_Ty);
   end Emit_User_Unop;

   procedure Emit_User_Binop (Fid : Integer; LR : Integer; LT : Integer; RR : Integer; RT : Integer;
                              Out_Reg : out Integer; Out_Ty : out Integer);

   procedure Emit_Factor (Out_Reg : out Integer; Out_Ty : out Integer) is
      K : Integer := Peek_Kind (0);
      LR, LT, RR, RT, Res, Neg_R, Cmp_R, L64, R64, P64, UFid : Integer := 0;
   begin
      if K = TK_ABS then
         T_Pos := T_Pos + 1;
         Emit_Primary (LR, LT);
         if Types (LT).Kind = TYK_RECORD then
            UFid := Find_Unop_Func ("abs", LT);
            if UFid >= 0 then
               Emit_User_Unop (UFid, LR, LT, Out_Reg, Out_Ty);
               return;
            end if;
         end if;
         if Is_Float_Type (LT) then
            Neg_R := Fresh_Reg;
            Cmp_R := Fresh_Reg;
            Res   := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Neg_R);
            Buf_Put_Str (BUF_BODY, " = fneg.");
            Emit_Pir_Scalar_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, Cmp_R);
            Buf_Put_Str (BUF_BODY, " = fcmp_olt.");
            Emit_Pir_Scalar_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, ", 0.0\n    ");
            Buf_Put_Reg (BUF_BODY, Res);
            Buf_Put_Str (BUF_BODY, " = select.");
            Emit_Pir_Scalar_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Reg (BUF_BODY, Cmp_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Neg_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, "\n");
         else
            Neg_R := Fresh_Reg;
            Cmp_R := Fresh_Reg;
            Res   := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Neg_R);
            Buf_Put_Str (BUF_BODY, " = neg.");
            Emit_Pir_Scalar_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, Cmp_R);
            Buf_Put_Str (BUF_BODY, " = cmp_lt_s.");
            Emit_Pir_Scalar_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, ", 0\n    ");
            Buf_Put_Reg (BUF_BODY, Res);
            Buf_Put_Str (BUF_BODY, " = select.");
            Emit_Pir_Scalar_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Reg (BUF_BODY, Cmp_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Neg_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
         Out_Reg := Res; Out_Ty := LT;
         return;
      elsif K = TK_NOT then
         T_Pos := T_Pos + 1;
         Emit_Factor (LR, LT);
         if Types (LT).Kind = TYK_RECORD then
            UFid := Find_Unop_Func ("not", LT);
            if UFid >= 0 then
               Emit_User_Unop (UFid, LR, LT, Out_Reg, Out_Ty);
               return;
            end if;
         end if;
         Res := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Res);
         if Types (LT).Kind = TYK_BOOL then
            Buf_Put_Str (BUF_BODY, " = cmp_eq.i8 ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, ", 0\n");
            Out_Reg := Res; Out_Ty := TID_BOOL;
         else
            Buf_Put_Str (BUF_BODY, " = not.");
            Emit_Pir_Scalar_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, " ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := Res; Out_Ty := LT;
         end if;
         return;
      end if;

      Emit_Primary (LR, LT);
      if Match (TK_POW) then
         Emit_Primary (RR, RT);
         if Types (LT).Kind = TYK_RECORD or Types (RT).Kind = TYK_RECORD then
            UFid := Find_Binop_Func ("**", LT, RT);
            if UFid >= 0 then
               Emit_User_Binop (UFid, LR, LT, RR, RT, Out_Reg, Out_Ty);
               return;
            end if;
         end if;
         Ensure_Ipow;
         Emit_Coerce (LR, LT, TID_I64, L64);
         Emit_Coerce (RR, RT, TID_I64, R64);
         P64 := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, P64);
         Buf_Put_Str (BUF_BODY, " = call @__ada_ipow(");
         Buf_Put_Reg (BUF_BODY, L64);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, R64);
         Buf_Put_Str (BUF_BODY, ")\n");
         Emit_Coerce (P64, TID_I64, LT, Res);
         Out_Reg := Res; Out_Ty := LT;
         return;
      end if;
      Out_Reg := LR; Out_Ty := LT;
   end Emit_Factor;

   procedure Emit_Unary (Out_Reg : out Integer; Out_Ty : out Integer) is
      K   : Integer := Peek_Kind (0);
      R, T, Res, UFid : Integer := 0;
   begin
      if K = TK_MINUS then
         T_Pos := T_Pos + 1;
         Emit_Unary (R, T);
         if Types (T).Kind = TYK_RECORD then
            UFid := Find_Unop_Func ("-", T);
            if UFid >= 0 then
               Emit_User_Unop (UFid, R, T, Out_Reg, Out_Ty);
               return;
            end if;
         end if;
         Res := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Res);
         if Is_Float_Type (T) then
            Buf_Put_Str (BUF_BODY, " = fneg.");
         else
            Buf_Put_Str (BUF_BODY, " = neg.");
         end if;
         Emit_Pir_Scalar_Type (BUF_BODY, T);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, R);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := Res;
         Out_Ty  := T;
      elsif K = TK_PLUS then
         T_Pos := T_Pos + 1;
         Emit_Unary (R, T);
         if Types (T).Kind = TYK_RECORD then
            UFid := Find_Unop_Func ("+", T);
            if UFid >= 0 then
               Emit_User_Unop (UFid, R, T, Out_Reg, Out_Ty);
               return;
            end if;
         end if;
         Out_Reg := R;
         Out_Ty  := T;
      else
         Emit_Factor (Out_Reg, Out_Ty);
      end if;
   end Emit_Unary;

   procedure Emit_User_Binop (Fid : Integer; LR : Integer; LT : Integer; RR : Integer; RT : Integer;
                              Out_Reg : out Integer; Out_Ty : out Integer) is
      Arg_R : array (0 .. 31) of Integer;
      Arg_T : array (0 .. 31) of Integer;
      Arg_O : array (0 .. 31) of Integer;
      Arg_L : array (0 .. 31) of Integer;
   begin
      for I in 0 .. 31 loop
         Arg_R (I) := 0; Arg_T (I) := 0; Arg_O (I) := 0; Arg_L (I) := 0;
      end loop;
      Arg_R (0) := LR; Arg_T (0) := LT;
      Arg_R (1) := RR; Arg_T (1) := RT;
      Emit_Func_Call_By_Id (Fid, Arg_R, Arg_T, Arg_O, Arg_L, 2, Out_Reg, Out_Ty);
   end Emit_User_Binop;

   procedure Emit_Mul (Out_Reg : out Integer; Out_Ty : out Integer) is
      LR, LT, RR, RT, CT, LC, RC, Res, Op, UFid : Integer := 0;
   begin
      Emit_Unary (LR, LT);
      while Peek_Kind (0) = TK_STAR or Peek_Kind (0) = TK_SLASH
            or Peek_Kind (0) = TK_MOD or Peek_Kind (0) = TK_REM loop
         Op := Peek_Kind (0);
         T_Pos := T_Pos + 1;
         Emit_Unary (RR, RT);

         -- Check for overloaded user operator on composite types
         UFid := -1;
         if Is_Agg_Type (LT) or Is_Agg_Type (RT) then
            if Op = TK_STAR then UFid := Find_Binop_Func ("*", LT, RT);
            elsif Op = TK_SLASH then UFid := Find_Binop_Func ("/", LT, RT);
            elsif Op = TK_MOD then UFid := Find_Binop_Func ("mod", LT, RT);
            else UFid := Find_Binop_Func ("rem", LT, RT);
            end if;
         end if;
         if UFid >= 0 then
            Emit_User_Binop (UFid, LR, LT, RR, RT, LR, LT);
         else
            CT := Common_Num_Ty (LT, RT);
            Emit_Coerce (LR, LT, CT, LC);
            Emit_Coerce (RR, RT, CT, RC);
            Res := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Res);
            if Is_Float_Type (CT) then
               if Op = TK_STAR then Buf_Put_Str (BUF_BODY, " = fmul.");
               else Buf_Put_Str (BUF_BODY, " = fdiv."); end if;
               Emit_Pir_Scalar_Type (BUF_BODY, CT);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Reg (BUF_BODY, LC);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, RC);
               Buf_Put_Str (BUF_BODY, "\n");
            elsif Op = TK_STAR then
               Buf_Put_Str (BUF_BODY, " = mul.");
               Emit_Pir_Scalar_Type (BUF_BODY, CT);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Reg (BUF_BODY, LC);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, RC);
               Buf_Put_Str (BUF_BODY, "\n");
            elsif Op = TK_SLASH then
               if Is_Unsigned_Type (CT) then Buf_Put_Str (BUF_BODY, " = div_u.");
               else Buf_Put_Str (BUF_BODY, " = div_s."); end if;
               Emit_Pir_Scalar_Type (BUF_BODY, CT);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Reg (BUF_BODY, LC);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, RC);
               Buf_Put_Str (BUF_BODY, "\n");
            else
               if Is_Unsigned_Type (CT) then Buf_Put_Str (BUF_BODY, " = rem_u.");
               else Buf_Put_Str (BUF_BODY, " = rem_s."); end if;
               Emit_Pir_Scalar_Type (BUF_BODY, CT);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Reg (BUF_BODY, LC);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, RC);
               Buf_Put_Str (BUF_BODY, "\n");
            end if;
            LR := Res;
            LT := CT;
         end if;
      end loop;
      Out_Reg := LR;
      Out_Ty  := LT;
   end Emit_Mul;

   -- String / Character concatenation: A & B -> fresh heap-backed @__ada_slice
   procedure Emit_Str_Concat (LR : Integer; LT : Integer; RR : Integer; RT : Integer;
                              Out_Reg : out Integer; Out_Ty : out Integer) is
      LP, LF, LL, LLen : Integer := 0;
      RP, RF, RL, RLen : Integer := 0;
      Tot_L, Alloc_Sz, Buf_P, Dst2, End_P, F1, Ign, Sl : Integer := 0;
      C_Slot : Integer := 0;
   begin
      Ensure_Malloc;
      Ensure_Memcpy;

      if Types (LT).Kind = TYK_U8 then
         C_Slot := Emit_Alloca (TID_U8);
         Emit_Store (C_Slot, TID_U8, LR, LT);
         LP   := C_Slot;
         LLen := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, LLen);
         Buf_Put_Str (BUF_BODY, " = const.i64 1\n");
      else
         Emit_Array_Parts (LR, LT, LP, LF, LL, LLen);
      end if;

      if Types (RT).Kind = TYK_U8 then
         C_Slot := Emit_Alloca (TID_U8);
         Emit_Store (C_Slot, TID_U8, RR, RT);
         RP   := C_Slot;
         RLen := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, RLen);
         Buf_Put_Str (BUF_BODY, " = const.i64 1\n");
      else
         Emit_Array_Parts (RR, RT, RP, RF, RL, RLen);
      end if;

      Tot_L    := Fresh_Reg;
      Alloc_Sz := Fresh_Reg;
      Buf_P    := Fresh_Reg;
      Ign      := Fresh_Reg;
      Dst2     := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Tot_L);
      Buf_Put_Str (BUF_BODY, " = add.i64 ");
      Buf_Put_Reg (BUF_BODY, LLen);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, RLen);
      Buf_Put_Str (BUF_BODY, "\n    ");
      Buf_Put_Reg (BUF_BODY, Alloc_Sz);
      Buf_Put_Str (BUF_BODY, " = add.i64 ");
      Buf_Put_Reg (BUF_BODY, Tot_L);
      Buf_Put_Str (BUF_BODY, ", 1\n    ");
      Buf_Put_Reg (BUF_BODY, Buf_P);
      Buf_Put_Str (BUF_BODY, " = call @malloc(");
      Buf_Put_Reg (BUF_BODY, Alloc_Sz);
      Buf_Put_Str (BUF_BODY, ")\n    ");
      Buf_Put_Reg (BUF_BODY, Ign);
      Buf_Put_Str (BUF_BODY, " = call @memcpy(");
      Buf_Put_Reg (BUF_BODY, Buf_P);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, LP);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, LLen);
      Buf_Put_Str (BUF_BODY, ")\n    ");
      Buf_Put_Reg (BUF_BODY, Dst2);
      Buf_Put_Str (BUF_BODY, " = elem_ptr i8, ");
      Buf_Put_Reg (BUF_BODY, Buf_P);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, LLen);
      Buf_Put_Str (BUF_BODY, "\n");
      Ign   := Fresh_Reg;
      End_P := Fresh_Reg;
      F1    := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Ign);
      Buf_Put_Str (BUF_BODY, " = call @memcpy(");
      Buf_Put_Reg (BUF_BODY, Dst2);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, RP);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, RLen);
      Buf_Put_Str (BUF_BODY, ")\n    ");
      Buf_Put_Reg (BUF_BODY, End_P);
      Buf_Put_Str (BUF_BODY, " = elem_ptr i8, ");
      Buf_Put_Reg (BUF_BODY, Buf_P);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Tot_L);
      Buf_Put_Str (BUF_BODY, "\n    store.i8 0, ");
      Buf_Put_Reg (BUF_BODY, End_P);
      Buf_Put_Str (BUF_BODY, ", align 1\n    ");
      Buf_Put_Reg (BUF_BODY, F1);
      Buf_Put_Str (BUF_BODY, " = const.i64 1\n");
      Sl := Emit_Alloca (TID_STR);
      Emit_Make_Slice (Sl, Buf_P, F1, Tot_L);
      Out_Reg := Sl;
      Out_Ty  := TID_STR;
   end Emit_Str_Concat;

   procedure Emit_Add (Out_Reg : out Integer; Out_Ty : out Integer) is
      LR, LT, RR, RT, CT, LC, RC, Res, Op, UFid : Integer := 0;
   begin
      Emit_Mul (LR, LT);
      while Peek_Kind (0) = TK_PLUS or Peek_Kind (0) = TK_MINUS or Peek_Kind (0) = TK_AMP loop
         Op := Peek_Kind (0);
         T_Pos := T_Pos + 1;
         Emit_Mul (RR, RT);

         UFid := -1;
         if Op = TK_AMP then
            if Types (LT).Kind = TYK_RECORD or Types (RT).Kind = TYK_RECORD then
               UFid := Find_Binop_Func ("&", LT, RT);
            end if;
            if UFid >= 0 then
               Emit_User_Binop (UFid, LR, LT, RR, RT, LR, LT);
            else
               Emit_Str_Concat (LR, LT, RR, RT, LR, LT);
            end if;
         else
            if Is_Agg_Type (LT) or Is_Agg_Type (RT) then
               if Op = TK_PLUS then UFid := Find_Binop_Func ("+", LT, RT);
               else UFid := Find_Binop_Func ("-", LT, RT); end if;
            end if;
            if UFid >= 0 then
               Emit_User_Binop (UFid, LR, LT, RR, RT, LR, LT);
            else
               CT := Common_Num_Ty (LT, RT);
               Emit_Coerce (LR, LT, CT, LC);
               Emit_Coerce (RR, RT, CT, RC);
               Res := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Res);
               if Is_Float_Type (CT) then
                  if Op = TK_PLUS then Buf_Put_Str (BUF_BODY, " = fadd.");
                  else Buf_Put_Str (BUF_BODY, " = fsub."); end if;
                  Emit_Pir_Scalar_Type (BUF_BODY, CT);
                  Buf_Put_Str (BUF_BODY, " ");
                  Buf_Put_Reg (BUF_BODY, LC);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, RC);
                  Buf_Put_Str (BUF_BODY, "\n");
               else
                  if Op = TK_PLUS then Buf_Put_Str (BUF_BODY, " = add.");
                  else Buf_Put_Str (BUF_BODY, " = sub."); end if;
                  Emit_Pir_Scalar_Type (BUF_BODY, CT);
                  Buf_Put_Str (BUF_BODY, " ");
                  Buf_Put_Reg (BUF_BODY, LC);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, RC);
                  Buf_Put_Str (BUF_BODY, "\n");
               end if;
               LR := Res;
               LT := CT;
            end if;
         end if;
      end loop;
      Out_Reg := LR;
      Out_Ty  := LT;
   end Emit_Add;

   -- String / Array / Record equality & lexicographical comparison
   procedure Emit_Agg_Cmp (Op : Integer; LR : Integer; LT : Integer; RR : Integer; RT : Integer;
                           Out_Reg : out Integer) is
      LP, LF, LL, LLen : Integer := 0;
      RP, RF, RL, RLen : Integer := 0;
      Min_L, Cmp_L, Eq_L, MC, Cmp_MC, Res, Not_R, B_Eq, B_Ne, B_End, Slot : Integer := 0;
      Esz, NB, F_St, F_Cnt, FP1, FP2, V1, V2, FEq, Acc_R, New_Acc : Integer := 0;
   begin
      -- Constrained or unconstrained array/string comparison
      if (Types (LT).Kind = TYK_ARRAY or Types (LT).Kind = TYK_UARRAY)
         and (Types (RT).Kind = TYK_ARRAY or Types (RT).Kind = TYK_UARRAY)
      then
         Ensure_Memcmp;
         Emit_Array_Parts (LR, LT, LP, LF, LL, LLen);
         Emit_Array_Parts (RR, RT, RP, RF, RL, RLen);
         Esz := Types (Types (LT).Elem_Ty).Size;
         if Esz <= 0 then Esz := 1; end if;

         if Op = TK_EQ or Op = TK_NE then
            Slot := Emit_Alloca (TID_BOOL);
            Buf_Put_Str (BUF_BODY, "    store.i8 0, ");
            Buf_Put_Reg (BUF_BODY, Slot);
            Buf_Put_Str (BUF_BODY, ", align 1\n");
            Eq_L  := Fresh_Reg;
            B_Eq  := Fresh_Blk;
            B_End := Fresh_Blk;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Eq_L);
            Buf_Put_Str (BUF_BODY, " = cmp_eq.i64 ");
            Buf_Put_Reg (BUF_BODY, LLen);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, RLen);
            Buf_Put_Str (BUF_BODY, "\n    br ");
            Buf_Put_Reg (BUF_BODY, Eq_L);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Lbl (BUF_BODY, B_Eq);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Lbl (BUF_BODY, B_End);
            Buf_Put_Str (BUF_BODY, "\n");

            Emit_Label (B_Eq);
            if Esz = 1 then
               NB := LLen;
            else
               NB := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, NB);
               Buf_Put_Str (BUF_BODY, " = mul.i64 ");
               Buf_Put_Reg (BUF_BODY, LLen);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Int (BUF_BODY, Long_Integer (Esz));
               Buf_Put_Str (BUF_BODY, "\n");
            end if;
            MC     := Fresh_Reg;
            Cmp_MC := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, MC);
            Buf_Put_Str (BUF_BODY, " = call @memcmp(");
            Buf_Put_Reg (BUF_BODY, LP);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, RP);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, NB);
            Buf_Put_Str (BUF_BODY, ")\n    ");
            Buf_Put_Reg (BUF_BODY, Cmp_MC);
            Buf_Put_Str (BUF_BODY, " = cmp_eq.i32 ");
            Buf_Put_Reg (BUF_BODY, MC);
            Buf_Put_Str (BUF_BODY, ", 0\n    store.i8 ");
            Buf_Put_Reg (BUF_BODY, Cmp_MC);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Slot);
            Buf_Put_Str (BUF_BODY, ", align 1\n    jmp ");
            Buf_Put_Lbl (BUF_BODY, B_End);
            Buf_Put_Str (BUF_BODY, "\n");

            Emit_Label (B_End);
            Emit_Load (Slot, TID_BOOL, Res);
            if Op = TK_NE then
               Not_R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Not_R);
               Buf_Put_Str (BUF_BODY, " = cmp_eq.i8 ");
               Buf_Put_Reg (BUF_BODY, Res);
               Buf_Put_Str (BUF_BODY, ", 0\n");
               Out_Reg := Not_R;
            else
               Out_Reg := Res;
            end if;
            return;
         else
            -- Lexicographical string comparison via memcmp(min(LLen, RLen))
            Cmp_L := Fresh_Reg;
            Min_L := Fresh_Reg;
            MC    := Fresh_Reg;
            B_Ne  := Fresh_Blk;
            B_Eq  := Fresh_Blk;
            B_End := Fresh_Blk;
            Slot  := Emit_Alloca (TID_BOOL);
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Cmp_L);
            Buf_Put_Str (BUF_BODY, " = cmp_lt_s.i64 ");
            Buf_Put_Reg (BUF_BODY, LLen);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, RLen);
            Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, Min_L);
            Buf_Put_Str (BUF_BODY, " = select.i64 ");
            Buf_Put_Reg (BUF_BODY, Cmp_L);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, LLen);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, RLen);
            Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, MC);
            Buf_Put_Str (BUF_BODY, " = call @memcmp(");
            Buf_Put_Reg (BUF_BODY, LP);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, RP);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Min_L);
            Buf_Put_Str (BUF_BODY, ")\n");
            Cmp_MC := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Cmp_MC);
            Buf_Put_Str (BUF_BODY, " = cmp_ne.i32 ");
            Buf_Put_Reg (BUF_BODY, MC);
            Buf_Put_Str (BUF_BODY, ", 0\n    br ");
            Buf_Put_Reg (BUF_BODY, Cmp_MC);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Lbl (BUF_BODY, B_Ne);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Lbl (BUF_BODY, B_Eq);
            Buf_Put_Str (BUF_BODY, "\n");

            Emit_Label (B_Ne);
            Res := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Res);
            case Op is
               when TK_LT => Buf_Put_Str (BUF_BODY, " = cmp_lt_s.i32 ");
               when TK_LE => Buf_Put_Str (BUF_BODY, " = cmp_le_s.i32 ");
               when TK_GT => Buf_Put_Str (BUF_BODY, " = cmp_gt_s.i32 ");
               when others => Buf_Put_Str (BUF_BODY, " = cmp_ge_s.i32 ");
            end case;
            Buf_Put_Reg (BUF_BODY, MC);
            Buf_Put_Str (BUF_BODY, ", 0\n    store.i8 ");
            Buf_Put_Reg (BUF_BODY, Res);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Slot);
            Buf_Put_Str (BUF_BODY, ", align 1\n    jmp ");
            Buf_Put_Lbl (BUF_BODY, B_End);
            Buf_Put_Str (BUF_BODY, "\n");

            Emit_Label (B_Eq);
            Res := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Res);
            case Op is
               when TK_LT => Buf_Put_Str (BUF_BODY, " = cmp_lt_s.i64 ");
               when TK_LE => Buf_Put_Str (BUF_BODY, " = cmp_le_s.i64 ");
               when TK_GT => Buf_Put_Str (BUF_BODY, " = cmp_gt_s.i64 ");
               when others => Buf_Put_Str (BUF_BODY, " = cmp_ge_s.i64 ");
            end case;
            Buf_Put_Reg (BUF_BODY, LLen);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, RLen);
            Buf_Put_Str (BUF_BODY, "\n    store.i8 ");
            Buf_Put_Reg (BUF_BODY, Res);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Slot);
            Buf_Put_Str (BUF_BODY, ", align 1\n    jmp ");
            Buf_Put_Lbl (BUF_BODY, B_End);
            Buf_Put_Str (BUF_BODY, "\n");

            Emit_Label (B_End);
            Emit_Load (Slot, TID_BOOL, Out_Reg);
            return;
         end if;
      end if;

      -- Record memberwise equality
      if Types (LT).Kind = TYK_RECORD then
         F_St  := Types (LT).Field_Start;
         F_Cnt := Types (LT).Field_Count;
         Acc_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Acc_R);
         Buf_Put_Str (BUF_BODY, " = const.i8 1\n");
         for I in 0 .. F_Cnt - 1 loop
            FP1 := Fresh_Reg;
            FP2 := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, FP1);
            Buf_Put_Str (BUF_BODY, " = field_ptr ");
            Emit_Pir_Full_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_St + I).Idx));
            Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, FP2);
            Buf_Put_Str (BUF_BODY, " = field_ptr ");
            Emit_Pir_Full_Type (BUF_BODY, LT);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, RR);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Fields (F_St + I).Idx));
            Buf_Put_Str (BUF_BODY, "\n");
            Emit_Load (FP1, Fields (F_St + I).Ty_Id, V1);
            Emit_Load (FP2, Fields (F_St + I).Ty_Id, V2);
            if Is_Agg_Type (Fields (F_St + I).Ty_Id) then
               Emit_Agg_Cmp (TK_EQ, V1, Fields (F_St + I).Ty_Id, V2, Fields (F_St + I).Ty_Id, FEq);
            else
               FEq := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, FEq);
               if Is_Float_Type (Fields (F_St + I).Ty_Id) then
                  Buf_Put_Str (BUF_BODY, " = fcmp_oeq.");
               else
                  Buf_Put_Str (BUF_BODY, " = cmp_eq.");
               end if;
               Emit_Pir_Scalar_Type (BUF_BODY, Fields (F_St + I).Ty_Id);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Reg (BUF_BODY, V1);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, V2);
               Buf_Put_Str (BUF_BODY, "\n");
            end if;
            New_Acc := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, New_Acc);
            Buf_Put_Str (BUF_BODY, " = and.i8 ");
            Buf_Put_Reg (BUF_BODY, Acc_R);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, FEq);
            Buf_Put_Str (BUF_BODY, "\n");
            Acc_R := New_Acc;
         end loop;
         if Op = TK_NE then
            Not_R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Not_R);
            Buf_Put_Str (BUF_BODY, " = cmp_eq.i8 ");
            Buf_Put_Reg (BUF_BODY, Acc_R);
            Buf_Put_Str (BUF_BODY, ", 0\n");
            Out_Reg := Not_R;
         else
            Out_Reg := Acc_R;
         end if;
         return;
      end if;

      Out_Reg := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Out_Reg);
      Buf_Put_Str (BUF_BODY, " = const.i8 0\n");
   end Emit_Agg_Cmp;

   procedure Emit_Rel (Out_Reg : out Integer; Out_Ty : out Integer) is
      LR, LT, RR, RT, CT, LC, RC, Res, Op, UFid, Not_R : Integer := 0;
      Is_Not_In : Boolean := False;
      Lo_R, Lo_T, Hi_R, Hi_T, C1, C2, C3, Saved, Sid, Pid, NOff, NLen, STy : Integer := 0;
      J, D, Rhs_Tgt : Integer := 0;
   begin
      -- If a comparison operator (=, /=, <, <=, >, >=) follows at depth 0, don't pass outer Boolean target into LHS!
      Saved := Cur_Target_Ty;
      J := T_Pos; D := 0; Rhs_Tgt := -2;
      while J < Tok_Count loop
         if Toks (J).Kind = TK_LPAREN then D := D + 1;
         elsif Toks (J).Kind = TK_RPAREN then
            if D = 0 then exit; end if;
            D := D - 1;
         elsif D = 0 then
            if Toks (J).Kind = TK_EQ or Toks (J).Kind = TK_NE then
               Rhs_Tgt := -1;
               if J + 1 < Tok_Count and Toks (J + 1).Kind = TK_IDENT then
                  Sid := Lookup_Sym (Toks (J + 1).Off, Toks (J + 1).Len);
                  if Sid >= 0 and (Syms (Sid).Kind = SK_FUNC or Syms (Sid).Kind = SK_LOCAL
                                   or Syms (Sid).Kind = SK_PARAM or Syms (Sid).Kind = SK_GLOBAL
                                   or Syms (Sid).Kind = SK_CONST or Syms (Sid).Kind = SK_FRAME_VAR)
                  then
                     Rhs_Tgt := Syms (Sid).Ty_Id;
                  end if;
               end if;
               exit;
            elsif Toks (J).Kind = TK_SEMI or Toks (J).Kind = TK_THEN or Toks (J).Kind = TK_LOOP
                  or Toks (J).Kind = TK_COMMA or Toks (J).Kind = TK_AND or Toks (J).Kind = TK_OR
                  or Toks (J).Kind = TK_XOR or Toks (J).Kind = TK_ARROW
            then
               exit;
            end if;
         end if;
         J := J + 1;
      end loop;
      if Rhs_Tgt /= -2 then
         Cur_Target_Ty := Rhs_Tgt;
      end if;
      Emit_Add (LR, LT);
      Cur_Target_Ty := Saved;

      -- Membership test: X [not] in Lo .. Hi  |  X [not] in Subtype
      if Peek_Kind (0) = TK_IN or (Peek_Kind (0) = TK_NOT and Peek_Kind (1) = TK_IN) then
         Is_Not_In := Match (TK_NOT);
         Expect (TK_IN);
         -- Check if subtype name (not followed by ..)
         Saved := T_Pos;
         if Peek_Kind (0) = TK_IDENT then
            Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
            if Sid >= 0 and Syms (Sid).Kind = SK_TYPE and Peek_Kind (0) /= TK_DOTDOT and Peek_Kind (0) /= TK_TICK then
               STy  := Syms (Sid).Ty_Id;
               Lo_R := Fresh_Reg;
               Hi_R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Lo_R);
               Buf_Put_Str (BUF_BODY, " = const.");
               Emit_Pir_Scalar_Type (BUF_BODY, STy);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Int (BUF_BODY, Types (STy).Range_Lo);
               Buf_Put_Str (BUF_BODY, "\n    ");
               Buf_Put_Reg (BUF_BODY, Hi_R);
               Buf_Put_Str (BUF_BODY, " = const.");
               Emit_Pir_Scalar_Type (BUF_BODY, STy);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Int (BUF_BODY, Types (STy).Range_Hi);
               Buf_Put_Str (BUF_BODY, "\n");
               Lo_T := STy; Hi_T := STy;
            else
               T_Pos := Saved;
               Emit_Add (Lo_R, Lo_T);
               Expect (TK_DOTDOT);
               Emit_Add (Hi_R, Hi_T);
            end if;
         else
            Emit_Add (Lo_R, Lo_T);
            Expect (TK_DOTDOT);
            Emit_Add (Hi_R, Hi_T);
         end if;

         CT := Common_Num_Ty (LT, Common_Num_Ty (Lo_T, Hi_T));
         Emit_Coerce (LR, LT, CT, LC);
         Emit_Coerce (Lo_R, Lo_T, CT, RC);
         Emit_Coerce (Hi_R, Hi_T, CT, RR);
         C1 := Fresh_Reg; C2 := Fresh_Reg; C3 := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, C1);
         if Is_Unsigned_Type (CT) then Buf_Put_Str (BUF_BODY, " = cmp_ge_u.");
         else Buf_Put_Str (BUF_BODY, " = cmp_ge_s."); end if;
         Emit_Pir_Scalar_Type (BUF_BODY, CT);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, LC);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, RC);
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, C2);
         if Is_Unsigned_Type (CT) then Buf_Put_Str (BUF_BODY, " = cmp_le_u.");
         else Buf_Put_Str (BUF_BODY, " = cmp_le_s."); end if;
         Emit_Pir_Scalar_Type (BUF_BODY, CT);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, LC);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, RR);
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, C3);
         Buf_Put_Str (BUF_BODY, " = and.i8 ");
         Buf_Put_Reg (BUF_BODY, C1);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, C2);
         Buf_Put_Str (BUF_BODY, "\n");
         if Is_Not_In then
            Not_R := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Not_R);
            Buf_Put_Str (BUF_BODY, " = cmp_eq.i8 ");
            Buf_Put_Reg (BUF_BODY, C3);
            Buf_Put_Str (BUF_BODY, ", 0\n");
            C3 := Not_R;
         end if;
         Out_Reg := C3; Out_Ty := TID_BOOL;
         return;
      end if;

      Op := Peek_Kind (0);
      if Op = TK_EQ or Op = TK_NE or Op = TK_LT or Op = TK_LE or Op = TK_GT or Op = TK_GE then
         T_Pos := T_Pos + 1;
         Saved := Cur_Target_Ty;
         if Op = TK_EQ or Op = TK_NE then
            Cur_Target_Ty := LT;
         end if;
         Emit_Add (RR, RT);
         Cur_Target_Ty := Saved;

         -- Overloaded comparison operator on record/composite types
         if Types (LT).Kind = TYK_RECORD or Types (RT).Kind = TYK_RECORD then
            if Op = TK_EQ then UFid := Find_Binop_Func ("=", LT, RT);
            elsif Op = TK_NE then UFid := Find_Binop_Func ("=", LT, RT);
            elsif Op = TK_LT then UFid := Find_Binop_Func ("<", LT, RT);
            elsif Op = TK_LE then UFid := Find_Binop_Func ("<=", LT, RT);
            elsif Op = TK_GT then UFid := Find_Binop_Func (">", LT, RT);
            else UFid := Find_Binop_Func (">=", LT, RT);
            end if;
            if UFid >= 0 then
               Emit_User_Binop (UFid, LR, LT, RR, RT, Res, Out_Ty);
               if Op = TK_NE then
                  Not_R := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Not_R);
                  Buf_Put_Str (BUF_BODY, " = cmp_eq.i8 ");
                  Buf_Put_Reg (BUF_BODY, Res);
                  Buf_Put_Str (BUF_BODY, ", 0\n");
                  Res := Not_R;
                  Out_Ty := TID_BOOL;
               end if;
               Out_Reg := Res;
               return;
            end if;
         end if;

         -- Aggregate comparison (String, Array, Record)
         if Is_Agg_Type (LT) or Is_Agg_Type (RT) then
            Emit_Agg_Cmp (Op, LR, LT, RR, RT, Out_Reg);
            Out_Ty := TID_BOOL;
            return;
         end if;

         -- Pointer comparison
         if Types (LT).Kind = TYK_PTR or Types (RT).Kind = TYK_PTR then
            Res := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Res);
            case Op is
               when TK_EQ => Buf_Put_Str (BUF_BODY, " = cmp_eq.ptr ");
               when TK_NE => Buf_Put_Str (BUF_BODY, " = cmp_ne.ptr ");
               when TK_LT => Buf_Put_Str (BUF_BODY, " = cmp_lt_u.ptr ");
               when TK_LE => Buf_Put_Str (BUF_BODY, " = cmp_le_u.ptr ");
               when TK_GT => Buf_Put_Str (BUF_BODY, " = cmp_gt_u.ptr ");
               when others => Buf_Put_Str (BUF_BODY, " = cmp_ge_u.ptr ");
            end case;
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, RR);
            Buf_Put_Str (BUF_BODY, "\n");
            Out_Reg := Res;
            Out_Ty  := TID_BOOL;
            return;
         end if;

         CT := Common_Num_Ty (LT, RT);
         Emit_Coerce (LR, LT, CT, LC);
         Emit_Coerce (RR, RT, CT, RC);
         Res := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Res);
         if Is_Float_Type (CT) then
            case Op is
               when TK_EQ => Buf_Put_Str (BUF_BODY, " = fcmp_oeq.");
               when TK_NE => Buf_Put_Str (BUF_BODY, " = fcmp_une.");
               when TK_LT => Buf_Put_Str (BUF_BODY, " = fcmp_olt.");
               when TK_LE => Buf_Put_Str (BUF_BODY, " = fcmp_ole.");
               when TK_GT => Buf_Put_Str (BUF_BODY, " = fcmp_ogt.");
               when others => Buf_Put_Str (BUF_BODY, " = fcmp_oge.");
            end case;
         else
            case Op is
               when TK_EQ => Buf_Put_Str (BUF_BODY, " = cmp_eq.");
               when TK_NE => Buf_Put_Str (BUF_BODY, " = cmp_ne.");
               when TK_LT =>
                  if Is_Unsigned_Type (CT) then Buf_Put_Str (BUF_BODY, " = cmp_lt_u.");
                  else Buf_Put_Str (BUF_BODY, " = cmp_lt_s."); end if;
               when TK_LE =>
                  if Is_Unsigned_Type (CT) then Buf_Put_Str (BUF_BODY, " = cmp_le_u.");
                  else Buf_Put_Str (BUF_BODY, " = cmp_le_s."); end if;
               when TK_GT =>
                  if Is_Unsigned_Type (CT) then Buf_Put_Str (BUF_BODY, " = cmp_gt_u.");
                  else Buf_Put_Str (BUF_BODY, " = cmp_gt_s."); end if;
               when others =>
                  if Is_Unsigned_Type (CT) then Buf_Put_Str (BUF_BODY, " = cmp_ge_u.");
                  else Buf_Put_Str (BUF_BODY, " = cmp_ge_s."); end if;
            end case;
         end if;
         Emit_Pir_Scalar_Type (BUF_BODY, CT);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, LC);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, RC);
         Buf_Put_Str (BUF_BODY, "\n");
         Out_Reg := Res;
         Out_Ty  := TID_BOOL;
         return;
      end if;
      Out_Reg := LR;
      Out_Ty  := LT;
   end Emit_Rel;

   procedure Emit_Expr (Out_Reg : out Integer; Out_Ty : out Integer) is
      LR, LT, RR, RT, CT, LC, RC, Res, Op : Integer := 0;
      Slot, Rhs_B, End_B : Integer := 0;
   begin
      Emit_Rel (LR, LT);
      while Peek_Kind (0) = TK_AND or Peek_Kind (0) = TK_OR or Peek_Kind (0) = TK_XOR loop
         Op := Peek_Kind (0);
         T_Pos := T_Pos + 1;
         if Op = TK_AND and Peek_Kind (0) = TK_THEN then
            T_Pos := T_Pos + 1;
         elsif Op = TK_OR and Peek_Kind (0) = TK_ELSE then
            T_Pos := T_Pos + 1;
         end if;

         if (Op = TK_AND or Op = TK_OR) and Types (LT).Kind = TYK_BOOL then
            Slot  := Emit_Alloca (TID_BOOL);
            Rhs_B := Fresh_Blk;
            End_B := Fresh_Blk;
            Buf_Put_Str (BUF_BODY, "    store.i8 ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Slot);
            Buf_Put_Str (BUF_BODY, ", align 1\n    br ");
            Buf_Put_Reg (BUF_BODY, LR);
            Buf_Put_Str (BUF_BODY, ", ");
            if Op = TK_AND then
               Buf_Put_Lbl (BUF_BODY, Rhs_B);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Lbl (BUF_BODY, End_B);
            else
               Buf_Put_Lbl (BUF_BODY, End_B);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Lbl (BUF_BODY, Rhs_B);
            end if;
            Buf_Put_Str (BUF_BODY, "\n");

            Emit_Label (Rhs_B);
            Emit_Rel (RR, RT);
            Emit_Coerce (RR, RT, TID_BOOL, RC);
            Buf_Put_Str (BUF_BODY, "    store.i8 ");
            Buf_Put_Reg (BUF_BODY, RC);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Slot);
            Buf_Put_Str (BUF_BODY, ", align 1\n    jmp ");
            Buf_Put_Lbl (BUF_BODY, End_B);
            Buf_Put_Str (BUF_BODY, "\n");

            Emit_Label (End_B);
            Emit_Load (Slot, TID_BOOL, Res);
            LR := Res;
            LT := TID_BOOL;
         else
            Emit_Rel (RR, RT);
            if Types (LT).Kind = TYK_RECORD or Types (RT).Kind = TYK_RECORD then
               if Op = TK_AND then CT := Find_Binop_Func ("and", LT, RT);
               elsif Op = TK_OR then CT := Find_Binop_Func ("or", LT, RT);
               else CT := Find_Binop_Func ("xor", LT, RT); end if;
               if CT >= 0 then
                  Emit_User_Binop (CT, LR, LT, RR, RT, Res, LT);
                  LR := Res;
               else
                  CT := Common_Num_Ty (LT, RT);
                  Emit_Coerce (LR, LT, CT, LC);
                  Emit_Coerce (RR, RT, CT, RC);
                  Res := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Res);
                  if Op = TK_AND then Buf_Put_Str (BUF_BODY, " = and.");
                  elsif Op = TK_OR then Buf_Put_Str (BUF_BODY, " = or.");
                  else Buf_Put_Str (BUF_BODY, " = xor."); end if;
                  Emit_Pir_Scalar_Type (BUF_BODY, CT); Buf_Put_Str (BUF_BODY, " ");
                  Buf_Put_Reg (BUF_BODY, LC); Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, RC); Buf_Put_Str (BUF_BODY, "\n");
                  LR := Res; LT := CT;
               end if;
            else
               CT := Common_Num_Ty (LT, RT);
               Emit_Coerce (LR, LT, CT, LC);
               Emit_Coerce (RR, RT, CT, RC);
               Res := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Res);
               if Op = TK_AND then Buf_Put_Str (BUF_BODY, " = and.");
               elsif Op = TK_OR then Buf_Put_Str (BUF_BODY, " = or.");
               else Buf_Put_Str (BUF_BODY, " = xor."); end if;
               Emit_Pir_Scalar_Type (BUF_BODY, CT);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Reg (BUF_BODY, LC);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, RC);
               Buf_Put_Str (BUF_BODY, "\n");
               LR := Res;
               LT := CT;
            end if;
         end if;
      end loop;
      Out_Reg := LR;
      Out_Ty  := LT;
   end Emit_Expr;

   -- =========================================================================
   -- Statements & Exception Handling Blocks
   -- =========================================================================

   procedure Emit_Stmt_List is
   begin
      while Peek_Kind (0) /= TK_END and Peek_Kind (0) /= TK_ELSE
            and Peek_Kind (0) /= TK_ELSIF and Peek_Kind (0) /= TK_WHEN
            and Peek_Kind (0) /= TK_EXCEPTION and Peek_Kind (0) /= TK_EOF loop
         if Blk_Term then
            Emit_Label (Fresh_Blk);
         end if;
         Emit_Stmt;
      end loop;
   end Emit_Stmt_List;

   -- Emit `begin <stmts> [exception when ...] end [Name];`
   procedure Emit_Handled_Seq (Allow_End_Ident : Boolean) is
      Has_Exc : Boolean := False;
      Jb_Slot, Sp_A, Sp_V, Sp64, Stk_A, Slot_A, Next_Sp, Rc_R, Is_Z : Integer := 0;
      Try_B, Exc_B, End_B, Re_B, Arm_B : Integer := 0;
      Cur_A, Cur_V, Eq_R, Next_T : Integer := 0;
      Saved_Pos : Integer := 0;
      Nest, Sid, Pid, NOff, NLen, Exc_Id : Integer := 0;
      Is_Oth : Boolean := False;
   begin
      Expect (TK_BEGIN);

      -- Quick scan ahead at depth 0 to check if an `exception` section exists before matching `end`
      Saved_Pos := T_Pos;
      Nest := 0;
      while Peek_Kind (0) /= TK_EOF loop
         if Peek_Kind (0) = TK_BEGIN then
            Nest := Nest + 1;
            T_Pos := T_Pos + 1;
         elsif Peek_Kind (0) = TK_END then
            T_Pos := T_Pos + 1;
            if Peek_Kind (0) = TK_IF or Peek_Kind (0) = TK_LOOP
               or Peek_Kind (0) = TK_CASE or Peek_Kind (0) = TK_RECORD
               or Peek_Kind (0) = TK_SELECT or Peek_Kind (0) = TK_ACCEPT then
               T_Pos := T_Pos + 1;
            elsif Nest = 0 then
               exit;
            else
               Nest := Nest - 1;
            end if;
         elsif Peek_Kind (0) = TK_EXCEPTION and Nest = 0 then
            Has_Exc := True;
            exit;
         else
            T_Pos := T_Pos + 1;
         end if;
      end loop;
      T_Pos := Saved_Pos;

      if not Has_Exc then
         Emit_Stmt_List;
         Expect (TK_END);
         if Allow_End_Ident and (Peek_Kind (0) = TK_IDENT or Peek_Kind (0) = TK_STR) then
            T_Pos := T_Pos + 1;
         end if;
         Expect (TK_SEMI);
         return;
      end if;

      -- Set up _setjmp exception frame
      Ensure_Exc_Rt;
      Jb_Slot := Fresh_Reg;
      Buf_Put_Str (BUF_ALLOC, "    ");
      Buf_Put_Reg (BUF_ALLOC, Jb_Slot);
      Buf_Put_Str (BUF_ALLOC, " = alloca array(512, i8), align 16\n");

      Sp_A    := Fresh_Reg;
      Sp_V    := Fresh_Reg;
      Sp64    := Fresh_Reg;
      Stk_A   := Fresh_Reg;
      Slot_A  := Fresh_Reg;
      Next_Sp := Fresh_Reg;
      Rc_R    := Fresh_Reg;
      Is_Z    := Fresh_Reg;
      Try_B   := Fresh_Blk;
      Exc_B   := Fresh_Blk;
      End_B   := Fresh_Blk;

      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Sp_A);
      Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_sp\n    ");
      Buf_Put_Reg (BUF_BODY, Sp_V);
      Buf_Put_Str (BUF_BODY, " = load.i32 ");
      Buf_Put_Reg (BUF_BODY, Sp_A);
      Buf_Put_Str (BUF_BODY, ", align 4\n    ");
      Buf_Put_Reg (BUF_BODY, Sp64);
      Buf_Put_Str (BUF_BODY, " = sext.i64 ");
      Buf_Put_Reg (BUF_BODY, Sp_V);
      Buf_Put_Str (BUF_BODY, "\n    ");
      Buf_Put_Reg (BUF_BODY, Stk_A);
      Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_stk\n    ");
      Buf_Put_Reg (BUF_BODY, Slot_A);
      Buf_Put_Str (BUF_BODY, " = elem_ptr ptr, ");
      Buf_Put_Reg (BUF_BODY, Stk_A);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Sp64);
      Buf_Put_Str (BUF_BODY, "\n    store.ptr ");
      Buf_Put_Reg (BUF_BODY, Jb_Slot);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Slot_A);
      Buf_Put_Str (BUF_BODY, ", align 8\n    ");
      Buf_Put_Reg (BUF_BODY, Next_Sp);
      Buf_Put_Str (BUF_BODY, " = add.i32 ");
      Buf_Put_Reg (BUF_BODY, Sp_V);
      Buf_Put_Str (BUF_BODY, ", 1\n    store.i32 ");
      Buf_Put_Reg (BUF_BODY, Next_Sp);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Sp_A);
      Buf_Put_Str (BUF_BODY, ", align 4\n    ");
      Buf_Put_Reg (BUF_BODY, Rc_R);
      Buf_Put_Str (BUF_BODY, " = call @_setjmp(");
      Buf_Put_Reg (BUF_BODY, Jb_Slot);
      Buf_Put_Str (BUF_BODY, ")\n    ");
      Buf_Put_Reg (BUF_BODY, Is_Z);
      Buf_Put_Str (BUF_BODY, " = cmp_eq.i32 ");
      Buf_Put_Reg (BUF_BODY, Rc_R);
      Buf_Put_Str (BUF_BODY, ", 0\n    br ");
      Buf_Put_Reg (BUF_BODY, Is_Z);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, Try_B);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, Exc_B);
      Buf_Put_Str (BUF_BODY, "\n");

      Emit_Label (Try_B);
      Cur_Exc_Depth := Cur_Exc_Depth + 1;
      Emit_Stmt_List;
      Cur_Exc_Depth := Cur_Exc_Depth - 1;
      if not Blk_Term then
         Emit_Exc_Pop;
         Buf_Put_Str (BUF_BODY, "    jmp ");
         Buf_Put_Lbl (BUF_BODY, End_B);
         Buf_Put_Str (BUF_BODY, "\n");
      end if;

      Expect (TK_EXCEPTION);
      Emit_Label (Exc_B);
      Cur_A := Fresh_Reg;
      Cur_V := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Cur_A);
      Buf_Put_Str (BUF_BODY, " = addr @__ada_exc_cur\n    ");
      Buf_Put_Reg (BUF_BODY, Cur_V);
      Buf_Put_Str (BUF_BODY, " = load.i32 ");
      Buf_Put_Reg (BUF_BODY, Cur_A);
      Buf_Put_Str (BUF_BODY, ", align 4\n");

      while Match (TK_WHEN) loop
         Is_Oth := False;
         Arm_B  := Fresh_Blk;
         Next_T := Fresh_Blk;
         if Match (TK_OTHERS) then
            Is_Oth := True;
            Expect (TK_ARROW);
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, Arm_B);
            Buf_Put_Str (BUF_BODY, "\n");
         else
            -- Check one or more exception choices separated by '|'
            loop
               Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
               Exc_Id := 0;
               if Sid >= 0 and Syms (Sid).Kind = SK_EXC then
                  Exc_Id := Integer (Syms (Sid).Const_Val);
               end if;
               Eq_R := Fresh_Reg;
               Re_B := Fresh_Blk;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Eq_R);
               Buf_Put_Str (BUF_BODY, " = cmp_eq.i32 ");
               Buf_Put_Reg (BUF_BODY, Cur_V);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Int (BUF_BODY, Long_Integer (Exc_Id));
               Buf_Put_Str (BUF_BODY, "\n    br ");
               Buf_Put_Reg (BUF_BODY, Eq_R);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Lbl (BUF_BODY, Arm_B);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Lbl (BUF_BODY, Re_B);
               Buf_Put_Str (BUF_BODY, "\n");
               Emit_Label (Re_B);
               exit when not Match (TK_PIPE);
            end loop;
            Expect (TK_ARROW);
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, Next_T);
            Buf_Put_Str (BUF_BODY, "\n");
         end if;

         Emit_Label (Arm_B);
         Emit_Stmt_List;
         if not Blk_Term then
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, End_B);
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
         Emit_Label (Next_T);
         if Is_Oth then
            exit;
         end if;
      end loop;

      -- Unhandled by any handler: re-raise!
      if not Is_Oth then
         Emit_Raise_Id (0);
      else
         Buf_Put_Str (BUF_BODY, "    jmp ");
         Buf_Put_Lbl (BUF_BODY, End_B);
         Buf_Put_Str (BUF_BODY, "\n");
      end if;

      Expect (TK_END);
      if Allow_End_Ident and (Peek_Kind (0) = TK_IDENT or Peek_Kind (0) = TK_STR) then
         T_Pos := T_Pos + 1;
      end if;
      Expect (TK_SEMI);
      Emit_Label (End_B);
   end Emit_Handled_Seq;

   procedure Emit_If_Stmt_Ex (Is_Elsif : Boolean) is
      Cond_R, Cond_T, Cond_B, Saved_Tgt : Integer := 0;
      Then_B, Else_B, End_B  : Integer := 0;
      Then_Term, Else_Term   : Boolean := False;
      Has_Else               : Boolean := False;
   begin
      if Is_Elsif then
         Expect (TK_ELSIF);
      else
         Expect (TK_IF);
      end if;
      Saved_Tgt := Cur_Target_Ty;
      Cur_Target_Ty := TID_BOOL;
      Emit_Expr (Cond_R, Cond_T);
      Cur_Target_Ty := Saved_Tgt;
      Emit_Coerce (Cond_R, Cond_T, TID_BOOL, Cond_B);
      Expect (TK_THEN);

      Then_B := Fresh_Blk;
      Else_B := Fresh_Blk;
      End_B  := Fresh_Blk;

      Buf_Put_Str (BUF_BODY, "    br ");
      Buf_Put_Reg (BUF_BODY, Cond_B);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, Then_B);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, Else_B);
      Buf_Put_Str (BUF_BODY, "\n");

      Emit_Label (Then_B);
      Emit_Stmt_List;
      Then_Term := Blk_Term;
      if not Then_Term then
         Buf_Put_Str (BUF_BODY, "    jmp ");
         Buf_Put_Lbl (BUF_BODY, End_B);
         Buf_Put_Str (BUF_BODY, "\n");
      end if;

      Emit_Label (Else_B);
      if Peek_Kind (0) = TK_ELSIF then
         Emit_If_Stmt_Ex (True);
         Has_Else := True;
         Else_Term := Blk_Term;
         if not Else_Term then
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, End_B);
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
         if not (Then_Term and Else_Term) then
            Emit_Label (End_B);
         else
            Blk_Term := True;
         end if;
         return;
      elsif Match (TK_ELSE) then
         Has_Else := True;
         Emit_Stmt_List;
         Else_Term := Blk_Term;
         if not Else_Term then
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, End_B);
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
      else
         Buf_Put_Str (BUF_BODY, "    jmp ");
         Buf_Put_Lbl (BUF_BODY, End_B);
         Buf_Put_Str (BUF_BODY, "\n");
      end if;

      Expect (TK_END);
      Expect (TK_IF);
      Expect (TK_SEMI);

      if not (Then_Term and Has_Else and Else_Term) then
         Emit_Label (End_B);
      else
         Blk_Term := True;
      end if;
   end Emit_If_Stmt_Ex;

   procedure Emit_If_Stmt is
   begin
      Emit_If_Stmt_Ex (False);
   end Emit_If_Stmt;

   procedure Emit_While_Stmt (Lbl_Off : Integer; Lbl_Len : Integer) is
      Cond_B, Body_B, Exit_B : Integer := 0;
      Cond_R, Cond_T, CB     : Integer := 0;
   begin
      Expect (TK_WHILE);
      Cond_B := Fresh_Blk;
      Body_B := Fresh_Blk;
      Exit_B := Fresh_Blk;

      Buf_Put_Str (BUF_BODY, "    jmp ");
      Buf_Put_Lbl (BUF_BODY, Cond_B);
      Buf_Put_Str (BUF_BODY, "\n");

      Emit_Label (Cond_B);
      Cond_T := Cur_Target_Ty;
      Cur_Target_Ty := TID_BOOL;
      Emit_Expr (Cond_R, CB);
      Cur_Target_Ty := Cond_T;
      Cond_T := CB;
      Emit_Coerce (Cond_R, Cond_T, TID_BOOL, CB);
      Expect (TK_LOOP);

      Buf_Put_Str (BUF_BODY, "    br ");
      Buf_Put_Reg (BUF_BODY, CB);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, Body_B);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, Exit_B);
      Buf_Put_Str (BUF_BODY, "\n");

      Loop_Stk (Loop_Depth).Exit_Blk := Exit_B;
      Loop_Stk (Loop_Depth).Name_Off := Lbl_Off;
      Loop_Stk (Loop_Depth).Name_Len := Lbl_Len;
      Loop_Stk (Loop_Depth).Exc_Base := Cur_Exc_Depth;
      Loop_Depth := Loop_Depth + 1;

      Emit_Label (Body_B);
      Emit_Stmt_List;
      if not Blk_Term then
         Buf_Put_Str (BUF_BODY, "    jmp ");
         Buf_Put_Lbl (BUF_BODY, Cond_B);
         Buf_Put_Str (BUF_BODY, "\n");
      end if;

      Loop_Depth := Loop_Depth - 1;
      Expect (TK_END);
      Expect (TK_LOOP);
      if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
      Expect (TK_SEMI);

      Emit_Label (Exit_B);
   end Emit_While_Stmt;

   -- Wrap-safe Ada for loop (handles Integer'Last, A'Range, Type_Name, Subtype range Lo .. Hi)
   procedure Emit_For_Stmt (Lbl_Off : Integer; Lbl_Len : Integer) is
      V_Off, V_Len : Integer := 0;
      Is_Rev       : Boolean := False;
      Lo_R, Lo_T   : Integer := 0;
      Hi_R, Hi_T   : Integer := 0;
      Loop_Ty      : Integer := TID_I32;
      Cur_Slot, Bound_Slot, Var_Slot, Saved_Syms, Sid, Pid, NOff, NLen : Integer := 0;
      Body_B, Step_B, Exit_B : Integer := 0;
      Cur_V, Bnd_V, Cmp_R, Nxt_V, Lo_C, Hi_C : Integer := 0;
      Saved, Addr_R, Arr_T, SP, SF, SL, SLen, STy : Integer := 0;
      Got_Bounds   : Boolean := False;
   begin
      Expect (TK_FOR);
      V_Off := Toks (T_Pos).Off;
      V_Len := Toks (T_Pos).Len;
      Expect (TK_IDENT);
      Expect (TK_IN);
      Is_Rev := Match (TK_REVERSE);

      -- Check for `Type_Name range Lo .. Hi`, bare `Type_Name`, or `Arr'Range`
      Saved := T_Pos;
      if Peek_Kind (0) = TK_IDENT then
         Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
         if Sid >= 0 and Syms (Sid).Kind = SK_TYPE then
            STy := Syms (Sid).Ty_Id;
            if Match (TK_RANGE) then
               Emit_Expr (Lo_R, Lo_T);
               Expect (TK_DOTDOT);
               Emit_Expr (Hi_R, Hi_T);
               Loop_Ty    := STy;
               Got_Bounds := True;
            elsif Peek_Kind (0) = TK_LOOP then
               Lo_R := Fresh_Reg; Hi_R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Lo_R);
               Buf_Put_Str (BUF_BODY, " = const.");
               Emit_Pir_Scalar_Type (BUF_BODY, STy);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Int (BUF_BODY, Types (STy).Range_Lo);
               Buf_Put_Str (BUF_BODY, "\n    ");
               Buf_Put_Reg (BUF_BODY, Hi_R);
               Buf_Put_Str (BUF_BODY, " = const.");
               Emit_Pir_Scalar_Type (BUF_BODY, STy);
               Buf_Put_Str (BUF_BODY, " ");
               Buf_Put_Int (BUF_BODY, Types (STy).Range_Hi);
               Buf_Put_Str (BUF_BODY, "\n");
               Lo_T := STy; Hi_T := STy; Loop_Ty := STy;
               Got_Bounds := True;
            else
               T_Pos := Saved;
            end if;
         else
            T_Pos := Saved;
         end if;
      end if;

      if not Got_Bounds then
         -- Check for `<lvalue>'Range`
         Saved := T_Pos;
         if Peek_Kind (0) = TK_IDENT then
            Emit_Lval (Addr_R, Arr_T);
            if Match (TK_TICK) then
               if Peek_Kind (0) = TK_RANGE or (Peek_Kind (0) = TK_IDENT and Pool_Eq_Str_CI (Toks (T_Pos).Off, Toks (T_Pos).Len, "range")) then
                  T_Pos := T_Pos + 1;
                  if Match (TK_LPAREN) then
                     SP := Integer (Eval_Const_Expr);
                     Expect (TK_RPAREN);
                  else
                     SP := 1;
                  end if;
                  if Types (Arr_T).Kind = TYK_ARRAY and SP = 2 then
                     Lo_R := Fresh_Reg; Hi_R := Fresh_Reg;
                     Buf_Put_Str (BUF_BODY, "    ");
                     Buf_Put_Reg (BUF_BODY, Lo_R);
                     Buf_Put_Str (BUF_BODY, " = const.i32 ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Types (Arr_T).Arr_Lo2));
                     Buf_Put_Str (BUF_BODY, "\n    ");
                     Buf_Put_Reg (BUF_BODY, Hi_R);
                     Buf_Put_Str (BUF_BODY, " = const.i32 ");
                     Buf_Put_Int (BUF_BODY, Long_Integer (Types (Arr_T).Arr_Lo2 + Types (Arr_T).Arr_Len2 - 1));
                     Buf_Put_Str (BUF_BODY, "\n");
                     Lo_T := TID_I32; Hi_T := TID_I32; Loop_Ty := TID_I32;
                  else
                     Emit_Array_Parts (Addr_R, Arr_T, SP, SF, SL, SLen);
                     Emit_Coerce (SF, TID_I64, TID_I32, Lo_R);
                     Emit_Coerce (SL, TID_I64, TID_I32, Hi_R);
                     Lo_T := TID_I32; Hi_T := TID_I32; Loop_Ty := TID_I32;
                  end if;
                  Got_Bounds := True;
               else
                  T_Pos := Saved;
               end if;
            else
               T_Pos := Saved;
            end if;
         end if;
      end if;

      if not Got_Bounds then
         Emit_Expr (Lo_R, Lo_T);
         Expect (TK_DOTDOT);
         Emit_Expr (Hi_R, Hi_T);
         Loop_Ty := Common_Num_Ty (Lo_T, Hi_T);
         if Types (Lo_T).Kind = TYK_U8 and Types (Hi_T).Kind = TYK_U8 then
            Loop_Ty := TID_U8;
         elsif Types (Lo_T).Kind = TYK_ENUM then
            Loop_Ty := Lo_T;
         end if;
      end if;
      Expect (TK_LOOP);

      Cur_Slot   := Emit_Alloca (Loop_Ty);
      Bound_Slot := Emit_Alloca (Loop_Ty);
      Var_Slot   := Emit_Alloca (Loop_Ty);

      Emit_Coerce (Lo_R, Lo_T, Loop_Ty, Lo_C);
      Emit_Coerce (Hi_R, Hi_T, Loop_Ty, Hi_C);

      Body_B := Fresh_Blk;
      Step_B := Fresh_Blk;
      Exit_B := Fresh_Blk;

      -- Guard empty range: if Lo > Hi then jump straight to Exit_B
      Cmp_R := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Cmp_R);
      if Is_Unsigned_Type (Loop_Ty) then Buf_Put_Str (BUF_BODY, " = cmp_le_u.");
      else Buf_Put_Str (BUF_BODY, " = cmp_le_s."); end if;
      Emit_Pir_Scalar_Type (BUF_BODY, Loop_Ty);
      Buf_Put_Str (BUF_BODY, " ");
      Buf_Put_Reg (BUF_BODY, Lo_C);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Reg (BUF_BODY, Hi_C);
      Buf_Put_Str (BUF_BODY, "\n");
      if Is_Rev then
         Emit_Store (Cur_Slot, Loop_Ty, Hi_C, Loop_Ty);
         Emit_Store (Bound_Slot, Loop_Ty, Lo_C, Loop_Ty);
      else
         Emit_Store (Cur_Slot, Loop_Ty, Lo_C, Loop_Ty);
         Emit_Store (Bound_Slot, Loop_Ty, Hi_C, Loop_Ty);
      end if;
      Buf_Put_Str (BUF_BODY, "    br ");
      Buf_Put_Reg (BUF_BODY, Cmp_R);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, Body_B);
      Buf_Put_Str (BUF_BODY, ", ");
      Buf_Put_Lbl (BUF_BODY, Exit_B);
      Buf_Put_Str (BUF_BODY, "\n");

      Emit_Label (Body_B);
      Emit_Load (Cur_Slot, Loop_Ty, Cur_V);
      Emit_Store (Var_Slot, Loop_Ty, Cur_V, Loop_Ty);

      Saved_Syms := Sym_Count;
      Sid := Add_Sym (V_Off, V_Len, SK_LOCAL, Loop_Ty);
      Syms (Sid).Reg_Id := Var_Slot;

      Loop_Stk (Loop_Depth).Exit_Blk := Exit_B;
      Loop_Stk (Loop_Depth).Name_Off := Lbl_Off;
      Loop_Stk (Loop_Depth).Name_Len := Lbl_Len;
      Loop_Stk (Loop_Depth).Exc_Base := Cur_Exc_Depth;
      Loop_Depth := Loop_Depth + 1;

      Emit_Stmt_List;
      if not Blk_Term then
         -- Wrap-safe end check: if Cur == Bound then Exit_B else Step_B
         Emit_Load (Cur_Slot, Loop_Ty, Cur_V);
         Emit_Load (Bound_Slot, Loop_Ty, Bnd_V);
         Cmp_R := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Cmp_R);
         Buf_Put_Str (BUF_BODY, " = cmp_eq.");
         Emit_Pir_Scalar_Type (BUF_BODY, Loop_Ty);
         Buf_Put_Str (BUF_BODY, " ");
         Buf_Put_Reg (BUF_BODY, Cur_V);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Bnd_V);
         Buf_Put_Str (BUF_BODY, "\n    br ");
         Buf_Put_Reg (BUF_BODY, Cmp_R);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Lbl (BUF_BODY, Exit_B);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Lbl (BUF_BODY, Step_B);
         Buf_Put_Str (BUF_BODY, "\n");
      end if;

      Emit_Label (Step_B);
      Emit_Load (Cur_Slot, Loop_Ty, Cur_V);
      Nxt_V := Fresh_Reg;
      Buf_Put_Str (BUF_BODY, "    ");
      Buf_Put_Reg (BUF_BODY, Nxt_V);
      if Is_Rev then Buf_Put_Str (BUF_BODY, " = sub.");
      else Buf_Put_Str (BUF_BODY, " = add."); end if;
      Emit_Pir_Scalar_Type (BUF_BODY, Loop_Ty);
      Buf_Put_Str (BUF_BODY, " ");
      Buf_Put_Reg (BUF_BODY, Cur_V);
      Buf_Put_Str (BUF_BODY, ", 1\n");
      Emit_Store (Cur_Slot, Loop_Ty, Nxt_V, Loop_Ty);
      Buf_Put_Str (BUF_BODY, "    jmp ");
      Buf_Put_Lbl (BUF_BODY, Body_B);
      Buf_Put_Str (BUF_BODY, "\n");

      Loop_Depth := Loop_Depth - 1;
      Sym_Count  := Saved_Syms;

      Expect (TK_END);
      Expect (TK_LOOP);
      if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
      Expect (TK_SEMI);

      Emit_Label (Exit_B);
   end Emit_For_Stmt;

   procedure Emit_Case_Stmt is
      Scrut_R, Scrut_T, SV : Integer := 0;
      Arm_Blk  : array (0 .. 127) of Integer;
      Arm_Tok  : array (0 .. 127) of Integer;
      Arm_Cnt  : Integer := 0;
      Pat_Lo   : array (0 .. 511) of Long_Integer;
      Pat_Hi   : array (0 .. 511) of Long_Integer;
      Pat_Arm  : array (0 .. 511) of Integer;
      Pat_Rng  : array (0 .. 511) of Boolean;
      Pat_Cnt  : Integer := 0;
      Has_Def  : Boolean := False;
      Def_Tok  : Integer := 0;
      Def_B    : Integer := 0;
      End_B    : Integer := 0;
      After_Case : Integer := 0;
      Nest     : Integer := 0;
      Lo_V, Hi_V : Long_Integer := 0;
      Is_R     : Boolean := False;
      Saved_C, CSid, CPid, CNOff, CNLen, CTy : Integer := 0;
   begin
      Expect (TK_CASE);
      Emit_Expr (Scrut_R, Scrut_T);
      Emit_Coerce (Scrut_R, Scrut_T, TID_I64, SV);
      Expect (TK_IS);

      while Peek_Kind (0) = TK_WHEN loop
         T_Pos := T_Pos + 1;
         if Match (TK_OTHERS) then
            Expect (TK_ARROW);
            Has_Def := True;
            Def_Tok := T_Pos;
         else
            Arm_Blk (Arm_Cnt) := Fresh_Blk;
            loop
               Saved_C := T_Pos;
               Is_R := False;
               CSid := -1;
               if Peek_Kind (0) = TK_IDENT then
                  Resolve_Qual_Sym (CSid, CPid, CNOff, CNLen);
                  if CSid >= 0 and Syms (CSid).Kind = SK_TYPE and Peek_Kind (0) /= TK_TICK and Peek_Kind (0) /= TK_LPAREN then
                     CTy  := Syms (CSid).Ty_Id;
                     Lo_V := Types (CTy).Range_Lo;
                     Hi_V := Types (CTy).Range_Hi;
                     Is_R := (Hi_V > Lo_V);
                  else
                     T_Pos := Saved_C;
                     CSid  := -1;
                  end if;
               end if;
               if CSid < 0 then
                  Lo_V := Eval_Const_Expr;
                  Hi_V := Lo_V;
                  if Match (TK_DOTDOT) then
                     Hi_V := Eval_Const_Expr;
                     Is_R := True;
                  end if;
               end if;
               -- Skip duplicate/overlapping switch case constants
               if Pat_Cnt < 512 then
                  CTy := 0;
                  for K in 0 .. Pat_Cnt - 1 loop
                     if Lo_V <= Pat_Hi (K) and Hi_V >= Pat_Lo (K) then
                        CTy := 1;
                        exit;
                     end if;
                  end loop;
                  if CTy = 0 then
                     Pat_Lo  (Pat_Cnt) := Lo_V;
                     Pat_Hi  (Pat_Cnt) := Hi_V;
                     Pat_Arm (Pat_Cnt) := Arm_Cnt;
                     Pat_Rng (Pat_Cnt) := Is_R;
                     Pat_Cnt := Pat_Cnt + 1;
                  end if;
               end if;
               exit when not Match (TK_PIPE);
            end loop;
            Expect (TK_ARROW);
            Arm_Tok (Arm_Cnt) := T_Pos;
            Arm_Cnt := Arm_Cnt + 1;
         end if;

         Nest := 0;
         while Peek_Kind (0) /= TK_EOF loop
            if Peek_Kind (0) = TK_CASE then
               Nest := Nest + 1;
               T_Pos := T_Pos + 1;
            elsif Peek_Kind (0) = TK_END and Peek_Kind (1) = TK_CASE then
               if Nest = 0 then exit; end if;
               Nest := Nest - 1;
               T_Pos := T_Pos + 2;
            elsif Peek_Kind (0) = TK_WHEN and Nest = 0
                  and (T_Pos = 0 or Toks (T_Pos - 1).Kind /= TK_EXIT)
                  and (T_Pos < 2 or not (Toks (T_Pos - 2).Kind = TK_EXIT and Toks (T_Pos - 1).Kind = TK_IDENT))
            then
               exit;
            else
               T_Pos := T_Pos + 1;
            end if;
         end loop;
      end loop;

      Expect (TK_END);
      Expect (TK_CASE);
      Expect (TK_SEMI);
      After_Case := T_Pos;

      Def_B := Fresh_Blk;
      End_B := Fresh_Blk;

      if Pat_Cnt = 0 then
         Buf_Put_Str (BUF_BODY, "    jmp ");
         Buf_Put_Lbl (BUF_BODY, Def_B);
         Buf_Put_Str (BUF_BODY, "\n");
      else
         Buf_Put_Str (BUF_BODY, "    switch.i64 ");
         Buf_Put_Reg (BUF_BODY, SV);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Lbl (BUF_BODY, Def_B);
         Buf_Put_Str (BUF_BODY, "\n");
         for I in 0 .. Pat_Cnt - 1 loop
            if Pat_Rng (I) and Pat_Hi (I) > Pat_Lo (I) then
               Buf_Put_Str (BUF_BODY, "        .range_s ");
               Buf_Put_Int (BUF_BODY, Pat_Lo (I));
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Int (BUF_BODY, Pat_Hi (I));
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Lbl (BUF_BODY, Arm_Blk (Pat_Arm (I)));
               Buf_Put_Str (BUF_BODY, "\n");
            elsif not Pat_Rng (I) or Pat_Hi (I) = Pat_Lo (I) then
               Buf_Put_Str (BUF_BODY, "        .case ");
               Buf_Put_Int (BUF_BODY, Pat_Lo (I));
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Lbl (BUF_BODY, Arm_Blk (Pat_Arm (I)));
               Buf_Put_Str (BUF_BODY, "\n");
            end if;
         end loop;
         Buf_Put_Str (BUF_BODY, "    .endswitch\n");
      end if;

      for I in 0 .. Arm_Cnt - 1 loop
         Emit_Label (Arm_Blk (I));
         T_Pos := Arm_Tok (I);
         Emit_Stmt_List;
         if not Blk_Term then
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, End_B);
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
      end loop;

      Emit_Label (Def_B);
      if Has_Def then
         T_Pos := Def_Tok;
         Emit_Stmt_List;
      end if;
      if not Blk_Term then
         Buf_Put_Str (BUF_BODY, "    jmp ");
         Buf_Put_Lbl (BUF_BODY, End_B);
         Buf_Put_Str (BUF_BODY, "\n");
      end if;

      Emit_Label (End_B);
      T_Pos := After_Case;
   end Emit_Case_Stmt;

   function Is_Assign_Ahead return Boolean is
      J     : Integer := T_Pos;
      Depth : Integer := 0;
   begin
      if Peek_Kind (0) /= TK_IDENT then
         return False;
      end if;
      J := J + 1;
      while J < Tok_Count loop
         if Toks (J).Kind = TK_LPAREN or Toks (J).Kind = TK_LBRACK then
            Depth := Depth + 1;
            J := J + 1;
         elsif Toks (J).Kind = TK_RPAREN or Toks (J).Kind = TK_RBRACK then
            if Depth = 0 then return False; end if;
            Depth := Depth - 1;
            J := J + 1;
         elsif Depth > 0 then
            J := J + 1;
         elsif Toks (J).Kind = TK_DOT then
            J := J + 2;
         elsif Toks (J).Kind = TK_ASSIGN then
            return True;
         else
            return False;
         end if;
      end loop;
      return False;
   end Is_Assign_Ahead;

   procedure Emit_Stmt is
      K : Integer := Peek_Kind (0);
      R, T, CR, Addr_R, Val_R, Val_T : Integer := 0;
      Body_B, Exit_B, Cont_B : Integer := 0;
      Saved_Syms, Saved_Use, Saved_Tgt : Integer := 0;
      Lbl_Off, Lbl_Len, Target_Idx, Sid, Pid, NOff, NLen, Exc_Id : Integer := 0;
      Is_Slice : Boolean := False;
   begin
      -- Optional <<Label>>
      if Match (TK_LTLT) then
         NOff := Toks (T_Pos).Off;
         NLen := Toks (T_Pos).Len;
         Expect (TK_IDENT);
         Expect (TK_GTGT);
         if not Blk_Term then
            Buf_Put_Str (BUF_BODY, "    jmp UL_");
            Buf_Put_Pool (BUF_BODY, NOff, NLen);
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
         Buf_Put_Str (BUF_BODY, "UL_");
         Buf_Put_Pool (BUF_BODY, NOff, NLen);
         Buf_Put_Str (BUF_BODY, ":\n");
         Blk_Term := False;
         return;
      end if;

      -- Labeled loop or block: Name : [for|while|loop|declare|begin]
      if K = TK_IDENT and Peek_Kind (1) = TK_COLON then
         Lbl_Off := Toks (T_Pos).Off;
         Lbl_Len := Toks (T_Pos).Len;
         T_Pos := T_Pos + 2;
         K := Peek_Kind (0);
         if K = TK_FOR then
            Emit_For_Stmt (Lbl_Off, Lbl_Len);
            return;
         elsif K = TK_WHILE then
            Emit_While_Stmt (Lbl_Off, Lbl_Len);
            return;
         elsif K = TK_LOOP then
            T_Pos := T_Pos + 1;
            Body_B := Fresh_Blk;
            Exit_B := Fresh_Blk;
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, Body_B);
            Buf_Put_Str (BUF_BODY, "\n");
            Loop_Stk (Loop_Depth).Exit_Blk := Exit_B;
            Loop_Stk (Loop_Depth).Name_Off := Lbl_Off;
            Loop_Stk (Loop_Depth).Name_Len := Lbl_Len;
            Loop_Stk (Loop_Depth).Exc_Base := Cur_Exc_Depth;
            Loop_Depth := Loop_Depth + 1;
            Emit_Label (Body_B);
            Emit_Stmt_List;
            if not Blk_Term then
               Buf_Put_Str (BUF_BODY, "    jmp ");
               Buf_Put_Lbl (BUF_BODY, Body_B);
               Buf_Put_Str (BUF_BODY, "\n");
            end if;
            Loop_Depth := Loop_Depth - 1;
            Expect (TK_END);
            Expect (TK_LOOP);
            if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
            Expect (TK_SEMI);
            Emit_Label (Exit_B);
            return;
         end if;
      end if;

      if K = TK_IF then
         Emit_If_Stmt;
      elsif K = TK_WHILE then
         Emit_While_Stmt (0, 0);
      elsif K = TK_FOR then
         Emit_For_Stmt (0, 0);
      elsif K = TK_LOOP then
         T_Pos := T_Pos + 1;
         Body_B := Fresh_Blk;
         Exit_B := Fresh_Blk;
         Buf_Put_Str (BUF_BODY, "    jmp ");
         Buf_Put_Lbl (BUF_BODY, Body_B);
         Buf_Put_Str (BUF_BODY, "\n");
         Loop_Stk (Loop_Depth).Exit_Blk := Exit_B;
         Loop_Stk (Loop_Depth).Name_Off := 0;
         Loop_Stk (Loop_Depth).Name_Len := 0;
         Loop_Stk (Loop_Depth).Exc_Base := Cur_Exc_Depth;
         Loop_Depth := Loop_Depth + 1;
         Emit_Label (Body_B);
         Emit_Stmt_List;
         if not Blk_Term then
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, Body_B);
            Buf_Put_Str (BUF_BODY, "\n");
         end if;
         Loop_Depth := Loop_Depth - 1;
         Expect (TK_END);
         Expect (TK_LOOP);
         if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
         Expect (TK_SEMI);
         Emit_Label (Exit_B);
      elsif K = TK_CASE then
         Emit_Case_Stmt;
      elsif K = TK_RETURN then
         T_Pos := T_Pos + 1;
         for I in 1 .. Cur_Exc_Depth loop
            Emit_Exc_Pop;
         end loop;
         if Match (TK_SEMI) then
            Emit_Frame_Restore;
            if In_Main_Func then
               R := Fresh_Reg; T := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, R); Buf_Put_Str (BUF_BODY, " = addr @__ada_s0_exit\n    ");
               Buf_Put_Reg (BUF_BODY, T); Buf_Put_Str (BUF_BODY, " = load.i32 "); Buf_Put_Reg (BUF_BODY, R);
               Buf_Put_Str (BUF_BODY, ", align 4\n    ret "); Buf_Put_Reg (BUF_BODY, T); Buf_Put_Str (BUF_BODY, "\n");
            elsif Cur_Ret_Ty = TID_VOID then
               Buf_Put_Str (BUF_BODY, "    ret\n");
            else
               Buf_Put_Str (BUF_BODY, "    ret 0\n");
            end if;
         else
            Saved_Tgt := Cur_Target_Ty;
            Cur_Target_Ty := Cur_Ret_Ty;
            Emit_Expr (R, T);
            Cur_Target_Ty := Saved_Tgt;
            Expect (TK_SEMI);
            if Cur_Sret_Reg /= 0 and Is_Agg_Type (Cur_Ret_Ty) then
               if Types (Cur_Ret_Ty).Kind = TYK_UARRAY then
                  -- Heap-clone returned unconstrained slice so slices of local stack arrays never dangle!
                  Ensure_Calloc;
                  Ensure_Memcpy;
                  Emit_Array_Parts (R, T, Addr_R, Val_R, Val_T, CR);
                  Body_B := Types (Types (Cur_Ret_Ty).Elem_Ty).Size;
                  if Body_B <= 0 then Body_B := 1; end if;
                  Exit_B := Fresh_Reg; Cont_B := Fresh_Reg; Exc_Id := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Exit_B);
                  Buf_Put_Str (BUF_BODY, " = mul.i64 "); Buf_Put_Reg (BUF_BODY, CR);
                  Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Int (BUF_BODY, Long_Integer (Body_B));
                  Buf_Put_Str (BUF_BODY, "\n    "); Buf_Put_Reg (BUF_BODY, Cont_B);
                  Buf_Put_Str (BUF_BODY, " = add.i64 "); Buf_Put_Reg (BUF_BODY, Exit_B);
                  Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Int (BUF_BODY, Long_Integer (Body_B));
                  Buf_Put_Str (BUF_BODY, "\n    "); Buf_Put_Reg (BUF_BODY, Exc_Id);
                  Buf_Put_Str (BUF_BODY, " = call @calloc("); Buf_Put_Reg (BUF_BODY, Cont_B);
                  Buf_Put_Str (BUF_BODY, ", 1)\n");
                  Sid := Fresh_Reg; Pid := Fresh_Blk; NOff := Fresh_Blk;
                  Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, Sid);
                  Buf_Put_Str (BUF_BODY, " = cmp_gt_s.i64 "); Buf_Put_Reg (BUF_BODY, Exit_B);
                  Buf_Put_Str (BUF_BODY, ", 0\n    br "); Buf_Put_Reg (BUF_BODY, Sid);
                  Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Lbl (BUF_BODY, Pid);
                  Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Lbl (BUF_BODY, NOff); Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Label (Pid);
                  NLen := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, NLen);
                  Buf_Put_Str (BUF_BODY, " = call @memcpy("); Buf_Put_Reg (BUF_BODY, Exc_Id);
                  Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, Addr_R);
                  Buf_Put_Str (BUF_BODY, ", "); Buf_Put_Reg (BUF_BODY, Exit_B);
                  Buf_Put_Str (BUF_BODY, ")\n    jmp "); Buf_Put_Lbl (BUF_BODY, NOff); Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Label (NOff);
                  Emit_Make_Slice (Cur_Sret_Reg, Exc_Id, Val_R, Val_T);
               else
                  Emit_Store (Cur_Sret_Reg, Cur_Ret_Ty, R, T);
               end if;
               Emit_Frame_Restore;
               Buf_Put_Str (BUF_BODY, "    ret\n");
            else
               Emit_Coerce (R, T, Cur_Ret_Ty, CR);
               Emit_Frame_Restore;
               Buf_Put_Str (BUF_BODY, "    ret ");
               Buf_Put_Reg (BUF_BODY, CR);
               Buf_Put_Str (BUF_BODY, "\n");
            end if;
         end if;
         Blk_Term := True;
      elsif K = TK_EXIT then
         T_Pos := T_Pos + 1;
         Target_Idx := Loop_Depth - 1;
         if Peek_Kind (0) = TK_IDENT then
            NOff := Toks (T_Pos).Off;
            NLen := Toks (T_Pos).Len;
            T_Pos := T_Pos + 1;
            for I in reverse 0 .. Loop_Depth - 1 loop
               if Loop_Stk (I).Name_Len > 0
                  and Pool_Eq_CI (Loop_Stk (I).Name_Off, Loop_Stk (I).Name_Len, NOff, NLen)
               then
                  Target_Idx := I;
                  exit;
               end if;
            end loop;
         end if;
         Exit_B := Loop_Stk (Target_Idx).Exit_Blk;
         if Match (TK_WHEN) then
            Emit_Expr (R, T);
            Emit_Coerce (R, T, TID_BOOL, CR);
            Expect (TK_SEMI);
            Cont_B := Fresh_Blk;
            Buf_Put_Str (BUF_BODY, "    br ");
            Buf_Put_Reg (BUF_BODY, CR);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Lbl (BUF_BODY, Exit_B);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Lbl (BUF_BODY, Cont_B);
            Buf_Put_Str (BUF_BODY, "\n");
            Emit_Label (Cont_B);
         else
            Expect (TK_SEMI);
            Buf_Put_Str (BUF_BODY, "    jmp ");
            Buf_Put_Lbl (BUF_BODY, Exit_B);
            Buf_Put_Str (BUF_BODY, "\n");
            Blk_Term := True;
         end if;
      elsif K = TK_RAISE then
         T_Pos := T_Pos + 1;
         Exc_Id := 0;
         if Peek_Kind (0) = TK_IDENT then
            Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
            if Sid >= 0 and Syms (Sid).Kind = SK_EXC then
               Exc_Id := Integer (Syms (Sid).Const_Val);
            else
               Exc_Id := 1;
            end if;
         end if;
         Expect (TK_SEMI);
         Emit_Raise_Id (Exc_Id);
      elsif K = TK_GOTO then
         T_Pos := T_Pos + 1;
         NOff := Toks (T_Pos).Off;
         NLen := Toks (T_Pos).Len;
         Expect (TK_IDENT);
         Expect (TK_SEMI);
         Buf_Put_Str (BUF_BODY, "    jmp UL_");
         Buf_Put_Pool (BUF_BODY, NOff, NLen);
         Buf_Put_Str (BUF_BODY, "\n");
         Blk_Term := True;
      elsif K = TK_NULL then
         T_Pos := T_Pos + 1;
         Expect (TK_SEMI);
      elsif K = TK_PRAGMA then
         while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
            T_Pos := T_Pos + 1;
         end loop;
         Expect (TK_SEMI);
      elsif K = TK_DECLARE or K = TK_BEGIN then
         Saved_Syms := Sym_Count;
         Saved_Use  := Use_Count;
         Target_Idx := Func_Count;
         if Match (TK_DECLARE) then
            while Peek_Kind (0) /= TK_BEGIN and Peek_Kind (0) /= TK_EOF loop
               Addr_R := Sym_Count;
               Parse_Decl_Item (False, True);
               -- If inside a function with nested subprograms, promote declare-block locals into its display frame!
               if Cur_Frame_Fid >= 0 and Cur_Frm_Slot >= 0 then
                  for S in Addr_R .. Sym_Count - 1 loop
                     if Syms (S).Kind = SK_LOCAL and Frame_Var_Cnt < 2047 then
                        Frame_Vars (Frame_Var_Cnt).Sym_Id    := S;
                        Frame_Vars (Frame_Var_Cnt).Field_Idx := Cur_Frm_Cnt;
                        Frame_Vars (Frame_Var_Cnt).Ty_Id     := Syms (S).Ty_Id;
                        Frame_Vars (Frame_Var_Cnt).Is_Ptr    := False;
                        Val_R := Fresh_Reg;
                        Buf_Put_Str (BUF_BODY, "    ");
                        Buf_Put_Reg (BUF_BODY, Val_R);
                        Buf_Put_Str (BUF_BODY, " = field_ptr @__frame_");
                        Buf_Put_Int (BUF_BODY, Long_Integer (Cur_Frame_Fid));
                        Buf_Put_Str (BUF_BODY, ", ");
                        Buf_Put_Reg (BUF_BODY, Cur_Frm_Slot);
                        Buf_Put_Str (BUF_BODY, ", ");
                        Buf_Put_Int (BUF_BODY, Long_Integer (Cur_Frm_Cnt));
                        Buf_Put_Str (BUF_BODY, "\n");
                        Emit_Load (Syms (S).Reg_Id, Syms (S).Ty_Id, Val_T);
                        Emit_Store (Val_R, Syms (S).Ty_Id, Val_T, Syms (S).Ty_Id);
                        Syms (S).Kind      := SK_FRAME_VAR;
                        Syms (S).Reg_Id    := Cur_Frm_Cnt;
                        Syms (S).Frame_Dep := Cur_Frame_Dep;
                        Syms (S).Frame_Fid := Cur_Frame_Fid;
                        Frame_Var_Cnt := Frame_Var_Cnt + 1;
                        Cur_Frm_Cnt   := Cur_Frm_Cnt + 1;
                     end if;
                  end loop;
               end if;
            end loop;
         end if;
         Emit_Handled_Seq (True);
         -- Keep declare-block symbols alive ONLY if this declare block defined nested subprograms,
         -- and hide them from subsequent sibling statements in the parent until children are emitted!
         if Cur_Frame_Fid >= 0 and Func_Count > Target_Idx then
            for S in Saved_Syms .. Sym_Count - 1 loop
               Syms (S).Is_Body_Priv := True;
            end loop;
         else
            Sym_Count := Saved_Syms;
         end if;
         Use_Count := Saved_Use;
      elsif Is_Assign_Ahead then
         Emit_Lval_Ex (Addr_R, T, Is_Slice);
         Expect (TK_ASSIGN);
         Saved_Tgt := Cur_Target_Ty;
         Cur_Target_Ty := T;
         Emit_Expr (Val_R, Val_T);
         Cur_Target_Ty := Saved_Tgt;
         Expect (TK_SEMI);
         if Is_Slice and Types (T).Kind = TYK_UARRAY then
            Emit_Slice_Elem_Copy (Addr_R, T, Val_R, Val_T);
         else
            Emit_Store (Addr_R, T, Val_R, Val_T);
         end if;
      else
         Want_Void_Call := True;
         Emit_Expr (R, T);
         Want_Void_Call := False;
         Expect (TK_SEMI);
      end if;
   end Emit_Stmt;

   -- =========================================================================
   -- Declaration Parsing (Types, Records/Variants, Subprograms, Generics, Packages)
   -- =========================================================================

   procedure Skip_Subprog_Body is
      Depth : Integer := 0;
      Nest_Pkgs : Integer := 0;
   begin
      -- Skip declarative part until matching BEGIN (handling nested subprograms/packages/records)
      while Peek_Kind (0) /= TK_EOF loop
         if Peek_Kind (0) = TK_BEGIN and Nest_Pkgs = 0 then
            exit;
         elsif Peek_Kind (0) = TK_PROCEDURE or Peek_Kind (0) = TK_FUNCTION then
            T_Pos := T_Pos + 1;
            if Peek_Kind (0) = TK_IDENT or Peek_Kind (0) = TK_STR then
               T_Pos := T_Pos + 1;
            end if;
            if Peek_Kind (0) = TK_LPAREN then
               Skip_Balanced_Parens;
            end if;
            if Match (TK_RETURN) then
               while Peek_Kind (0) /= TK_IS and Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_RENAMES
                     and Peek_Kind (0) /= TK_WITH and Peek_Kind (0) /= TK_EOF loop
                  T_Pos := T_Pos + 1;
               end loop;
            end if;
            if Match (TK_IS) then
               if Match (TK_SEPARATE) or Match (TK_NEW) then
                  while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
                     T_Pos := T_Pos + 1;
                  end loop;
                  if Peek_Kind (0) = TK_SEMI then T_Pos := T_Pos + 1; end if;
               else
                  Skip_Subprog_Body;
               end if;
            else
               while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
                  T_Pos := T_Pos + 1;
               end loop;
               if Peek_Kind (0) = TK_SEMI then T_Pos := T_Pos + 1; end if;
            end if;
         elsif Peek_Kind (0) = TK_RECORD then
            Nest_Pkgs := Nest_Pkgs + 1;
            T_Pos := T_Pos + 1;
         elsif Peek_Kind (0) = TK_END and Peek_Kind (1) = TK_RECORD then
            if Nest_Pkgs > 0 then Nest_Pkgs := Nest_Pkgs - 1; end if;
            T_Pos := T_Pos + 2;
         elsif Peek_Kind (0) = TK_PACKAGE then
            T_Pos := T_Pos + 1;
            if Match (TK_BODY) then null; end if;
            if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
            if Match (TK_IS) then
               if Match (TK_NEW) or Match (TK_SEPARATE) then
                  while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
                     T_Pos := T_Pos + 1;
                  end loop;
                  if Peek_Kind (0) = TK_SEMI then T_Pos := T_Pos + 1; end if;
               else
                  Nest_Pkgs := Nest_Pkgs + 1;
               end if;
            end if;
         elsif Peek_Kind (0) = TK_END and Nest_Pkgs > 0 then
            T_Pos := T_Pos + 1;
            if Peek_Kind (0) = TK_IF or Peek_Kind (0) = TK_LOOP or Peek_Kind (0) = TK_CASE then
               T_Pos := T_Pos + 1;
            else
               Nest_Pkgs := Nest_Pkgs - 1;
               while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
                  T_Pos := T_Pos + 1;
               end loop;
               if Peek_Kind (0) = TK_SEMI then T_Pos := T_Pos + 1; end if;
            end if;
         else
            T_Pos := T_Pos + 1;
         end if;
      end loop;

      Expect (TK_BEGIN);
      Depth := 1;
      while Depth > 0 and Peek_Kind (0) /= TK_EOF loop
         if Peek_Kind (0) = TK_BEGIN then
            Depth := Depth + 1;
            T_Pos := T_Pos + 1;
         elsif Peek_Kind (0) = TK_END then
            T_Pos := T_Pos + 1;
            if Peek_Kind (0) = TK_IF or Peek_Kind (0) = TK_LOOP
               or Peek_Kind (0) = TK_CASE or Peek_Kind (0) = TK_RECORD
               or Peek_Kind (0) = TK_SELECT or Peek_Kind (0) = TK_ACCEPT then
               T_Pos := T_Pos + 1;
            else
               Depth := Depth - 1;
               if Depth = 0 then
                  if Peek_Kind (0) = TK_IDENT or Peek_Kind (0) = TK_STR then
                     T_Pos := T_Pos + 1;
                  end if;
                  Expect (TK_SEMI);
                  return;
               end if;
            end if;
         else
            T_Pos := T_Pos + 1;
         end if;
      end loop;
   end Skip_Subprog_Body;

   procedure Parse_Param_List (P_Start : out Integer; P_Count : out Integer) is
      Names_Off : array (0 .. 15) of Integer;
      Names_Len : array (0 .. 15) of Integer;
      Ncnt      : Integer := 0;
      Is_Ref    : Boolean := False;
      Ty        : Integer := TID_I32;
      Def_T     : Integer := -1;
      Start_Idx : Integer := FParam_Count;
      D         : Integer := 0;
   begin
      if not Match (TK_LPAREN) then
         P_Start := Start_Idx;
         P_Count := 0;
         return;
      end if;
      if Peek_Kind (0) /= TK_RPAREN then
         loop
            Ncnt := 0;
            loop
               Names_Off (Ncnt) := Toks (T_Pos).Off;
               Names_Len (Ncnt) := Toks (T_Pos).Len;
               Expect (TK_IDENT);
               Ncnt := Ncnt + 1;
               exit when not Match (TK_COMMA);
            end loop;
            Expect (TK_COLON);
            Is_Ref := False;
            if Match (TK_IN) then
               if Match (TK_OUT) then
                  Is_Ref := True;
               end if;
            elsif Match (TK_OUT) then
               Is_Ref := True;
            end if;
            Ty := Parse_Type_Ref;
            Def_T := -1;
            if Match (TK_ASSIGN) then
               Def_T := T_Pos;
               D := 0;
               while Peek_Kind (0) /= TK_EOF loop
                  if Peek_Kind (0) = TK_LPAREN then D := D + 1;
                  elsif Peek_Kind (0) = TK_RPAREN then
                     if D = 0 then exit; end if;
                     D := D - 1;
                  elsif Peek_Kind (0) = TK_SEMI and D = 0 then
                     exit;
                  end if;
                  T_Pos := T_Pos + 1;
               end loop;
            end if;
            for I in 0 .. Ncnt - 1 loop
               FParams (FParam_Count).Name_Off := Names_Off (I);
               FParams (FParam_Count).Name_Len := Names_Len (I);
               FParams (FParam_Count).Ty_Id    := Ty;
               FParams (FParam_Count).Is_Byref := Is_Ref;
               FParams (FParam_Count).Def_Tok  := Def_T;
               FParam_Count := FParam_Count + 1;
            end loop;
            exit when not Match (TK_SEMI);
         end loop;
      end if;
      Expect (TK_RPAREN);
      P_Start := Start_Idx;
      P_Count := FParam_Count - Start_Idx;
   end Parse_Param_List;

   procedure Emit_Record_Type_Decl (Tid : Integer) is
      F_St  : Integer := Types (Tid).Field_Start;
      F_Cnt : Integer := Types (Tid).Field_Count;
   begin
      if Types (Tid).Emitted then
         return;
      end if;
      Types (Tid).Emitted := True;
      Buf_Put_Str (BUF_TYPES, ".type @");
      Buf_Put_Pool (BUF_TYPES, Types (Tid).Pir_Off, Types (Tid).Pir_Len);
      Buf_Put_Str (BUF_TYPES, ", struct\n");
      if F_Cnt = 0 then
         Buf_Put_Str (BUF_TYPES, "    .field i8\n");
      else
         for I in 0 .. F_Cnt - 1 loop
            Buf_Put_Str (BUF_TYPES, "    .field ");
            Emit_Pir_Full_Type (BUF_TYPES, Fields (F_St + I).Ty_Id);
            Buf_Put_Str (BUF_TYPES, "\n");
         end loop;
      end if;
      Buf_Put_Str (BUF_TYPES, ".endtype\n");
   end Emit_Record_Type_Decl;

   -- Parse record fields (including flattened variant part `case D is when ... end case;`)
   procedure Parse_Record_Fields (Disc_Cnt : Integer; F_Start : Integer;
                                  F_Cnt : in out Integer; Off_V : in out Integer; Max_Al : in out Integer) is
      Names_Off : array (0 .. 15) of Integer;
      Names_Len : array (0 .. 15) of Integer;
      Ncnt      : Integer := 0;
      FTy, Def_T, D, Disc_F, Saved_P : Integer := 0;
      Is_Dyn    : Boolean := False;
      LT, HT    : Integer := -1;
      Lo_V      : Long_Integer := 1;
   begin
      while Peek_Kind (0) /= TK_END and Peek_Kind (0) /= TK_WHEN and Peek_Kind (0) /= TK_EOF loop
         if Match (TK_NULL) then
            Expect (TK_SEMI);
         elsif Match (TK_CASE) then
            -- Variant part: `case Disc is when ... => fields ... end case;`
            while Peek_Kind (0) /= TK_IS and Peek_Kind (0) /= TK_EOF loop
               T_Pos := T_Pos + 1;
            end loop;
            Expect (TK_IS);
            while Match (TK_WHEN) loop
               while Peek_Kind (0) /= TK_ARROW and Peek_Kind (0) /= TK_EOF loop
                  T_Pos := T_Pos + 1;
               end loop;
               Expect (TK_ARROW);
               Parse_Record_Fields (Disc_Cnt, F_Start, F_Cnt, Off_V, Max_Al);
            end loop;
            Expect (TK_END);
            Expect (TK_CASE);
            Expect (TK_SEMI);
         elsif Peek_Kind (0) = TK_PRAGMA then
            while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
               T_Pos := T_Pos + 1;
            end loop;
            Expect (TK_SEMI);
         else
            Ncnt := 0;
            loop
               Names_Off (Ncnt) := Toks (T_Pos).Off;
               Names_Len (Ncnt) := Toks (T_Pos).Len;
               Expect (TK_IDENT);
               Ncnt := Ncnt + 1;
               exit when not Match (TK_COMMA);
            end loop;
            Expect (TK_COLON);
            FTy := Parse_Type_Ref_Full (Is_Dyn, LT, HT);
            Disc_F := -1;
            Lo_V   := 1;
            if Is_Dyn and HT >= 0 and Toks (HT).Kind = TK_IDENT then
               -- Check if upper bound matches a discriminant field
               for I in 0 .. Disc_Cnt - 1 loop
                  if Pool_Eq_CI (Fields (F_Start + I).Name_Off, Fields (F_Start + I).Name_Len,
                                 Toks (HT).Off, Toks (HT).Len)
                  then
                     Disc_F := I;
                     if LT >= 0 then
                        Saved_P := T_Pos;
                        T_Pos   := LT;
                        Lo_V    := Eval_Const_Expr;
                        T_Pos   := Saved_P;
                     end if;
                     exit;
                  end if;
               end loop;
            end if;
            Def_T := -1;
            if Match (TK_ASSIGN) then
               Def_T := T_Pos;
               D := 0;
               while Peek_Kind (0) /= TK_EOF loop
                  if Peek_Kind (0) = TK_LPAREN then D := D + 1;
                  elsif Peek_Kind (0) = TK_RPAREN then
                     if D > 0 then D := D - 1; end if;
                  elsif Peek_Kind (0) = TK_SEMI and D = 0 then
                     exit;
                  end if;
                  T_Pos := T_Pos + 1;
               end loop;
            end if;
            Expect (TK_SEMI);
            for I in 0 .. Ncnt - 1 loop
               Fields (Field_Count).Name_Off   := Names_Off (I);
               Fields (Field_Count).Name_Len   := Names_Len (I);
               Fields (Field_Count).Ty_Id      := FTy;
               Fields (Field_Count).Idx        := F_Cnt;
               Fields (Field_Count).Def_Tok    := Def_T;
               Fields (Field_Count).Disc_Field := Disc_F;
               Fields (Field_Count).Disc_Lo    := Integer (Lo_V);
               Field_Count := Field_Count + 1;
               F_Cnt := F_Cnt + 1;
               Off_V := Align_Up (Off_V, Types (FTy).Align) + Types (FTy).Size;
               if Types (FTy).Align > Max_Al then
                  Max_Al := Types (FTy).Align;
               end if;
            end loop;
         end if;
      end loop;
   end Parse_Record_Fields;

   procedure Parse_Type_Decl is
      NOff, NLen : Integer := 0;
      Tid, Sid, Existing_Sid : Integer := -1;
      F_Start, F_Cnt, Disc_Cnt, Off_V, Max_Al, D_Off, D_Len : Integer := 0;
      FTy, Def_T, D : Integer := 0;
      Names_Off : array (0 .. 15) of Integer;
      Names_Len : array (0 .. 15) of Integer;
      Ncnt      : Integer := 0;
      Ev        : Long_Integer := 0;
      Lo, Hi, Lo2, Hi2 : Long_Integer := 0;
      Is_Unc1, Is_Dyn1, Is_Unc2, Is_Dyn2, Has_Dim2 : Boolean := False;
      LT1, HT1, LT2, HT2 : Integer := -1;
      Alen1, Alen2, Tot, Enum_S, Pir_O, Pir_L : Integer := 0;
   begin
      if Match (TK_SUBTYPE) then
         NOff := Toks (T_Pos).Off;
         NLen := Toks (T_Pos).Len;
         Expect (TK_IDENT);
         Expect (TK_IS);
         Tid := Parse_Type_Ref;
         Expect (TK_SEMI);
         Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         return;
      end if;

      Expect (TK_TYPE);
      NOff := Toks (T_Pos).Off;
      NLen := Toks (T_Pos).Len;
      Expect (TK_IDENT);

      -- Check if completing an incomplete or private type in the same package (NOT shadowing inside a subprogram!)
      if Cur_Func_Id < 0 then
         Existing_Sid := Lookup_Sym_Of_Kind (Cur_Pkg, NOff, NLen, SK_TYPE);
      else
         Existing_Sid := -1;
      end if;
      if Existing_Sid >= 0 and Types (Syms (Existing_Sid).Ty_Id).Field_Count = 0 then
         Tid := Syms (Existing_Sid).Ty_Id;
      else
         Tid := -1;
      end if;

      -- Optional discriminant part: (D1 : T1 := Def; D2 : T2)
      F_Start  := Field_Count;
      F_Cnt    := 0;
      Disc_Cnt := 0;
      Off_V    := 0;
      Max_Al   := 1;
      if Match (TK_LPAREN) then
         if Peek_Kind (0) /= TK_RPAREN then
            loop
               Ncnt := 0;
               loop
                  Names_Off (Ncnt) := Toks (T_Pos).Off;
                  Names_Len (Ncnt) := Toks (T_Pos).Len;
                  Expect (TK_IDENT);
                  Ncnt := Ncnt + 1;
                  exit when not Match (TK_COMMA);
               end loop;
               Expect (TK_COLON);
               FTy := Parse_Type_Ref;
               Def_T := -1;
               if Match (TK_ASSIGN) then
                  Def_T := T_Pos;
                  D := 0;
                  while Peek_Kind (0) /= TK_EOF loop
                     if Peek_Kind (0) = TK_LPAREN then D := D + 1;
                     elsif Peek_Kind (0) = TK_RPAREN then
                        if D = 0 then exit; end if;
                        D := D - 1;
                     elsif Peek_Kind (0) = TK_SEMI and D = 0 then
                        exit;
                     end if;
                     T_Pos := T_Pos + 1;
                  end loop;
               end if;
               for I in 0 .. Ncnt - 1 loop
                  Fields (Field_Count).Name_Off   := Names_Off (I);
                  Fields (Field_Count).Name_Len   := Names_Len (I);
                  Fields (Field_Count).Ty_Id      := FTy;
                  Fields (Field_Count).Idx        := F_Cnt;
                  Fields (Field_Count).Def_Tok    := Def_T;
                  Fields (Field_Count).Disc_Field := -1;
                  Fields (Field_Count).Disc_Lo    := 1;
                  Field_Count := Field_Count + 1;
                  F_Cnt    := F_Cnt + 1;
                  Disc_Cnt := Disc_Cnt + 1;
                  Off_V := Align_Up (Off_V, Types (FTy).Align) + Types (FTy).Size;
                  if Types (FTy).Align > Max_Al then Max_Al := Types (FTy).Align; end if;
               end loop;
               exit when not Match (TK_SEMI);
            end loop;
         end if;
         Expect (TK_RPAREN);
      end if;

      -- Incomplete type declaration: `type Node;`
      if Match (TK_SEMI) then
         if Tid < 0 then
            Tid := Add_Type (TYK_RECORD, NOff, NLen, 8, 8);
            Make_Mangled_Name ("t_", Cur_Pkg, NOff, NLen, Tid, Pir_O, Pir_L);
            Types (Tid).Pir_Off := Pir_O;
            Types (Tid).Pir_Len := Pir_L;
            Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         end if;
         return;
      end if;

      Expect (TK_IS);

      -- Private / limited private type placeholder
      if Match (TK_LIMITED) then
         null;
      end if;
      if Match (TK_PRIVATE) then
         Expect (TK_SEMI);
         if Tid < 0 then
            Tid := Add_Type (TYK_RECORD, NOff, NLen, 8, 8);
            Make_Mangled_Name ("t_", Cur_Pkg, NOff, NLen, Tid, Pir_O, Pir_L);
            Types (Tid).Pir_Off := Pir_O;
            Types (Tid).Pir_Len := Pir_L;
            Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         end if;
         return;
      end if;

      if Match (TK_RECORD) then
         Parse_Record_Fields (Disc_Cnt, F_Start, F_Cnt, Off_V, Max_Al);
         Expect (TK_END);
         Expect (TK_RECORD);
         Expect (TK_SEMI);

         if Off_V = 0 then Off_V := 1; end if;
         Off_V := Align_Up (Off_V, Max_Al);
         if Tid < 0 then
            Tid := Add_Type (TYK_RECORD, NOff, NLen, Off_V, Max_Al);
            Make_Mangled_Name ("t_", Cur_Pkg, NOff, NLen, Tid, Pir_O, Pir_L);
            Types (Tid).Pir_Off := Pir_O;
            Types (Tid).Pir_Len := Pir_L;
            Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         else
            Types (Tid).Kind  := TYK_RECORD;
            Types (Tid).Size  := Off_V;
            Types (Tid).Align := Max_Al;
         end if;
         Types (Tid).Field_Start := F_Start;
         Types (Tid).Field_Count := F_Cnt;
         Types (Tid).Disc_Count  := Disc_Cnt;
         Emit_Record_Type_Decl (Tid);

      elsif Match (TK_LPAREN) then
         if Tid < 0 then
            Tid := Add_Type (TYK_ENUM, NOff, NLen, 4, 4);
            Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         else
            Types (Tid).Kind := TYK_ENUM; Types (Tid).Size := 4; Types (Tid).Align := 4;
         end if;
         Enum_S := Sym_Count;
         Ev := 0;
         loop
            if Peek_Kind (0) = TK_CHAR then
               -- Character enum literal
               T_Pos := T_Pos + 1;
            else
               Sid := Add_Sym (Toks (T_Pos).Off, Toks (T_Pos).Len, SK_CONST, Tid);
               Syms (Sid).Const_Val := Ev;
               Expect (TK_IDENT);
            end if;
            Ev := Ev + 1;
            exit when not Match (TK_COMMA);
         end loop;
         Types (Tid).Range_Lo   := 0;
         Types (Tid).Range_Hi   := Ev - 1;
         Types (Tid).Enum_Start := Enum_S;
         Types (Tid).Enum_Count := Integer (Ev);
         Expect (TK_RPAREN);
         Expect (TK_SEMI);

      elsif Match (TK_ARRAY) then
         Expect (TK_LPAREN);
         Parse_Index_Bound (Is_Unc1, Is_Dyn1, Lo, Hi, LT1, HT1);
         Has_Dim2 := False;
         if Match (TK_COMMA) then
            Has_Dim2 := True;
            Parse_Index_Bound (Is_Unc2, Is_Dyn2, Lo2, Hi2, LT2, HT2);
            while Match (TK_COMMA) loop
               Parse_Index_Bound (Is_Unc2, Is_Dyn2, Lo2, Hi2, LT2, HT2);
            end loop;
         end if;
         Expect (TK_RPAREN);
         Expect (TK_OF);
         FTy := Parse_Type_Ref;
         Expect (TK_SEMI);
         if Is_Unc1 or Is_Dyn1 then
            if Tid < 0 then
               Tid := Add_Type (TYK_UARRAY, NOff, NLen, 24, 8);
               Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
            else
               Types (Tid).Kind := TYK_UARRAY; Types (Tid).Size := 24; Types (Tid).Align := 8;
            end if;
            Types (Tid).Elem_Ty := FTy;
         else
            Alen1 := Integer (Hi - Lo + 1);
            if Alen1 < 0 then Alen1 := 0; end if;
            Alen2 := 0;
            Tot := Alen1;
            if Has_Dim2 then
               Alen2 := Integer (Hi2 - Lo2 + 1);
               if Alen2 < 0 then Alen2 := 0; end if;
               Tot := Alen1 * Alen2;
            end if;
            if Tid < 0 then
               Tid := Add_Type (TYK_ARRAY, NOff, NLen, Types (FTy).Size * Tot, Types (FTy).Align);
               Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
            else
               Types (Tid).Kind  := TYK_ARRAY;
               Types (Tid).Size  := Types (FTy).Size * Tot;
               Types (Tid).Align := Types (FTy).Align;
            end if;
            Types (Tid).Elem_Ty  := FTy;
            Types (Tid).Arr_Lo   := Integer (Lo);
            Types (Tid).Arr_Len  := Alen1;
            Types (Tid).Arr_Lo2  := Integer (Lo2);
            Types (Tid).Arr_Len2 := Alen2;
         end if;

      elsif Match (TK_ACCESS) then
         if Match (TK_ALL) or Match (TK_CONSTANT) then null; end if;
         FTy := Parse_Type_Ref;
         Expect (TK_SEMI);
         if Tid < 0 then
            Tid := Add_Type (TYK_PTR, NOff, NLen, 8, 8);
            Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         else
            Types (Tid).Kind := TYK_PTR; Types (Tid).Size := 8; Types (Tid).Align := 8;
         end if;
         Types (Tid).Elem_Ty := FTy;

      elsif Match (TK_NEW) then
         FTy := Parse_Type_Ref;
         Expect (TK_SEMI);
         if Tid < 0 then
            Tid := Add_Type (Types (FTy).Kind, NOff, NLen, Types (FTy).Size, Types (FTy).Align);
            Types (Tid).Elem_Ty     := Types (FTy).Elem_Ty;
            Types (Tid).Arr_Lo      := Types (FTy).Arr_Lo;
            Types (Tid).Arr_Len     := Types (FTy).Arr_Len;
            Types (Tid).Field_Start := Types (FTy).Field_Start;
            Types (Tid).Field_Count := Types (FTy).Field_Count;
            Types (Tid).Pir_Off     := Types (FTy).Pir_Off;
            Types (Tid).Pir_Len     := Types (FTy).Pir_Len;
            Types (Tid).Range_Lo    := Types (FTy).Range_Lo;
            Types (Tid).Range_Hi    := Types (FTy).Range_Hi;
            Types (Tid).Emitted     := Types (FTy).Emitted;
            Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         else
            Types (Tid) := Types (FTy);
         end if;

      elsif Match (TK_RANGE) then
         Lo := Eval_Const_Expr;
         Expect (TK_DOTDOT);
         Hi := Eval_Const_Expr;
         Expect (TK_SEMI);
         if Lo >= 0 and Hi <= 255 then FTy := TID_U8;
         elsif Lo >= -128 and Hi <= 127 then FTy := TID_I8;
         elsif Lo >= -32768 and Hi <= 32767 then FTy := TID_I16;
         elsif Lo >= -2147483648 and Hi <= 2147483647 then FTy := TID_I32;
         else FTy := TID_I64;
         end if;
         if Tid < 0 then
            Tid := Add_Type (Types (FTy).Kind, NOff, NLen, Types (FTy).Size, Types (FTy).Align);
            Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         else
            Types (Tid).Kind  := Types (FTy).Kind;
            Types (Tid).Size  := Types (FTy).Size;
            Types (Tid).Align := Types (FTy).Align;
         end if;
         Types (Tid).Range_Lo := Lo;
         Types (Tid).Range_Hi := Hi;

      elsif Match (TK_DIGITS) or Match (TK_DELTA) then
         while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
            T_Pos := T_Pos + 1;
         end loop;
         Expect (TK_SEMI);
         if Tid < 0 then
            Tid := Add_Type (TYK_F64, NOff, NLen, 8, 8);
            Sid := Add_Sym (NOff, NLen, SK_TYPE, Tid);
         else
            Types (Tid).Kind := TYK_F64; Types (Tid).Size := 8; Types (Tid).Align := 8;
         end if;
      else
         while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
            T_Pos := T_Pos + 1;
         end loop;
         Expect (TK_SEMI);
      end if;
      if D_Off < 0 or D_Len < 0 then null; end if;
   end Parse_Type_Decl;

   procedure Emit_Extern_Decl (Fid : Integer) is
      P_Start : Integer := Funcs (Fid).Param_Start;
      P_Cnt   : Integer := Funcs (Fid).Param_Count;
   begin
      Buf_Put_Str (BUF_EXT, ".proc extern @");
      Buf_Put_Pool (BUF_EXT, Funcs (Fid).Link_Off, Funcs (Fid).Link_Len);
      Buf_Put_Str (BUF_EXT, " (");
      for I in 0 .. P_Cnt - 1 loop
         if I > 0 then
            Buf_Put_Str (BUF_EXT, ", ");
         end if;
         Buf_Put_Str (BUF_EXT, "%p");
         Buf_Put_Int (BUF_EXT, Long_Integer (I));
         Buf_Put_Str (BUF_EXT, ": ");
         if FParams (P_Start + I).Is_Byref or Is_Agg_Type (FParams (P_Start + I).Ty_Id) then
            Buf_Put_Str (BUF_EXT, "ptr");
         else
            Emit_Pir_Scalar_Type (BUF_EXT, FParams (P_Start + I).Ty_Id);
         end if;
      end loop;
      if Funcs (Fid).Is_Varargs then
         if P_Cnt > 0 then
            Buf_Put_Str (BUF_EXT, ", ");
         end if;
         Buf_Put_Str (BUF_EXT, "...");
      end if;
      Buf_Put_Str (BUF_EXT, ") : ");
      Emit_Pir_Scalar_Type (BUF_EXT, Funcs (Fid).Ret_Ty);
      Buf_Put_Str (BUF_EXT, ", cc \"c\"\n");
   end Emit_Extern_Decl;

   -- Find an existing body-less spec Func_Rec matching (Pkg_Id, Name, Param_Count, Param types)
   function Find_Spec_Func (Pkg : Integer; NOff : Integer; NLen : Integer;
                            P_Start : Integer; P_Cnt : Integer; Ret_Ty : Integer) return Integer is
      Ok : Boolean := True;
      OS : Integer := 0;
   begin
      for Fid in reverse 0 .. Func_Count - 1 loop
         if Funcs (Fid).Pkg_Id = Pkg
            and not Funcs (Fid).Has_Body
            and not Funcs (Fid).Is_Extern
            and Funcs (Fid).Param_Count = P_Cnt
            and Pool_Eq_CI (Funcs (Fid).Name_Off, Funcs (Fid).Name_Len, NOff, NLen)
         then
            OS := Funcs (Fid).Param_Start;
            Ok := True;
            for I in 0 .. P_Cnt - 1 loop
               if FParams (OS + I).Ty_Id /= FParams (P_Start + I).Ty_Id then
                  Ok := False;
                  exit;
               end if;
            end loop;
            if Ok and Funcs (Fid).Ret_Ty = Ret_Ty then
               return Fid;
            end if;
         end if;
      end loop;
      return -1;
   end Find_Spec_Func;

   -- =========================================================================
   -- Generic Declarations & Token-Replay Instantiation
   -- =========================================================================

   function Lookup_Gen (Pid : Integer; NOff : Integer; NLen : Integer) return Integer is
   begin
      for I in reverse 0 .. Gen_Count - 1 loop
         if Pool_Eq_CI (Gens (I).Name_Off, Gens (I).Name_Len, NOff, NLen) then
            if Pid >= 0 then
               if Gens (I).Pkg_Id = Pid then return I; end if;
            elsif Gens (I).Pkg_Id = Cur_Pkg or Gens (I).Pkg_Id = 0 or Is_Pkg_Used (Gens (I).Pkg_Id) then
               return I;
            end if;
         end if;
      end loop;
      return -1;
   end Lookup_Gen;

   procedure Parse_Generic_Decl is
      Gid      : Integer := Gen_Count;
      GP_Start : Integer := Gen_Param_Count;
      NOff, NLen, Spec_T, Sid, Nest : Integer := 0;
      Is_Pkg, Is_Fn : Boolean := False;
   begin
      Expect (TK_GENERIC);
      -- Parse generic formal parameters until `package`, `procedure`, or `function`
      while Peek_Kind (0) /= TK_PACKAGE and Peek_Kind (0) /= TK_PROCEDURE
            and Peek_Kind (0) /= TK_FUNCTION and Peek_Kind (0) /= TK_EOF loop
         if Match (TK_TYPE) then
            Gen_Params (Gen_Param_Count).Kind     := 1;
            Gen_Params (Gen_Param_Count).Name_Off := Toks (T_Pos).Off;
            Gen_Params (Gen_Param_Count).Name_Len := Toks (T_Pos).Len;
            Gen_Params (Gen_Param_Count).Def_Kind := 0;
            Gen_Params (Gen_Param_Count).Def_Tok  := -1;
            Gen_Param_Count := Gen_Param_Count + 1;
            while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
               T_Pos := T_Pos + 1;
            end loop;
            Expect (TK_SEMI);
         elsif Match (TK_WITH) then
            if Match (TK_FUNCTION) or Match (TK_PROCEDURE) then
               Gen_Params (Gen_Param_Count).Kind     := 2;
               Gen_Params (Gen_Param_Count).Name_Off := Toks (T_Pos).Off;
               Gen_Params (Gen_Param_Count).Name_Len := Toks (T_Pos).Len;
               Gen_Params (Gen_Param_Count).Def_Kind := 0;
               Gen_Params (Gen_Param_Count).Def_Tok  := -1;
               T_Pos := T_Pos + 1;
               if Peek_Kind (0) = TK_LPAREN then Skip_Balanced_Parens; end if;
               while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
                  if Match (TK_IS) then
                     if Match (TK_BOX) then
                        Gen_Params (Gen_Param_Count).Def_Kind := 1;
                     else
                        Gen_Params (Gen_Param_Count).Def_Kind := 2;
                        Gen_Params (Gen_Param_Count).Def_Tok  := T_Pos;
                     end if;
                  else
                     T_Pos := T_Pos + 1;
                  end if;
               end loop;
               Gen_Param_Count := Gen_Param_Count + 1;
               Expect (TK_SEMI);
            end if;
         else
            -- Generic formal object
            Gen_Params (Gen_Param_Count).Kind     := 3;
            Gen_Params (Gen_Param_Count).Name_Off := Toks (T_Pos).Off;
            Gen_Params (Gen_Param_Count).Name_Len := Toks (T_Pos).Len;
            Gen_Params (Gen_Param_Count).Def_Kind := 0;
            Gen_Params (Gen_Param_Count).Def_Tok  := -1;
            Gen_Param_Count := Gen_Param_Count + 1;
            Skip_To_Semi_Balanced;
            Expect (TK_SEMI);
         end if;
      end loop;

      Spec_T := T_Pos;
      if Match (TK_PACKAGE) then
         Is_Pkg := True;
         Is_Fn  := False;
         NOff   := Toks (T_Pos).Off;
         NLen   := Toks (T_Pos).Len;
         Expect (TK_IDENT);
         Expect (TK_IS);
         -- Skip generic package spec tokens until matching `end [Name];`
         Nest := 1;
         while Nest > 0 and Peek_Kind (0) /= TK_EOF loop
            if Peek_Kind (0) = TK_RECORD then
               Nest := Nest + 1; T_Pos := T_Pos + 1;
            elsif Peek_Kind (0) = TK_END then
               T_Pos := T_Pos + 1;
               if Peek_Kind (0) = TK_RECORD or Peek_Kind (0) = TK_CASE or Peek_Kind (0) = TK_IF or Peek_Kind (0) = TK_LOOP then
                  if Peek_Kind (0) = TK_RECORD then Nest := Nest - 1; end if;
                  T_Pos := T_Pos + 1;
               else
                  Nest := Nest - 1;
                  if Nest = 0 then
                     if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
                     Expect (TK_SEMI);
                  end if;
               end if;
            else
               T_Pos := T_Pos + 1;
            end if;
         end loop;
      else
         Is_Pkg := False;
         Is_Fn  := Match (TK_FUNCTION);
         if not Is_Fn then Expect (TK_PROCEDURE); end if;
         NOff := Toks (T_Pos).Off;
         NLen := Toks (T_Pos).Len;
         T_Pos := T_Pos + 1;
         Skip_To_Semi_Balanced;
         Expect (TK_SEMI);
      end if;

      Gens (Gid).Name_Off    := NOff;
      Gens (Gid).Name_Len    := NLen;
      Gens (Gid).Pkg_Id      := Cur_Pkg;
      Gens (Gid).Is_Pkg      := Is_Pkg;
      Gens (Gid).Is_Fn       := Is_Fn;
      Gens (Gid).Param_Start := GP_Start;
      Gens (Gid).Param_Count := Gen_Param_Count - GP_Start;
      Gens (Gid).Spec_Tok    := Spec_T;
      Gens (Gid).Body_Tok    := -1;
      Gen_Count := Gen_Count + 1;

      Sid := Add_Sym (NOff, NLen, SK_GEN, TID_VOID);
      Syms (Sid).Func_Id := Gid;
   end Parse_Generic_Decl;

   procedure Parse_Package_Spec_Body (In_Body : Boolean; Force_Pkg_Id : Integer);

   procedure Instantiate_Generic (Inst_Name_Off : Integer; Inst_Name_Len : Integer;
                                  Is_Pkg : Boolean; Is_Fn : Boolean) is
      G_Sid, G_Pid, G_NOff, G_NLen, Gid : Integer := -1;
      Inst_Id, New_Pkg, Saved_Pos, Saved_Pkg, Saved_Inst, Saved_Syms : Integer := 0;
      Act_NOff : array (0 .. 15) of Integer;
      Act_NLen : array (0 .. 15) of Integer;
      Act_Tok  : array (0 .. 15) of Integer;
      Gen_Done : array (0 .. 15) of Boolean;
      Act_Cnt  : Integer := 0;
      Depth, Slot, GP_St, GP_Cnt, ASid, APid, ANOff, ANLen : Integer := 0;
      Src_Ty, Dst_Ty, Fid, Sid, P_St, Link_O, Link_L, Op_K : Integer := 0;
   begin
      Resolve_Qual_Sym (G_Sid, G_Pid, G_NOff, G_NLen);

      -- Builtin Text_IO.Integer_IO / Enumeration_IO / Float_IO / Direct_IO / Sequential_IO
      if (G_Pid >= 0 and Pkgs (G_Pid).Builtin_Kind = BPKG_TEXTIO)
         or (G_Sid >= 0 and Syms (G_Sid).Kind = SK_PKG and Pkgs (Syms (G_Sid).Func_Id).Builtin_Kind = BPKG_DIRIO)
      then
         if Peek_Kind (0) = TK_LPAREN then Skip_Balanced_Parens; end if;
         Expect (TK_SEMI);
         New_Pkg := Add_Pkg (Inst_Name_Off, Inst_Name_Len, Cur_Pkg, BPKG_INTIO);
         if G_Sid >= 0 and Syms (G_Sid).Kind = SK_PKG and Pkgs (Syms (G_Sid).Func_Id).Builtin_Kind = BPKG_DIRIO then
            Pkgs (New_Pkg).Builtin_Kind := BPKG_DIRIO;
            Saved_Pkg := Cur_Pkg;
            Cur_Pkg   := New_Pkg;
            Sid := Add_Sym (Pool_Add_Str ("file_type"), 9, SK_TYPE, TID_PTR);
            Sid := Add_Sym (Pool_Add_Str ("file_mode"), 9, SK_TYPE, TID_I32);
            Sid := Add_Sym (Pool_Add_Str ("in_file"), 7, SK_CONST, TID_I32); Syms (Sid).Const_Val := 0;
            Sid := Add_Sym (Pool_Add_Str ("out_file"), 8, SK_CONST, TID_I32); Syms (Sid).Const_Val := 1;
            Sid := Add_Sym (Pool_Add_Str ("inout_file"), 10, SK_CONST, TID_I32); Syms (Sid).Const_Val := 2;
            Sid := Add_Sym (Pool_Add_Str ("count"), 5, SK_TYPE, TID_I32);
            Sid := Add_Sym (Pool_Add_Str ("positive_count"), 14, SK_TYPE, TID_POS);
            Sid := Add_Sym (Pool_Add_Str ("status_error"), 12, SK_EXC, TID_I32); Syms (Sid).Const_Val := 6;
            Sid := Add_Sym (Pool_Add_Str ("mode_error"), 10, SK_EXC, TID_I32); Syms (Sid).Const_Val := 7;
            Sid := Add_Sym (Pool_Add_Str ("name_error"), 10, SK_EXC, TID_I32); Syms (Sid).Const_Val := 8;
            Sid := Add_Sym (Pool_Add_Str ("use_error"), 9, SK_EXC, TID_I32); Syms (Sid).Const_Val := 9;
            Sid := Add_Sym (Pool_Add_Str ("device_error"), 12, SK_EXC, TID_I32); Syms (Sid).Const_Val := 10;
            Sid := Add_Sym (Pool_Add_Str ("end_error"), 9, SK_EXC, TID_I32); Syms (Sid).Const_Val := 11;
            Sid := Add_Sym (Pool_Add_Str ("data_error"), 10, SK_EXC, TID_I32); Syms (Sid).Const_Val := 12;
            Cur_Pkg   := Saved_Pkg;
         elsif Pool_Eq_Str_CI (G_NOff, G_NLen, "enumeration_io") then
            Pkgs (New_Pkg).Builtin_Kind := BPKG_ENUMIO;
         elsif Pool_Eq_Str_CI (G_NOff, G_NLen, "float_io") then
            Pkgs (New_Pkg).Builtin_Kind := BPKG_FLTIO;
         end if;
         Sid := Add_Sym (Inst_Name_Off, Inst_Name_Len, SK_PKG, TID_VOID);
         Syms (Sid).Func_Id := New_Pkg;
         return;
      end if;

      -- Builtin Unchecked_Conversion (Source, Target)
      if Pool_Eq_Str_CI (G_NOff, G_NLen, "unchecked_conversion") then
         Expect (TK_LPAREN);
         if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then T_Pos := T_Pos + 2; end if;
         Src_Ty := Parse_Type_Ref;
         Expect (TK_COMMA);
         if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then T_Pos := T_Pos + 2; end if;
         Dst_Ty := Parse_Type_Ref;
         Expect (TK_RPAREN);
         Expect (TK_SEMI);
         P_St := FParam_Count;
         FParams (FParam_Count).Name_Off := Pool_Add_Str ("s");
         FParams (FParam_Count).Name_Len := 1;
         FParams (FParam_Count).Ty_Id    := Src_Ty;
         FParams (FParam_Count).Is_Byref := False;
         FParams (FParam_Count).Def_Tok  := -1;
         FParam_Count := FParam_Count + 1;
         Fid := Func_Count;
         Funcs (Fid).Name_Off    := Inst_Name_Off;
         Funcs (Fid).Name_Len    := Inst_Name_Len;
         Funcs (Fid).Link_Off    := Inst_Name_Off;
         Funcs (Fid).Link_Len    := Inst_Name_Len;
         Funcs (Fid).Ret_Ty      := Dst_Ty;
         Funcs (Fid).Pkg_Id      := Cur_Pkg;
         Funcs (Fid).Param_Start := P_St;
         Funcs (Fid).Param_Count := 1;
         Funcs (Fid).Is_Extern   := False;
         Funcs (Fid).Is_Export   := False;
         Funcs (Fid).Is_Varargs  := False;
         Funcs (Fid).Has_Body    := True;
         Funcs (Fid).Has_Nested  := False;
         Funcs (Fid).Nest_Depth  := 0;
         Funcs (Fid).Def_Tok     := -1;
         Funcs (Fid).Inst_Id     := -1;
         Funcs (Fid).Special_Op  := SOP_UNCONV;
         Funcs (Fid).Op_Src_Ty   := Src_Ty;
         Funcs (Fid).Op_Dst_Ty   := Dst_Ty;
         Funcs (Fid).Emitted     := True;
         Func_Count := Func_Count + 1;
         Sid := Add_Sym (Inst_Name_Off, Inst_Name_Len, SK_FUNC, Dst_Ty);
         Syms (Sid).Func_Id := Fid;
         return;
      end if;

      -- Builtin Unchecked_Deallocation (Object, Name)
      if Pool_Eq_Str_CI (G_NOff, G_NLen, "unchecked_deallocation") then
         Expect (TK_LPAREN);
         if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then T_Pos := T_Pos + 2; end if;
         Src_Ty := Parse_Type_Ref;
         Expect (TK_COMMA);
         if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then T_Pos := T_Pos + 2; end if;
         Dst_Ty := Parse_Type_Ref;
         Expect (TK_RPAREN);
         Expect (TK_SEMI);
         P_St := FParam_Count;
         FParams (FParam_Count).Name_Off := Pool_Add_Str ("x");
         FParams (FParam_Count).Name_Len := 1;
         FParams (FParam_Count).Ty_Id    := Dst_Ty;
         FParams (FParam_Count).Is_Byref := True;
         FParams (FParam_Count).Def_Tok  := -1;
         FParam_Count := FParam_Count + 1;
         Fid := Func_Count;
         Funcs (Fid).Name_Off    := Inst_Name_Off;
         Funcs (Fid).Name_Len    := Inst_Name_Len;
         Funcs (Fid).Link_Off    := Inst_Name_Off;
         Funcs (Fid).Link_Len    := Inst_Name_Len;
         Funcs (Fid).Ret_Ty      := TID_VOID;
         Funcs (Fid).Pkg_Id      := Cur_Pkg;
         Funcs (Fid).Param_Start := P_St;
         Funcs (Fid).Param_Count := 1;
         Funcs (Fid).Is_Extern   := False;
         Funcs (Fid).Is_Export   := False;
         Funcs (Fid).Is_Varargs  := False;
         Funcs (Fid).Has_Body    := True;
         Funcs (Fid).Has_Nested  := False;
         Funcs (Fid).Nest_Depth  := 0;
         Funcs (Fid).Def_Tok     := -1;
         Funcs (Fid).Inst_Id     := -1;
         Funcs (Fid).Special_Op  := SOP_UNDEALL;
         Funcs (Fid).Op_Src_Ty   := Src_Ty;
         Funcs (Fid).Op_Dst_Ty   := Dst_Ty;
         Funcs (Fid).Emitted     := True;
         Func_Count := Func_Count + 1;
         Sid := Add_Sym (Inst_Name_Off, Inst_Name_Len, SK_FUNC, TID_VOID);
         Syms (Sid).Func_Id := Fid;
         return;
      end if;

      -- Parse generic actual arguments
      for I in 0 .. 15 loop
         Act_NOff (I) := 0; Act_NLen (I) := 0; Act_Tok (I) := -1; Gen_Done (I) := False;
      end loop;
      if Match (TK_LPAREN) then
         if Peek_Kind (0) /= TK_RPAREN then
            loop
               if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then
                  Act_NOff (Act_Cnt) := Toks (T_Pos).Off;
                  Act_NLen (Act_Cnt) := Toks (T_Pos).Len;
                  T_Pos := T_Pos + 2;
               end if;
               Act_Tok (Act_Cnt) := T_Pos;
               Depth := 0;
               while Peek_Kind (0) /= TK_EOF loop
                  if Peek_Kind (0) = TK_LPAREN then Depth := Depth + 1;
                  elsif Peek_Kind (0) = TK_RPAREN then
                     if Depth = 0 then exit; end if;
                     Depth := Depth - 1;
                  elsif Peek_Kind (0) = TK_COMMA and Depth = 0 then exit;
                  end if;
                  T_Pos := T_Pos + 1;
               end loop;
               Act_Cnt := Act_Cnt + 1;
               exit when not Match (TK_COMMA);
            end loop;
         end if;
         Expect (TK_RPAREN);
      end if;
      Expect (TK_SEMI);
      Saved_Pos := T_Pos;

      -- Find generic template
      if G_Sid >= 0 and Syms (G_Sid).Kind = SK_GEN then
         Gid := Syms (G_Sid).Func_Id;
      else
         Gid := Lookup_Gen (G_Pid, G_NOff, G_NLen);
      end if;
      if Gid < 0 then
         -- Unknown external generic: create stub package/proc so parsing continues
         if Is_Pkg then
            New_Pkg := Add_Pkg (Inst_Name_Off, Inst_Name_Len, Cur_Pkg, BPKG_NONE);
            Sid := Add_Sym (Inst_Name_Off, Inst_Name_Len, SK_PKG, TID_VOID);
            Syms (Sid).Func_Id := New_Pkg;
         end if;
         return;
      end if;

      Inst_Id := Next_Inst_Id;
      Next_Inst_Id := Next_Inst_Id + 1;
      GP_St  := Gens (Gid).Param_Start;
      GP_Cnt := Gens (Gid).Param_Count;

      -- Resolve each generic actual and record Inst_Binds
      for A in 0 .. Act_Cnt - 1 loop
         if Act_NLen (A) > 0 then
            Slot := -1;
            for P in 0 .. GP_Cnt - 1 loop
               if Pool_Eq_CI (Gen_Params (GP_St + P).Name_Off, Gen_Params (GP_St + P).Name_Len,
                              Act_NOff (A), Act_NLen (A))
               then
                  Slot := P; exit;
               end if;
            end loop;
            if Slot < 0 then Slot := A; end if;
         else
            Slot := A;
         end if;

         if Slot < GP_Cnt then
            Gen_Done (Slot) := True;
            T_Pos := Act_Tok (A);
            if Gen_Params (GP_St + Slot).Kind = 1 then
               -- Type parameter
               Dst_Ty := Parse_Type_Ref;
               Inst_Binds (Inst_Bind_Count).Inst_Id   := Inst_Id;
               Inst_Binds (Inst_Bind_Count).Name_Off  := Gen_Params (GP_St + Slot).Name_Off;
               Inst_Binds (Inst_Bind_Count).Name_Len  := Gen_Params (GP_St + Slot).Name_Len;
               Inst_Binds (Inst_Bind_Count).Sym_Kind  := SK_TYPE;
               Inst_Binds (Inst_Bind_Count).Ty_Id     := Dst_Ty;
               Inst_Binds (Inst_Bind_Count).Func_Id   := -1;
               Inst_Binds (Inst_Bind_Count).Const_Val := 0;
               Inst_Bind_Count := Inst_Bind_Count + 1;
            elsif Gen_Params (GP_St + Slot).Kind = 2 then
               -- Subprogram parameter (ident or operator string "=")
               if Peek_Kind (0) = TK_STR then
                  ANOff := Toks (T_Pos).Off;
                  ANLen := Toks (T_Pos).Len;
                  T_Pos := T_Pos + 1;
                  Op_K := SOP_OP_EQ;
                  if Pool_Eq_Str_CI (ANOff, ANLen, "=") then Op_K := SOP_OP_EQ;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, "/=") then Op_K := SOP_OP_NE;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, "<") then Op_K := SOP_OP_LT;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, "<=") then Op_K := SOP_OP_LE;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, ">") then Op_K := SOP_OP_GT;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, ">=") then Op_K := SOP_OP_GE;
                  end if;
                  -- Create synthetic special-op func for builtin operator actual
                  P_St := FParam_Count;
                  for K in 0 .. 1 loop
                     FParams (FParam_Count).Name_Off := Pool_Add_Str ("a");
                     FParams (FParam_Count).Name_Len := 1;
                     FParams (FParam_Count).Ty_Id    := TID_I64;
                     FParams (FParam_Count).Is_Byref := False;
                     FParams (FParam_Count).Def_Tok  := -1;
                     FParam_Count := FParam_Count + 1;
                  end loop;
                  Fid := Func_Count;
                  Funcs (Fid).Name_Off    := Gen_Params (GP_St + Slot).Name_Off;
                  Funcs (Fid).Name_Len    := Gen_Params (GP_St + Slot).Name_Len;
                  Funcs (Fid).Link_Off    := Gen_Params (GP_St + Slot).Name_Off;
                  Funcs (Fid).Link_Len    := Gen_Params (GP_St + Slot).Name_Len;
                  Funcs (Fid).Ret_Ty      := TID_BOOL;
                  Funcs (Fid).Pkg_Id      := Cur_Pkg;
                  Funcs (Fid).Param_Start := P_St;
                  Funcs (Fid).Param_Count := 2;
                  Funcs (Fid).Is_Extern   := False;
                  Funcs (Fid).Is_Export   := False;
                  Funcs (Fid).Is_Varargs  := False;
                  Funcs (Fid).Has_Body    := True;
                  Funcs (Fid).Has_Nested  := False;
                  Funcs (Fid).Nest_Depth  := 0;
                  Funcs (Fid).Def_Tok     := -1;
                  Funcs (Fid).Inst_Id     := Inst_Id;
                  Funcs (Fid).Special_Op  := Op_K;
                  Funcs (Fid).Emitted     := True;
                  Func_Count := Func_Count + 1;
                  Inst_Binds (Inst_Bind_Count).Inst_Id   := Inst_Id;
                  Inst_Binds (Inst_Bind_Count).Name_Off  := Gen_Params (GP_St + Slot).Name_Off;
                  Inst_Binds (Inst_Bind_Count).Name_Len  := Gen_Params (GP_St + Slot).Name_Len;
                  Inst_Binds (Inst_Bind_Count).Sym_Kind  := SK_FUNC;
                  Inst_Binds (Inst_Bind_Count).Ty_Id     := TID_BOOL;
                  Inst_Binds (Inst_Bind_Count).Func_Id   := Fid;
                  Inst_Binds (Inst_Bind_Count).Const_Val := 0;
                  Inst_Bind_Count := Inst_Bind_Count + 1;
               else
                  Resolve_Qual_Sym (ASid, APid, ANOff, ANLen);
                  if ASid >= 0 and Syms (ASid).Kind = SK_FUNC then
                     Inst_Binds (Inst_Bind_Count).Inst_Id   := Inst_Id;
                     Inst_Binds (Inst_Bind_Count).Name_Off  := Gen_Params (GP_St + Slot).Name_Off;
                     Inst_Binds (Inst_Bind_Count).Name_Len  := Gen_Params (GP_St + Slot).Name_Len;
                     Inst_Binds (Inst_Bind_Count).Sym_Kind  := SK_FUNC;
                     Inst_Binds (Inst_Bind_Count).Ty_Id     := Syms (ASid).Ty_Id;
                     Inst_Binds (Inst_Bind_Count).Func_Id   := Syms (ASid).Func_Id;
                     Inst_Binds (Inst_Bind_Count).Const_Val := 0;
                     Inst_Bind_Count := Inst_Bind_Count + 1;
                  end if;
               end if;
            else
               -- Constant object parameter (string or integer)
               Inst_Binds (Inst_Bind_Count).Inst_Id   := Inst_Id;
               Inst_Binds (Inst_Bind_Count).Name_Off  := Gen_Params (GP_St + Slot).Name_Off;
               Inst_Binds (Inst_Bind_Count).Name_Len  := Gen_Params (GP_St + Slot).Name_Len;
               Inst_Binds (Inst_Bind_Count).Sym_Kind  := SK_CONST;
               if Peek_Kind (0) = TK_STR then
                  Inst_Binds (Inst_Bind_Count).Ty_Id     := TID_STR;
                  Inst_Binds (Inst_Bind_Count).Func_Id   := T_Pos; -- store token index!
                  Inst_Binds (Inst_Bind_Count).Const_Val := 0;
                  T_Pos := T_Pos + 1;
               else
                  Inst_Binds (Inst_Bind_Count).Ty_Id     := TID_I32;
                  Inst_Binds (Inst_Bind_Count).Func_Id   := -1;
                  Inst_Binds (Inst_Bind_Count).Const_Val := Eval_Const_Expr;
               end if;
               Inst_Bind_Count := Inst_Bind_Count + 1;
            end if;
         end if;
      end loop;

      -- Fill omitted generic formal subprograms with their declared defaults (e.g. `is "="` or `is <>`)
      for P in 0 .. GP_Cnt - 1 loop
         if not Gen_Done (P) and Gen_Params (GP_St + P).Kind = 2 and Gen_Params (GP_St + P).Def_Kind > 0 then
            if Gen_Params (GP_St + P).Def_Kind = 2 and Gen_Params (GP_St + P).Def_Tok >= 0 then
               T_Pos := Gen_Params (GP_St + P).Def_Tok;
               if Peek_Kind (0) = TK_STR then
                  ANOff := Toks (T_Pos).Off;
                  ANLen := Toks (T_Pos).Len;
                  Op_K := SOP_OP_EQ;
                  if Pool_Eq_Str_CI (ANOff, ANLen, "=") then Op_K := SOP_OP_EQ;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, "/=") then Op_K := SOP_OP_NE;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, "<") then Op_K := SOP_OP_LT;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, "<=") then Op_K := SOP_OP_LE;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, ">") then Op_K := SOP_OP_GT;
                  elsif Pool_Eq_Str_CI (ANOff, ANLen, ">=") then Op_K := SOP_OP_GE;
                  end if;
                  P_St := FParam_Count;
                  for K in 0 .. 1 loop
                     FParams (FParam_Count).Name_Off := Pool_Add_Str ("a");
                     FParams (FParam_Count).Name_Len := 1;
                     FParams (FParam_Count).Ty_Id    := TID_I64;
                     FParams (FParam_Count).Is_Byref := False;
                     FParams (FParam_Count).Def_Tok  := -1;
                     FParam_Count := FParam_Count + 1;
                  end loop;
                  Fid := Func_Count;
                  Funcs (Fid).Name_Off    := Gen_Params (GP_St + P).Name_Off;
                  Funcs (Fid).Name_Len    := Gen_Params (GP_St + P).Name_Len;
                  Funcs (Fid).Link_Off    := Gen_Params (GP_St + P).Name_Off;
                  Funcs (Fid).Link_Len    := Gen_Params (GP_St + P).Name_Len;
                  Funcs (Fid).Ret_Ty      := TID_BOOL;
                  Funcs (Fid).Pkg_Id      := Cur_Pkg;
                  Funcs (Fid).Param_Start := P_St;
                  Funcs (Fid).Param_Count := 2;
                  Funcs (Fid).Is_Extern   := False;
                  Funcs (Fid).Is_Export   := False;
                  Funcs (Fid).Is_Varargs  := False;
                  Funcs (Fid).Has_Body    := True;
                  Funcs (Fid).Has_Nested  := False;
                  Funcs (Fid).Nest_Depth  := 0;
                  Funcs (Fid).Def_Tok     := -1;
                  Funcs (Fid).Inst_Id     := Inst_Id;
                  Funcs (Fid).Special_Op  := Op_K;
                  Funcs (Fid).Emitted     := True;
                  Func_Count := Func_Count + 1;
                  Inst_Binds (Inst_Bind_Count).Inst_Id   := Inst_Id;
                  Inst_Binds (Inst_Bind_Count).Name_Off  := Gen_Params (GP_St + P).Name_Off;
                  Inst_Binds (Inst_Bind_Count).Name_Len  := Gen_Params (GP_St + P).Name_Len;
                  Inst_Binds (Inst_Bind_Count).Sym_Kind  := SK_FUNC;
                  Inst_Binds (Inst_Bind_Count).Ty_Id     := TID_BOOL;
                  Inst_Binds (Inst_Bind_Count).Func_Id   := Fid;
                  Inst_Binds (Inst_Bind_Count).Const_Val := 0;
                  Inst_Bind_Count := Inst_Bind_Count + 1;
               else
                  Resolve_Qual_Sym (ASid, APid, ANOff, ANLen);
                  if ASid >= 0 and Syms (ASid).Kind = SK_FUNC then
                     Inst_Binds (Inst_Bind_Count).Inst_Id   := Inst_Id;
                     Inst_Binds (Inst_Bind_Count).Name_Off  := Gen_Params (GP_St + P).Name_Off;
                     Inst_Binds (Inst_Bind_Count).Name_Len  := Gen_Params (GP_St + P).Name_Len;
                     Inst_Binds (Inst_Bind_Count).Sym_Kind  := SK_FUNC;
                     Inst_Binds (Inst_Bind_Count).Ty_Id     := Syms (ASid).Ty_Id;
                     Inst_Binds (Inst_Bind_Count).Func_Id   := Syms (ASid).Func_Id;
                     Inst_Binds (Inst_Bind_Count).Const_Val := 0;
                     Inst_Bind_Count := Inst_Bind_Count + 1;
                  end if;
               end if;
            end if;
         end if;
      end loop;

      Saved_Pkg  := Cur_Pkg;
      Saved_Inst := Cur_Inst;

      if Is_Pkg then
         New_Pkg := Add_Pkg (Inst_Name_Off, Inst_Name_Len, Cur_Pkg, BPKG_NONE);
         Pkgs (New_Pkg).Inst_Id := Inst_Id;
         Sid := Add_Sym (Inst_Name_Off, Inst_Name_Len, SK_PKG, TID_VOID);
         Syms (Sid).Func_Id := New_Pkg;

         -- Push generic bindings into New_Pkg scope
         Cur_Pkg  := New_Pkg;
         Cur_Inst := Inst_Id;
         for I in 0 .. Inst_Bind_Count - 1 loop
            if Inst_Binds (I).Inst_Id = Inst_Id then
               Sid := Add_Sym (Inst_Binds (I).Name_Off, Inst_Binds (I).Name_Len,
                               Inst_Binds (I).Sym_Kind, Inst_Binds (I).Ty_Id);
               Syms (Sid).Func_Id   := Inst_Binds (I).Func_Id;
               Syms (Sid).Const_Val := Inst_Binds (I).Const_Val;
            end if;
         end loop;

         -- Replay generic package spec
         T_Pos := Gens (Gid).Spec_Tok;
         Parse_Package_Spec_Body (False, New_Pkg);

         -- Replay generic package body if loaded
         if Gens (Gid).Body_Tok >= 0 then
            T_Pos := Gens (Gid).Body_Tok;
            Parse_Package_Spec_Body (True, New_Pkg);
         end if;

         Cur_Pkg  := Saved_Pkg;
         Cur_Inst := Saved_Inst;
      else
         -- Generic subprogram instantiation!
         Saved_Syms := Sym_Count;
         Cur_Inst   := Inst_Id;
         for I in 0 .. Inst_Bind_Count - 1 loop
            if Inst_Binds (I).Inst_Id = Inst_Id then
               Sid := Add_Sym (Inst_Binds (I).Name_Off, Inst_Binds (I).Name_Len,
                               Inst_Binds (I).Sym_Kind, Inst_Binds (I).Ty_Id);
               Syms (Sid).Func_Id   := Inst_Binds (I).Func_Id;
               Syms (Sid).Const_Val := Inst_Binds (I).Const_Val;
            end if;
         end loop;

         -- Parse signature from Body_Tok (or Spec_Tok)
         if Gens (Gid).Body_Tok >= 0 then
            T_Pos := Gens (Gid).Body_Tok;
         else
            T_Pos := Gens (Gid).Spec_Tok;
         end if;
         T_Pos := T_Pos + 1; -- skip procedure/function
         T_Pos := T_Pos + 1; -- skip generic name
         Parse_Param_List (P_St, Depth);
         if Is_Fn then
            Expect (TK_RETURN);
            Dst_Ty := Parse_Type_Ref;
         else
            Dst_Ty := TID_VOID;
         end if;
         Fid := Func_Count;
         Make_Mangled_Name ("f_", Cur_Pkg, Inst_Name_Off, Inst_Name_Len, Fid, Link_O, Link_L);
         Funcs (Fid).Name_Off    := Inst_Name_Off;
         Funcs (Fid).Name_Len    := Inst_Name_Len;
         Funcs (Fid).Link_Off    := Link_O;
         Funcs (Fid).Link_Len    := Link_L;
         Funcs (Fid).Ret_Ty      := Dst_Ty;
         Funcs (Fid).Pkg_Id      := Cur_Pkg;
         Funcs (Fid).Param_Start := P_St;
         Funcs (Fid).Param_Count := Depth;
         Funcs (Fid).Is_Extern   := False;
         Funcs (Fid).Is_Export   := False;
         Funcs (Fid).Is_Varargs  := False;
         Funcs (Fid).Has_Body    := (Gens (Gid).Body_Tok >= 0);
         Funcs (Fid).Has_Nested  := False;
         Funcs (Fid).Nest_Depth  := Cur_Nest_Dep;
         Funcs (Fid).Inst_Id     := Inst_Id;
         Funcs (Fid).Special_Op  := SOP_NONE;
         Funcs (Fid).Emitted     := False;
         if Match (TK_IS) then
            Funcs (Fid).Def_Tok := T_Pos;
         else
            Funcs (Fid).Def_Tok := -1;
         end if;
         Func_Count := Func_Count + 1;

         -- Bind generic template's own name to Fid so recursive calls inside generic subprogram body work!
         Inst_Binds (Inst_Bind_Count).Inst_Id   := Inst_Id;
         Inst_Binds (Inst_Bind_Count).Name_Off  := Gens (Gid).Name_Off;
         Inst_Binds (Inst_Bind_Count).Name_Len  := Gens (Gid).Name_Len;
         Inst_Binds (Inst_Bind_Count).Sym_Kind  := SK_FUNC;
         Inst_Binds (Inst_Bind_Count).Ty_Id     := Dst_Ty;
         Inst_Binds (Inst_Bind_Count).Func_Id   := Fid;
         Inst_Binds (Inst_Bind_Count).Const_Val := 0;
         Inst_Bind_Count := Inst_Bind_Count + 1;

         Sym_Count := Saved_Syms;
         Cur_Inst  := Saved_Inst;
         Sid := Add_Sym (Inst_Name_Off, Inst_Name_Len, SK_FUNC, Dst_Ty);
         Syms (Sid).Func_Id := Fid;
      end if;

      T_Pos := Saved_Pos;
   end Instantiate_Generic;

   -- =========================================================================
   -- Unified Declaration Parser (Package Spec/Body, Top-Level, Local/Declare)
   -- =========================================================================

   procedure Parse_Decl_Item (In_Spec : Boolean; Is_Local : Boolean) is
      K : Integer := Peek_Kind (0);
      Is_Fn : Boolean := False;
      Def_Tok, NOff, NLen, P_Start, P_Cnt, Ret_Ty, Fid, Sid, Pid : Integer := 0;
      Link_Off, Link_Len, Gid, Target_Sid, Target_Pid, TNOff, TNLen : Integer := 0;
      Is_Vararg, Is_Const, Is_Dyn, Has_Init : Boolean := False;
      Names_Off : array (0 .. 15) of Integer;
      Names_Len : array (0 .. 15) of Integer;
      Ncnt      : Integer := 0;
      Ty, LT, HT, Slot, Init_R, Init_T, Lo_R, Lo_T, Hi_R, Hi_T, Lo64, Hi64, Sub_R, Len_R, NBytes, Buf_P : Integer := 0;
      Cv        : Long_Integer := 0;
      Expr_Start, Saved_P, Saved_Tgt, Esz, D, Existing_Sid : Integer := 0;
      U_Off, U_Len, UPid : Integer := 0;
   begin
      if K = TK_TYPE or K = TK_SUBTYPE then
         Parse_Type_Decl;
         return;

      elsif K = TK_GENERIC then
         Parse_Generic_Decl;
         return;

      elsif K = TK_USE then
         T_Pos := T_Pos + 1;
         if Match (TK_TYPE) then null; end if;
         loop
            U_Off := Toks (T_Pos).Off;
            U_Len := Toks (T_Pos).Len;
            Expect (TK_IDENT);
            while Match (TK_DOT) loop
               U_Off := Toks (T_Pos).Off;
               U_Len := Toks (T_Pos).Len;
               Expect (TK_IDENT);
            end loop;
            UPid := Find_Pkg (U_Off, U_Len, 0);
            if UPid < 0 then
               UPid := Find_Pkg (U_Off, U_Len, Cur_Pkg);
            end if;
            if UPid > 0 and Use_Count < 1023 then
               Use_Pkgs (Use_Count) := UPid;
               Use_Count := Use_Count + 1;
               Add_Pkg_Use (Cur_Pkg, UPid);
            end if;
            exit when not Match (TK_COMMA);
         end loop;
         Expect (TK_SEMI);
         return;

      elsif K = TK_PRAGMA then
         T_Pos := T_Pos + 1;
         NOff := Toks (T_Pos).Off;
         NLen := Toks (T_Pos).Len;
         Expect (TK_IDENT);
         -- Handle pragma Import / Export attached to previously declared subprogram
         if (Pool_Eq_Str_CI (NOff, NLen, "import") or Pool_Eq_Str_CI (NOff, NLen, "export"))
            and Match (TK_LPAREN)
         then
            -- Skip convention (C)
            while Peek_Kind (0) /= TK_COMMA and Peek_Kind (0) /= TK_RPAREN and Peek_Kind (0) /= TK_EOF loop
               T_Pos := T_Pos + 1;
            end loop;
            if Match (TK_COMMA) then
               TNOff := Toks (T_Pos).Off;
               TNLen := Toks (T_Pos).Len;
               T_Pos := T_Pos + 1;
               Link_Off := TNOff;
               Link_Len := TNLen;
               Is_Vararg := False;
               while Peek_Kind (0) /= TK_RPAREN and Peek_Kind (0) /= TK_EOF loop
                  if Peek_Kind (0) = TK_STR then
                     Link_Off := Toks (T_Pos).Off;
                     Link_Len := Toks (T_Pos).Len;
                  elsif Peek_Kind (0) = TK_IDENT and Pool_Eq_Str_CI (Toks (T_Pos).Off, Toks (T_Pos).Len, "varargs") then
                     Is_Vararg := True;
                  end if;
                  T_Pos := T_Pos + 1;
               end loop;
               Expect (TK_RPAREN);
               Expect (TK_SEMI);
               Sid := Lookup_Sym_Of_Kind (Cur_Pkg, TNOff, TNLen, SK_FUNC);
               if Sid >= 0 then
                  Fid := Syms (Sid).Func_Id;
                  Funcs (Fid).Link_Off := Link_Off;
                  Funcs (Fid).Link_Len := Link_Len;
                  if Pool_Eq_Str_CI (NOff, NLen, "import") then
                     Funcs (Fid).Is_Extern  := True;
                     Funcs (Fid).Is_Varargs := Is_Vararg;
                     if not Compile_Only and (Pool_Eq_Str_CI (Link_Off, Link_Len, "__ada_cmd_arg_count")
                                              or Pool_Eq_Str_CI (Link_Off, Link_Len, "__ada_cmd_arg_len")
                                              or Pool_Eq_Str_CI (Link_Off, Link_Len, "__ada_cmd_arg_copy")
                                              or Pool_Eq_Str_CI (Link_Off, Link_Len, "__ada_cmd_set_exit_status"))
                     then
                        Has_Ada_Cmd_Rt := True;
                        Ensure_Strlen;
                        Ensure_Memcpy;
                     else
                        Emit_Extern_Decl (Fid);
                     end if;
                  else
                     Funcs (Fid).Is_Export := True;
                  end if;
               end if;
               return;
            end if;
         end if;
         while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
            T_Pos := T_Pos + 1;
         end loop;
         Expect (TK_SEMI);
         return;

      elsif K = TK_FOR then
         -- Representation clause: `for T'Size use 8;` or `for T use (...);` or `for T use record ... end record;`
         T_Pos := T_Pos + 1;
         Resolve_Qual_Sym (Sid, Pid, NOff, NLen);
         if Match (TK_TICK) then
            TNOff := Toks (T_Pos).Off;
            TNLen := Toks (T_Pos).Len;
            Expect (TK_IDENT);
            Expect (TK_USE);
            Cv := Eval_Const_Expr;
            Expect (TK_SEMI);
            if Sid >= 0 and Syms (Sid).Kind = SK_TYPE and Pool_Eq_Str_CI (TNOff, TNLen, "size") then
               Ty := Syms (Sid).Ty_Id;
               if Is_Int_Like (Ty) then
                  if Cv = 8 then
                     if Types (Ty).Range_Lo >= 0 then Types (Ty).Kind := TYK_U8; else Types (Ty).Kind := TYK_I8; end if;
                     Types (Ty).Size := 1; Types (Ty).Align := 1;
                  elsif Cv = 16 then
                     if Types (Ty).Range_Lo >= 0 then Types (Ty).Kind := TYK_U16; else Types (Ty).Kind := TYK_I16; end if;
                     Types (Ty).Size := 2; Types (Ty).Align := 2;
                  elsif Cv = 32 then
                     if Types (Ty).Range_Hi > 2147483647 then Types (Ty).Kind := TYK_U32; else Types (Ty).Kind := TYK_I32; end if;
                     Types (Ty).Size := 4; Types (Ty).Align := 4;
                  elsif Cv = 64 then
                     Types (Ty).Kind := TYK_I64; Types (Ty).Size := 8; Types (Ty).Align := 8;
                  end if;
               end if;
            end if;
         else
            Expect (TK_USE);
            if Match (TK_RECORD) then
               while not (Peek_Kind (0) = TK_END and Peek_Kind (1) = TK_RECORD) and Peek_Kind (0) /= TK_EOF loop
                  T_Pos := T_Pos + 1;
               end loop;
               Expect (TK_END); Expect (TK_RECORD); Expect (TK_SEMI);
            else
               while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
                  T_Pos := T_Pos + 1;
               end loop;
               Expect (TK_SEMI);
            end if;
         end if;
         return;

      elsif K = TK_PACKAGE then
         if Peek_Kind (1) = TK_BODY then
            Parse_Package_Spec_Body (True, -1);
         else
            Saved_P := T_Pos;
            T_Pos := T_Pos + 1;
            NOff := Toks (T_Pos).Off;
            NLen := Toks (T_Pos).Len;
            Expect (TK_IDENT);
            if Match (TK_RENAMES) then
               Resolve_Qual_Sym (Target_Sid, Target_Pid, TNOff, TNLen);
               Expect (TK_SEMI);
               if Target_Sid >= 0 and Syms (Target_Sid).Kind = SK_PKG then
                  Sid := Add_Sym (NOff, NLen, SK_PKG, TID_VOID);
                  Syms (Sid).Func_Id := Syms (Target_Sid).Func_Id;
               end if;
            elsif Match (TK_IS) and Match (TK_NEW) then
               Instantiate_Generic (NOff, NLen, True, False);
            else
               T_Pos := Saved_P;
               Parse_Package_Spec_Body (False, -1);
            end if;
         end if;
         return;

      elsif K = TK_PROCEDURE or K = TK_FUNCTION then
         Def_Tok := T_Pos;
         Is_Fn := (K = TK_FUNCTION);
         T_Pos := T_Pos + 1;
         NOff := Toks (T_Pos).Off;
         NLen := Toks (T_Pos).Len;
         if Peek_Kind (0) = TK_STR then
            T_Pos := T_Pos + 1;
         else
            Expect (TK_IDENT);
         end if;

         -- Generic subprogram instantiation: `procedure Foo is new Bar (...);`
         if Peek_Kind (0) = TK_IS and Peek_Kind (1) = TK_NEW then
            T_Pos := T_Pos + 2;
            Instantiate_Generic (NOff, NLen, False, Is_Fn);
            return;
         end if;

         -- Check if this is the body of a previously declared generic subprogram!
         Gid := Lookup_Gen (Cur_Pkg, NOff, NLen);
         if Gid >= 0 and not Gens (Gid).Is_Pkg and Gens (Gid).Body_Tok < 0 then
            Gens (Gid).Body_Tok := Def_Tok;
            Skip_Subprog_Body;
            return;
         end if;

         Parse_Param_List (P_Start, P_Cnt);
         if Is_Fn then
            Expect (TK_RETURN);
            Ret_Ty := Parse_Type_Ref;
         else
            Ret_Ty := TID_VOID;
         end if;

         -- Subprogram renaming: `function Foo (...) return T renames Bar;`
         if Match (TK_RENAMES) then
            Resolve_Qual_Sym (Target_Sid, Target_Pid, TNOff, TNLen);
            Expect (TK_SEMI);
            if Target_Sid >= 0 and Syms (Target_Sid).Kind = SK_FUNC then
               Sid := Add_Sym (NOff, NLen, SK_FUNC, Ret_Ty);
               Syms (Sid).Func_Id := Syms (Target_Sid).Func_Id;
            elsif Target_Sid >= 0 and Syms (Target_Sid).Kind = SK_CONST then
               Sid := Add_Sym (NOff, NLen, SK_CONST, Ret_Ty);
               Syms (Sid).Const_Val := Syms (Target_Sid).Const_Val;
            end if;
            return;
         end if;

         -- Ada 2012 aspect extern
         if Match (TK_WITH) then
            Link_Off := NOff;
            Link_Len := NLen;
            while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
               if Peek_Kind (0) = TK_STR then
                  Link_Off := Toks (T_Pos).Off;
                  Link_Len := Toks (T_Pos).Len;
               end if;
               T_Pos := T_Pos + 1;
            end loop;
            Expect (TK_SEMI);
            Fid := Func_Count;
            Funcs (Fid).Name_Off    := NOff;
            Funcs (Fid).Name_Len    := NLen;
            Funcs (Fid).Link_Off    := Link_Off;
            Funcs (Fid).Link_Len    := Link_Len;
            Funcs (Fid).Ret_Ty      := Ret_Ty;
            Funcs (Fid).Pkg_Id      := Cur_Pkg;
            Funcs (Fid).Param_Start := P_Start;
            Funcs (Fid).Param_Count := P_Cnt;
            Funcs (Fid).Is_Extern   := True;
            Funcs (Fid).Is_Export   := False;
            Funcs (Fid).Is_Varargs  := False;
            Funcs (Fid).Has_Body    := False;
            Funcs (Fid).Has_Nested  := False;
            Funcs (Fid).Nest_Depth  := 0;
            Funcs (Fid).Def_Tok     := Def_Tok;
            Funcs (Fid).Inst_Id     := Cur_Inst;
            Funcs (Fid).Special_Op  := SOP_NONE;
            Funcs (Fid).Emitted     := True;
            Func_Count := Func_Count + 1;
            Sid := Add_Sym (NOff, NLen, SK_FUNC, Ret_Ty);
            Syms (Sid).Func_Id := Fid;
            Emit_Extern_Decl (Fid);
            return;
         end if;

         -- Forward / spec declaration (possibly followed by pragma Import/Export)
         if Match (TK_SEMI) then
            Fid := Func_Count;
            Make_Mangled_Name ("f_", Cur_Pkg, NOff, NLen, Fid, Link_Off, Link_Len);
            Funcs (Fid).Name_Off    := NOff;
            Funcs (Fid).Name_Len    := NLen;
            Funcs (Fid).Link_Off    := Link_Off;
            Funcs (Fid).Link_Len    := Link_Len;
            Funcs (Fid).Ret_Ty      := Ret_Ty;
            Funcs (Fid).Pkg_Id      := Cur_Pkg;
            Funcs (Fid).Param_Start := P_Start;
            Funcs (Fid).Param_Count := P_Cnt;
            Funcs (Fid).Is_Extern   := False;
            Funcs (Fid).Is_Export   := False;
            Funcs (Fid).Is_Varargs  := False;
            Funcs (Fid).Has_Body    := False;
            Funcs (Fid).Has_Nested  := False;
            Funcs (Fid).Nest_Depth  := Cur_Nest_Dep;
            Funcs (Fid).Def_Tok     := -1;
            Funcs (Fid).Inst_Id     := Cur_Inst;
            Funcs (Fid).Special_Op  := SOP_NONE;
            Funcs (Fid).Emitted     := False;
            Func_Count := Func_Count + 1;
            Sid := Add_Sym (NOff, NLen, SK_FUNC, Ret_Ty);
            Syms (Sid).Func_Id := Fid;
            return;
         end if;

         Expect (TK_IS);

         -- Separate body stub: `procedure Foo is separate;`
         if Match (TK_SEPARATE) then
            Expect (TK_SEMI);
            Fid := Find_Spec_Func (Cur_Pkg, NOff, NLen, P_Start, P_Cnt, Ret_Ty);
            if Fid < 0 then
               Fid := Func_Count;
               Make_Mangled_Name ("f_", Cur_Pkg, NOff, NLen, Fid, Link_Off, Link_Len);
               Funcs (Fid).Name_Off    := NOff;
               Funcs (Fid).Name_Len    := NLen;
               Funcs (Fid).Link_Off    := Link_Off;
               Funcs (Fid).Link_Len    := Link_Len;
               Funcs (Fid).Ret_Ty      := Ret_Ty;
               Funcs (Fid).Pkg_Id      := Cur_Pkg;
               Funcs (Fid).Param_Start := P_Start;
               Funcs (Fid).Param_Count := P_Cnt;
               Funcs (Fid).Is_Extern   := False;
               Funcs (Fid).Is_Export   := False;
               Funcs (Fid).Is_Varargs  := False;
               Funcs (Fid).Has_Body    := False;
               Funcs (Fid).Has_Nested  := False;
               Funcs (Fid).Nest_Depth  := Cur_Nest_Dep;
               Funcs (Fid).Def_Tok     := -1;
               Funcs (Fid).Inst_Id     := Cur_Inst;
               Funcs (Fid).Special_Op  := SOP_NONE;
               Funcs (Fid).Emitted     := False;
               Func_Count := Func_Count + 1;
               Sid := Add_Sym (NOff, NLen, SK_FUNC, Ret_Ty);
               Syms (Sid).Func_Id := Fid;
            end if;
            return;
         end if;

         -- Regular subprogram body! Match existing spec if present
         Fid := Find_Spec_Func (Cur_Pkg, NOff, NLen, P_Start, P_Cnt, Ret_Ty);
         if Fid >= 0 then
            Funcs (Fid).Has_Body := True;
            Funcs (Fid).Def_Tok  := T_Pos;
            Funcs (Fid).Param_Start := P_Start;
            Funcs (Fid).Param_Count := P_Cnt;
         else
            Fid := Func_Count;
            Make_Mangled_Name ("f_", Cur_Pkg, NOff, NLen, Fid, Link_Off, Link_Len);
            Funcs (Fid).Name_Off    := NOff;
            Funcs (Fid).Name_Len    := NLen;
            Funcs (Fid).Link_Off    := Link_Off;
            Funcs (Fid).Link_Len    := Link_Len;
            Funcs (Fid).Ret_Ty      := Ret_Ty;
            Funcs (Fid).Pkg_Id      := Cur_Pkg;
            Funcs (Fid).Param_Start := P_Start;
            Funcs (Fid).Param_Count := P_Cnt;
            Funcs (Fid).Is_Extern   := False;
            Funcs (Fid).Is_Export   := False;
            Funcs (Fid).Is_Varargs  := False;
            Funcs (Fid).Has_Body    := True;
            Funcs (Fid).Has_Nested  := False;
            Funcs (Fid).Nest_Depth  := Cur_Nest_Dep;
            Funcs (Fid).Def_Tok     := T_Pos;
            Funcs (Fid).Inst_Id     := Cur_Inst;
            Funcs (Fid).Special_Op  := SOP_NONE;
            Funcs (Fid).Emitted     := False;
            Func_Count := Func_Count + 1;
            Sid := Add_Sym (NOff, NLen, SK_FUNC, Ret_Ty);
            Syms (Sid).Func_Id := Fid;
         end if;
         Skip_Subprog_Body;
         return;
      end if;

      -- Object, constant, exception, or renaming declaration
      Ncnt := 0;
      loop
         Names_Off (Ncnt) := Toks (T_Pos).Off;
         Names_Len (Ncnt) := Toks (T_Pos).Len;
         Expect (TK_IDENT);
         Ncnt := Ncnt + 1;
         exit when not Match (TK_COMMA);
      end loop;
      Expect (TK_COLON);

      -- Exception declaration: `My_Err : exception [renames Other];`
      if Match (TK_EXCEPTION) then
         if Match (TK_RENAMES) then
            Resolve_Qual_Sym (Target_Sid, Target_Pid, TNOff, TNLen);
            Expect (TK_SEMI);
            for I in 0 .. Ncnt - 1 loop
               Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_EXC, TID_I32);
               if Target_Sid >= 0 then
                  Syms (Sid).Const_Val := Syms (Target_Sid).Const_Val;
               end if;
            end loop;
         else
            Expect (TK_SEMI);
            for I in 0 .. Ncnt - 1 loop
               Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_EXC, TID_I32);
               Syms (Sid).Const_Val := Long_Integer (Next_Exc_Id);
               Next_Exc_Id := Next_Exc_Id + 1;
            end loop;
         end if;
         return;
      end if;

      Is_Const := Match (TK_CONSTANT);
      Is_Dyn   := False;
      LT := -1; HT := -1;
      Last_Disc_Tok := -1;
      if Is_Const and Peek_Kind (0) = TK_ASSIGN then
         Ty := TID_I32;
      else
         Ty := Parse_Type_Ref_Full (Is_Dyn, LT, HT);
      end if;
      Target_Sid := Last_Disc_Tok; -- preserve discriminant constraint token if any

      -- Object renaming: `X : T renames Expr;`
      if Match (TK_RENAMES) then
         if Is_Local then
            Emit_Lval (Init_R, Init_T);
            Expect (TK_SEMI);
            for I in 0 .. Ncnt - 1 loop
               Slot := Emit_Alloca (TID_PTR);
               Emit_Store (Slot, TID_PTR, Init_R, TID_PTR);
               Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_RENAME, Init_T);
               Syms (Sid).Reg_Id := Slot;
            end loop;
         else
            -- Package-level object renaming: create a global pointer alias initialized during elaboration
            Expr_Start := T_Pos;
            while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
               T_Pos := T_Pos + 1;
            end loop;
            Expect (TK_SEMI);
            for I in 0 .. Ncnt - 1 loop
               Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_GLOB_REN, Ty);
               Make_Mangled_Name ("gren_", Cur_Pkg, Names_Off (I), Names_Len (I), Sid, Link_Off, Link_Len);
               Syms (Sid).Link_Off := Link_Off;
               Syms (Sid).Link_Len := Link_Len;
               Buf_Put_Str (BUF_DATA, ".data @");
               Buf_Put_Pool (BUF_DATA, Link_Off, Link_Len);
               Buf_Put_Str (BUF_DATA, ", ptr, align 8\n    .ptr null\n.enddata\n");
               if Elab_Count < 4096 then
                  Elabs (Elab_Count).Kind     := 4;
                  Elabs (Elab_Count).Sym_Id   := Sid;
                  Elabs (Elab_Count).Pkg_Id   := Cur_Pkg;
                  Elabs (Elab_Count).Inst_Id  := Cur_Inst;
                  Elabs (Elab_Count).Expr_Tok := Expr_Start;
                  Elab_Count := Elab_Count + 1;
               end if;
            end loop;
         end if;
         return;
      end if;

      -- Local variable / constant (inside a subprogram or declare block)
      if Is_Local then
         if Is_Dyn then
            -- Dynamic-bound local array: `Buf : String (1 .. N) [:= (others => Pad) | := Expr];`
            Ensure_Calloc;
            Saved_P := T_Pos;
            T_Pos := LT; Emit_Expr (Lo_R, Lo_T);
            T_Pos := HT; Emit_Expr (Hi_R, Hi_T);
            T_Pos := Saved_P;
            Emit_Coerce (Lo_R, Lo_T, TID_I64, Lo64);
            Emit_Coerce (Hi_R, Hi_T, TID_I64, Hi64);
            Sub_R := Fresh_Reg; Len_R := Fresh_Reg; NBytes := Fresh_Reg; Buf_P := Fresh_Reg;
            Esz := Types (Types (Ty).Elem_Ty).Size;
            if Esz <= 0 then Esz := 1; end if;
            Buf_Put_Str (BUF_BODY, "    ");
            Buf_Put_Reg (BUF_BODY, Sub_R);
            Buf_Put_Str (BUF_BODY, " = sub.i64 ");
            Buf_Put_Reg (BUF_BODY, Hi64);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Lo64);
            Buf_Put_Str (BUF_BODY, "\n    ");
            Buf_Put_Reg (BUF_BODY, Len_R);
            Buf_Put_Str (BUF_BODY, " = add.i64 ");
            Buf_Put_Reg (BUF_BODY, Sub_R);
            Buf_Put_Str (BUF_BODY, ", 1\n    ");
            Buf_Put_Reg (BUF_BODY, NBytes);
            Buf_Put_Str (BUF_BODY, " = add.i64 ");
            Buf_Put_Reg (BUF_BODY, Len_R);
            Buf_Put_Str (BUF_BODY, ", 1\n    ");
            Buf_Put_Reg (BUF_BODY, Buf_P);
            Buf_Put_Str (BUF_BODY, " = call @calloc(");
            Buf_Put_Reg (BUF_BODY, NBytes);
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Esz));
            Buf_Put_Str (BUF_BODY, ")\n");

            Has_Init := Match (TK_ASSIGN);
            if Has_Init then
               if Peek_Kind (0) = TK_LPAREN and Peek_Kind (1) = TK_OTHERS then
                  T_Pos := T_Pos + 2;
                  Expect (TK_ARROW);
                  Emit_Expr (Init_R, Init_T);
                  Expect (TK_RPAREN);
                  -- Fill Len_R elements of Buf_P with Init_R via simple loop
                  Slot := Emit_Alloca (TID_I64);
                  Buf_Put_Str (BUF_BODY, "    store.i64 0, ");
                  Buf_Put_Reg (BUF_BODY, Slot);
                  Buf_Put_Str (BUF_BODY, ", align 8\n");
                  Target_Sid := Fresh_Blk; Target_Pid := Fresh_Blk; TNOff := Fresh_Blk;
                  Buf_Put_Str (BUF_BODY, "    jmp ");
                  Buf_Put_Lbl (BUF_BODY, Target_Sid);
                  Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Label (Target_Sid);
                  Emit_Load (Slot, TID_I64, TNLen);
                  Fid := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Fid);
                  Buf_Put_Str (BUF_BODY, " = cmp_lt_s.i64 ");
                  Buf_Put_Reg (BUF_BODY, TNLen);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Len_R);
                  Buf_Put_Str (BUF_BODY, "\n    br ");
                  Buf_Put_Reg (BUF_BODY, Fid);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Lbl (BUF_BODY, Target_Pid);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Lbl (BUF_BODY, TNOff);
                  Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Label (Target_Pid);
                  Emit_Elem_Ptr_Reg (Types (Ty).Elem_Ty, Buf_P, TNLen, Pid);
                  Emit_Store (Pid, Types (Ty).Elem_Ty, Init_R, Init_T);
                  Gid := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, Gid);
                  Buf_Put_Str (BUF_BODY, " = add.i64 ");
                  Buf_Put_Reg (BUF_BODY, TNLen);
                  Buf_Put_Str (BUF_BODY, ", 1\n    store.i64 ");
                  Buf_Put_Reg (BUF_BODY, Gid);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Slot);
                  Buf_Put_Str (BUF_BODY, ", align 8\n    jmp ");
                  Buf_Put_Lbl (BUF_BODY, Target_Sid);
                  Buf_Put_Str (BUF_BODY, "\n");
                  Emit_Label (TNOff);
                  Has_Init := False;
               else
                  Emit_Expr (Init_R, Init_T);
               end if;
            end if;
            Expect (TK_SEMI);
            for I in 0 .. Ncnt - 1 loop
               Slot := Emit_Alloca (Ty);
               Emit_Make_Slice (Slot, Buf_P, Lo64, Hi64);
               if Has_Init then
                  Emit_Slice_Elem_Copy (Slot, Ty, Init_R, Init_T);
               end if;
               Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_LOCAL, Ty);
               Syms (Sid).Reg_Id    := Slot;
               Syms (Sid).Is_DynArr := True;
            end loop;
            return;
         end if;

         Has_Init := Match (TK_ASSIGN);
         if Has_Init then
            Saved_Tgt := Cur_Target_Ty;
            Cur_Target_Ty := Ty;
            Emit_Expr (Init_R, Init_T);
            Cur_Target_Ty := Saved_Tgt;
            if Is_Const and Ty = TID_I32 then
               Ty := Init_T;
            end if;
         end if;
         Expect (TK_SEMI);
         for I in 0 .. Ncnt - 1 loop
            Slot := Emit_Alloca (Ty);
            Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_LOCAL, Ty);
            Syms (Sid).Reg_Id := Slot;
            if Has_Init then
               Emit_Store (Slot, Ty, Init_R, Init_T);
            else
               Emit_Zero_Init (Slot, Ty);
            end if;
         end loop;
         return;
      end if;

      -- Global / Package-level constant or variable
      -- Deferred constant in package spec: `Null_Unbounded_String : constant Unbounded_String;`
      if Is_Const and Match (TK_SEMI) then
         for I in 0 .. Ncnt - 1 loop
            Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_GLOBAL, Ty);
            Make_Mangled_Name ("g_", Cur_Pkg, Names_Off (I), Names_Len (I), Sid, Link_Off, Link_Len);
            Syms (Sid).Link_Off := Link_Off;
            Syms (Sid).Link_Len := Link_Len;
         end loop;
         return;
      end if;

      if Is_Const and not Is_Agg_Type (Ty) and not Is_Float_Type (Ty) then
         -- Try compile-time integer constant evaluation
         Expect (TK_ASSIGN);
         Saved_P := T_Pos;
         if Peek_Kind (0) = TK_FLOAT then
            for I in 0 .. Ncnt - 1 loop
               Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_CONST_F64, TID_F64);
               Syms (Sid).Init_Tok := Saved_P;
            end loop;
            T_Pos := T_Pos + 1;
            Expect (TK_SEMI);
            return;
         end if;
         -- Check if pure static expression (no calls/variables)
         D := 0;
         Has_Init := True;
         while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
            if Peek_Kind (0) = TK_IDENT then
               Target_Sid := Lookup_Sym (Toks (T_Pos).Off, Toks (T_Pos).Len);
               if Target_Sid >= 0 and (Syms (Target_Sid).Kind = SK_FUNC or Syms (Target_Sid).Kind = SK_GLOBAL) then
                  Has_Init := False;
               end if;
            end if;
            T_Pos := T_Pos + 1;
         end loop;
         T_Pos := Saved_P;
         if Has_Init then
            Cv := Eval_Const_Expr;
            Expect (TK_SEMI);
            if Ty = TID_I32 and (Cv > 2147483647 or Cv < -2147483647) then
               Ty := TID_I64;
            end if;
            for I in 0 .. Ncnt - 1 loop
               Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_CONST, Ty);
               Syms (Sid).Const_Val := Cv;
            end loop;
            return;
         end if;
         -- Otherwise fall through to runtime-initialized global!
         Expr_Start := T_Pos;
         while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
            T_Pos := T_Pos + 1;
         end loop;
         Expect (TK_SEMI);
      else
         Expr_Start := -1;
         if Match (TK_ASSIGN) then
            Expr_Start := T_Pos;
            while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
               T_Pos := T_Pos + 1;
            end loop;
         end if;
         Expect (TK_SEMI);
      end if;

      for I in 0 .. Ncnt - 1 loop
         -- Reuse deferred constant global if completing it in private part
         Existing_Sid := -1;
         if Is_Const then
            Existing_Sid := Lookup_Sym_Of_Kind (Cur_Pkg, Names_Off (I), Names_Len (I), SK_GLOBAL);
         end if;
         if Existing_Sid >= 0 then
            Sid := Existing_Sid;
            Syms (Sid).Ty_Id := Ty;
            Link_Off := Syms (Sid).Link_Off;
            Link_Len := Syms (Sid).Link_Len;
         else
            Sid := Add_Sym (Names_Off (I), Names_Len (I), SK_GLOBAL, Ty);
            Make_Mangled_Name ("g_", Cur_Pkg, Names_Off (I), Names_Len (I), Sid, Link_Off, Link_Len);
            Syms (Sid).Link_Off := Link_Off;
            Syms (Sid).Link_Len := Link_Len;
         end if;

         Buf_Put_Str (BUF_DATA, ".data @");
         Buf_Put_Pool (BUF_DATA, Link_Off, Link_Len);
         Buf_Put_Str (BUF_DATA, ", ");
         Emit_Pir_Full_Type (BUF_DATA, Ty);
         Buf_Put_Str (BUF_DATA, ", align ");
         Buf_Put_Int (BUF_DATA, Long_Integer (Types (Ty).Align));
         Buf_Put_Str (BUF_DATA, "\n");
         if Is_Agg_Type (Ty) then
            Buf_Put_Str (BUF_DATA, "    .zero\n");
         elsif Types (Ty).Kind = TYK_PTR then
            Buf_Put_Str (BUF_DATA, "    .ptr null\n");
         elsif Types (Ty).Kind = TYK_F32 then
            Buf_Put_Str (BUF_DATA, "    .f32 0.0\n");
         elsif Types (Ty).Kind = TYK_F64 then
            Buf_Put_Str (BUF_DATA, "    .f64 0.0\n");
         else
            Buf_Put_Str (BUF_DATA, "    .");
            Emit_Pir_Scalar_Type (BUF_DATA, Ty);
            Buf_Put_Str (BUF_DATA, " 0\n");
         end if;
         Buf_Put_Str (BUF_DATA, ".enddata\n");

         if Expr_Start >= 0 then
            Elabs (Elab_Count).Kind     := 1;
            Elabs (Elab_Count).Sym_Id   := Sid;
            Elabs (Elab_Count).Expr_Tok := Expr_Start;
            Elabs (Elab_Count).Pkg_Id   := Cur_Pkg;
            Elabs (Elab_Count).Inst_Id  := Cur_Inst;
            Elab_Count := Elab_Count + 1;
         elsif Target_Sid >= 0 and Types (Ty).Kind = TYK_RECORD and Types (Ty).Field_Count > 0 then
            Elabs (Elab_Count).Kind     := 3; -- discriminant field 0 init
            Elabs (Elab_Count).Sym_Id   := Sid;
            Elabs (Elab_Count).Expr_Tok := Target_Sid;
            Elabs (Elab_Count).Pkg_Id   := Cur_Pkg;
            Elabs (Elab_Count).Inst_Id  := Cur_Inst;
            Elab_Count := Elab_Count + 1;
         end if;
      end loop;
      if In_Spec or D < 0 then null; end if;
   end Parse_Decl_Item;

   -- =========================================================================
   -- Package Spec & Body Parsing
   -- =========================================================================

   procedure Parse_Package_Spec_Body (In_Body : Boolean; Force_Pkg_Id : Integer) is
      NOff, NLen, Pid, Sid, Saved_Pkg, Saved_Use, Gid, Start_Tok : Integer := 0;
      Saved_Body_D : Boolean := In_Pkg_Body_D;
      Nest : Integer := 0;
   begin
      Start_Tok := T_Pos;
      Expect (TK_PACKAGE);
      if In_Body then
         Expect (TK_BODY);
      end if;
      NOff := Toks (T_Pos).Off;
      NLen := Toks (T_Pos).Len;
      Expect (TK_IDENT);

      -- If this is a package body (and not currently instantiating), auto-load spec first
      -- so we know whether it's a generic package body!
      if In_Body and Force_Pkg_Id < 0 then
         Gid := Lookup_Gen (Cur_Pkg, NOff, NLen);
         Pid := Find_Pkg (NOff, NLen, Cur_Pkg);
         if Gid < 0 and Pid < 0 then
            Load_Unit_By_Name (NOff, NLen, False);
            Gid := Lookup_Gen (Cur_Pkg, NOff, NLen);
         end if;
         if Gid >= 0 and Gens (Gid).Is_Pkg then
            Gens (Gid).Body_Tok := Start_Tok;
            Expect (TK_IS);
            Nest := 1;
            while Nest > 0 and Peek_Kind (0) /= TK_EOF loop
               if Peek_Kind (0) = TK_BEGIN or Peek_Kind (0) = TK_RECORD then
                  Nest := Nest + 1; T_Pos := T_Pos + 1;
               elsif Peek_Kind (0) = TK_END then
                  T_Pos := T_Pos + 1;
                  if Peek_Kind (0) = TK_IF or Peek_Kind (0) = TK_LOOP or Peek_Kind (0) = TK_CASE then
                     T_Pos := T_Pos + 1;
                  elsif Peek_Kind (0) = TK_RECORD then
                     Nest := Nest - 1; T_Pos := T_Pos + 1;
                  else
                     Nest := Nest - 1;
                     if Nest = 0 then
                        if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
                        Expect (TK_SEMI);
                     end if;
                  end if;
               else
                  T_Pos := T_Pos + 1;
               end if;
            end loop;
            return;
         end if;
      end if;

      Expect (TK_IS);

      -- Separate package body stub
      if In_Body and Match (TK_SEPARATE) then
         Expect (TK_SEMI);
         return;
      end if;

      if Force_Pkg_Id >= 0 then
         Pid := Force_Pkg_Id;
      else
         Pid := Find_Pkg (NOff, NLen, Cur_Pkg);
         if Pid < 0 then
            Pid := Add_Pkg (NOff, NLen, Cur_Pkg, BPKG_NONE);
            if Pool_Eq_Str_CI (NOff, NLen, "text2_io") then
               Pkgs (Pid).Builtin_Kind := BPKG_TEXTIO;
            end if;
            Sid := Add_Sym (NOff, NLen, SK_PKG, TID_VOID);
            Syms (Sid).Func_Id := Pid;
         end if;
      end if;

      -- Attach active context-clause `use` packages to this package permanently!
      for I in Use_Base .. Use_Count - 1 loop
         Add_Pkg_Use (Pid, Use_Pkgs (I));
      end loop;

      if In_Body then Pkgs (Pid).Body_Done := True;
      else Pkgs (Pid).Spec_Done := True;
      end if;

      Saved_Pkg     := Cur_Pkg;
      Saved_Use     := Use_Count;
      Cur_Pkg       := Pid;
      In_Pkg_Body_D := In_Body;

      while Peek_Kind (0) /= TK_END and Peek_Kind (0) /= TK_BEGIN and Peek_Kind (0) /= TK_EOF loop
         if Match (TK_PRIVATE) then
            null;
         else
            Parse_Decl_Item (not In_Body, False);
         end if;
      end loop;

      In_Pkg_Body_D := Saved_Body_D;

      -- Optional package body elaboration statements (`begin ... end P;`)
      if In_Body and Peek_Kind (0) = TK_BEGIN then
         Elabs (Elab_Count).Kind     := 2;
         Elabs (Elab_Count).Sym_Id   := -1;
         Elabs (Elab_Count).Expr_Tok := T_Pos;
         Elabs (Elab_Count).Pkg_Id   := Pid;
         Elabs (Elab_Count).Inst_Id  := Cur_Inst;
         Elab_Count := Elab_Count + 1;
         -- Skip over elaboration begin ... end [Name];
         Expect (TK_BEGIN);
         Nest := 1;
         while Nest > 0 and Peek_Kind (0) /= TK_EOF loop
            if Peek_Kind (0) = TK_BEGIN then
               Nest := Nest + 1; T_Pos := T_Pos + 1;
            elsif Peek_Kind (0) = TK_END then
               T_Pos := T_Pos + 1;
               if Peek_Kind (0) = TK_IF or Peek_Kind (0) = TK_LOOP or Peek_Kind (0) = TK_CASE
                  or Peek_Kind (0) = TK_RECORD or Peek_Kind (0) = TK_SELECT then
                  T_Pos := T_Pos + 1;
               else
                  Nest := Nest - 1;
                  if Nest = 0 then
                     if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
                     Expect (TK_SEMI);
                  end if;
               end if;
            else
               T_Pos := T_Pos + 1;
            end if;
         end loop;
      else
         Expect (TK_END);
         if Peek_Kind (0) = TK_IDENT then T_Pos := T_Pos + 1; end if;
         Expect (TK_SEMI);
      end if;

      Cur_Pkg   := Saved_Pkg;
      Use_Count := Saved_Use;
   end Parse_Package_Spec_Body;

   -- =========================================================================
   -- Multi-Unit File Loader (-I search paths, .ads/.adb + DIANA _.a/.a)
   -- =========================================================================

   function Try_Open_Path_In_Dir (Dir_Idx : Integer; NOff : Integer; NLen : Integer;
                                  Max_Name : Integer; Ext : String) return Address is
      Pos  : Integer := 0;
      DOff : Integer := Inc_Dir_Off (Dir_Idx);
      DLen : Integer := Inc_Dir_Len (Dir_Idx);
      Use_L : Integer := NLen;
      ELen : Integer := Integer (Length (Ext));
   begin
      if Max_Name > 0 and Use_L > Max_Name then
         Use_L := Max_Name;
      end if;
      for I in 0 .. DLen - 1 loop
         Path_Buf (Pos) := Pool (DOff + I);
         Pos := Pos + 1;
      end loop;
      if Pos > 0 and Path_Buf (Pos - 1) /= 47 then
         Path_Buf (Pos) := 47; -- '/'
         Pos := Pos + 1;
      end if;
      for I in 0 .. Use_L - 1 loop
         Path_Buf (Pos) := To_Lower (Pool (NOff + I));
         Pos := Pos + 1;
      end loop;
      for I in 0 .. ELen - 1 loop
         Path_Buf (Pos) := Ext (I);
         Pos := Pos + 1;
      end loop;
      Path_Buf (Pos) := 0;
      Path_Len := Pos;
      return C_Fopen_Buf (Path_Buf (0), "rb");
   end Try_Open_Path_In_Dir;

   function Is_Path_Loaded return Boolean is
      Ok : Boolean := True;
   begin
      for I in 0 .. Loaded_Count - 1 loop
         if Loaded_Len (I) = Path_Len then
            Ok := True;
            for J in 0 .. Path_Len - 1 loop
               if Pool (Loaded_Off (I) + J) /= Path_Buf (J) then
                  Ok := False;
                  exit;
               end if;
            end loop;
            if Ok then return True; end if;
         end if;
      end loop;
      return False;
   end Is_Path_Loaded;

   procedure Mark_Path_Loaded is
      Off : Integer := Pool_Len;
   begin
      if Loaded_Count < 256 then
         for J in 0 .. Path_Len - 1 loop
            Pool_Put_Byte (Path_Buf (J));
         end loop;
         Loaded_Off (Loaded_Count) := Off;
         Loaded_Len (Loaded_Count) := Path_Len;
         Loaded_Count := Loaded_Count + 1;
      end if;
   end Mark_Path_Loaded;

   function Load_File_Into_Toks (Fp : Address) return Integer is
      N_Read : Long_Integer := 0;
      Rc     : Integer := 0;
   begin
      N_Read := C_Fread (Src_Buf (0), 1, 524280, Fp);
      Rc     := C_Fclose (Fp);
      if Rc < 0 then null; end if;
      Src_Len := Integer (N_Read);
      Src_Buf (Src_Len) := 0;
      return Lex_Append;
   end Load_File_Into_Toks;

   procedure Load_Unit_By_Name (NOff : Integer; NLen : Integer; Need_Body : Boolean) is
      Pid, Gid, FSid, Saved_Pos, Saved_Pkg, Saved_Use, Saved_Use_Base, Start_T : Integer := 0;
      Saved_With : Boolean := In_With_Load;
      Fp : Address := null;
      Alt_Off : Integer := 0;
   begin
      -- Skip builtin standard/library packages
      if Pool_Eq_Str_CI (NOff, NLen, "text_io")
         or Pool_Eq_Str_CI (NOff, NLen, "ada")
         or Pool_Eq_Str_CI (NOff, NLen, "system")
         or Pool_Eq_Str_CI (NOff, NLen, "interfaces")
         or Pool_Eq_Str_CI (NOff, NLen, "unchecked_conversion")
         or Pool_Eq_Str_CI (NOff, NLen, "unchecked_deallocation")
         or Pool_Eq_Str_CI (NOff, NLen, "io_exceptions")
         or Pool_Eq_Str_CI (NOff, NLen, "direct_io")
         or Pool_Eq_Str_CI (NOff, NLen, "sequential_io")
         or Pool_Eq_Str_CI (NOff, NLen, "calendar")
         or Pool_Eq_Str_CI (NOff, NLen, "standard")
      then
         return;
      end if;

      Pid := Find_Pkg (NOff, NLen, 0);
      Gid := Lookup_Gen (0, NOff, NLen);

      -- Load spec if not yet loaded
      if (Pid < 0 or (Pid >= 0 and not Pkgs (Pid).Spec_Done)) and Gid < 0 then
         Fp := null;
         for D in 0 .. Inc_Dir_Count - 1 loop
            Fp := Try_Open_Path_In_Dir (D, NOff, NLen, 0, ".ads");
            if Fp /= null then exit; end if;
            Fp := Try_Open_Path_In_Dir (D, NOff, NLen, 0, "_.a");
            if Fp /= null then exit; end if;
            Fp := Try_Open_Path_In_Dir (D, NOff, NLen, 7, "_.a");
            if Fp /= null then exit; end if;
            if Pool_Eq_Str_CI (NOff, NLen, "dianattr") then
               Alt_Off := Pool_Add_Str ("diana");
               Fp := Try_Open_Path_In_Dir (D, Alt_Off, 5, 0, "_.a");
               if Fp /= null then exit; end if;
            end if;
         end loop;
         if Fp /= null then
            if Is_Path_Loaded then
               Saved_Pos := C_Fclose (Fp);
            else
               Mark_Path_Loaded;
               Start_T        := Load_File_Into_Toks (Fp);
               Saved_Pos      := T_Pos;
               Saved_Pkg      := Cur_Pkg;
               Saved_Use      := Use_Count;
               Saved_Use_Base := Use_Base;
               Cur_Pkg        := 0;
               Use_Base       := Use_Count;
               In_With_Load   := True;
               Compile_Unit_From_Tok (Start_T);
               In_With_Load   := Saved_With;
               T_Pos          := Saved_Pos;
               Cur_Pkg        := Saved_Pkg;
               Use_Count      := Saved_Use;
               Use_Base       := Saved_Use_Base;
            end if;
         end if;
      end if;

      Pid  := Find_Pkg (NOff, NLen, 0);
      Gid  := Lookup_Gen (0, NOff, NLen);
      FSid := Lookup_Sym_Of_Kind (0, NOff, NLen, SK_FUNC);

      -- Load body if needed (Phase 2 body pass OR generic package whose body is needed for instantiation!)
      if (Need_Body or (Gid >= 0 and Gens (Gid).Body_Tok < 0))
         and ((Pid >= 0 and not Pkgs (Pid).Body_Done)
              or (Gid >= 0 and Gens (Gid).Body_Tok < 0)
              or (Pid < 0 and Gid < 0 and FSid >= 0 and not Funcs (Syms (FSid).Func_Id).Has_Body))
      then
         if Pid >= 0 and Need_Body then
            Pkgs (Pid).Body_Done := True;
         end if;
         Fp := null;
         for D in 0 .. Inc_Dir_Count - 1 loop
            Fp := Try_Open_Path_In_Dir (D, NOff, NLen, 0, ".adb");
            if Fp /= null then exit; end if;
            Fp := Try_Open_Path_In_Dir (D, NOff, NLen, 0, ".a");
            if Fp /= null then exit; end if;
            Fp := Try_Open_Path_In_Dir (D, NOff, NLen, 8, ".a");
            if Fp /= null then exit; end if;
         end loop;
         if Fp /= null then
            if Is_Path_Loaded then
               Saved_Pos := C_Fclose (Fp);
            else
               Mark_Path_Loaded;
               if Pid >= 0 then
                  Pkgs (Pid).Body_Done := True;
               end if;
               Start_T        := Load_File_Into_Toks (Fp);
               Saved_Pos      := T_Pos;
               Saved_Pkg      := Cur_Pkg;
               Saved_Use      := Use_Count;
               Saved_Use_Base := Use_Base;
               Cur_Pkg        := 0;
               Use_Base       := Use_Count;
               In_With_Load   := True;
               Compile_Unit_From_Tok (Start_T);
               In_With_Load   := Saved_With;
               T_Pos          := Saved_Pos;
               Cur_Pkg        := Saved_Pkg;
               Use_Count      := Saved_Use;
               Use_Base       := Saved_Use_Base;
            end if;
         end if;
      end if;
   end Load_Unit_By_Name;

   -- =========================================================================
   -- Subprogram Emission (with Nested Subprograms, Display Frames & Generic Bindings)
   -- =========================================================================

   procedure Flush_Cur_Func_To_Func_Buf is
   begin
      for I in 0 .. Alloc_Len - 1 loop
         Buf_Put_Byte (BUF_FUNC, Alloc_Buf (I));
      end loop;
      for I in 0 .. Body_Len - 1 loop
         Buf_Put_Byte (BUF_FUNC, Body_Buf (I));
      end loop;
      Buf_Put_Str (BUF_FUNC, ".endproc\n\n");
   end Flush_Cur_Func_To_Func_Buf;

   -- Scan ENTIRE subprogram body (including declare blocks) to detect nested subprograms or local generics
   function Decl_Part_Has_Nested (Start_Tok : Integer) return Boolean is
      J     : Integer := Start_Tok;
      K     : Integer := 0;
      Depth : Integer := 0;
      In_Body : Boolean := False;
   begin
      while J < Tok_Count loop
         K := Toks (J).Kind;
         if K = TK_EOF then
            return False;
         elsif K = TK_PROCEDURE or K = TK_FUNCTION or (K = TK_PACKAGE and J + 2 < Tok_Count and Toks (J + 2).Kind = TK_IS) then
            return True;
         elsif K = TK_BEGIN then
            Depth   := Depth + 1;
            In_Body := True;
            J := J + 1;
         elsif K = TK_END and In_Body then
            J := J + 1;
            if J < Tok_Count and (Toks (J).Kind = TK_IF or Toks (J).Kind = TK_LOOP
               or Toks (J).Kind = TK_CASE or Toks (J).Kind = TK_RECORD
               or Toks (J).Kind = TK_SELECT or Toks (J).Kind = TK_ACCEPT)
            then
               J := J + 1;
            else
               Depth := Depth - 1;
               if Depth <= 0 then
                  return False;
               end if;
            end if;
         else
            J := J + 1;
         end if;
      end loop;
      return False;
   end Decl_Part_Has_Nested;

   procedure Emit_User_Func (Fid : Integer) is
      Saved_Syms    : Integer := Sym_Count;
      Saved_Pkg     : Integer := Cur_Pkg;
      Saved_Use     : Integer := Use_Count;
      Saved_Inst    : Integer := Cur_Inst;
      Saved_Nest    : Integer := Cur_Nest_Dep;
      Saved_F_Fid   : Integer := Cur_Frame_Fid;
      Saved_F_Old   : Integer := Cur_Frame_Old;
      Saved_F_Dep   : Integer := Cur_Frame_Dep;
      Saved_F_Slot  : Integer := Cur_Frm_Slot;
      Saved_F_Base  : Integer := Cur_Frm_Base;
      Saved_F_Cnt   : Integer := Cur_Frm_Cnt;
      P_Start       : Integer := Funcs (Fid).Param_Start;
      P_Cnt         : Integer := Funcs (Fid).Param_Count;
      Ret_T         : Integer := Funcs (Fid).Ret_Ty;
      Is_Sret       : Boolean := Is_Agg_Type (Ret_T) and not Funcs (Fid).Is_Extern;
      Arg_Off       : Integer := 0;
      PTy, Slot, Sid, Frm_Slot, Disp_A, Disp_S, Old_P, FPtr, Child_Start, Child_End : Integer := 0;
      Has_Nst       : Boolean := False;
      My_Frame_Base : Integer := 0;
      My_Frame_Cnt  : Integer := 0;
      My_Frame_Dep  : Integer := 0;
      Parent_Sym_Start : Integer := 0;
   begin
      if Funcs (Fid).Emitted or not Funcs (Fid).Has_Body or Funcs (Fid).Is_Extern or Funcs (Fid).Def_Tok < 0 then
         return;
      end if;
      Funcs (Fid).Emitted := True;

      Cur_Pkg      := Funcs (Fid).Pkg_Id;
      Cur_Inst     := Funcs (Fid).Inst_Id;
      Cur_Nest_Dep := Funcs (Fid).Nest_Depth;
      Has_Nst      := Decl_Part_Has_Nested (Funcs (Fid).Def_Tok);
      Funcs (Fid).Has_Nested := Has_Nst;

      -- Push generic instantiation bindings if this function belongs to a generic instance
      if Cur_Inst > 0 then
         for I in 0 .. Inst_Bind_Count - 1 loop
            if Inst_Binds (I).Inst_Id = Cur_Inst then
               Sid := Add_Sym (Inst_Binds (I).Name_Off, Inst_Binds (I).Name_Len,
                               Inst_Binds (I).Sym_Kind, Inst_Binds (I).Ty_Id);
               if Inst_Binds (I).Sym_Kind = SK_CONST and Inst_Binds (I).Ty_Id = TID_STR then
                  Syms (Sid).Init_Tok := Inst_Binds (I).Func_Id;
               else
                  Syms (Sid).Func_Id := Inst_Binds (I).Func_Id;
               end if;
               Syms (Sid).Const_Val := Inst_Binds (I).Const_Val;
            end if;
         end loop;
      end if;

      Next_Reg      := 0;
      Next_Blk      := 1;
      Blk_Term      := False;
      Alloc_Len     := 0;
      Body_Len      := 0;
      Loop_Depth    := 0;
      Cur_Exc_Depth := 0;
      Cur_Ret_Ty    := Ret_T;
      Cur_Frame_Fid := -1;
      Cur_Frame_Old := -1;
      Cur_Frame_Dep := 0;
      Cur_Frm_Slot  := -1;
      Cur_Frm_Base  := Frame_Var_Cnt;
      Cur_Frm_Cnt   := 0;

      if Funcs (Fid).Is_Export then
         Buf_Put_Str (BUF_FUNC, ".proc export @");
      else
         Buf_Put_Str (BUF_FUNC, ".proc @");
      end if;
      Buf_Put_Pool (BUF_FUNC, Funcs (Fid).Link_Off, Funcs (Fid).Link_Len);
      Buf_Put_Str (BUF_FUNC, " (");

      Arg_Off := 0;
      Cur_Sret_Reg := 0;
      -- Ensure body-less external Ada functions get an extern func declaration in PIR
      if not Funcs (Fid).Has_Body and not Funcs (Fid).Is_Extern and Funcs (Fid).Special_Op = SOP_NONE then
         Emit_Extern_Ada_Decl (Fid);
      end if;

      if Is_Sret then
         Buf_Put_Str (BUF_FUNC, "%arg_0: ptr");
         Cur_Sret_Reg := -1; -- %arg_0
         Arg_Off := 1;
      end if;

      Parent_Sym_Start := Sym_Count;
      for I in 0 .. P_Cnt - 1 loop
         if I > 0 or Is_Sret then
            Buf_Put_Str (BUF_FUNC, ", ");
         end if;
         PTy := FParams (P_Start + I).Ty_Id;
         Buf_Put_Str (BUF_FUNC, "%arg_");
         Buf_Put_Int (BUF_FUNC, Long_Integer (I + Arg_Off));
         Buf_Put_Str (BUF_FUNC, ": ");
         if FParams (P_Start + I).Is_Byref or Is_Agg_Type (PTy) then
            Buf_Put_Str (BUF_FUNC, "ptr");
            Sid := Add_Sym (FParams (P_Start + I).Name_Off, FParams (P_Start + I).Name_Len, SK_PARAM, PTy);
            Syms (Sid).Is_Byref := True;
            Syms (Sid).Reg_Id   := -(I + Arg_Off + 1);
         else
            Emit_Pir_Scalar_Type (BUF_FUNC, PTy);
            Slot := Emit_Alloca (PTy);
            Buf_Put_Str (BUF_BODY, "    store.");
            Emit_Pir_Scalar_Type (BUF_BODY, PTy);
            Buf_Put_Str (BUF_BODY, " %arg_");
            Buf_Put_Int (BUF_BODY, Long_Integer (I + Arg_Off));
            Buf_Put_Str (BUF_BODY, ", ");
            Buf_Put_Reg (BUF_BODY, Slot);
            Buf_Put_Str (BUF_BODY, ", align ");
            Buf_Put_Int (BUF_BODY, Long_Integer (Types (PTy).Align));
            Buf_Put_Str (BUF_BODY, "\n");
            Sid := Add_Sym (FParams (P_Start + I).Name_Off, FParams (P_Start + I).Name_Len, SK_PARAM, PTy);
            Syms (Sid).Reg_Id := Slot;
         end if;
      end loop;

      Buf_Put_Str (BUF_FUNC, ") : ");
      -- Ensure body-less external Ada functions get an extern decl in PIR
      if not Funcs (Fid).Has_Body and not Funcs (Fid).Is_Extern and Funcs (Fid).Special_Op = SOP_NONE then
         Emit_Extern_Ada_Decl (Fid);
      end if;

      if Is_Sret then
         Buf_Put_Str (BUF_FUNC, "void");
      else
         Emit_Pir_Scalar_Type (BUF_FUNC, Ret_T);
      end if;
      if Funcs (Fid).Is_Export then
         Buf_Put_Str (BUF_FUNC, ", cc \"c\"\nentry:\n");
      else
         Buf_Put_Str (BUF_FUNC, ", cc \"internal\"\nentry:\n");
      end if;

      -- Parse local declarations (including nested subprograms!)
      Child_Start  := Func_Count;
      Cur_Nest_Dep := Funcs (Fid).Nest_Depth + 1;
      T_Pos        := Funcs (Fid).Def_Tok;

      -- If this function has nested subprograms, set up display frame for its params & locals!
      if Has_Nst then
         Ensure_Disp_Rt;
         My_Frame_Dep  := Funcs (Fid).Nest_Depth;
         if My_Frame_Dep > 15 then My_Frame_Dep := 15; end if;
         My_Frame_Base := Frame_Var_Cnt;

         -- First parse all local decls (locals + nested subprogs)
         -- Wait: to let parent AND children access the SAME frame struct, allocate frame struct AFTER scanning locals,
         -- OR put params & locals into @__frame_<fid> up front!
         -- Let's allocate @__frame_<fid> in BUF_ALLOC and emit type @__frame_<fid> after parsing locals!
         Frm_Slot := Fresh_Reg;
         Buf_Put_Str (BUF_ALLOC, "    ");
         Buf_Put_Reg (BUF_ALLOC, Frm_Slot);
         Buf_Put_Str (BUF_ALLOC, " = alloca @__frame_");
         Buf_Put_Int (BUF_ALLOC, Long_Integer (Fid));
         Buf_Put_Str (BUF_ALLOC, ", align 8\n");

         -- Save previous display slot & store Frm_Slot into @__ada_disp[My_Frame_Dep]
         Disp_A := Fresh_Reg;
         Disp_S := Fresh_Reg;
         Old_P  := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    ");
         Buf_Put_Reg (BUF_BODY, Disp_A);
         Buf_Put_Str (BUF_BODY, " = addr @__ada_disp\n    ");
         Buf_Put_Reg (BUF_BODY, Disp_S);
         Buf_Put_Str (BUF_BODY, " = elem_ptr ptr, ");
         Buf_Put_Reg (BUF_BODY, Disp_A);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Int (BUF_BODY, Long_Integer (My_Frame_Dep));
         Buf_Put_Str (BUF_BODY, "\n    ");
         Buf_Put_Reg (BUF_BODY, Old_P);
         Buf_Put_Str (BUF_BODY, " = load.ptr ");
         Buf_Put_Reg (BUF_BODY, Disp_S);
         Buf_Put_Str (BUF_BODY, ", align 8\n    store.ptr ");
         Buf_Put_Reg (BUF_BODY, Frm_Slot);
         Buf_Put_Str (BUF_BODY, ", ");
         Buf_Put_Reg (BUF_BODY, Disp_S);
         Buf_Put_Str (BUF_BODY, ", align 8\n");
         Cur_Frame_Fid := Fid;
         Cur_Frame_Old := Old_P;
         Cur_Frame_Dep := My_Frame_Dep;
         Cur_Frm_Slot  := Frm_Slot;
         Cur_Frm_Base  := My_Frame_Base;
         Cur_Frm_Cnt   := 0;

         -- Promote parameters into @__frame_<fid>
         My_Frame_Cnt := 0;
         for S in Parent_Sym_Start .. Sym_Count - 1 loop
            if Syms (S).Kind = SK_PARAM then
               Frame_Vars (Frame_Var_Cnt).Sym_Id    := S;
               Frame_Vars (Frame_Var_Cnt).Field_Idx := Cur_Frm_Cnt;
               Frame_Vars (Frame_Var_Cnt).Ty_Id     := Syms (S).Ty_Id;
               Frame_Vars (Frame_Var_Cnt).Is_Ptr    := Syms (S).Is_Byref;
               FPtr := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, FPtr);
               Buf_Put_Str (BUF_BODY, " = field_ptr @__frame_");
               Buf_Put_Int (BUF_BODY, Long_Integer (Fid));
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, Frm_Slot);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Int (BUF_BODY, Long_Integer (Cur_Frm_Cnt));
               Buf_Put_Str (BUF_BODY, "\n");
               if Syms (S).Is_Byref then
                  Buf_Put_Str (BUF_BODY, "    store.ptr ");
                  Buf_Put_Reg (BUF_BODY, Syms (S).Reg_Id);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, FPtr);
                  Buf_Put_Str (BUF_BODY, ", align 8\n");
               else
                  Emit_Load (Syms (S).Reg_Id, Syms (S).Ty_Id, Slot);
                  Emit_Store (FPtr, Syms (S).Ty_Id, Slot, Syms (S).Ty_Id);
               end if;
               Syms (S).Kind      := SK_FRAME_VAR;
               Syms (S).Reg_Id    := Cur_Frm_Cnt;
               Syms (S).Frame_Dep := My_Frame_Dep;
               Syms (S).Frame_Fid := Fid;
               Frame_Var_Cnt := Frame_Var_Cnt + 1;
               Cur_Frm_Cnt   := Cur_Frm_Cnt + 1;
            end if;
         end loop;
      end if;

      -- Parse local declarations; if Has_Nst, promote each SK_LOCAL into @__frame_<fid> too!
      while Peek_Kind (0) /= TK_BEGIN and Peek_Kind (0) /= TK_EOF loop
         Slot := Sym_Count;
         Parse_Decl_Item (False, True);
         if Has_Nst then
            for S in Slot .. Sym_Count - 1 loop
               if Syms (S).Kind = SK_LOCAL and Frame_Var_Cnt < 2047 then
                  Frame_Vars (Frame_Var_Cnt).Sym_Id    := S;
                  Frame_Vars (Frame_Var_Cnt).Field_Idx := Cur_Frm_Cnt;
                  Frame_Vars (Frame_Var_Cnt).Ty_Id     := Syms (S).Ty_Id;
                  Frame_Vars (Frame_Var_Cnt).Is_Ptr    := False;
                  FPtr := Fresh_Reg;
                  Buf_Put_Str (BUF_BODY, "    ");
                  Buf_Put_Reg (BUF_BODY, FPtr);
                  Buf_Put_Str (BUF_BODY, " = field_ptr @__frame_");
                  Buf_Put_Int (BUF_BODY, Long_Integer (Fid));
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Reg (BUF_BODY, Frm_Slot);
                  Buf_Put_Str (BUF_BODY, ", ");
                  Buf_Put_Int (BUF_BODY, Long_Integer (Cur_Frm_Cnt));
                  Buf_Put_Str (BUF_BODY, "\n");
                  -- Copy initial value from local alloca slot into frame field
                  Emit_Load (Syms (S).Reg_Id, Syms (S).Ty_Id, Old_P);
                  Emit_Store (FPtr, Syms (S).Ty_Id, Old_P, Syms (S).Ty_Id);
                  Syms (S).Kind      := SK_FRAME_VAR;
                  Syms (S).Reg_Id    := Cur_Frm_Cnt;
                  Syms (S).Frame_Dep := My_Frame_Dep;
                  Syms (S).Frame_Fid := Fid;
                  Frame_Var_Cnt := Frame_Var_Cnt + 1;
                  Cur_Frm_Cnt   := Cur_Frm_Cnt + 1;
               end if;
            end loop;
         end if;
      end loop;

      -- Emit body statements (with optional exception handler!); declare blocks may add fields to @__frame_<fid>!
      Emit_Handled_Seq (True);

      -- Emit PIR struct definition for @__frame_<fid> AFTER body so all declare-block fields are included!
      if Has_Nst then
         My_Frame_Cnt := Cur_Frm_Cnt;
         Buf_Put_Str (BUF_TYPES, ".type @__frame_");
         Buf_Put_Int (BUF_TYPES, Long_Integer (Fid));
         Buf_Put_Str (BUF_TYPES, ", struct\n");
         if My_Frame_Cnt = 0 then
            Buf_Put_Str (BUF_TYPES, "    .field i8\n");
         else
            for I in 0 .. My_Frame_Cnt - 1 loop
               Buf_Put_Str (BUF_TYPES, "    .field ");
               if Frame_Vars (My_Frame_Base + I).Is_Ptr then
                  Buf_Put_Str (BUF_TYPES, "ptr");
               else
                  Emit_Pir_Full_Type (BUF_TYPES, Frame_Vars (My_Frame_Base + I).Ty_Id);
               end if;
               Buf_Put_Str (BUF_TYPES, "\n");
            end loop;
         end if;
         Buf_Put_Str (BUF_TYPES, ".endtype\n");
      end if;

      if not Blk_Term then
         Emit_Frame_Restore;
         if Is_Sret or Ret_T = TID_VOID then
            Buf_Put_Str (BUF_BODY, "    ret\n");
         elsif Types (Ret_T).Kind = TYK_PTR then
            Buf_Put_Str (BUF_BODY, "    ret null\n");
         elsif Types (Ret_T).Kind = TYK_F32 or Types (Ret_T).Kind = TYK_F64 then
            Buf_Put_Str (BUF_BODY, "    ret 0.0\n");
         else
            Buf_Put_Str (BUF_BODY, "    ret 0\n");
         end if;
      end if;

      Flush_Cur_Func_To_Func_Buf;

      -- Emit ALL nested child subprograms (including those declared inside declare blocks!) while parent frame vars are on Syms!
      Child_End := Func_Count;
      if Child_End > Child_Start then
         for S in Parent_Sym_Start .. Sym_Count - 1 loop
            Syms (S).Is_Body_Priv := False;
         end loop;
         for C in Child_Start .. Child_End - 1 loop
            Emit_User_Func (C);
         end loop;
      end if;

      if Has_Nst then
         Frame_Var_Cnt := My_Frame_Base;
      end if;

      Sym_Count     := Saved_Syms;
      Cur_Pkg       := Saved_Pkg;
      Use_Count     := Saved_Use;
      Cur_Inst      := Saved_Inst;
      Cur_Nest_Dep  := Saved_Nest;
      Cur_Frame_Fid := Saved_F_Fid;
      Cur_Frame_Old := Saved_F_Old;
      Cur_Frame_Dep := Saved_F_Dep;
      Cur_Frm_Slot  := Saved_F_Slot;
      Cur_Frm_Base  := Saved_F_Base;
      Cur_Frm_Cnt   := Saved_F_Cnt;
   end Emit_User_Func;

   -- =========================================================================
   -- Compilation Unit Driver (Handles Procedures, Packages, Generics, Subunits)
   -- =========================================================================

   procedure Parse_Context_Clauses (Need_Bodies : Boolean) is
      U_Off, U_Len, UPid : Integer := 0;
   begin
      while Peek_Kind (0) = TK_WITH or Peek_Kind (0) = TK_USE or Peek_Kind (0) = TK_PRAGMA loop
         if Match (TK_WITH) then
            loop
               U_Off := Toks (T_Pos).Off;
               U_Len := Toks (T_Pos).Len;
               Expect (TK_IDENT);
               while Match (TK_DOT) loop
                  U_Off := Toks (T_Pos).Off;
                  U_Len := Toks (T_Pos).Len;
                  Expect (TK_IDENT);
               end loop;
               Load_Unit_By_Name (U_Off, U_Len, Need_Bodies);
               exit when not Match (TK_COMMA);
            end loop;
            Expect (TK_SEMI);
         elsif Match (TK_USE) then
            if Match (TK_TYPE) then null; end if;
            loop
               U_Off := Toks (T_Pos).Off;
               U_Len := Toks (T_Pos).Len;
               Expect (TK_IDENT);
               while Match (TK_DOT) loop
                  U_Off := Toks (T_Pos).Off;
                  U_Len := Toks (T_Pos).Len;
                  Expect (TK_IDENT);
               end loop;
               UPid := Find_Pkg (U_Off, U_Len, 0);
               if UPid > 0 and Use_Count < 1023 then
                  Use_Pkgs (Use_Count) := UPid;
                  Use_Count := Use_Count + 1;
               end if;
               exit when not Match (TK_COMMA);
            end loop;
            Expect (TK_SEMI);
         elsif Match (TK_PRAGMA) then
            while Peek_Kind (0) /= TK_SEMI and Peek_Kind (0) /= TK_EOF loop
               T_Pos := T_Pos + 1;
            end loop;
            Expect (TK_SEMI);
         end if;
      end loop;
   end Parse_Context_Clauses;

   procedure Compile_Unit_From_Tok (Start_Tok : Integer) is
      K, Saved_Pkg, Parent_Pid, POff, PLen : Integer := 0;
   begin
      T_Pos := Start_Tok;
      while Peek_Kind (0) /= TK_EOF loop
         Parse_Context_Clauses (False);
         K := Peek_Kind (0);
         exit when K = TK_EOF;

         if K = TK_GENERIC then
            Parse_Generic_Decl;

         elsif K = TK_PACKAGE then
            if Peek_Kind (1) = TK_BODY then
               Parse_Package_Spec_Body (True, -1);
            elsif Peek_Kind (1) = TK_IDENT and Peek_Kind (2) = TK_IS and Peek_Kind (3) = TK_NEW then
               T_Pos := T_Pos + 1;
               POff := Toks (T_Pos).Off;
               PLen := Toks (T_Pos).Len;
               T_Pos := T_Pos + 3;
               Instantiate_Generic (POff, PLen, True, False);
            else
               Parse_Package_Spec_Body (False, -1);
            end if;

         elsif K = TK_SEPARATE then
            -- Subunit: `separate (Parent) [procedure|function|package body] ...`
            T_Pos := T_Pos + 1;
            Expect (TK_LPAREN);
            POff := Toks (T_Pos).Off;
            PLen := Toks (T_Pos).Len;
            Expect (TK_IDENT);
            while Match (TK_DOT) loop
               POff := Toks (T_Pos).Off;
               PLen := Toks (T_Pos).Len;
               Expect (TK_IDENT);
            end loop;
            Expect (TK_RPAREN);
            Load_Unit_By_Name (POff, PLen, False);
            Parent_Pid := Find_Pkg (POff, PLen, 0);
            Saved_Pkg  := Cur_Pkg;
            if Parent_Pid > 0 then
               Cur_Pkg := Parent_Pid;
            end if;
            Parse_Decl_Item (False, False);
            Cur_Pkg := Saved_Pkg;

         elsif K = TK_PROCEDURE and not Compile_Only and not In_With_Load and Main_Body_Tok < 0 then
            for I in Use_Base .. Use_Count - 1 loop
               Add_Pkg_Use (Cur_Pkg, Use_Pkgs (I));
            end loop;
            -- Top-level main procedure!
            T_Pos := T_Pos + 1;
            Expect (TK_IDENT);
            if Peek_Kind (0) = TK_LPAREN then
               -- Parameterized procedure, not main!
               T_Pos := T_Pos - 2;
               Parse_Decl_Item (False, False);
            else
               Expect (TK_IS);
               while Peek_Kind (0) /= TK_BEGIN and Peek_Kind (0) /= TK_EOF loop
                  Parse_Decl_Item (False, False);
               end loop;
               Main_Body_Tok := T_Pos; -- points to TK_BEGIN
               Main_Sym_Base := Sym_Count;
               -- Skip main body (it will be emitted in Emit_All_Code!)
               Skip_Subprog_Body;
            end if;

         elsif K = TK_PROCEDURE or K = TK_FUNCTION then
            for I in Use_Base .. Use_Count - 1 loop
               Add_Pkg_Use (Cur_Pkg, Use_Pkgs (I));
            end loop;
            Parse_Decl_Item (False, False);
         else
            Fatal_Error ("unexpected top-level token in compilation unit");
         end if;
      end loop;
   end Compile_Unit_From_Tok;

   procedure Load_All_Bodies is
      Changed : Boolean := True;
   begin
      if Compile_Only then
         return;
      end if;
      while Changed loop
         Changed := False;
         for P in 1 .. Pkg_Count - 1 loop
            if Pkgs (P).Spec_Done and not Pkgs (P).Body_Done and Pkgs (P).Builtin_Kind = BPKG_NONE then
               Load_Unit_By_Name (Pkgs (P).Name_Off, Pkgs (P).Name_Len, True);
               Changed := True;
            end if;
         end loop;
         for F in 0 .. Func_Count - 1 loop
            if Funcs (F).Pkg_Id = 0 and not Funcs (F).Has_Body and not Funcs (F).Is_Extern and Funcs (F).Special_Op = SOP_NONE then
               Load_Unit_By_Name (Funcs (F).Name_Off, Funcs (F).Name_Len, True);
               if Funcs (F).Has_Body then
                  Changed := True;
               end if;
            end if;
         end loop;
      end loop;
   end Load_All_Bodies;

   procedure Emit_All_Code is
      R, T, Addr_R, Sid, Saved_Pkg, Saved_Inst, Saved_Tgt : Integer := 0;
      I : Integer := 0;
   begin
      -- Emit all user subprograms (loop because nested subprogs append to Func_Count)
      I := 0;
      while I < Func_Count loop
         if Funcs (I).Has_Body and not Funcs (I).Is_Extern and not Funcs (I).Emitted then
            Emit_User_Func (I);
         end if;
         I := I + 1;
      end loop;

      -- Emit CLI argc/argv/exit globals when main or __ada_cmd_* runtime is emitted
      if (Main_Body_Tok >= 0 or Has_Ada_Cmd_Rt) and not Compile_Only then
         Buf_Put_Str (BUF_DATA, ".data @__ada_s0_argc, i32, align 4\n    .i32 0\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".data @__ada_s0_argv, ptr, align 8\n    .ptr null\n.enddata\n");
         Buf_Put_Str (BUF_DATA, ".data @__ada_s0_exit, i32, align 4\n    .i32 0\n.enddata\n");
      end if;

      -- Emit exported C @main if a top-level main procedure was compiled
      if Main_Body_Tok >= 0 and not Compile_Only then
         Emitted_Main  := True;
         In_Main_Func  := True;
         Next_Reg      := 0;
         Next_Blk      := 1;
         Blk_Term      := False;
         Alloc_Len     := 0;
         Body_Len      := 0;
         Loop_Depth    := 0;
         Cur_Exc_Depth := 0;
         Cur_Ret_Ty    := TID_I32;
         Cur_Sret_Reg  := 0;
         Cur_Frame_Fid := -1;
         Cur_Frame_Old := -1;
         Cur_Pkg       := 0;

         Buf_Put_Str (BUF_FUNC, ".proc export @main (%argc: i32, %argv: ptr) : i32, cc \"c\"\nentry:\n");
         R := Fresh_Reg; T := Fresh_Reg;
         Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, R); Buf_Put_Str (BUF_BODY, " = addr @__ada_s0_argc\n    store.i32 %argc, ");
         Buf_Put_Reg (BUF_BODY, R); Buf_Put_Str (BUF_BODY, ", align 4\n    ");
         Buf_Put_Reg (BUF_BODY, T); Buf_Put_Str (BUF_BODY, " = addr @__ada_s0_argv\n    store.ptr %argv, ");
         Buf_Put_Reg (BUF_BODY, T); Buf_Put_Str (BUF_BODY, ", align 8\n");

         -- Run package global initializers & package body elaboration statements
         for E in 0 .. Elab_Count - 1 loop
            Saved_Pkg  := Cur_Pkg;
            Saved_Inst := Cur_Inst;
            Cur_Pkg    := Elabs (E).Pkg_Id;
            Cur_Inst   := Elabs (E).Inst_Id;
            if Elabs (E).Kind = 1 then
               Sid := Elabs (E).Sym_Id;
               T_Pos := Elabs (E).Expr_Tok;
               Saved_Tgt := Cur_Target_Ty;
               Cur_Target_Ty := Syms (Sid).Ty_Id;
               Emit_Expr (R, T);
               Cur_Target_Ty := Saved_Tgt;
               Addr_R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Addr_R);
               Buf_Put_Str (BUF_BODY, " = addr @");
               if Syms (Sid).Link_Len > 0 then
                  Buf_Put_Pool (BUF_BODY, Syms (Sid).Link_Off, Syms (Sid).Link_Len);
               else
                  Buf_Put_Str (BUF_BODY, "g_");
                  Buf_Put_Pool (BUF_BODY, Syms (Sid).Name_Off, Syms (Sid).Name_Len);
               end if;
               Buf_Put_Str (BUF_BODY, "\n");
               Emit_Store (Addr_R, Syms (Sid).Ty_Id, R, T);
            elsif Elabs (E).Kind = 2 then
               T_Pos := Elabs (E).Expr_Tok;
               Emit_Handled_Seq (True);
            elsif Elabs (E).Kind = 3 then
               Sid := Elabs (E).Sym_Id;
               T_Pos := Elabs (E).Expr_Tok;
               if Peek_Kind (0) = TK_IDENT and Peek_Kind (1) = TK_ARROW then T_Pos := T_Pos + 2; end if;
               Emit_Expr (R, T);
               Addr_R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Addr_R);
               Buf_Put_Str (BUF_BODY, " = addr @");
               if Syms (Sid).Link_Len > 0 then
                  Buf_Put_Pool (BUF_BODY, Syms (Sid).Link_Off, Syms (Sid).Link_Len);
               else
                  Buf_Put_Str (BUF_BODY, "g_");
                  Buf_Put_Pool (BUF_BODY, Syms (Sid).Name_Off, Syms (Sid).Name_Len);
               end if;
               Buf_Put_Str (BUF_BODY, "\n");
               Saved_Tgt := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Saved_Tgt);
               Buf_Put_Str (BUF_BODY, " = field_ptr ");
               Emit_Pir_Full_Type (BUF_BODY, Syms (Sid).Ty_Id);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, Addr_R);
               Buf_Put_Str (BUF_BODY, ", 0\n");
               Emit_Store (Saved_Tgt, Fields (Types (Syms (Sid).Ty_Id).Field_Start).Ty_Id, R, T);
            elsif Elabs (E).Kind = 4 then
               Sid := Elabs (E).Sym_Id;
               T_Pos := Elabs (E).Expr_Tok;
               Emit_Lval (R, T);
               Addr_R := Fresh_Reg;
               Buf_Put_Str (BUF_BODY, "    ");
               Buf_Put_Reg (BUF_BODY, Addr_R);
               Buf_Put_Str (BUF_BODY, " = addr @");
               Buf_Put_Pool (BUF_BODY, Syms (Sid).Link_Off, Syms (Sid).Link_Len);
               Buf_Put_Str (BUF_BODY, "\n    store.ptr ");
               Buf_Put_Reg (BUF_BODY, R);
               Buf_Put_Str (BUF_BODY, ", ");
               Buf_Put_Reg (BUF_BODY, Addr_R);
               Buf_Put_Str (BUF_BODY, ", align 8\n");
            end if;
            Cur_Pkg  := Saved_Pkg;
            Cur_Inst := Saved_Inst;
         end loop;

         -- Emit main procedure body (with optional exception handler)
         T_Pos := Main_Body_Tok;
         Emit_Handled_Seq (True);

         if not Blk_Term then
            R := Fresh_Reg; T := Fresh_Reg;
            Buf_Put_Str (BUF_BODY, "    "); Buf_Put_Reg (BUF_BODY, R); Buf_Put_Str (BUF_BODY, " = addr @__ada_s0_exit\n    ");
            Buf_Put_Reg (BUF_BODY, T); Buf_Put_Str (BUF_BODY, " = load.i32 "); Buf_Put_Reg (BUF_BODY, R);
            Buf_Put_Str (BUF_BODY, ", align 4\n    ret "); Buf_Put_Reg (BUF_BODY, T); Buf_Put_Str (BUF_BODY, "\n");
         end if;
         In_Main_Func := False;
         Flush_Cur_Func_To_Func_Buf;
      end if;
   end Emit_All_Code;

   -- =========================================================================
   -- Output Emission & CLI Driver
   -- =========================================================================

   procedure Write_Buf_Out (Fp : Address; Which : Integer) is
      Dummy : Long_Integer := 0;
   begin
      case Which is
         when BUF_TYPES =>
            if Types_Len > 0 then
               if Fp /= null then
                  Dummy := C_Fwrite (Types_Buf (0), 1, Long_Integer (Types_Len), Fp);
               else
                  for I in 0 .. Types_Len - 1 loop
                     Dummy := Long_Integer (C_Putchar (Integer (Types_Buf (I))));
                  end loop;
               end if;
            end if;
         when BUF_DATA =>
            if Data_Len > 0 then
               if Fp /= null then
                  Dummy := C_Fwrite (Data_Buf (0), 1, Long_Integer (Data_Len), Fp);
               else
                  for I in 0 .. Data_Len - 1 loop
                     Dummy := Long_Integer (C_Putchar (Integer (Data_Buf (I))));
                  end loop;
               end if;
            end if;
         when BUF_EXT =>
            if Ext_Len > 0 then
               if Fp /= null then
                  Dummy := C_Fwrite (Ext_Buf (0), 1, Long_Integer (Ext_Len), Fp);
               else
                  for I in 0 .. Ext_Len - 1 loop
                     Dummy := Long_Integer (C_Putchar (Integer (Ext_Buf (I))));
                  end loop;
               end if;
            end if;
         when BUF_FUNC =>
            if Func_Len > 0 then
               if Fp /= null then
                  Dummy := C_Fwrite (Func_Buf (0), 1, Long_Integer (Func_Len), Fp);
               else
                  for I in 0 .. Func_Len - 1 loop
                     Dummy := Long_Integer (C_Putchar (Integer (Func_Buf (I))));
                  end loop;
               end if;
            end if;
         when others =>
            null;
      end case;
   end Write_Buf_Out;

   procedure Write_Raw_Str (Fp : Address; S : String) is
      N     : Integer := Integer (Length (S));
      Tmp   : Unsigned_8 := 0;
      Dummy : Long_Integer := 0;
   begin
      for I in 0 .. N - 1 loop
         if Fp /= null then
            Tmp := S (I);
            Dummy := C_Fwrite (Tmp, 1, 1, Fp);
         else
            Dummy := Long_Integer (C_Putchar (Integer (S (I))));
         end if;
      end loop;
   end Write_Raw_Str;

   procedure Write_Raw_Pool (Fp : Address; Off : Integer; Len : Integer) is
      Tmp   : Unsigned_8 := 0;
      Dummy : Long_Integer := 0;
   begin
      for I in 0 .. Len - 1 loop
         if Fp /= null then
            Tmp := Pool (Off + I);
            Dummy := C_Fwrite (Tmp, 1, 1, Fp);
         else
            Dummy := Long_Integer (C_Putchar (Integer (Pool (Off + I))));
         end if;
      end loop;
   end Write_Raw_Pool;

   procedure Add_Inc_Dir_Str (S : String) is
      Off : Integer := Pool_Add_Str (S);
      Len : Integer := Integer (Length (S));
   begin
      if Inc_Dir_Count < 32 and Len > 0 then
         Inc_Dir_Off (Inc_Dir_Count) := Off;
         Inc_Dir_Len (Inc_Dir_Count) := Len;
         Inc_Dir_Count := Inc_Dir_Count + 1;
      end if;
   end Add_Inc_Dir_Str;

   procedure Add_Dir_Of_File (Path : String) is
      N : Integer := Integer (Length (Path));
      Last_Slash : Integer := -1;
      Off : Integer := 0;
   begin
      for I in 0 .. N - 1 loop
         if Path (I) = 47 then -- '/'
            Last_Slash := I;
         end if;
      end loop;
      if Last_Slash > 0 and Inc_Dir_Count < 32 then
         Off := Pool_Len;
         for I in 0 .. Last_Slash - 1 loop
            Pool_Put_Byte (Path (I));
         end loop;
         Inc_Dir_Off (Inc_Dir_Count) := Off;
         Inc_Dir_Len (Inc_Dir_Count) := Last_Slash;
         Inc_Dir_Count := Inc_Dir_Count + 1;
      elsif Inc_Dir_Count < 32 then
         Add_Inc_Dir_Str (".");
      end if;
   end Add_Dir_Of_File;

   function Str_Starts_With (S : String; Prefix : String) return Boolean is
      SL : Integer := Integer (Length (S));
      PL : Integer := Integer (Length (Prefix));
   begin
      if SL < PL then return False; end if;
      for I in 0 .. PL - 1 loop
         if S (I) /= Prefix (I) then return False; end if;
      end loop;
      return True;
   end Str_Starts_With;

   Argc       : Integer := 0;
   Arg_Idx    : Integer := 1;
   Arg        : String := "";
   In_Path    : String := "";
   Out_Path   : String := "";
   Has_In     : Boolean := False;
   Has_Out    : Boolean := False;
   In_Fp      : Address := null;
   Out_Fp     : Address := null;
   Start_T    : Integer := 0;
   Rc         : Integer := 0;
   ALen       : Integer := 0;

begin
   Init_Types;

   Argc := ParamCount ();
   while Arg_Idx <= Argc loop
      Arg  := ParamStr (Arg_Idx);
      ALen := Integer (Length (Arg));
      if Arg = "-o" and Arg_Idx + 1 <= Argc then
         Arg_Idx  := Arg_Idx + 1;
         Out_Path := ParamStr (Arg_Idx);
         Has_Out  := True;
      elsif Arg = "-I" and Arg_Idx + 1 <= Argc then
         Arg_Idx := Arg_Idx + 1;
         Add_Inc_Dir_Str (ParamStr (Arg_Idx));
      elsif Str_Starts_With (Arg, "-I") and ALen > 2 then
         if Inc_Dir_Count < 32 then
            Inc_Dir_Off (Inc_Dir_Count) := Pool_Len;
            for J in 2 .. ALen - 1 loop
               Pool_Put_Byte (Arg (J));
            end loop;
            Inc_Dir_Len (Inc_Dir_Count) := ALen - 2;
            Inc_Dir_Count := Inc_Dir_Count + 1;
         end if;
      elsif Arg = "-c" then
         Compile_Only := True;
      elsif Str_Starts_With (Arg, "--target=") and ALen > 9 then
         Has_Target := True;
         Target_Off := Pool_Len;
         for J in 9 .. ALen - 1 loop
            Pool_Put_Byte (Arg (J));
         end loop;
         Target_Len := ALen - 9;
      elsif not Has_In then
         In_Path := Arg;
         Has_In  := True;
      end if;
      Arg_Idx := Arg_Idx + 1;
   end loop;

   if not Has_In then
      WriteLn ("Usage: ada_s0 [-I <dir>] [-c] [--target=<triple>] <input.adb> [-o <out.pir>]");
      C_Exit (1);
   end if;

   -- Auto-add directory of input file to search paths
   Add_Dir_Of_File (In_Path);

   In_Fp := C_Fopen (In_Path, "rb");
   if In_Fp = null then
      WriteLn ("ada_s0: cannot open input file: ", In_Path);
      C_Exit (1);
   end if;

   Start_T := Load_File_Into_Toks (In_Fp);
   Compile_Unit_From_Tok (Start_T);
   Load_All_Bodies;
   Emit_All_Code;

   if Has_Out then
      Out_Fp := C_Fopen (Out_Path, "wb");
      if Out_Fp = null then
         WriteLn ("ada_s0: cannot open output file: ", Out_Path);
         C_Exit (1);
      end if;
   end if;

   Write_Raw_Str (Out_Fp, "; Generated by ada_s0 (Stage-0 Ada 83 compiler) - PIR v1.0.0 HIR\n");
   if Has_Target and Target_Len > 0 then
      Write_Raw_Str (Out_Fp, ".target \"");
      Write_Raw_Pool (Out_Fp, Target_Off, Target_Len);
      Write_Raw_Str (Out_Fp, "\"\n");
   end if;
   Write_Raw_Str (Out_Fp, "\n");
   if Has_Slice_Type then
      Write_Raw_Str (Out_Fp, ".type @__ada_slice, struct\n    .field ptr\n    .field i64\n    .field i64\n.endtype\n");
   end if;
   if Types_Len > 0 then
      Write_Buf_Out (Out_Fp, BUF_TYPES);
      Write_Raw_Str (Out_Fp, "\n");
   elsif Has_Slice_Type then
      Write_Raw_Str (Out_Fp, "\n");
   end if;
   if Data_Len > 0 then
      Write_Buf_Out (Out_Fp, BUF_DATA);
      Write_Raw_Str (Out_Fp, "\n");
   end if;
   if Ext_Len > 0 then
      Write_Buf_Out (Out_Fp, BUF_EXT);
      Write_Raw_Str (Out_Fp, "\n");
   end if;
   if Has_Ipow then
      Write_Raw_Str (Out_Fp, ".proc @__ada_ipow (%b: i64, %e: i64) : i64, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %res = alloca i64, align 8\n    %cur = alloca i64, align 8\n    %exp = alloca i64, align 8\n");
      Write_Raw_Str (Out_Fp, "    store.i64 1, %res, align 8\n    store.i64 %b, %cur, align 8\n    store.i64 %e, %exp, align 8\n");
      Write_Raw_Str (Out_Fp, "    jmp L1\nL1:\n    %ev = load.i64 %exp, align 8\n    %gt = cmp_gt_s.i64 %ev, 0\n");
      Write_Raw_Str (Out_Fp, "    br %gt, L2, L4\nL2:\n    %odd = and.i64 %ev, 1\n    %is1 = cmp_ne.i64 %odd, 0\n");
      Write_Raw_Str (Out_Fp, "    br %is1, L3, L3b\nL3:\n    %r1 = load.i64 %res, align 8\n    %c1 = load.i64 %cur, align 8\n");
      Write_Raw_Str (Out_Fp, "    %r2 = mul.i64 %r1, %c1\n    store.i64 %r2, %res, align 8\n    jmp L3b\nL3b:\n");
      Write_Raw_Str (Out_Fp, "    %c2 = load.i64 %cur, align 8\n    %c3 = mul.i64 %c2, %c2\n    store.i64 %c3, %cur, align 8\n");
      Write_Raw_Str (Out_Fp, "    %e2 = div_s.i64 %ev, 2\n    store.i64 %e2, %exp, align 8\n    jmp L1\nL4:\n");
      Write_Raw_Str (Out_Fp, "    %fin = load.i64 %res, align 8\n    ret %fin\n.endproc\n\n");
   end if;
   if Has_Ada_Cmd_Rt and not Compile_Only then
      Write_Raw_Str (Out_Fp, ".proc @__ada_cmd_arg_count () : i32, cc \"c\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %pa = addr @__ada_s0_argc\n    %ac = load.i32 %pa, align 4\n    %gt = cmp_gt_s.i32 %ac, 1\n");
      Write_Raw_Str (Out_Fp, "    %d = sub.i32 %ac, 1\n    %r = select.i32 %gt, %d, 0\n    ret %r\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_cmd_arg_len (%idx: i32) : i32, cc \"c\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %pa = addr @__ada_s0_argc\n    %ac = load.i32 %pa, align 4\n    %lt0 = cmp_lt_s.i32 %idx, 0\n");
      Write_Raw_Str (Out_Fp, "    br %lt0, z, c1\nc1:\n    %ge = cmp_ge_s.i32 %idx, %ac\n    br %ge, z, c2\nc2:\n");
      Write_Raw_Str (Out_Fp, "    %pv = addr @__ada_s0_argv\n    %av = load.ptr %pv, align 8\n    %nv = cmp_eq.ptr %av, null\n");
      Write_Raw_Str (Out_Fp, "    br %nv, z, c3\nc3:\n    %i64 = sext.i64 %idx\n    %ep = elem_ptr ptr, %av, %i64\n");
      Write_Raw_Str (Out_Fp, "    %s = load.ptr %ep, align 8\n    %ns = cmp_eq.ptr %s, null\n    br %ns, z, ok\nok:\n");
      Write_Raw_Str (Out_Fp, "    %l64 = call @strlen(%s)\n    %l32 = trunc.i32 %l64\n    ret %l32\nz:\n    ret 0\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_cmd_arg_copy (%idx: i32, %buf: ptr, %max: i32) : i32, cc \"c\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %pa = addr @__ada_s0_argc\n    %ac = load.i32 %pa, align 4\n    %lt0 = cmp_lt_s.i32 %idx, 0\n");
      Write_Raw_Str (Out_Fp, "    br %lt0, z, c1\nc1:\n    %ge = cmp_ge_s.i32 %idx, %ac\n    br %ge, z, c2\nc2:\n");
      Write_Raw_Str (Out_Fp, "    %nb = cmp_eq.ptr %buf, null\n    br %nb, z, c3\nc3:\n");
      Write_Raw_Str (Out_Fp, "    %le0 = cmp_le_s.i32 %max, 0\n    br %le0, z, c4\nc4:\n");
      Write_Raw_Str (Out_Fp, "    %pv = addr @__ada_s0_argv\n    %av = load.ptr %pv, align 8\n    %nv = cmp_eq.ptr %av, null\n");
      Write_Raw_Str (Out_Fp, "    br %nv, z, c5\nc5:\n    %i64 = sext.i64 %idx\n    %ep = elem_ptr ptr, %av, %i64\n");
      Write_Raw_Str (Out_Fp, "    %s = load.ptr %ep, align 8\n    %ns = cmp_eq.ptr %s, null\n    br %ns, z, ok\nok:\n");
      Write_Raw_Str (Out_Fp, "    %l64 = call @strlen(%s)\n    %m64 = sext.i64 %max\n    %gt = cmp_gt_s.i64 %l64, %m64\n");
      Write_Raw_Str (Out_Fp, "    %n = select.i64 %gt, %m64, %l64\n    %pos = cmp_gt_s.i64 %n, 0\n    br %pos, cp, dn\ncp:\n");
      Write_Raw_Str (Out_Fp, "    %dm = call @memcpy(%buf, %s, %n)\n    jmp dn\ndn:\n    %r = trunc.i32 %n\n    ret %r\nz:\n    ret 0\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_cmd_set_exit_status (%code: i32) : void, cc \"c\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %pe = addr @__ada_s0_exit\n    store.i32 %code, %pe, align 4\n    ret\n.endproc\n\n");
   end if;
   if Has_File_IO then
      Write_Raw_Str (Out_Fp, ".proc @__ada_raise_exc (%eid: i32) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %ca = addr @__ada_exc_cur\n    store.i32 %eid, %ca, align 4\n");
      Write_Raw_Str (Out_Fp, "    %sa = addr @__ada_exc_sp\n    %sp = load.i32 %sa, align 4\n");
      Write_Raw_Str (Out_Fp, "    %hh = cmp_gt_s.i32 %sp, 0\n    br %hh, h, u\nh:\n");
      Write_Raw_Str (Out_Fp, "    %idx = sub.i32 %sp, 1\n    store.i32 %idx, %sa, align 4\n");
      Write_Raw_Str (Out_Fp, "    %i64 = sext.i64 %idx\n    %st = addr @__ada_exc_stk\n    %sl = elem_ptr ptr, %st, %i64\n");
      Write_Raw_Str (Out_Fp, "    %jb = load.ptr %sl, align 8\n    call @_longjmp(%jb, 1)\n    ret\nu:\n");
      Write_Raw_Str (Out_Fp, "    %m = addr @__ada_exc_msg\n    %d = call @printf(%m, %eid)\n    call @exit(1)\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_open (%fp_out: ptr, %mode: i32, %name_sl: ptr, %is_cr: i32) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %p0 = field_ptr @__ada_slice, %name_sl, 0\n    %sp = load.ptr %p0, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p1 = field_ptr @__ada_slice, %name_sl, 1\n    %sf = load.i64 %p1, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p2 = field_ptr @__ada_slice, %name_sl, 2\n    %sl = load.i64 %p2, align 8\n");
      Write_Raw_Str (Out_Fp, "    %d1 = sub.i64 %sl, %sf\n    %d2 = add.i64 %d1, 1\n");
      Write_Raw_Str (Out_Fp, "    %neg = cmp_lt_s.i64 %d2, 0\n    %len = select.i64 %neg, 0, %d2\n");
      Write_Raw_Str (Out_Fp, "    %sz = add.i64 %len, 1\n    %cs = call @malloc(%sz)\n");
      Write_Raw_Str (Out_Fp, "    %has = cmp_gt_s.i64 %len, 0\n    br %has, cp, nt\ncp:\n");
      Write_Raw_Str (Out_Fp, "    %dm = call @memcpy(%cs, %sp, %len)\n    jmp nt\nnt:\n");
      Write_Raw_Str (Out_Fp, "    %ep = elem_ptr i8, %cs, %len\n    store.i8 0, %ep, align 1\n");
      Write_Raw_Str (Out_Fp, "    %mrb = addr @__fio_rb\n    %mwb = addr @__fio_wb\n    %mrp = addr @__fio_rpb\n    %mwp = addr @__fio_wpb\n");
      Write_Raw_Str (Out_Fp, "    %ic = cmp_ne.i32 %is_cr, 0\n    %is2 = cmp_eq.i32 %mode, 2\n    %is1 = cmp_eq.i32 %mode, 1\n");
      Write_Raw_Str (Out_Fp, "    %cm = select.ptr %is2, %mwp, %mwb\n    %om1 = select.ptr %is1, %mwb, %mrb\n");
      Write_Raw_Str (Out_Fp, "    %om = select.ptr %is2, %mrp, %om1\n    %ms = select.ptr %ic, %cm, %om\n");
      Write_Raw_Str (Out_Fp, "    %fp = call @fopen(%cs, %ms)\n    call @free(%cs)\n");
      Write_Raw_Str (Out_Fp, "    store.ptr %fp, %fp_out, align 8\n    %nf = cmp_eq.ptr %fp, null\n    br %nf, err, ok\nerr:\n");
      Write_Raw_Str (Out_Fp, "    call @__ada_raise_exc(8)\n    ret\nok:\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_close (%fp_p: ptr) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %fp = load.ptr %fp_p, align 8\n    %nf = cmp_eq.ptr %fp, null\n    br %nf, dn, cl\ncl:\n");
      Write_Raw_Str (Out_Fp, "    %d = call @fclose(%fp)\n    store.ptr null, %fp_p, align 8\n    jmp dn\ndn:\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_is_open (%fp: ptr) : i8, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %ok = cmp_ne.ptr %fp, null\n    ret %ok\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_eof (%fp: ptr) : i8, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, yes, rd\nrd:\n");
      Write_Raw_Str (Out_Fp, "    %c = call @fgetc(%fp)\n    %e = cmp_lt_s.i32 %c, 0\n    br %e, yes, no\nno:\n");
      Write_Raw_Str (Out_Fp, "    %d = call @ungetc(%c, %fp)\n    ret 0\nyes:\n    ret 1\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_eol (%fp: ptr) : i8, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, yes, rd\nrd:\n");
      Write_Raw_Str (Out_Fp, "    %c = call @fgetc(%fp)\n    %e = cmp_lt_s.i32 %c, 0\n    br %e, yes, pb\npb:\n");
      Write_Raw_Str (Out_Fp, "    %d = call @ungetc(%c, %fp)\n    %n10 = cmp_eq.i32 %c, 10\n    br %n10, yes, c13\nc13:\n");
      Write_Raw_Str (Out_Fp, "    %n13 = cmp_eq.i32 %c, 13\n    ret %n13\nyes:\n    ret 1\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_skip_line (%fp: ptr) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, dn, lp\nlp:\n");
      Write_Raw_Str (Out_Fp, "    %c = call @fgetc(%fp)\n    %e = cmp_lt_s.i32 %c, 0\n    br %e, dn, c1\nc1:\n");
      Write_Raw_Str (Out_Fp, "    %nl = cmp_eq.i32 %c, 10\n    br %nl, dn, lp\ndn:\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_get_char (%fp: ptr, %out_p: ptr) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, eof, lp\nlp:\n");
      Write_Raw_Str (Out_Fp, "    %c = call @fgetc(%fp)\n    %e = cmp_lt_s.i32 %c, 0\n    br %e, eof, c1\nc1:\n");
      Write_Raw_Str (Out_Fp, "    %is10 = cmp_eq.i32 %c, 10\n    br %is10, lp, c2\nc2:\n");
      Write_Raw_Str (Out_Fp, "    %is13 = cmp_eq.i32 %c, 13\n    br %is13, lp, ok\nok:\n");
      Write_Raw_Str (Out_Fp, "    %b = trunc.i8 %c\n    store.i8 %b, %out_p, align 1\n    ret\neof:\n");
      Write_Raw_Str (Out_Fp, "    call @__ada_raise_exc(11)\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_get_int (%fp: ptr, %out_p: ptr) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %v = alloca i64, align 8\n    %neg = alloca i32, align 4\n");
      Write_Raw_Str (Out_Fp, "    store.i64 0, %v, align 8\n    store.i32 0, %neg, align 4\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, dn, ws\nws:\n");
      Write_Raw_Str (Out_Fp, "    %c = call @fgetc(%fp)\n    %e = cmp_lt_s.i32 %c, 0\n    br %e, dn, w1\nw1:\n");
      Write_Raw_Str (Out_Fp, "    %s1 = cmp_eq.i32 %c, 32\n    br %s1, ws, w2\nw2:\n");
      Write_Raw_Str (Out_Fp, "    %s2 = cmp_eq.i32 %c, 9\n    br %s2, ws, w3\nw3:\n");
      Write_Raw_Str (Out_Fp, "    %s3 = cmp_eq.i32 %c, 10\n    br %s3, ws, w4\nw4:\n");
      Write_Raw_Str (Out_Fp, "    %s4 = cmp_eq.i32 %c, 13\n    br %s4, ws, sg\nsg:\n");
      Write_Raw_Str (Out_Fp, "    %im = cmp_eq.i32 %c, 45\n    br %im, sm, sp\nsm:\n");
      Write_Raw_Str (Out_Fp, "    store.i32 1, %neg, align 4\n    jmp dg\nsp:\n");
      Write_Raw_Str (Out_Fp, "    %ip = cmp_eq.i32 %c, 43\n    br %ip, dg, ug\nug:\n");
      Write_Raw_Str (Out_Fp, "    %du = call @ungetc(%c, %fp)\n    jmp dg\ndg:\n");
      Write_Raw_Str (Out_Fp, "    %c2 = call @fgetc(%fp)\n    %e2 = cmp_lt_s.i32 %c2, 0\n    br %e2, dn, d1\nd1:\n");
      Write_Raw_Str (Out_Fp, "    %lo = cmp_lt_s.i32 %c2, 48\n    br %lo, pb, d2\nd2:\n");
      Write_Raw_Str (Out_Fp, "    %hi = cmp_gt_s.i32 %c2, 57\n    br %hi, pb, ac\nac:\n");
      Write_Raw_Str (Out_Fp, "    %cur = load.i64 %v, align 8\n    %t10 = mul.i64 %cur, 10\n");
      Write_Raw_Str (Out_Fp, "    %d32 = sub.i32 %c2, 48\n    %d64 = sext.i64 %d32\n");
      Write_Raw_Str (Out_Fp, "    %nv = add.i64 %t10, %d64\n    store.i64 %nv, %v, align 8\n    jmp dg\npb:\n");
      Write_Raw_Str (Out_Fp, "    %dp = call @ungetc(%c2, %fp)\n    jmp dn\ndn:\n");
      Write_Raw_Str (Out_Fp, "    %fv = load.i64 %v, align 8\n    %ng = load.i32 %neg, align 4\n    %in = cmp_ne.i32 %ng, 0\n");
      Write_Raw_Str (Out_Fp, "    %mf = neg.i64 %fv\n    %sv = select.i64 %in, %mf, %fv\n");
      Write_Raw_Str (Out_Fp, "    %r32 = trunc.i32 %sv\n    store.i32 %r32, %out_p, align 4\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_get_line (%fp: ptr, %sl_p: ptr, %last_p: ptr) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %i = alloca i64, align 8\n    store.i64 0, %i, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p0 = field_ptr @__ada_slice, %sl_p, 0\n    %bp = load.ptr %p0, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p1 = field_ptr @__ada_slice, %sl_p, 1\n    %sf = load.i64 %p1, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p2 = field_ptr @__ada_slice, %sl_p, 2\n    %sl = load.i64 %p2, align 8\n");
      Write_Raw_Str (Out_Fp, "    %d1 = sub.i64 %sl, %sf\n    %cap = add.i64 %d1, 1\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, dn, lp\nlp:\n");
      Write_Raw_Str (Out_Fp, "    %iv = load.i64 %i, align 8\n    %lt = cmp_lt_s.i64 %iv, %cap\n    br %lt, rd, dn\nrd:\n");
      Write_Raw_Str (Out_Fp, "    %c = call @fgetc(%fp)\n    %e = cmp_lt_s.i32 %c, 0\n    br %e, dn, c1\nc1:\n");
      Write_Raw_Str (Out_Fp, "    %cr = cmp_eq.i32 %c, 13\n    br %cr, lp, c2\nc2:\n");
      Write_Raw_Str (Out_Fp, "    %nl = cmp_eq.i32 %c, 10\n    br %nl, dn, st\nst:\n");
      Write_Raw_Str (Out_Fp, "    %ep = elem_ptr i8, %bp, %iv\n    %b = trunc.i8 %c\n    store.i8 %b, %ep, align 1\n");
      Write_Raw_Str (Out_Fp, "    %nx = add.i64 %iv, 1\n    store.i64 %nx, %i, align 8\n    jmp lp\ndn:\n");
      Write_Raw_Str (Out_Fp, "    %fi = load.i64 %i, align 8\n    %s1 = add.i64 %sf, %fi\n    %s2 = sub.i64 %s1, 1\n");
      Write_Raw_Str (Out_Fp, "    %r32 = trunc.i32 %s2\n    store.i32 %r32, %last_p, align 4\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_put_str (%fp: ptr, %sl_p: ptr, %nl: i32) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, dn, go\ngo:\n");
      Write_Raw_Str (Out_Fp, "    %p0 = field_ptr @__ada_slice, %sl_p, 0\n    %bp = load.ptr %p0, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p1 = field_ptr @__ada_slice, %sl_p, 1\n    %sf = load.i64 %p1, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p2 = field_ptr @__ada_slice, %sl_p, 2\n    %sl = load.i64 %p2, align 8\n");
      Write_Raw_Str (Out_Fp, "    %d1 = sub.i64 %sl, %sf\n    %len = add.i64 %d1, 1\n");
      Write_Raw_Str (Out_Fp, "    %pos = cmp_gt_s.i64 %len, 0\n    br %pos, wr, cn\nwr:\n");
      Write_Raw_Str (Out_Fp, "    %dw = call @fwrite(%bp, 1, %len, %fp)\n    jmp cn\ncn:\n");
      Write_Raw_Str (Out_Fp, "    %wnl = cmp_ne.i32 %nl, 0\n    br %wnl, pnl, dn\npnl:\n");
      Write_Raw_Str (Out_Fp, "    %dc = call @fputc(10, %fp)\n    jmp dn\ndn:\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_put_char (%fp: ptr, %ch: i32) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, dn, go\ngo:\n");
      Write_Raw_Str (Out_Fp, "    %d = call @fputc(%ch, %fp)\n    jmp dn\ndn:\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_fio_put_int (%fp: ptr, %val: i64, %w: i32) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %buf = alloca array(64, i8), align 1\n    %nr = alloca i32, align 4\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, dn, go\ngo:\n");
      Write_Raw_Str (Out_Fp, "    %hw = cmp_gt_s.i32 %w, 0\n    br %hw, fw, fd\nfw:\n");
      Write_Raw_Str (Out_Fp, "    %m1 = addr @__fio_fmw\n    %n1 = call @snprintf(%buf, 64, %m1, %w, %val)\n");
      Write_Raw_Str (Out_Fp, "    store.i32 %n1, %nr, align 4\n    jmp wr\nfd:\n");
      Write_Raw_Str (Out_Fp, "    %m2 = addr @__fio_fmd\n    %n2 = call @snprintf(%buf, 64, %m2, %val)\n");
      Write_Raw_Str (Out_Fp, "    store.i32 %n2, %nr, align 4\n    jmp wr\nwr:\n");
      Write_Raw_Str (Out_Fp, "    %nv = load.i32 %nr, align 4\n    %pos = cmp_gt_s.i32 %nv, 0\n    br %pos, w2, dn\nw2:\n");
      Write_Raw_Str (Out_Fp, "    %n64 = sext.i64 %nv\n    %dw = call @fwrite(%buf, 1, %n64, %fp)\n    jmp dn\ndn:\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_dio_read (%fp: ptr, %buf: ptr, %esz: i64, %pos: i64) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, eof, c1\nc1:\n");
      Write_Raw_Str (Out_Fp, "    %hp = cmp_gt_s.i64 %pos, 0\n    br %hp, sk, rd\nsk:\n");
      Write_Raw_Str (Out_Fp, "    %p1 = sub.i64 %pos, 1\n    %off = mul.i64 %p1, %esz\n");
      Write_Raw_Str (Out_Fp, "    %ds = call @fseek(%fp, %off, 0)\n    jmp rd\nrd:\n");
      Write_Raw_Str (Out_Fp, "    %got = call @fread(%buf, %esz, 1, %fp)\n    %z = cmp_eq.i64 %got, 0\n    br %z, eof, ok\neof:\n");
      Write_Raw_Str (Out_Fp, "    call @__ada_raise_exc(11)\n    ret\nok:\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_dio_write (%fp: ptr, %buf: ptr, %esz: i64, %pos: i64) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %nf = cmp_eq.ptr %fp, null\n    br %nf, dn, c1\nc1:\n");
      Write_Raw_Str (Out_Fp, "    %hp = cmp_gt_s.i64 %pos, 0\n    br %hp, sk, wr\nsk:\n");
      Write_Raw_Str (Out_Fp, "    %p1 = sub.i64 %pos, 1\n    %off = mul.i64 %p1, %esz\n");
      Write_Raw_Str (Out_Fp, "    %ds = call @fseek(%fp, %off, 0)\n    jmp wr\nwr:\n");
      Write_Raw_Str (Out_Fp, "    %dw = call @fwrite(%buf, %esz, 1, %fp)\n    jmp dn\ndn:\n    ret\n.endproc\n\n");

      Write_Raw_Str (Out_Fp, ".proc @__ada_flt_put_str (%sl_p: ptr, %val: f64) : void, cc \"internal\"\nentry:\n");
      Write_Raw_Str (Out_Fp, "    %tmp = alloca array(64, i8), align 1\n    %i = alloca i64, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p0 = field_ptr @__ada_slice, %sl_p, 0\n    %bp = load.ptr %p0, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p1 = field_ptr @__ada_slice, %sl_p, 1\n    %sf = load.i64 %p1, align 8\n");
      Write_Raw_Str (Out_Fp, "    %p2 = field_ptr @__ada_slice, %sl_p, 2\n    %sl = load.i64 %p2, align 8\n");
      Write_Raw_Str (Out_Fp, "    %d1 = sub.i64 %sl, %sf\n    %cap = add.i64 %d1, 1\n");
      Write_Raw_Str (Out_Fp, "    store.i64 0, %i, align 8\n    jmp sp\nsp:\n");
      Write_Raw_Str (Out_Fp, "    %iv = load.i64 %i, align 8\n    %lt = cmp_lt_s.i64 %iv, %cap\n    br %lt, s1, fm\ns1:\n");
      Write_Raw_Str (Out_Fp, "    %ep = elem_ptr i8, %bp, %iv\n    store.i8 32, %ep, align 1\n");
      Write_Raw_Str (Out_Fp, "    %nx = add.i64 %iv, 1\n    store.i64 %nx, %i, align 8\n    jmp sp\nfm:\n");
      Write_Raw_Str (Out_Fp, "    %fmt = addr @__fio_fme\n    %n32 = call @snprintf(%tmp, 64, %fmt, %val)\n");
      Write_Raw_Str (Out_Fp, "    %n64 = sext.i64 %n32\n    %gt = cmp_gt_s.i64 %n64, %cap\n");
      Write_Raw_Str (Out_Fp, "    %cpn = select.i64 %gt, %cap, %n64\n    %pos = cmp_gt_s.i64 %cpn, 0\n    br %pos, cp, dn\ncp:\n");
      Write_Raw_Str (Out_Fp, "    %dm = call @memcpy(%bp, %tmp, %cpn)\n    jmp dn\ndn:\n    ret\n.endproc\n\n");
   end if;
   Write_Buf_Out (Out_Fp, BUF_FUNC);

   if Out_Fp /= null then
      Rc := C_Fclose (Out_Fp);
   end if;
   if Rc < 0 then null; end if;
end Ada_S0;
