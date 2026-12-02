-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Program Library Index (UNITS.IDX), unit source caching, and
-- LRM Chapter 10 Binder (dependency checking, obsolescence, cycle detection,
-- topological elaboration order, and binder_main.pir emission).

with A95_Ids; use A95_Ids;

package A95_Lib is

   function Is_Predefined_Unit (Name_Low : String) return Boolean;

   -- Record compiled unit metadata + source path + object path into <Lib_Dir>/UNITS.IDX
   procedure Record_Unit
     (U        : Unit_Id;
      Obj_Path : String;
      Lib_Dir  : String);

   -- Look up the source file path recorded for a library unit in <Lib_Dir>/UNITS.IDX
   function Find_Recorded_Source
     (Lib_Dir   : String;
      Unit_Name : String;
      Want_Body : Boolean := False) return String;

   -- Bind program library -> emits binder_main.pir and live_objs.txt
   procedure Bind_Library
     (Lib_Dir       : String;
      Main_Unit     : String;
      Target_Triple : String;
      Pir_Out_Path  : String;
      Objs_Out_Path : String;
      Success       : out Boolean);

end A95_Lib;
