-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Direct regression test for frontends/ada95-pir/src/support/ (A95_Containers & A95_OS),
-- compiled directly with ada95-pir across target architectures and optimization levels.

with Ada.Command_Line;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Ada.Text_IO;
with A95_Containers; use A95_Containers;
with A95_Containers.Vectors;
with A95_Containers.Hashed_Maps;
with A95_Containers.Hashed_Sets;
with A95_Containers.String_Maps;
with A95_OS;
with Interfaces; use Interfaces;

procedure Support_Lib_Test is
   use Ada.Text_IO;

   Failed : Natural := 0;

   procedure Check (Cond : Boolean; Label : String) is
   begin
      if not Cond then
         Put_Line (Standard_Error, "FAIL: " & Label);
         Failed := Failed + 1;
      end if;
   end Check;

   function Hash_Int (K : Integer) return Hash_Type is
      U : constant Unsigned_32 := Unsigned_32 (K mod 2**30 + 2**30);
   begin
      return Hash_Type (U) * 16#9E37_79B1#;
   end Hash_Int;

   package Pos_Vecs is new A95_Containers.Vectors (Positive, Integer);
   package Nat_Vecs is new A95_Containers.Vectors (Natural, Integer);

   package Int_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Integer,
      Element_Type    => Integer,
      Hash            => Hash_Int,
      Equivalent_Keys => "=");

   package Int_Sets is new A95_Containers.Hashed_Sets
     (Element_Type        => Integer,
      Hash                => Hash_Int,
      Equivalent_Elements => "=");

   package Str_Int_Maps is new A95_Containers.String_Maps
     (Element_Type => Integer);

   procedure Test_Vectors is
      V  : Pos_Vecs.Vector;
      V1 : Pos_Vecs.Vector;
      V2 : Pos_Vecs.Vector;
      V3 : Pos_Vecs.Vector;
      V4 : Pos_Vecs.Vector;
      NV : Nat_Vecs.Vector;
      Raised : Boolean;
      Ign    : Integer;
      pragma Unreferenced (Ign);
   begin
      -- Empty edge cases (Positive index)
      Check (Pos_Vecs.Is_Empty (V), "pos_vec empty");
      Check (Pos_Vecs.Length (V) = 0, "pos_vec len 0");
      Check (Pos_Vecs.First_Index (V) = 1, "pos_vec first_index");
      Check (Pos_Vecs.Last_Index (V) = 0, "pos_vec last_index empty");
      Check (not Pos_Vecs.Contains (V, 42), "pos_vec contains empty");
      Pos_Vecs.Delete_Last (V);
      Pos_Vecs.Reserve_Capacity (V, 0);
      Check (Pos_Vecs.Is_Empty (V), "pos_vec still empty after delete_last/reserve 0");

      Raised := False;
      begin
         Ign := Pos_Vecs.First_Element (V);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "pos_vec first_element empty raises");

      Raised := False;
      begin
         Ign := Pos_Vecs.Last_Element (V);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "pos_vec last_element empty raises");

      Raised := False;
      begin
         Ign := Pos_Vecs.Element (V, 1);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "pos_vec element empty raises");

      Raised := False;
      begin
         Pos_Vecs.Delete (V, 1);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "pos_vec delete empty raises");

      Raised := False;
      begin
         Pos_Vecs.Replace_Element (V, 1, 7);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "pos_vec replace empty raises");

      -- Reserve_Capacity shrink after Delete_Last (previously raised Constraint_Error!)
      for I in 1 .. 12 loop
         Pos_Vecs.Append (V, I * 10);
      end loop;
      Pos_Vecs.Delete_Last (V);
      Pos_Vecs.Delete_Last (V);
      Check (Pos_Vecs.Length (V) = 10, "pos_vec len after 2 delete_last");
      Pos_Vecs.Reserve_Capacity (V, 3);
      Check (Pos_Vecs.Length (V) = 10, "pos_vec len after reserve(3)");
      Check (Pos_Vecs.Element (V, 1) = 10 and then Pos_Vecs.Element (V, 10) = 100,
             "pos_vec elements intact after reserve(3)");
      Pos_Vecs.Delete_Last (V);
      Pos_Vecs.Reserve_Capacity (V, 0);
      Check (Pos_Vecs.Length (V) = 9 and then Pos_Vecs.Element (V, 9) = 90,
             "pos_vec elements intact after reserve(0) with stale Used");

      -- Delete down to 0 then Reserve_Capacity (0)
      Pos_Vecs.Clear (V);
      Pos_Vecs.Append (V, 123);
      Pos_Vecs.Delete_Last (V);
      Pos_Vecs.Reserve_Capacity (V, 0);
      Check (Pos_Vecs.Is_Empty (V), "pos_vec empty after delete_last to 0 + reserve(0)");

      -- COW safety: Delete_Last then Replace_Element on shallow copy
      Pos_Vecs.Clear (V1);
      Pos_Vecs.Append (V1, 10);
      Pos_Vecs.Append (V1, 20);
      Pos_Vecs.Append (V1, 30);
      Pos_Vecs.Append (V1, 40);
      V2 := V1;
      Pos_Vecs.Delete_Last (V2);
      Pos_Vecs.Replace_Element (V2, 1, 999);
      Check (Pos_Vecs.Element (V1, 1) = 10 and then Pos_Vecs.Length (V1) = 4,
             "cow replace_element preserves V1");
      Check (Pos_Vecs.Element (V2, 1) = 999 and then Pos_Vecs.Length (V2) = 3,
             "cow replace_element mutates V2");

      -- COW safety: Delete_Last then Delete on shallow copy
      V3 := V1;
      Pos_Vecs.Delete_Last (V3);
      Pos_Vecs.Delete (V3, 1);
      Check (Pos_Vecs.Element (V1, 1) = 10 and then Pos_Vecs.Element (V1, 2) = 20
             and then Pos_Vecs.Length (V1) = 4,
             "cow delete preserves V1");
      Check (Pos_Vecs.Length (V3) = 2
             and then Pos_Vecs.Element (V3, 1) = 20
             and then Pos_Vecs.Element (V3, 2) = 30,
             "cow delete mutates V3");

      -- COW safety: Delete keeps Used monotonic so subsequent Append/Replace on shallow copy reallocates
      Pos_Vecs.Clear (V1);
      Pos_Vecs.Append (V1, 1);
      Pos_Vecs.Append (V1, 2);
      Pos_Vecs.Append (V1, 3);
      Pos_Vecs.Delete (V1, 2); -- V1 = [1, 3], Used remains 3
      V2 := V1;
      Pos_Vecs.Append (V2, 77);
      Check (Pos_Vecs.Length (V1) = 2
             and then Pos_Vecs.Element (V1, 1) = 1
             and then Pos_Vecs.Element (V1, 2) = 3,
             "cow delete+append preserves V1");
      Check (Pos_Vecs.Length (V2) = 3 and then Pos_Vecs.Element (V2, 3) = 77,
             "cow delete+append updates V2");
      V3 := V1;
      Pos_Vecs.Replace_Element (V3, 1, 555);
      Check (Pos_Vecs.Element (V1, 1) = 1 and then Pos_Vecs.Element (V3, 1) = 555,
             "cow delete+replace preserves V1");

      -- Contains, Append_Unique, Insert, Copy_Vector
      Pos_Vecs.Clear (V);
      Pos_Vecs.Append_Unique (V, 5);
      Pos_Vecs.Append_Unique (V, 10);
      Pos_Vecs.Append_Unique (V, 5);
      Pos_Vecs.Append_Unique (V, 15);
      Pos_Vecs.Append_Unique (V, 10);
      Check (Pos_Vecs.Length (V) = 3, "append_unique length");
      Check (Pos_Vecs.Contains (V, 5) and then Pos_Vecs.Contains (V, 15)
             and then not Pos_Vecs.Contains (V, 99),
             "contains");

      Pos_Vecs.Insert (V, Before => 1, Item => 1);   -- [1, 5, 10, 15]
      Pos_Vecs.Insert (V, Before => 3, Item => 7);   -- [1, 5, 7, 10, 15]
      Pos_Vecs.Insert (V, Before => 6, Item => 20);  -- [1, 5, 7, 10, 15, 20]
      Check (Pos_Vecs.Length (V) = 6
             and then Pos_Vecs.Element (V, 1) = 1
             and then Pos_Vecs.Element (V, 3) = 7
             and then Pos_Vecs.Element (V, 6) = 20,
             "insert begin/mid/end");

      Raised := False;
      begin
         Pos_Vecs.Insert (V, Before => 8, Item => 99);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "insert past end raises");

      Pos_Vecs.Copy_Vector (V4, V);
      Pos_Vecs.Replace_Element (V4, 1, 888);
      Check (Pos_Vecs.Element (V, 1) = 1 and then Pos_Vecs.Element (V4, 1) = 888,
             "copy_vector isolation");
      Pos_Vecs.Copy_Vector (V, V);
      Check (Pos_Vecs.Length (V) = 6 and then Pos_Vecs.Element (V, 1) = 1,
             "copy_vector self-copy");

      -- Natural (0-based) index vector
      Check (Nat_Vecs.First_Index (NV) = 0, "nat_vec first_index");
      Check (Nat_Vecs.Last_Index (NV) = -1, "nat_vec last_index empty");
      Nat_Vecs.Insert (NV, Before => 0, Item => 20);
      Nat_Vecs.Insert (NV, Before => 0, Item => 10);
      Nat_Vecs.Insert (NV, Before => 2, Item => 30);
      Nat_Vecs.Append_Unique (NV, 20);
      Nat_Vecs.Append_Unique (NV, 40);
      Check (Nat_Vecs.Length (NV) = 4
             and then Nat_Vecs.Last_Index (NV) = 3
             and then Nat_Vecs.Element (NV, 0) = 10
             and then Nat_Vecs.Element (NV, 3) = 40
             and then Nat_Vecs.Contains (NV, 30),
             "nat_vec 0-based ops");
      Nat_Vecs.Delete (NV, 0);
      Check (Nat_Vecs.Length (NV) = 3 and then Nat_Vecs.Element (NV, 0) = 20,
             "nat_vec delete 0");
   end Test_Vectors;

   procedure Test_Hashed_Maps is
      M      : Int_Maps.Map;
      M2     : Int_Maps.Map;
      C      : Int_Maps.Cursor;
      Raised : Boolean;
      Ign    : Integer;
      Count  : Natural := 0;
      Sum_V  : Integer := 0;
      pragma Unreferenced (Ign);
   begin
      -- Empty operations
      Check (Int_Maps.Is_Empty (M), "hmap empty");
      Check (Int_Maps.Length (M) = 0, "hmap len 0");
      Check (not Int_Maps.Contains (M, 1), "hmap contains empty");
      Check (not Int_Maps.Has_Element (Int_Maps.Find (M, 1)), "hmap find empty");
      Check (not Int_Maps.Has_Element (Int_Maps.First (M)), "hmap first empty");
      Int_Maps.Exclude (M, 1);

      Raised := False;
      begin
         Ign := Int_Maps.Element (M, 1);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "hmap element missing raises");

      Raised := False;
      begin
         Int_Maps.Delete (M, 1);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "hmap delete missing raises");

      Raised := False;
      begin
         Int_Maps.Replace (M, 1, 99);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "hmap replace missing raises");

      -- 150 insertions forcing multiple Grow rehashes (32 -> 64 -> 128 -> 256)
      for I in 1 .. 150 loop
         Int_Maps.Insert (M, I, I * 7);
      end loop;
      Check (Int_Maps.Length (M) = 150, "hmap len 150");

      Raised := False;
      begin
         Int_Maps.Insert (M, 42, 0);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "hmap duplicate insert raises");

      -- Verify all entries and iteration
      for I in 1 .. 150 loop
         Check (Int_Maps.Contains (M, I) and then Int_Maps.Element (M, I) = I * 7,
                "hmap lookup after grow");
      end loop;
      C := Int_Maps.First (M);
      while Int_Maps.Has_Element (C) loop
         Count := Count + 1;
         Sum_V := Sum_V + Int_Maps.Element (C);
         Int_Maps.Next (C);
      end loop;
      Check (Count = 150 and then Sum_V = (150 * 151 / 2) * 7, "hmap iteration sum");

      -- Copy_Map isolation & self-copy
      Int_Maps.Copy_Map (M2, M);
      Int_Maps.Replace (M2, 1, 9999);
      Int_Maps.Delete (M2, 2);
      Int_Maps.Include (M2, 500, 1234);
      Check (Int_Maps.Element (M, 1) = 7
             and then Int_Maps.Contains (M, 2)
             and then not Int_Maps.Contains (M, 500)
             and then Int_Maps.Length (M) = 150,
             "hmap copy isolation");
      Check (Int_Maps.Element (M2, 1) = 9999
             and then not Int_Maps.Contains (M2, 2)
             and then Int_Maps.Element (M2, 500) = 1234
             and then Int_Maps.Length (M2) = 150,
             "hmap copy mutated");

      Int_Maps.Copy_Map (M, M);
      Check (Int_Maps.Length (M) = 150 and then Int_Maps.Element (M, 100) = 700,
             "hmap self-copy");
   end Test_Hashed_Maps;

   procedure Test_Hashed_Sets is
      S      : Int_Sets.Set;
      S2     : Int_Sets.Set;
      C      : Int_Sets.Cursor;
      Raised : Boolean;
      Count  : Natural := 0;
   begin
      Check (Int_Sets.Is_Empty (S), "hset empty");
      Check (not Int_Sets.Contains (S, 10), "hset contains empty");
      Int_Sets.Exclude (S, 10);

      Raised := False;
      begin
         Int_Sets.Delete (S, 10);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "hset delete missing raises");

      for I in 1 .. 150 loop
         Int_Sets.Insert (S, I);
      end loop;
      Check (Int_Sets.Length (S) = 150, "hset len 150");

      Raised := False;
      begin
         Int_Sets.Insert (S, 75);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "hset duplicate insert raises");

      C := Int_Sets.First (S);
      while Int_Sets.Has_Element (C) loop
         Count := Count + 1;
         Int_Sets.Next (C);
      end loop;
      Check (Count = 150, "hset iterate 150");

      Int_Sets.Copy_Set (S2, S);
      Int_Sets.Delete (S2, 1);
      Int_Sets.Include (S2, 999);
      Check (Int_Sets.Contains (S, 1) and then not Int_Sets.Contains (S, 999),
             "hset copy isolation");
      Int_Sets.Copy_Set (S, S);
      Check (Int_Sets.Length (S) = 150 and then Int_Sets.Contains (S, 150),
             "hset self-copy");
   end Test_Hashed_Sets;

   procedure Test_String_Maps is
      SM     : Str_Int_Maps.Map;
      SM2    : Str_Int_Maps.Map;
      Raised : Boolean;
   begin
      Check (Str_Int_Maps.Is_Empty (SM), "smap empty");
      for I in 1 .. 120 loop
         declare
            K : constant String := "key_" & Integer'Image (I);
         begin
            Str_Int_Maps.Insert (SM, K, I * 3);
         end;
      end loop;
      Check (Str_Int_Maps.Length (SM) = 120, "smap len 120");
      Check (Str_Int_Maps.Element (SM, "key_" & Integer'Image (120)) = 360, "smap lookup 120");

      Raised := False;
      begin
         Str_Int_Maps.Insert (SM, "key_" & Integer'Image (1), 0);
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "smap duplicate insert raises");

      Raised := False;
      begin
         Str_Int_Maps.Delete (SM, "no_such_key");
      exception
         when Constraint_Error => Raised := True;
      end;
      Check (Raised, "smap delete missing raises");

      Str_Int_Maps.Copy_Map (SM2, SM);
      Str_Int_Maps.Delete (SM2, "key_" & Integer'Image (1));
      Str_Int_Maps.Include (SM2, "extra", 42);
      Check (Str_Int_Maps.Contains (SM, "key_" & Integer'Image (1))
             and then not Str_Int_Maps.Contains (SM, "extra"),
             "smap copy isolation");
      Str_Int_Maps.Copy_Map (SM, SM);
      Check (Str_Int_Maps.Length (SM) = 120, "smap self-copy");
   end Test_String_Maps;

   procedure Test_OS is
      Cwd   : constant String := A95_OS.Full_Name ("");
      SlBuf : constant String := "XXXXa//bYYYY";
      Sl2   : constant String := "XXXX/fooYYYY";
      Sl3   : constant String := "XXXX/a/./b/../cYYYY";
      Sh    : constant String := A95_OS.Locate_Exec_On_Path ("sh");
      Rel_Up : Unbounded_String;
   begin
      -- Full_Name normalization
      Check (A95_OS.Full_Name ("/a/./b") = "/a/b", "full_name /a/./b");
      Check (A95_OS.Full_Name ("/a/b/.") = "/a/b", "full_name /a/b/.");
      Check (A95_OS.Full_Name ("/a//b///c") = "/a/b/c", "full_name //");
      Check (A95_OS.Full_Name ("/a/b/../c") = "/a/c", "full_name /..");
      Check (A95_OS.Full_Name ("/") = "/", "full_name /");
      Check (A95_OS.Full_Name ("///") = "/", "full_name ///");
      Check (A95_OS.Full_Name ("/a/../../..") = "/", "full_name clamp root");
      Check (A95_OS.Full_Name (".") = Cwd, "full_name dot equals cwd");
      Check (A95_OS.Full_Name ("./") = Cwd, "full_name ./ equals cwd");
      Check (A95_OS.Full_Name (Sl3 (5 .. 15)) = "/a/c", "full_name non-1-based slice");
      if Cwd = "/" then
         Check (A95_OS.Full_Name ("./a/./b/../c") = "/a/c", "full_name rel from root");
      else
         Check (A95_OS.Full_Name ("./a/./b/../c") = Cwd & "/a/c", "full_name rel");
      end if;

      -- Containing_Directory edge cases & non-1-based slices
      Check (A95_OS.Containing_Directory ("") = ".", "cdir empty");
      Check (A95_OS.Containing_Directory ("/") = "/", "cdir /");
      Check (A95_OS.Containing_Directory ("///") = "/", "cdir ///");
      Check (A95_OS.Containing_Directory ("foo") = ".", "cdir foo");
      Check (A95_OS.Containing_Directory ("foo/") = ".", "cdir foo/");
      Check (A95_OS.Containing_Directory ("/foo") = "/", "cdir /foo");
      Check (A95_OS.Containing_Directory ("/foo/") = "/", "cdir /foo/");
      Check (A95_OS.Containing_Directory ("a//b") = "a", "cdir a//b");
      Check (A95_OS.Containing_Directory ("a///b///") = "a", "cdir a///b///");
      Check (A95_OS.Containing_Directory ("/a/b/c") = "/a/b", "cdir /a/b/c");
      Check (A95_OS.Containing_Directory (SlBuf (5 .. 8)) = "a", "cdir slice a//b");
      Check (A95_OS.Containing_Directory (Sl2 (5 .. 8)) = "/", "cdir slice /foo");

      -- Locate_Exec_On_Path
      Check (A95_OS.Locate_Exec_On_Path ("/bin/sh") = "/bin/sh", "locate /bin/sh");
      Check (A95_OS.Locate_Exec_On_Path ("/nonexistent_ada95_dir/sh") = "", "locate bad abs");
      Check (A95_OS.Locate_Exec_On_Path ("") = "", "locate empty");
      Check (A95_OS.Locate_Exec_On_Path ("__no_such_ada95_exec_xyz__") = "", "locate nonexistent");
      Check (Sh'Length >= 3 and then A95_OS.Exists (Sh), "locate sh on PATH");
      Check (A95_OS.Locate_Exec_On_Path ("./__no_such_rel_exec_xyz__") = "", "locate bad rel");
      -- Build a relative path with '/' pointing to /bin/sh via ../ chains
      for I in Cwd'Range loop
         if Cwd (I) = '/' then
            Append (Rel_Up, "../");
         end if;
      end loop;
      Append (Rel_Up, "bin/sh");
      Check (A95_OS.Locate_Exec_On_Path (To_String (Rel_Up)) = To_String (Rel_Up),
             "locate relative path with slash");

      -- Create_Path & Exists
      declare
         Dir : constant String := "/tmp/a95_support_lib_test_dir/nested";
      begin
         A95_OS.Create_Path (Dir);
         Check (A95_OS.Exists (Dir), "create_path exists");
         Check (A95_OS.Locate_Exec_On_Path (Dir) = "", "locate ignores directory");
         Check (not A95_OS.Exists ("/tmp/__a95_definitely_nonexistent_path__"), "exists false");
      end;
   end Test_OS;

begin
   Test_Vectors;
   Test_Hashed_Maps;
   Test_Hashed_Sets;
   Test_String_Maps;
   Test_OS;

   if Failed > 0 then
      Put_Line (Standard_Error, "Support_Lib_Test FAILED:" & Natural'Image (Failed) & " check(s)");
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
   else
      Put_Line ("Support_Lib_Test: ALL PASS");
   end if;
end Support_Lib_Test;
