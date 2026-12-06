with Text_IO; use Text_IO;
procedure W2_1007_Null_Match is
   type Fix is delta 0.25 range -10.0 .. 10.0;
   subtype Idx is Integer range 1 .. 2;
   function Id_I (X : Integer) return Integer is begin return X; end;
   function Id_F (X : Float) return Float is begin return X; end;
   function Id_X (X : Fix) return Fix is begin return X; end;
begin
   declare
      subtype I_Null1 is Integer range Id_I (2) .. Id_I (1);
      subtype I_Null2 is Integer range Id_I (5) .. Id_I (4);
      type AI2 is array (Idx) of I_Null2;
      subtype F_Null1 is Float range Id_F (2.0) .. Id_F (1.0);
      subtype F_Null2 is Float range Id_F (5.0) .. Id_F (4.0);
      type AF2 is array (Idx) of F_Null2;
      subtype X_Null1 is Fix range Id_X (2.0) .. Id_X (1.0);
      subtype X_Null2 is Fix range Id_X (5.0) .. Id_X (4.0);
      type AX2 is array (Idx) of X_Null2;
      generic type A is array (Idx) of I_Null1; package GI is end GI;
      generic type A is array (Idx) of F_Null1; package GF is end GF;
      generic type A is array (Idx) of X_Null1; package GX is end GX;
   begin
      begin declare package P is new GI (AI2); begin Put_Line ("INT_NULL: MATCHED"); end;
      exception when Constraint_Error => Put_Line ("INT_NULL: CE"); end;
      begin declare package P is new GF (AF2); begin Put_Line ("FLT_NULL: MATCHED"); end;
      exception when Constraint_Error => Put_Line ("FLT_NULL: CE"); end;
      begin declare package P is new GX (AX2); begin Put_Line ("FIX_NULL: MATCHED"); end;
      exception when Constraint_Error => Put_Line ("FIX_NULL: CE"); end;
   end;
end W2_1007_Null_Match;
