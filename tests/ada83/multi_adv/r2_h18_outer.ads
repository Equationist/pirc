generic
   Base : Integer;
package R2_H18_Outer is
   generic
      Delta_V : Integer;
   package Inner_G is
      procedure Raise_Outer_Exc;
      function Query_All return Integer;
   end Inner_G;
end R2_H18_Outer;
