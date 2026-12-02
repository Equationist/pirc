with Ada.Text_IO;                use Ada.Text_IO;
with Ada.Strings.Unbounded;      use Ada.Strings.Unbounded;
with Ada.Unchecked_Deallocation;

procedure Test_17_Ch58_Stmts_Ctrl_Renamings is
   -- 1. Unconstrained String & Base'Class function return
   function Make_Tag (N : Integer) return String is
   begin
      if N > 0 then
         return "POS_" & Integer'Image (N);
      else
         return "NONPOS";
      end if;
   end Make_Tag;

   package Shapes is
      type Base is tagged record
         Id : Integer := 0;
      end record;
      function Kind (B : Base) return Integer;

      type Circle is new Base with record
         R : Integer := 0;
      end record;
      function Kind (C : Circle) return Integer;

      function Make_Shape (Flag : Boolean) return Base'Class;
   end Shapes;

   package body Shapes is
      function Kind (B : Base) return Integer is
      begin
         return B.Id * 10 + 1;
      end Kind;

      function Kind (C : Circle) return Integer is
      begin
         return C.Id * 10 + C.R;
      end Kind;

      function Make_Shape (Flag : Boolean) return Base'Class is
      begin
         if Flag then
            return Circle'(Id => 3, R => 7);
         else
            return Base'(Id => 4);
         end if;
      end Make_Shape;
   end Shapes;

   -- 2. Renamings: array element, function call, nested capture, variant component
   type Int_Arr is array (1 .. 5) of Integer;
   Call_Count : Integer := 0;

   function Get_Val return Integer is
   begin
      Call_Count := Call_Count + 1;
      return Call_Count * 100;
   end Get_Val;

   type Var_Rec (Flag : Boolean := False) is record
      Common : Integer := 0;
      case Flag is
         when False =>
            A : Integer := 1;
         when True =>
            B : Integer := 2;
      end case;
   end record;

   -- 3. Library-level controlled type (Unbounded_String) in record/array/heap/goto
   type Holder is record
      Name : Unbounded_String;
      Tag  : Integer := 0;
   end record;
   type Ustr_Arr is array (1 .. 3) of Unbounded_String;
   type Ustr_Ptr is access Unbounded_String;
   procedure Free_Ustr is new Ada.Unchecked_Deallocation (Unbounded_String, Ustr_Ptr);

   -- 4. User-defined "=" implicitly redefining "/=" (non-limited & limited) + non-Boolean "/="
   package Eq_Tests is
      type Pair is record
         X, Y : Integer;
      end record;
      function "=" (L, R : Pair) return Boolean;

      type Lim_Box is limited record
         V : Integer;
      end record;
      function "=" (L, R : Lim_Box) return Boolean;

      type Weird is record
         V : Integer;
      end record;
      function "/=" (L, R : Weird) return Integer;
   end Eq_Tests;

   package body Eq_Tests is
      function "=" (L, R : Pair) return Boolean is
      begin
         return (L.X + L.Y) = (R.X + R.Y);
      end "=";

      function "=" (L, R : Lim_Box) return Boolean is
      begin
         return (L.V mod 10) = (R.V mod 10);
      end "=";

      function "/=" (L, R : Weird) return Integer is
      begin
         return abs (L.V - R.V);
      end "/=";
   end Eq_Tests;

   -- 5. Subprogram renaming: own param names/defaults, renaming-as-body, "+", 'Image, enum literal
   type Color is (Red, Green, Blue);

   function Add_Base (A : Integer; B : Integer) return Integer is
   begin
      return A * 10 + B;
   end Add_Base;

   function Add_Ren (V : Integer := 5; Step : Integer := 2) return Integer renames Add_Base;
   function Plus (L, R : Integer) return Integer renames "+";
   function Int_Img (V : Integer) return String renames Integer'Image;
   function G_Lit return Color renames Green;

   package Ren_Body is
      procedure Inc (X : in out Integer);
   end Ren_Body;

   package body Ren_Body is
      procedure Helper_Inc (Val : in out Integer) is
      begin
         Val := Val + 7;
      end Helper_Inc;

      procedure Inc (X : in out Integer) renames Helper_Inc;
   end Ren_Body;

   -- 7. Case statement with subtype mark choice
   subtype Small is Integer range 1 .. 5;
   subtype Mid   is Integer range 6 .. 10;

   function Classify (X : Integer) return Integer is
   begin
      case X is
         when Small =>
            return 1;
         when Mid =>
            return 2;
         when others =>
            return 3;
      end case;
   end Classify;

   -- 8 & 9. Limited private with non-limited full view, untagged record with limited component,
   --        multi-identifier deferred constants
   package Lim_Pkg is
      type Lim_Priv is limited private;
      A, B : constant Lim_Priv;

      -- Untagged record with limited component (implicitly limited without 'limited' keyword)
      type Wrapper is record
         Inner : Lim_Priv;
         Extra : Integer := 0;
      end record;

      function Value_Of (X : Lim_Priv) return Integer;
      procedure Copy_Inside (Dest : out Lim_Priv; Src : in Lim_Priv);
   private
      type Lim_Priv is new Integer;
      A : constant Lim_Priv := 111;
      B : constant Lim_Priv := 222;
   end Lim_Pkg;

   package body Lim_Pkg is
      function Value_Of (X : Lim_Priv) return Integer is
      begin
         return Integer (X);
      end Value_Of;

      procedure Copy_Inside (Dest : out Lim_Priv; Src : in Lim_Priv) is
      begin
         -- Legal inside defining package body where full view is non-limited!
         Dest := Src;
      end Copy_Inside;
   end Lim_Pkg;

   -- 11. Array assignment sliding
   type Day is (Mon, Tue, Wed, Thu, Fri, Sat, Sun);
   type Day_Arr is array (Day range <>) of Integer;

   -- Locals
   Arr   : Int_Arr := (10, 20, 30, 40, 50);
   Idx   : Integer := 2;
   C_Rec : Var_Rec (True) := (Flag => True, Common => 7, B => 88);
   H_Ptr : Ustr_Ptr := null;
   Goto_Val : Integer := 0;
   Outer_V  : Integer := 10;
   WA       : Day_Arr (Mon .. Fri) := (others => 9);
