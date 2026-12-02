-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 4 expression analysis, 2-pass overload resolution (RM 8.6),
-- syntactic ASIS node reclassification (Call vs Index vs Slice vs Conversion),
-- aggregates, attributes, dispatching calls (RM 3.9.2), and static evaluation (RM 4.9).

with A95_Ids; use A95_Ids;
with A95_Univ;

package A95_Sem.Exprs is

   -- Analyze & resolve an expression with an optional expected type (Nil = any valid type).
   -- Sets Sem_Type, Sem_Def, reclassifies ambiguous ASIS nodes, and evaluates static values.
   function Resolve_Expr
     (S          : in out Sem_Context;
      Expr       : Node_Id;
      Expected_T : Node_Id := Nil_Node_Id;
      Any_Class  : Boolean := False) return Node_Id;

   procedure Resolve_Expr
     (S          : in out Sem_Context;
      Expr       : Node_Id;
      Expected_T : Node_Id := Nil_Node_Id;
      Any_Class  : Boolean := False);

   -- Resolve a Boolean condition expression (if, while, exit when, guard, barrier)
   procedure Resolve_Condition (S : in out Sem_Context; Cond : Node_Id);

   -- Resolve a subtype mark (A, Pkg.T, T'Base, T'Class) -> returns type/subtype decl Node_Id
   function Resolve_Subtype_Mark (S : in out Sem_Context; Mark : Node_Id) return Node_Id;
   procedure Resolve_Subtype_Mark (S : in out Sem_Context; Mark : Node_Id);

   -- Resolve a subtype indication (Mark [Constraint]) -> creates/decorates subtype info
   function Resolve_Subtype_Indication (S : in out Sem_Context; Ind : Node_Id) return Node_Id;

   -- Resolve a discrete range or range constraint with optional expected discrete type
   function Resolve_Range
     (S          : in out Sem_Context;
      Rng        : Node_Id;
      Expected_T : Node_Id := Nil_Node_Id) return Node_Id;

   procedure Resolve_Range
     (S          : in out Sem_Context;
      Rng        : Node_Id;
      Expected_T : Node_Id := Nil_Node_Id);

   -- Resolve an lvalue / target name (for assignment LHS, out/in-out actuals, 'Access, renamings)
   function Resolve_Name
     (S              : in out Sem_Context;
      Name_Node      : Node_Id;
      Expected_T     : Node_Id := Nil_Node_Id;
      Require_Var    : Boolean := False;
      Allow_Subp     : Boolean := False) return Node_Id;

   procedure Resolve_Name
     (S              : in out Sem_Context;
      Name_Node      : Node_Id;
      Expected_T     : Node_Id := Nil_Node_Id;
      Require_Var    : Boolean := False;
      Allow_Subp     : Boolean := False);

   -- Resolve a procedure or entry call statement (reclassifies Procedure_Call vs Entry_Call)
   procedure Resolve_Call_Stmt (S : in out Sem_Context; Stmt : Node_Id);

   -- Evaluate a resolved expression statically if possible (RM 4.9)
   function Eval_Static
     (S    : in out Sem_Context;
      Expr : Node_Id) return A95_Univ.Static_Val;

   -- Require a static integer expression (for modular, digits, representation clauses, etc.)
   function Require_Static_Int
     (S    : in out Sem_Context;
      Expr : Node_Id;
      What : String) return A95_Univ.Big_Int;

   -- Require a static real expression (for delta, real ranges, etc.)
   function Require_Static_Real
     (S    : in out Sem_Context;
      Expr : Node_Id;
      What : String) return A95_Univ.Univ_Real;

end A95_Sem.Exprs;
