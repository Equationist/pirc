-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Annex K attribute reference code generation ('First, 'Last, 'Length,
-- 'Pos, 'Val, 'Image, 'Value, 'Width, 'Pred, 'Succ, 'Min, 'Max, 'Mod, 'Tag,
-- 'Access, 'Unchecked_Access, 'Address, 'Size, 'Alignment, 'Bit_Position,
-- 'Rounding, 'Floor, 'Ceiling, 'Truncation, 'Remainder, 'Callable, 'Terminated,
-- 'Count, 'Identity, 'Read, 'Write, 'Input, 'Output, etc.).

package A95_CG_Expr.Attrs is

   function Emit_Attribute (Ctx : in out Context; Node : Node_Id; Target_Type : Node_Id := Nil_Node_Id) return Expr_Val;

   -- Emit attribute call statement (e.g. T'Write(S, X); T'Read(S, X);)
   procedure Emit_Attribute_Call_Stmt (Ctx : in out Context; Attr_Node : Node_Id; Args : List_Slice);

   -- Emit/lookup global C-string image table for enumeration type Enum_T
   function Ensure_Enum_Image_Table
     (Ctx     : in out Context;
      Enum_T  : Node_Id;
      Out_Cnt : out Natural) return String;

   -- Emit deferred @AdaTagRec class-wide stream thunks (slots 8..11)
   procedure Emit_Pending_Stream_Thunks (Ctx : in out Context);

end A95_CG_Expr.Attrs;
