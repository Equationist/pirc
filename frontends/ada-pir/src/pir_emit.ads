-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Hash_Sets;
with A83_Strings; use A83_Strings;

package Pir_Emit is

   type Emitter is limited private;

   procedure Init (E : in out Emitter; Target_Triple : String);

   -- Module-level sections
   procedure Add_File_Decl (E : Emitter; File_Id : Natural; Path : String);
   procedure Add_Type_Decl (E : Emitter; Decl : String);
   procedure Add_Data_Decl (E : Emitter; Name : String; Decl : String);
   procedure Add_Global_Decl (E : Emitter; Name : String; Decl : String);
   procedure Add_Extern_Func (E : Emitter; Name : String; Decl : String);
   procedure Add_Dbg_Decl (E : Emitter; Key : String; Decl : String);
   function Has_Symbol (E : Emitter; Name : String) return Boolean;
   function Has_Dbg (E : Emitter; Key : String) return Boolean;
   function Is_Nounwind_Sym (E : Emitter; Name : String) return Boolean;

   -- PIR v1.0.0 declaration formatters
   function Format_Agg_Type
     (Name       : String;
      Kind       : String;
      Fields_CSV : String;
      Align      : Natural := 0) return String;
   function Format_Data_Zero
     (Linkage : String;
      Sym     : String;
      Ty      : String;
      Align   : Natural) return String;
   function Format_Data_Item
     (Linkage   : String;
      Sym       : String;
      Ty        : String;
      Item_Line : String;
      Align     : Natural) return String;
   function Format_Extern_Data
     (Sym       : String;
      Ty        : String;
      Align     : Natural;
      Read_Only : Boolean := False) return String;
   function Format_Rodata_Bytes
     (Linkage    : String;
      Sym        : String;
      Bytes_Expr : String;
      Align      : Natural := 1) return String;

   -- Function-level buffering (supports nested function emission via save/restore)
   type Func_Buffer is private;

   procedure Begin_Func
     (E           : Emitter;
      Saved       : out Func_Buffer;
      Header_Line : String);

   procedure End_Func
     (E     : Emitter;
      Saved : in out Func_Buffer);

   function Next_Reg (E : Emitter; Prefix : String := "t") return String;
   function Next_Label (E : Emitter; Prefix : String := "L") return String;
   function Next_Sym_Id (E : Emitter) return Natural;

   -- Emit an alloca into the current function's entry block
   procedure Emit_Entry_Alloca (E : Emitter; Line : String);

   -- Emit into the current basic block
   procedure Emit_Label (E : Emitter; Label : String; Params : String := "");
   procedure Emit_Inst (E : Emitter; Line : String);
   procedure Emit_Term (E : Emitter; Line : String);
   procedure Emit_Loc
     (E       : Emitter;
      File_Id : Natural;
      Line    : Natural;
      Col     : Natural;
      Scope   : String := "");
   procedure Emit_Comment (E : Emitter; Text : String);

   function Is_Terminated (E : Emitter) return Boolean;

   -- String escaping for PIR data literals
   function Escape_Pir_String (S : String) return String;
   function Img (V : Long_Integer) return String;
   function Img (V : Integer) return String;

   -- Write complete PIR module to stdout or a file
   procedure Write_Module (E : Emitter; Output_Path : String := "");

private

   package Str_Sets is new A83_Hash_Sets
     (Element_Type        => Unbounded_String,
      Hash                => A83_Strings.Hash_UString,
      Equivalent_Elements => A83_Strings.Eq);

   type Func_Buffer is record
      Header        : Unbounded_String;
      Entry_Alloc   : Unbounded_String;
      Entry_Body    : Unbounded_String;
      Rest_Body     : Unbounded_String;
      In_Entry      : Boolean := True;
      Terminated    : Boolean := False;
      Can_Throw     : Boolean := False;
      Reg_Counter   : Natural := 0;
      Lbl_Counter   : Natural := 0;
      Last_Loc_Line : Natural := 0;
      Last_Loc_Col  : Natural := 0;
   end record;

   type Emitter_State is record
      Target        : Unbounded_String;
      Files_Buf     : Unbounded_String;
      Types_Buf     : Unbounded_String;
      Data_Buf      : Unbounded_String;
      Globals_Buf   : Unbounded_String;
      Ext_Data_Buf  : Unbounded_String;
      Externs_Buf   : Unbounded_String;
      Dbg_Buf       : Unbounded_String;
      Funcs_Buf     : Unbounded_String;
      Def_Data_Syms : Str_Sets.Set; -- defined data/global symbols
      Ext_Data_Syms : Str_Sets.Set; -- extern data/global symbols
      Ext_Func_Syms : Str_Sets.Set; -- extern func symbols
      Def_Funcs     : Str_Sets.Set; -- defined func symbols
      Nounwind_Syms : Str_Sets.Set; -- known nounwind func symbols
      Type_Set      : Str_Sets.Set; -- declared type/sig names
      Dbg_Set       : Str_Sets.Set; -- declared debug record ids
      Cur           : Func_Buffer;
      Sym_Counter   : Natural := 0;
   end record;

   type Emitter is access Emitter_State;

end Pir_Emit;
