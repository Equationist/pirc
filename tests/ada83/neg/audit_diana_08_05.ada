-- A83-08-05: library-level function cannot use operator symbol designator (RM83 10.1(4) / BA1001A)
function "+" (A, B : Integer) return Integer is
begin
   return A - B;
end "+";
