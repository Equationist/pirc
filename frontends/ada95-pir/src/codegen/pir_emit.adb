-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Strings.Fixed;
with Ada.Text_IO;

package body Pir_Emit is

   NL : constant Character := ASCII.LF;

   procedure Init (E : in out Emitter; Target_Triple : String) is
   begin
      if E = null then
         E := new Emitter_State;
      end if;
      E.Target       := To_Unbounded_String (Target_Triple);
      E.Types_Buf    := Null_Unbounded_String;
      E.Sigs_Buf     := Null_Unbounded_String;
      E.Data_Buf     := Null_Unbounded_String;
      E.Globals_Buf  := Null_Unbounded_String;
      E.Ext_Data_Buf := Null_Unbounded_String;
      E.Externs_Buf  := Null_Unbounded_String;
      E.Funcs_Buf    := Null_Unbounded_String;
      Str_Sets.Clear (E.Def_Data_Syms);
      Str_Sets.Clear (E.Ext_Data_Syms);
      Str_Sets.Clear (E.Ext_Func_Syms);
      Str_Sets.Clear (E.Def_Funcs);
      Str_Sets.Clear (E.Type_Set);
      Str_Sets.Clear (E.Sig_Set);
      E.Cur := (Header      => Null_Unbounded_String,
                Entry_Alloc => Null_Unbounded_String,
                Entry_Body  => Null_Unbounded_String,
                Rest_Body   => Null_Unbounded_String,
                In_Entry    => True,
                Terminated  => False,
                Reg_Counter => 0,
                Lbl_Counter => 0);
      E.Sym_Counter := 0;
   end Init;

   function Is_Extern_Decl (Decl : String) return Boolean is
   begin
      return Decl'Length >= 7 and then Decl (Decl'First .. Decl'First + 6) = "extern ";
   end Is_Extern_Decl;

   function Has_Symbol (E : Emitter; Name : String) return Boolean is
      U : constant Unbounded_String := To_Unbounded_String (Name);
   begin
      return Str_Sets.Contains (E.Def_Data_Syms, U)
        or else Str_Sets.Contains (E.Ext_Data_Syms, U)
        or else Str_Sets.Contains (E.Ext_Func_Syms, U)
        or else Str_Sets.Contains (E.Def_Funcs, U);
   end Has_Symbol;

   procedure Add_Type_Decl (E : Emitter; Decl : String) is
      At_Pos : constant Natural := Ada.Strings.Fixed.Index (Decl, "@");
      Eq_Pos : constant Natural := Ada.Strings.Fixed.Index (Decl, "=");
   begin
      if At_Pos > 0 and then Eq_Pos > At_Pos then
         declare
            TName : constant Unbounded_String :=
              To_Unbounded_String (Ada.Strings.Fixed.Trim (Decl (At_Pos .. Eq_Pos - 1), Ada.Strings.Both));
         begin
            if Str_Sets.Contains (E.Type_Set, TName) then
               return;
            end if;
            Str_Sets.Include (E.Type_Set, TName);
         end;
      end if;
      Append (E.Types_Buf, Decl & NL);
   end Add_Type_Decl;

   procedure Add_Sig_Decl (E : Emitter; Name : String; Decl : String) is
      U : constant Unbounded_String := To_Unbounded_String (Name);
   begin
      if Str_Sets.Contains (E.Sig_Set, U) then
         return;
      end if;
      Str_Sets.Include (E.Sig_Set, U);
      Append (E.Sigs_Buf, Decl & NL);
   end Add_Sig_Decl;

   procedure Add_Sym_Decl
     (E         : Emitter;
      Name      : String;
      Decl      : String;
      Is_Global : Boolean)
   is
      U : constant Unbounded_String := To_Unbounded_String (Name);
   begin
      if Is_Extern_Decl (Decl) then
         if Str_Sets.Contains (E.Def_Data_Syms, U) or else Str_Sets.Contains (E.Ext_Data_Syms, U) then
            return;
         end if;
         Str_Sets.Include (E.Ext_Data_Syms, U);
         Append (E.Ext_Data_Buf, Decl & NL);
      else
         if Str_Sets.Contains (E.Def_Data_Syms, U) then
            return;
         end if;
         Str_Sets.Include (E.Def_Data_Syms, U);
         if Is_Global then
            Append (E.Globals_Buf, Decl & NL);
         else
            Append (E.Data_Buf, Decl & NL);
         end if;
      end if;
   end Add_Sym_Decl;

   procedure Add_Data_Decl (E : Emitter; Name : String; Decl : String) is
   begin
      Add_Sym_Decl (E, Name, Decl, Is_Global => False);
   end Add_Data_Decl;

   procedure Add_Global_Decl (E : Emitter; Name : String; Decl : String) is
   begin
      Add_Sym_Decl (E, Name, Decl, Is_Global => True);
   end Add_Global_Decl;

   procedure Add_Extern_Func (E : Emitter; Name : String; Decl : String) is
      U : constant Unbounded_String := To_Unbounded_String (Name);
   begin
      if Str_Sets.Contains (E.Def_Funcs, U) or else Str_Sets.Contains (E.Ext_Func_Syms, U) then
         return;
      end if;
      Str_Sets.Include (E.Ext_Func_Syms, U);
      Append (E.Externs_Buf, Decl & NL);
   end Add_Extern_Func;

   procedure Begin_Func
     (E           : Emitter;
      Saved       : out Func_Buffer;
      Header_Line : String)
   is
   begin
      Saved := E.Cur;
      E.Cur := (Header      => To_Unbounded_String (Header_Line),
                Entry_Alloc => Null_Unbounded_String,
                Entry_Body  => Null_Unbounded_String,
                Rest_Body   => Null_Unbounded_String,
                In_Entry    => True,
                Terminated  => False,
                Reg_Counter => 0,
                Lbl_Counter => 0);
   end Begin_Func;

   procedure End_Func
     (E     : Emitter;
      Saved : Func_Buffer)
   is
      Hdr    : constant String := To_String (E.Cur.Header);
      At_Pos : constant Natural := Ada.Strings.Fixed.Index (Hdr, "@");
      LP_Pos : Natural := 0;
      FKey   : Unbounded_String;
   begin
      if At_Pos > 0 then
         LP_Pos := Ada.Strings.Fixed.Index (Hdr (At_Pos .. Hdr'Last), "(");
      end if;
      if At_Pos > 0 and then LP_Pos > At_Pos then
         FKey := To_Unbounded_String (Hdr (At_Pos .. LP_Pos - 1));
      end if;
      if Length (FKey) = 0 or else not Str_Sets.Contains (E.Def_Funcs, FKey) then
         if Length (FKey) > 0 then
            Str_Sets.Include (E.Def_Funcs, FKey);
         end if;
         Append (E.Funcs_Buf, E.Cur.Header & " {" & NL);
         Append (E.Funcs_Buf, ".entry:" & NL);
         Append (E.Funcs_Buf, E.Cur.Entry_Alloc);
         Append (E.Funcs_Buf, E.Cur.Entry_Body);
         Append (E.Funcs_Buf, E.Cur.Rest_Body);
         Append (E.Funcs_Buf, "}" & NL & NL);
      end if;
      E.Cur := Saved;
   end End_Func;

   function Img (V : Long_Long_Integer) return String is
      S : constant String := Long_Long_Integer'Image (V);
   begin
      if S (S'First) = ' ' then
         return S (S'First + 1 .. S'Last);
      else
         return S;
      end if;
   end Img;

   function Img (V : Integer) return String is
   begin
      return Img (Long_Long_Integer (V));
   end Img;

   function Next_Reg (E : Emitter; Prefix : String := "t") return String is
      N : constant Natural := E.Cur.Reg_Counter;
   begin
      E.Cur.Reg_Counter := N + 1;
      return "%" & Prefix & "_" & Img (N);
   end Next_Reg;

   function Next_Label (E : Emitter; Prefix : String := "L") return String is
      N : constant Natural := E.Cur.Lbl_Counter;
   begin
      E.Cur.Lbl_Counter := N + 1;
      return "." & Prefix & Img (N);
   end Next_Label;

   function Next_Sym_Id (E : Emitter) return Natural is
      N : constant Natural := E.Sym_Counter;
   begin
      E.Sym_Counter := N + 1;
      return N;
   end Next_Sym_Id;

   procedure Emit_Entry_Alloca (E : Emitter; Line : String) is
   begin
      Append (E.Cur.Entry_Alloc, "    " & Line & NL);
   end Emit_Entry_Alloca;

   procedure Emit_Label (E : Emitter; Label : String; Params : String := "") is
   begin
      E.Cur.In_Entry := False;
      E.Cur.Terminated := False;
      if Params'Length > 0 then
         Append (E.Cur.Rest_Body, Label & "(" & Params & "):" & NL);
      else
         Append (E.Cur.Rest_Body, Label & ":" & NL);
      end if;
   end Emit_Label;

   procedure Emit_Inst (E : Emitter; Line : String) is
   begin
      if E.Cur.Terminated then
         return;
      end if;
      if E.Cur.In_Entry then
         Append (E.Cur.Entry_Body, "    " & Line & NL);
      else
         Append (E.Cur.Rest_Body, "    " & Line & NL);
      end if;
   end Emit_Inst;

   procedure Emit_Term (E : Emitter; Line : String) is
   begin
      Emit_Inst (E, Line);
      E.Cur.Terminated := True;
   end Emit_Term;

   function Is_Terminated (E : Emitter) return Boolean is
   begin
      return E.Cur.Terminated;
   end Is_Terminated;

   function Escape_Pir_String (S : String) return String is
      Hex : constant String := "0123456789abcdef";
      Res : Unbounded_String;
   begin
      for I in S'Range loop
         declare
            C : constant Character := S (I);
         begin
            case C is
               when '"' => Append (Res, "\""");
               when '\' => Append (Res, "\\");
               when ASCII.LF => Append (Res, "\n");
               when ASCII.CR => Append (Res, "\r");
               when ASCII.HT => Append (Res, "\t");
               when ASCII.NUL => Append (Res, "\0");
               when others =>
                  declare
                     Code : constant Natural := Character'Pos (C);
                  begin
                     if Code >= 32 and then Code <= 126 then
                        Append (Res, C);
                     else
                        Append (Res, "\x" & Hex (Code / 16 + 1) & Hex (Code mod 16 + 1));
                     end if;
                  end;
            end case;
         end;
      end loop;
      return To_String (Res);
   end Escape_Pir_String;

   procedure Write_Module (E : Emitter; Output_Path : String := "") is
      Out_File : Ada.Text_IO.File_Type;

      procedure Dump_Filtered_Lines
        (F         : Ada.Text_IO.File_Type;
         Buf       : Unbounded_String;
         Skip_Set  : Str_Sets.Set;
         End_Delim : String)
      is
         S   : constant String := To_String (Buf);
         Pos : Positive := S'First;
      begin
         if S'Length = 0 then
            return;
         end if;
         while Pos <= S'Last loop
            declare
               LF_Pos : constant Natural := Ada.Strings.Fixed.Index (S (Pos .. S'Last), (1 => NL));
               End_P  : Natural;
            begin
               if LF_Pos > 0 then
                  End_P := LF_Pos - 1;
               else
                  End_P := S'Last;
               end if;
               declare
                  Line   : constant String := S (Pos .. End_P);
                  At_Pos : constant Natural := Ada.Strings.Fixed.Index (Line, "@");
                  DL_Pos : Natural := 0;
                  Skip   : Boolean := False;
               begin
                  if At_Pos > 0 then
                     DL_Pos := Ada.Strings.Fixed.Index (Line (At_Pos .. Line'Last), End_Delim);
                  end if;
                  if At_Pos > 0 and then DL_Pos > At_Pos then
                     declare
                        EName : constant String :=
                          Ada.Strings.Fixed.Trim (Line (At_Pos .. DL_Pos - 1), Ada.Strings.Both);
                     begin
                        if Str_Sets.Contains (Skip_Set, To_Unbounded_String (EName)) then
                           Skip := True;
                        end if;
                     end;
                  end if;
                  if not Skip and then Line'Length > 0 then
                     Ada.Text_IO.Put_Line (F, Line);
                  end if;
                  if LF_Pos = 0 then
                     exit;
                  end if;
                  Pos := LF_Pos + 1;
               end;
            end;
         end loop;
         Ada.Text_IO.New_Line (F);
      end Dump_Filtered_Lines;

      procedure Dump (F : Ada.Text_IO.File_Type) is
      begin
         Ada.Text_IO.Put_Line (F, "target """ & To_String (E.Target) & """");
         Ada.Text_IO.New_Line (F);
         if Length (E.Types_Buf) > 0 then
            Ada.Text_IO.Put_Line (F, To_String (E.Types_Buf));
         end if;
         if Length (E.Sigs_Buf) > 0 then
            Ada.Text_IO.Put_Line (F, To_String (E.Sigs_Buf));
         end if;
         if Length (E.Data_Buf) > 0 then
            Ada.Text_IO.Put_Line (F, To_String (E.Data_Buf));
         end if;
         if Length (E.Globals_Buf) > 0 then
            Ada.Text_IO.Put_Line (F, To_String (E.Globals_Buf));
         end if;
         if Length (E.Ext_Data_Buf) > 0 then
            Dump_Filtered_Lines (F, E.Ext_Data_Buf, E.Def_Data_Syms, "=");
         end if;
         if Length (E.Externs_Buf) > 0 then
            Dump_Filtered_Lines (F, E.Externs_Buf, E.Def_Funcs, "(");
         end if;
         declare
            FS : constant String := To_String (E.Funcs_Buf);
         begin
            if FS'Length > 0 and then FS (FS'Last) = NL then
               Ada.Text_IO.Put_Line (F, FS (FS'First .. FS'Last - 1));
            elsif FS'Length > 0 then
               Ada.Text_IO.Put_Line (F, FS);
            end if;
         end;
      end Dump;
   begin
      if Output_Path'Length = 0 then
         Dump (Ada.Text_IO.Standard_Output);
      else
         Ada.Text_IO.Create (Out_File, Ada.Text_IO.Out_File, Output_Path);
         begin
            Dump (Out_File);
            Ada.Text_IO.Close (Out_File);
         exception
            when others =>
               if Ada.Text_IO.Is_Open (Out_File) then
                  Ada.Text_IO.Close (Out_File);
               end if;
               raise;
         end;
      end if;
   end Write_Module;

end Pir_Emit;
