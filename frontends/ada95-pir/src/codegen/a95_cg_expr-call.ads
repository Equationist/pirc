-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Subprogram calls: direct, nested static-link, dispatching (tagged vtable),
-- indirect (access-to-subprogram), protected subprogram/entry calls,
-- task entry calls, C-ABI Import/Export, and predefined RTL intrinsics.

package A95_CG_Expr.Call is

   function Emit_Subp_Call
     (Ctx       : in out Context;
      Call_Node : Node_Id;
      Is_Func   : Boolean) return Expr_Val;

   -- Generate or retrieve a uniform fat-pointer wrapper thunk for P'Access
   function Ensure_Subp_Thunk (Ctx : in out Context; Subp_Decl : Node_Id) return String;

end A95_CG_Expr.Call;
