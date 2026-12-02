-- Neg 48: 'Count attribute used outside protected body (RM 9.9(5))
procedure Neg_48_Count_Outside_Body is
   protected P is
      entry Wait;
   end P;
   protected body P is
      entry Wait when True is
      begin
         null;
      end Wait;
   end P;
   N : Integer;
begin
   N := P.Wait'Count;
end Neg_48_Count_Outside_Body;
