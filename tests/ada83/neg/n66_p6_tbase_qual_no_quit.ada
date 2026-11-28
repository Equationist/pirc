-- W9.3: T'Base as qualified expression type mark must emit error, not QUIT.
procedure N66_P6_TBase_Qual_No_Quit is
   X : Integer := Integer'Base'(1);
begin
   null;
end N66_P6_TBase_Qual_No_Quit;
