-- Adversarial regression: 03_1_2_decls_objs / ADV-03-09
package S02_Def_Const_Nonconf_Mark is
   type T is private;
   subtype S is T;
   C : constant T;
private
   type T is new Integer;
   C : constant S := 1;
end S02_Def_Const_Nonconf_Mark;
-- Also silently accepted:
package S03_Def_Const_Constraint is
   type T is private;
   C : constant T;
private
   type T is new Integer;
   C : constant T range 1 .. 10 := 5;
end S03_Def_Const_Constraint;
