-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
-- Regression [Audit-B3]: Access-before-elaboration on package body subunit.

with Text_IO; use Text_IO;

procedure Adv_Pkg_Subu_Abe is
   package SubP is
      function G return Integer;
   end SubP;

   package Caller is
      function Try_Early return Integer;
   end Caller;

   package body Caller is
      function Try_Early return Integer is
      begin
         return SubP.G;
      exception
         when Program_Error =>
            return -99;
      end Try_Early;
   end Caller;

   package Early_Eval is
      X : Integer := Caller.Try_Early;
   end Early_Eval;

   package body SubP is separate;
begin
   if Early_Eval.X = -99 and then SubP.G = 42 then
      Put_Line ("ADV_PKG_SUBU_ABE_OK");
   else
      raise Program_Error;
   end if;
end Adv_Pkg_Subu_Abe;
