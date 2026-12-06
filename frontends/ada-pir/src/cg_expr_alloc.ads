-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Alloc is

   -- Unified storage pool ('STORAGE_SIZE) lookup & global symbol emission
   -- (shared by allocators, Unchecked_Deallocation, 'STORAGE_SIZE)
   type Storage_Pool_Info is record
      Found       : Boolean := False;
      Owner_Type  : TREE := CONST_VOID;
      SS_Expr     : TREE := CONST_VOID;
      Is_Lib_Pool : Boolean := False;
      Used_Sym    : Unbounded_String;
      SS_Sym      : Unbounded_String;
   end record;

   function Resolve_Storage_Pool_Info
     (Ctx          : Context;
      Raw_Type     : TREE;
      Include_Task : Boolean := False) return Storage_Pool_Info;

   function Emit_Pool_Used_Ptr
     (Ctx : Context;
      PI  : Storage_Pool_Info) return String;

   function Emit_Load_Storage_Size_I64
     (Ctx         : Context;
      PI          : Storage_Pool_Info;
      Target_Type : TREE := CONST_VOID) return String;

   function Emit_Clamp_Alloc_Size_I64
     (Ctx       : Context;
      Bytes_Reg : String;
      Min_Align : Natural := 1;
      Prefix    : String := "al") return String;

   procedure Emit_Temp_Buffer_Begin
     (Ctx          : Context;
      Byte_Sz      : String;
      Align        : Natural;
      Static_Bytes : Natural;
      Buf_Ptr      : out Unbounded_String;
      SS_Mark      : out Unbounded_String;
      Used_SS      : out Boolean);

   procedure Emit_Temp_Buffer_End
     (Ctx     : Context;
      SS_Mark : String;
      Used_SS : Boolean);

   function Emit_Allocator_Expr
     (Ctx  : Context;
      Node : TREE) return Expr_Val;

end Cg_Expr_Alloc;
