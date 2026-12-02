package body Reg_Sub_P is
   package Inner is
      function Divide (A, B : Integer) return Integer;
   end Inner;

   package body Inner is separate;

   protected Cnt is
      procedure Add (D : Integer; Res : out Integer);
   private
      Val : Integer := 0;
   end Cnt;

   protected body Cnt is separate;

   function Safe_Div (A, B : Integer) return Integer is
   begin
      return Inner.Divide (A, B);
   end Safe_Div;

   function Next_Count (Step : Integer) return Integer is
      R : Integer;
   begin
      Cnt.Add (Step, R);
      return R;
   end Next_Count;
end Reg_Sub_P;
