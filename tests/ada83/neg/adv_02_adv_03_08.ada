-- Adversarial regression: 03_1_2_decls_objs / ADV-03-08
package S04_Def_Const_Missing_Full is
   type T is private;
   C : constant T;
private
   type T is new Integer;
end S04_Def_Const_Missing_Full;
