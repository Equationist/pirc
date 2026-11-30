-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

separate (Adv_Pkg_Subu_Abe)
package body SubP is
   V : Integer := 42;
   function G return Integer is
   begin
      return V;
   end G;
end SubP;
