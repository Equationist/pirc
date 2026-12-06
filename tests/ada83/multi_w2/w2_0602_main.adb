with W2_0602_I;
procedure W2_0602_Main is
   procedure Sub is separate;
begin
   W2_0602_I.Foo (A => 10);
   W2_0602_I.Foo (B => 20);
   Sub;
end W2_0602_Main;
