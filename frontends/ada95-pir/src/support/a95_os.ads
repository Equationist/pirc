-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 OS / Filesystem / Process interface backed by PIR PAL (__pir_os_*).
-- Replaces Ada.Directories (Ada 2005) and GNAT.OS_Lib (GNAT-specific).

package A95_OS is

   function Exists (Path : String) return Boolean;
   procedure Create_Path (Path : String);
   function Full_Name (Path : String) return String;
   function Containing_Directory (Path : String) return String;
   function Locate_Exec_On_Path (Cmd : String) return String;

   -- Spawn a child process with 5 arguments (used for generic body recompilation)
   function Spawn_5
     (Prog : String;
      Arg1 : String;
      Arg2 : String;
      Arg3 : String;
      Arg4 : String;
      Arg5 : String) return Integer;

end A95_OS;
