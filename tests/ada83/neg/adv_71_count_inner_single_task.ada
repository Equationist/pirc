-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
-- Negative test [Audit-B1]: LRM 9.9(5) / ACVC B99002C forbids E'Count inside
-- any nested program unit within a task body, including a nested single task.

procedure Adv_71_Count_Inner_Single_Task is
   task T is
      entry E;
   end T;
   task body T is
      task Inner;
      task body Inner is
         C : Integer;
      begin
         C := E'Count; -- ERROR: E'Count in nested single task body
      end Inner;
   begin
      accept E;
   end T;
begin
   T.E;
end Adv_71_Count_Inner_Single_Task;
