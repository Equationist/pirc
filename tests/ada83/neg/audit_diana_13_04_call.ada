-- A83-13-04: non-object function-call component prefixes for 'Size/'Address/'First_Bit (RM83 3.2(1), 13.7.2)
with System;
procedure Audit_Diana_13_04_Call is
   type Rec is record
      A : Integer := 0;
   end record;
   type Arr is array (1 .. 3) of Integer;
   Ad : System.Address;
   N  : Integer;
   function FR return Rec is begin return (A => 1); end FR;
   function FA return Arr is begin return (1, 2, 3); end FA;
begin
   Ad := FR.A'Address;
   Ad := FA (1)'Address;
   N  := FR.A'Size;
   N  := FR.A'First_Bit;
end Audit_Diana_13_04_Call;
