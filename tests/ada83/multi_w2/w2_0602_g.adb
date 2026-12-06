with Text_IO; use Text_IO;
package body W2_0602_G is
   procedure Foo (A : T) is
   begin
      Put_Line ("Called Foo(A : T)");
   end Foo;
   procedure Foo (B : Integer) is
   begin
      Put_Line ("Called Foo(B : Integer) =" & Integer'Image (B));
   end Foo;
end W2_0602_G;
