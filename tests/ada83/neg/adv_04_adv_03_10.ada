-- Adversarial regression: 03_1_2_decls_objs / ADV-03-10
package S01_Dup_Def_Const is
   type T is private;
   C : constant T;
   C : constant T;
private
   type T is new Integer;
   C : constant T := 1;
end S01_Dup_Def_Const;
