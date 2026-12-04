-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- PIR v1.0.0 HIR text emitter (supports nested functions, symbol dedup,
-- entry-block allocas, deterministic register/label numbering).

with A95_Containers.Hashed_Sets;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;

package Pir_Emit is

   type Emitter is limited private;

   procedure Init (E : in out Emitter; Target_Triple : String);

   -- Module-level sections
   procedure Add_Type_Decl   (E : Emitter; Decl : String);
   procedure Add_Sig_Decl    (E : Emitter; Name : String; Decl : String);
   procedure Add_Data_Decl   (E : Emitter; Name : String; Decl : String);
   procedure Add_Global_Decl (E : Emitter; Name : String; Decl : String);
   procedure Add_Extern_Func (E : Emitter; Name : String; Decl : String);
   function Has_Symbol (E : Emitter; Name : String) return Boolean;

   -- Function-level buffering (supports nested function emission via save/restore)
   type Func_Buffer is private;

   procedure Begin_Func
     (E           : Emitter;
      Saved       : out Func_Buffer;
      Header_Line : String);

   procedure End_Func
     (E     : Emitter;
      Saved : Func_Buffer);

   function Next_Reg    (E : Emitter; Prefix : String := "t") return String;
   function Next_Label  (E : Emitter; Prefix : String := "L") return String;
   function Next_Sym_Id (E : Emitter) return Natural;

   -- Emit an alloca into the current function's .entry block
   procedure Emit_Entry_Alloca (E : Emitter; Line : String);

   -- Emit into the current basic block
   procedure Emit_Label   (E : Emitter; Label : String; Params : String := "");
   procedure Emit_Inst    (E : Emitter; Line : String);
   procedure Emit_Term    (E : Emitter; Line : String);

   function Is_Terminated (E : Emitter) return Boolean;

   -- Formatting utilities
   function Escape_Pir_String (S : String) return String;
   function Img (V : Long_Long_Integer) return String;
   function Img (V : Integer) return String;

   -- Write complete PIR module to stdout or a file
   procedure Write_Module (E : Emitter; Output_Path : String := "");

   package Str_Sets is new A95_Containers.Hashed_Sets
     (Element_Type        => Unbounded_String,
      Hash                => A95_Containers.Hash_Unbounded_String,
      Equivalent_Elements => "=");

private

   type Func_Buffer is record
      Header      : Unbounded_String;
      Entry_Alloc : Unbounded_String;
      Entry_Body  : Unbounded_String;
      Rest_Body   : Unbounded_String;
      In_Entry    : Boolean := True;
      Terminated  : Boolean := False;
      Reg_Counter : Natural := 0;
      Lbl_Counter : Natural := 0;
   end record;

   type Emitter_State is limited record
      Target        : Unbounded_String;
      Types_Buf     : Unbounded_String;
      Sigs_Buf      : Unbounded_String;
      Data_Buf      : Unbounded_String;
      Globals_Buf   : Unbounded_String;
      Ext_Data_Buf  : Unbounded_String;
      Externs_Buf   : Unbounded_String;
      Funcs_Buf     : Unbounded_String;
      Def_Data_Syms : Str_Sets.Set;
      Ext_Data_Syms : Str_Sets.Set;
      Ext_Func_Syms : Str_Sets.Set;
      Def_Funcs     : Str_Sets.Set;
      Type_Set      : Str_Sets.Set;
      Sig_Set       : Str_Sets.Set;
      Cur           : Func_Buffer;
      Sym_Counter   : Natural := 0;
   end record;

   type Emitter is access Emitter_State;

end Pir_Emit;
