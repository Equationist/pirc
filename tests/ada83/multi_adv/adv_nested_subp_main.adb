-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Adv_Nested_Subp_A;
with Text_IO; use Text_IO;

procedure Adv_Nested_Subp_Main is
begin
   Adv_Nested_Subp_A.B.C;
   if Adv_Nested_Subp_A.Hit = 42 then
      Put_Line ("ADV_NESTED_SUBP_OK");
   else
      raise Program_Error;
   end if;
end Adv_Nested_Subp_Main;
