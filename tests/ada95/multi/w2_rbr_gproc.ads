-- Library-level generic subprogram whose instantiation evaluates formal in object at elab time
generic
   Bias : in Integer;
function W2_Rbr_Gproc (X : Integer) return Integer;
