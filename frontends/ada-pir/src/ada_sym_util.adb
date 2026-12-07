-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Strings; use A83_Strings;

package body Ada_Sym_Util is

   use A83_Bits;

   function FNV1a_32 (S : String) return A83_Bits.Unsigned_32 is
      H : Unsigned_32 := 16#811C_9DC5#;
   begin
      for I in S'Range loop
         H := U32_Mod (U32_Xor (H, Unsigned_32 (Character'Pos (S (I)))) * 16#0100_0193#);
      end loop;
      return H;
   end FNV1a_32;

   function FNV1a_64 (S : String) return A83_Bits.Unsigned_64 is
      H     : Unsigned_64 := U64_From_Halves (16#CBF2_9CE4#, 16#8422_2325#);
      Prime : constant Unsigned_64 := U64_From_Halves (16#0000_0100#, 16#0000_01B3#);
   begin
      for I in S'Range loop
         H.Lo := U32_Xor (H.Lo, Unsigned_32 (Character'Pos (S (I))));
         H := H * Prime;
      end loop;
      return H;
   end FNV1a_64;

   function Cap_Pir_Sym (Full : String; Suffix : String := "") return String is
   begin
      if Full'Length <= 96 then
         return Full;
      end if;
      declare
         Hex  : constant String := "0123456789abcdef";
         HStr : String (1 .. 16);
         Tmp  : Unsigned_64 := FNV1a_64 (Full);
      begin
         for K in reverse 1 .. 16 loop
            HStr (K) := Hex (Natural (Tmp.Lo mod 16) + 1);
            Tmp := Shift_Right (Tmp, 4);
         end loop;
         return Full (Full'First .. Full'First + 47) & "_h" & HStr & Suffix;
      end;
   end Cap_Pir_Sym;

   -- P6-W8.1: Single canonical Ada identifier/operator sanitizer shared across codegen & binder.
   -- Uses triple-underscore `___op_*` for all 19 Ada operator symbols (impossible in any legal Ada
   -- identifier per LRM 2.3(3)) so operators never collide with user identifiers like `Op_Plus`!
   function Sanitize_Ada_Ident (S : String) return String is
      L : constant String := A83_Strings.To_Lower (S);
      R : Unbounded_String;
      C : Character;
   begin
      if L = """+""" then return "___op_plus";
      elsif L = """-""" then return "___op_minus";
      elsif L = """*""" then return "___op_mul";
      elsif L = """/""" then return "___op_div";
      elsif L = """mod""" then return "___op_mod";
      elsif L = """rem""" then return "___op_rem";
      elsif L = """**""" then return "___op_exp";
      elsif L = """=""" then return "___op_eq";
      elsif L = """/=""" then return "___op_ne";
      elsif L = """<""" then return "___op_lt";
      elsif L = """<=""" then return "___op_le";
      elsif L = """>""" then return "___op_gt";
      elsif L = """>=""" then return "___op_ge";
      elsif L = """&""" then return "___op_cat";
      elsif L = """and""" then return "___op_and";
      elsif L = """or""" then return "___op_or";
      elsif L = """xor""" then return "___op_xor";
      elsif L = """not""" then return "___op_not";
      elsif L = """abs""" then return "___op_abs";
      end if;
      for I in L'Range loop
         C := L (I);
         if (C in 'a' .. 'z' or else C in '0' .. '9' or else C = '_') then
            Append (R, C);
         elsif C = '+' then Append (R, "___op_plus");
         elsif C = '-' then Append (R, "___op_minus");
         elsif C = '*' then Append (R, "___op_mul");
         elsif C = '/' then Append (R, "___op_div");
         elsif C = '=' then Append (R, "___op_eq");
         elsif C = '<' then Append (R, "___op_lt");
         elsif C = '>' then Append (R, "___op_gt");
         elsif C = '&' then Append (R, "___op_cat");
         elsif C /= '"' then
            Append (R, '_');
         end if;
      end loop;
      if Length (R) = 0 then
         return "anon";
      end if;
      return To_String (R);
   end Sanitize_Ada_Ident;

   function Main_Entry_Sym (Unit_Name : String) return String is
   begin
      return Cap_Pir_Sym ("@ada__" & Sanitize_Ada_Ident (Unit_Name));
   end Main_Entry_Sym;

end Ada_Sym_Util;
