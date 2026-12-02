-- RM 3.9.2(8): dispatching call cannot mix statically and dynamically tagged operands
procedure Neg_21_Mixed_Dispatch is
   package P is
      type T is tagged record
         V : Integer := 0;
      end record;
      function Combine (A, B : T) return Integer;
   end P;
   package body P is
      function Combine (A, B : T) return Integer is
      begin
         return A.V + B.V;
      end Combine;
   end P;
   procedure Check (CW : P.T'Class) is
      St : P.T := (V => 1);
      R  : Integer;
   begin
      R := P.Combine (CW, St);
   end Check;
begin
   null;
end Neg_21_Mixed_Dispatch;
