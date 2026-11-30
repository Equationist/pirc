-- Adversarial regression: 03_3_4_types_derived / ADV-3.4-05
package P09b1_Pkg is
   type T is new Integer;
   package Inner is
      type D is new T;
   end Inner;
end P09b1_Pkg;
