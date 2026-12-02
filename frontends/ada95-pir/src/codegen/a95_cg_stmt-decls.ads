-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Declaration emission: objects, types, subtypes, tagged vtables,
-- packages, renamings, exceptions, and instantiated generics.

package A95_CG_Stmt.Decls is

   procedure Pre_Register_Decls
     (Ctx        : in out Context;
      Items      : List_Slice;
      Parent_Sub : Node_Id;
      Export_All : Boolean);

   procedure Emit_Decl_List
     (Ctx        : in out Context;
      Items      : List_Slice;
      Is_Global  : Boolean;
      Export_All : Boolean);

   procedure Emit_Decl_Item
     (Ctx        : in out Context;
      Decl       : Node_Id;
      Is_Global  : Boolean;
      Export_All : Boolean);

end A95_CG_Stmt.Decls;