begin
   -- 1. Unconstrained String & Base'Class function return
   Put_Line ("STR_RET=" & Make_Tag (5) & "|" & Make_Tag (0));
   declare
      S1 : Shapes.Base'Class := Shapes.Make_Shape (True);
      S2 : Shapes.Base'Class := Shapes.Make_Shape (False);
   begin
      Put_Line ("CW_RET=" & Integer'Image (Shapes.Kind (S1)) & ","
                & Integer'Image (Shapes.Kind (S2)));
   end;

   -- 2. Local scalar object renaming, function-call renaming, nested capture, constrained variant renaming
   declare
      R_Elem : Integer renames Arr (Idx);
      R_Fn   : Integer renames Get_Val;
      R_Var  : Integer renames C_Rec.B;

      procedure Bump_Renamed is
      begin
         R_Elem := R_Elem + 5;
         R_Var  := R_Var + 12;
      end Bump_Renamed;
   begin
      Idx := 4; -- R_Elem must still refer to Arr (2)!
      Bump_Renamed;
      Put_Line ("REN_ELEM=" & Integer'Image (R_Elem) & ","
                & Integer'Image (Arr (2)) & "," & Integer'Image (Arr (4)));
      Put_Line ("REN_FN=" & Integer'Image (R_Fn) & ","
                & Integer'Image (R_Fn) & "," & Integer'Image (Call_Count));
      Put_Line ("REN_VAR=" & Integer'Image (R_Var) & "," & Integer'Image (C_Rec.B));
   end;

   -- 3 & 6. Controlled Unbounded_String in record/array/heap & goto unwind
   declare
      H  : Holder := (Name => To_Unbounded_String ("hello"), Tag => 1);
      UA : Ustr_Arr := (To_Unbounded_String ("one"),
                        To_Unbounded_String ("two"),
                        To_Unbounded_String ("three"));
   begin
      UA (2) := UA (1);
      H_Ptr := new Unbounded_String'(To_Unbounded_String ("heap_alive"));
      Put_Line ("USTR_REC=" & To_String (H.Name) & "," & To_String (UA (2)));
   end;
   Put_Line ("USTR_HEAP=" & To_String (H_Ptr.all));
   Free_Ustr (H_Ptr);

   declare
      Temp_S : Unbounded_String := To_Unbounded_String ("unwind_me");
   begin
      Goto_Val := Length (Temp_S);
      if Goto_Val > 0 then
         goto After_Block;
      end if;
      Goto_Val := -1;
   end;
<<After_Block>>
   Put_Line ("GOTO_UNWIND=" & Integer'Image (Goto_Val));

   -- 4. User-defined "=" & "/="
   declare
      use Eq_Tests;
      P1 : Pair := (1, 4);
      P2 : Pair := (2, 3);
      P3 : Pair := (1, 9);
      L1 : Lim_Box;
      L2 : Lim_Box;
      L3 : Lim_Box;
      W1 : Weird := (V => 10);
      W2 : Weird := (V => 25);
   begin
      L1.V := 17;
      L2.V := 27;
      L3.V := 28;
      Put_Line ("EQ_PAIR=" & Boolean'Image (P1 = P2) & "," & Boolean'Image (P1 /= P2)
                & "," & Boolean'Image (P1 /= P3));
      Put_Line ("EQ_LIM=" & Boolean'Image (L1 = L2) & "," & Boolean'Image (L1 /= L2)
                & "," & Boolean'Image (L1 /= L3));
      Put_Line ("NEQ_NONBOOL=" & Integer'Image (W1 /= W2));
   end;

   -- 5. Subprogram renamings
   declare
      N : Integer := 10;
   begin
      Ren_Body.Inc (N);
      Put_Line ("REN_DEFAULTS=" & Integer'Image (Add_Ren) & ","
                & Integer'Image (Add_Ren (Step => 9)) & ","
                & Integer'Image (Add_Ren (V => 3)));
      Put_Line ("REN_BODY=" & Integer'Image (N));
      Put_Line ("REN_OP=" & Integer'Image (Plus (14, 28)));
      Put_Line ("REN_ATTR=" & Int_Img (123));
      Put_Line ("REN_LIT=" & Color'Image (G_Lit));
   end;

   -- 7. Case with subtype mark choice
   Put_Line ("CASE_SUB=" & Integer'Image (Classify (3)) & ","
             & Integer'Image (Classify (8)) & ","
             & Integer'Image (Classify (99)));

   -- 8 & 9. Deferred constants, limited private full view, implicit limited wrapper
   declare
      W : Lim_Pkg.Wrapper;
   begin
      Lim_Pkg.Copy_Inside (W.Inner, Lim_Pkg.B);
      W.Extra := 5;
      Put_Line ("DEF_CONST=" & Integer'Image (Lim_Pkg.Value_Of (Lim_Pkg.A)) & ","
                & Integer'Image (Lim_Pkg.Value_Of (Lim_Pkg.B)) & ","
                & Integer'Image (Lim_Pkg.Value_Of (W.Inner) + W.Extra));
   end;

   -- 10. Declare-block nested subprogram modifying enclosing variable
   declare
      procedure Mutate_Outer (Delta_V : Integer) is
      begin
         Outer_V := Outer_V + Delta_V;
      end Mutate_Outer;
   begin
      Mutate_Outer (35);
   end;
   Put_Line ("DECL_NESTED=" & Integer'Image (Outer_V));

   -- 11. Array assignment sliding
   WA := (Wed .. Fri => 0, Sat .. Sun => 1);
   Put_Line ("ARR_SLIDE=" & Integer'Image (WA (Mon)) & ","
             & Integer'Image (WA (Wed)) & ","
             & Integer'Image (WA (Thu)) & ","
             & Integer'Image (WA (Fri)));
end Test_17_Ch58_Stmts_Ctrl_Renamings;
