separate (Reg_Sub_P)
protected body Cnt is
   procedure Add (D : Integer; Res : out Integer) is
   begin
      Val := Val + D;
      Res := Val;
   end Add;
end Cnt;
