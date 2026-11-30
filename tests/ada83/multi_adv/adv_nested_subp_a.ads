-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
-- Regression [Audit-B2]: Nested subprogram subunit A -> B -> C with spec in A.

package Adv_Nested_Subp_A is
   Hit : Integer := 0;
   package B is
      procedure C;
   end B;
end Adv_Nested_Subp_A;
