-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_OS;

package body Pir_Emit is

   NL : constant Character := ASCII.LF;

   function Has_Prefix (S : String; Pfx : String) return Boolean is
   begin
      return S'Length >= Pfx'Length
        and then S (S'First .. S'First + Pfx'Length - 1) = Pfx;
   end Has_Prefix;

   function Extract_Sym_At (S : String) return String is
      At_Pos : constant Natural := A83_Strings.Index (S, "@");
      J      : Natural;
   begin
      if At_Pos = 0 then
         return "";
      end if;
      J := At_Pos + 1;
      if J + 3 <= S'Last and then S (J) = 'r' and then S (J + 1) = 'a'
        and then S (J + 2) = 'w' and then S (J + 3) = '"'
      then
         J := J + 3;
      end if;
      if J <= S'Last and then S (J) = '"' then
         J := J + 1;
         while J <= S'Last loop
            if S (J) = '\' and then J < S'Last then
               J := J + 2;
            elsif S (J) = '"' then
               J := J + 1;
               exit;
            else
               J := J + 1;
            end if;
         end loop;
         return S (At_Pos .. J - 1);
      end if;
      while J <= S'Last loop
         exit when S (J) = ',' or else S (J) = '(' or else S (J) = ' '
           or else S (J) = '=' or else S (J) = ASCII.LF or else S (J) = ASCII.CR;
         J := J + 1;
      end loop;
      return S (At_Pos .. J - 1);
   end Extract_Sym_At;

   procedure Init (E : in out Emitter; Target_Triple : String) is
   begin
      if E = null then
         E := new Emitter_State;
      end if;
      E.Target       := To_Unbounded_String (Target_Triple);
      E.Files_Buf    := Null_Unbounded_String;
      E.Types_Buf    := Null_Unbounded_String;
      E.Data_Buf     := Null_Unbounded_String;
      E.Globals_Buf  := Null_Unbounded_String;
      E.Ext_Data_Buf := Null_Unbounded_String;
      E.Externs_Buf  := Null_Unbounded_String;
      E.Dbg_Buf      := Null_Unbounded_String;
      E.Funcs_Buf    := Null_Unbounded_String;
      Str_Sets.Clear (E.Def_Data_Syms);
      Str_Sets.Clear (E.Ext_Data_Syms);
      Str_Sets.Clear (E.Ext_Func_Syms);
      Str_Sets.Clear (E.Def_Funcs);
      Str_Sets.Clear (E.Nounwind_Syms);
      Str_Sets.Clear (E.Type_Set);
      Str_Sets.Clear (E.Dbg_Set);
      E.Cur := (Header        => Null_Unbounded_String,
                Entry_Alloc   => Null_Unbounded_String,
                Entry_Body    => Null_Unbounded_String,
                Rest_Body     => Null_Unbounded_String,
                In_Entry      => True,
                Terminated    => False,
                Can_Throw     => False,
                Reg_Counter   => 0,
                Lbl_Counter   => 0,
                Last_Loc_Line => 0,
                Last_Loc_Col  => 0);
      E.Sym_Counter := 0;
   end Init;

   function Is_Extern_Decl (Decl : String) return Boolean is
   begin
      return Has_Prefix (Decl, ".data extern ")
        or else Has_Prefix (Decl, ".rodata extern ")
        or else Has_Prefix (Decl, ".tls extern ")
        or else Has_Prefix (Decl, ".data weak extern ")
        or else Has_Prefix (Decl, ".rodata weak extern ")
        or else Has_Prefix (Decl, ".tls weak extern ");
   end Is_Extern_Decl;

   function Has_Symbol (E : Emitter; Name : String) return Boolean is
      U : constant Unbounded_String := To_Unbounded_String (Name);
   begin
      return Str_Sets.Contains (E.Def_Data_Syms, U)
        or else Str_Sets.Contains (E.Ext_Data_Syms, U)
        or else Str_Sets.Contains (E.Ext_Func_Syms, U)
        or else Str_Sets.Contains (E.Def_Funcs, U);
   end Has_Symbol;

   function Has_Dbg (E : Emitter; Key : String) return Boolean is
   begin
      return Str_Sets.Contains (E.Dbg_Set, To_Unbounded_String (Key));
   end Has_Dbg;

   procedure Add_File_Decl (E : Emitter; File_Id : Natural; Path : String) is
   begin
      Append (E.Files_Buf,
        ".file " & Img (File_Id) & ", """ & Escape_Pir_String (Path) & """" & NL);
   end Add_File_Decl;

   procedure Add_Dbg_Decl (E : Emitter; Key : String; Decl : String) is
      U : constant Unbounded_String := To_Unbounded_String (Key);
   begin
      if Str_Sets.Contains (E.Dbg_Set, U) then
         return;
      end if;
      Str_Sets.Include (E.Dbg_Set, U);
      Append (E.Dbg_Buf, Decl & NL);
   end Add_Dbg_Decl;

   procedure Add_Type_Decl (E : Emitter; Decl : String) is
      Sym : constant String := Extract_Sym_At (Decl);
   begin
      if Sym'Length > 0 then
         declare
            TName : constant Unbounded_String := To_Unbounded_String (Sym);
         begin
            if Str_Sets.Contains (E.Type_Set, TName) then
               return;
            end if;
            Str_Sets.Include (E.Type_Set, TName);
         end;
      end if;
      Append (E.Types_Buf, Decl & NL);
   end Add_Type_Decl;

   function Format_Agg_Type
     (Name       : String;
      Kind       : String;
      Fields_CSV : String;
      Align      : Natural := 0) return String
   is
      Buf   : Unbounded_String := To_Unbounded_String (".type " & Name & ", " & Kind);
      Start : Positive := Fields_CSV'First;
      Depth : Natural := 0;
   begin
      if Align > 1 then
         Append (Buf, ", align " & Img (Align));
      end if;
      Append (Buf, NL);
      if Fields_CSV'Length > 0 then
         for I in Fields_CSV'Range loop
            if Fields_CSV (I) = '(' then
               Depth := Depth + 1;
            elsif Fields_CSV (I) = ')' and then Depth > 0 then
               Depth := Depth - 1;
            elsif Fields_CSV (I) = ',' and then Depth = 0 then
               declare
                  F : constant String := A83_Strings.Trim (Fields_CSV (Start .. I - 1));
               begin
                  if F'Length > 0 then
                     Append (Buf, "    .field " & F & NL);
                  end if;
               end;
               Start := I + 1;
            end if;
         end loop;
         if Start <= Fields_CSV'Last then
            declare
               F : constant String := A83_Strings.Trim (Fields_CSV (Start .. Fields_CSV'Last));
            begin
               if F'Length > 0 then
                  Append (Buf, "    .field " & F & NL);
               end if;
            end;
         end if;
      end if;
      Append (Buf, ".endtype");
      return To_String (Buf);
   end Format_Agg_Type;

   function Format_Data_Zero
     (Linkage : String;
      Sym     : String;
      Ty      : String;
      Align   : Natural) return String
   is
      L    : constant String := A83_Strings.Trim (Linkage);
      LPfx : constant String := A83_Strings.Sel_Str (L'Length > 0, L & " ", "");
   begin
      return ".data " & LPfx & Sym & ", " & Ty & ", align " & Img (Align) & NL &
             "    .zero" & NL &
             ".enddata";
   end Format_Data_Zero;

   function Format_Data_Item
     (Linkage   : String;
      Sym       : String;
      Ty        : String;
      Item_Line : String;
      Align     : Natural) return String
   is
      L    : constant String := A83_Strings.Trim (Linkage);
      LPfx : constant String := A83_Strings.Sel_Str (L'Length > 0, L & " ", "");
   begin
      return ".data " & LPfx & Sym & ", " & Ty & ", align " & Img (Align) & NL &
             "    " & Item_Line & NL &
             ".enddata";
   end Format_Data_Item;

   function Format_Extern_Data
     (Sym       : String;
      Ty        : String;
      Align     : Natural;
      Read_Only : Boolean := False) return String
   is
      Sec : constant String := A83_Strings.Sel_Str (Read_Only, ".rodata extern ", ".data extern ");
   begin
      return Sec & Sym & ", " & Ty & ", align " & Img (Align);
   end Format_Extern_Data;

   function Format_Rodata_Bytes
     (Linkage    : String;
      Sym        : String;
      Bytes_Expr : String;
      Align      : Natural := 1) return String
   is
      L    : constant String := A83_Strings.Trim (Linkage);
      LPfx : constant String := A83_Strings.Sel_Str (L'Length > 0, L & " ", "");
   begin
      return ".rodata " & LPfx & Sym & ", align " & Img (Align) & NL &
             "    .bytes " & Bytes_Expr & NL &
             ".enddata";
   end Format_Rodata_Bytes;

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

   function Is_Nounwind_Sym (E : Emitter; Name : String) return Boolean is
      Sym : constant String := Extract_Sym_At (Name);
   begin
      if Sym'Length = 0 then
         return False;
      end if;
      return Str_Sets.Contains (E.Nounwind_Syms, To_Unbounded_String (Sym));
   end Is_Nounwind_Sym;

   procedure Check_Line_Can_Throw (E : Emitter; Line : String) is
   begin
      if E.Cur.Can_Throw then
         return;
      end if;
      if Has_Prefix (Line, "resume ") then
         E.Cur.Can_Throw := True;
         return;
      end if;
      if A83_Strings.Index (Line, "[nounwind]") > 0 then
         return;
      end if;
      if Has_Prefix (Line, "call_indirect ")
        or else A83_Strings.Index (Line, " = call_indirect ") > 0
        or else Has_Prefix (Line, "tailcall_indirect ")
      then
         E.Cur.Can_Throw := True;
         return;
      end if;
      if Has_Prefix (Line, "call ")
        or else A83_Strings.Index (Line, " = call ") > 0
        or else Has_Prefix (Line, "tailcall ")
      then
         declare
            Callee : constant String := Extract_Sym_At (Line);
         begin
            if Callee'Length = 0
              or else not Str_Sets.Contains (E.Nounwind_Syms, To_Unbounded_String (Callee))
            then
               E.Cur.Can_Throw := True;
            end if;
         end;
      end if;
   end Check_Line_Can_Throw;

   procedure Add_Extern_Func (E : Emitter; Name : String; Decl : String) is
      U : constant Unbounded_String := To_Unbounded_String (Name);
   begin
      if A83_Strings.Index (Decl, "nounwind") > 0 then
         Str_Sets.Include (E.Nounwind_Syms, U);
      end if;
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
      E.Cur := (Header        => To_Unbounded_String (Header_Line),
                Entry_Alloc   => Null_Unbounded_String,
                Entry_Body    => Null_Unbounded_String,
                Rest_Body     => Null_Unbounded_String,
                In_Entry      => True,
                Terminated    => False,
                Can_Throw     => False,
                Reg_Counter   => 0,
                Lbl_Counter   => 0,
                Last_Loc_Line => 0,
                Last_Loc_Col  => 0);
   end Begin_Func;

   procedure End_Func
     (E     : Emitter;
      Saved : in out Func_Buffer)
   is
      Hdr  : constant String := To_String (E.Cur.Header);
      Sym  : constant String := Extract_Sym_At (Hdr);
      FKey : constant Unbounded_String := To_Unbounded_String (Sym);
   begin
      if Length (FKey) = 0 or else not Str_Sets.Contains (E.Def_Funcs, FKey) then
         if Length (FKey) > 0 then
            Str_Sets.Include (E.Def_Funcs, FKey);
            if not E.Cur.Can_Throw then
               Str_Sets.Include (E.Nounwind_Syms, FKey);
               if A83_Strings.Index (Hdr, "nounwind") = 0 then
                  declare
                     Dbg_Pos : constant Natural := A83_Strings.Index (Hdr, ", !dbg ");
                  begin
                     if Dbg_Pos > 0 then
                        E.Cur.Header := To_Unbounded_String
                          (Hdr (Hdr'First .. Dbg_Pos - 1) & ", nounwind" & Hdr (Dbg_Pos .. Hdr'Last));
                     else
                        Append (E.Cur.Header, ", nounwind");
                     end if;
                  end;
               end if;
            end if;
         end if;
         Append (E.Funcs_Buf, E.Cur.Header & NL);
         Append (E.Funcs_Buf, "entry:" & NL);
         Append (E.Funcs_Buf, E.Cur.Entry_Alloc);
         Append (E.Funcs_Buf, E.Cur.Entry_Body);
         Append (E.Funcs_Buf, E.Cur.Rest_Body);
         Append (E.Funcs_Buf, ".endproc" & NL & NL);
      end if;
      E.Cur := Saved;
   end End_Func;

   function Img (V : Long_Integer) return String is
      S : constant String := Long_Integer'Image (V);
   begin
      if S (S'First) = ' ' then
         return S (S'First + 1 .. S'Last);
      else
         return S;
      end if;
   end Img;

   function Img (V : Integer) return String is
   begin
      return Img (Long_Integer (V));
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
      return Prefix & Img (N);
   end Next_Label;

   function Next_Sym_Id (E : Emitter) return Natural is
      N : constant Natural := E.Sym_Counter;
   begin
      E.Sym_Counter := N + 1;
      return N;
   end Next_Sym_Id;

   procedure Emit_Entry_Alloca (E : Emitter; Line : String) is
   begin
      Check_Line_Can_Throw (E, Line);
      Append (E.Cur.Entry_Alloc, "    " & Line & NL);
   end Emit_Entry_Alloca;

   procedure Emit_Label (E : Emitter; Label : String; Params : String := "") is
   begin
      E.Cur.In_Entry := False;
      E.Cur.Terminated := False;
      E.Cur.Last_Loc_Line := 0;
      E.Cur.Last_Loc_Col := 0;
      if Params'Length > 0 then
         Append (E.Cur.Rest_Body, Label & " (" & Params & "):" & NL);
      else
         Append (E.Cur.Rest_Body, Label & ":" & NL);
      end if;
   end Emit_Label;

   procedure Emit_Inst (E : Emitter; Line : String) is
   begin
      if E.Cur.Terminated then
         return;
      end if;
      Check_Line_Can_Throw (E, Line);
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

   procedure Emit_Loc
     (E       : Emitter;
      File_Id : Natural;
      Line    : Natural;
      Col     : Natural;
      Scope   : String := "")
   is
      Eff_Col : Natural := Col;
   begin
      if E.Cur.Terminated or else Line = 0 then
         return;
      end if;
      if Eff_Col = 0 then
         Eff_Col := 1;
      end if;
      if E.Cur.Last_Loc_Line = Line and then E.Cur.Last_Loc_Col = Eff_Col then
         return;
      end if;
      E.Cur.Last_Loc_Line := Line;
      E.Cur.Last_Loc_Col := Eff_Col;
      if Scope'Length > 0 then
         Emit_Inst (E, ".loc " & Img (File_Id) & ", " & Img (Line) & ", " & Img (Eff_Col) & ", scope " & Scope);
      else
         Emit_Inst (E, ".loc " & Img (File_Id) & ", " & Img (Line) & ", " & Img (Eff_Col));
      end if;
   end Emit_Loc;

   procedure Emit_Comment (E : Emitter; Text : String) is
   begin
      if E.Cur.In_Entry then
         Append (E.Cur.Entry_Body, "    ; " & Text & NL);
      else
         Append (E.Cur.Rest_Body, "    ; " & Text & NL);
      end if;
   end Emit_Comment;

   function Is_Terminated (E : Emitter) return Boolean is
   begin
      return E.Cur.Terminated;
   end Is_Terminated;

   function Escape_Pir_String (S : String) return String is
      Hex : constant String := "0123456789abcdef";
      Res : Unbounded_String;
      C   : Character;
   begin
      for I in S'Range loop
         C := S (I);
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
      end loop;
      return To_String (Res);
   end Escape_Pir_String;

   procedure Write_Module (E : Emitter; Output_Path : String := "") is
      Out_Buf : Unbounded_String := Null_Unbounded_String;

      procedure Append_Filtered_Lines
        (Buf      : Unbounded_String;
         Skip_Set : Str_Sets.Set)
      is
         S   : constant String := To_String (Buf);
         Pos : Positive := S'First;
      begin
         if S'Length = 0 then
            return;
         end if;
         while Pos <= S'Last loop
            declare
               LF_Pos : constant Natural := A83_Strings.Index (S, (1 => NL), From => Pos);
               End_P  : Natural;
            begin
               if LF_Pos > 0 then
                  End_P := LF_Pos - 1;
               else
                  End_P := S'Last;
               end if;
               declare
                  Line  : constant String := S (Pos .. End_P);
                  EName : constant String := Extract_Sym_At (Line);
                  Skip  : Boolean := False;
               begin
                  if EName'Length > 0 and then Str_Sets.Contains (Skip_Set, To_Unbounded_String (EName)) then
                     Skip := True;
                  end if;
                  if not Skip and then Line'Length > 0 then
                     Append (Out_Buf, Line);
                     Append (Out_Buf, NL);
                  end if;
               end;
               if LF_Pos = 0 then
                  exit;
               end if;
               Pos := LF_Pos + 1;
            end;
         end loop;
         Append (Out_Buf, NL);
      end Append_Filtered_Lines;
   begin
      Append (Out_Buf, ".target """ & To_String (E.Target) & """" & NL);
      if Length (E.Files_Buf) > 0 then
         Append (Out_Buf, E.Files_Buf);
      end if;
      Append (Out_Buf, NL);
      if Length (E.Types_Buf) > 0 then
         Append (Out_Buf, E.Types_Buf);
         Append (Out_Buf, NL);
      end if;
      if Length (E.Data_Buf) > 0 then
         Append (Out_Buf, E.Data_Buf);
         Append (Out_Buf, NL);
      end if;
      if Length (E.Globals_Buf) > 0 then
         Append (Out_Buf, E.Globals_Buf);
         Append (Out_Buf, NL);
      end if;
      if Length (E.Ext_Data_Buf) > 0 then
         -- Filter out extern data/global decls that were subsequently defined in this module
         Append_Filtered_Lines (E.Ext_Data_Buf, E.Def_Data_Syms);
      end if;
      if Length (E.Externs_Buf) > 0 then
         -- Filter out extern proc decls that were subsequently defined in this module
         Append_Filtered_Lines (E.Externs_Buf, E.Def_Funcs);
      end if;
      if Length (E.Dbg_Buf) > 0 then
         Append (Out_Buf, E.Dbg_Buf);
         Append (Out_Buf, NL);
      end if;
      Append (Out_Buf, E.Funcs_Buf);

      if Output_Path'Length = 0 then
         A83_OS.Put_Out (To_String (Out_Buf));
      else
         A83_OS.Write_File (Output_Path, To_String (Out_Buf));
      end if;
   end Write_Module;

end Pir_Emit;
