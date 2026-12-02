with Ada.Text_IO; use Ada.Text_IO;
with Ada.Tags;    use Ada.Tags;

procedure Test_04_Tagged_OOP_Dispatch is
   package Shapes is
      type Shape is abstract tagged record
         X : Integer := 0;
         Y : Integer := 0;
      end record;

      function Area (S : Shape) return Integer is abstract;
      function Kind_Code (S : Shape) return Integer;
      function Describe (S : Shape'Class) return Integer;

      type Rect is new Shape with record
         W : Integer := 1;
         H : Integer := 1;
      end record;

      function Area (S : Rect) return Integer;
      function Kind_Code (S : Rect) return Integer;

      type Square is new Rect with null record;
      function Kind_Code (S : Square) return Integer;
   end Shapes;

   package body Shapes is
      function Kind_Code (S : Shape) return Integer is
      begin
         return 100 + S.X;
      end Kind_Code;

      function Describe (S : Shape'Class) return Integer is
      begin
         return Area (S) * 10 + Kind_Code (S);
      end Describe;

      function Area (S : Rect) return Integer is
      begin
         return S.W * S.H;
      end Area;

      function Kind_Code (S : Rect) return Integer is
      begin
         return 200 + S.X;
      end Kind_Code;

      function Kind_Code (S : Square) return Integer is
      begin
         return 300 + S.X;
      end Kind_Code;
   end Shapes;

   use Shapes;
   R : Rect := (X => 1, Y => 2, W => 4, H => 5);
   Q : Square := (R with null record);

   function Dispatch_Check (S : Shape'Class) return Integer is
   begin
      if S in Square'Class then
         return 9000 + Describe (S);
      elsif S in Rect'Class then
         return 8000 + Describe (S);
      else
         return 7000;
      end if;
   end Dispatch_Check;
begin
   Put_Line ("R_DESC=" & Integer'Image (Describe (R)));
   Put_Line ("Q_DESC=" & Integer'Image (Describe (Q)));
   Put_Line ("R_CHK="  & Integer'Image (Dispatch_Check (R)));
   Put_Line ("Q_CHK="  & Integer'Image (Dispatch_Check (Q)));

   if Shape'Class (R)'Tag /= Shape'Class (Q)'Tag and then Rect'Tag /= Square'Tag then
      Put_Line ("TAG_DIFF=TRUE");
   else
      Put_Line ("TAG_DIFF=FALSE");
   end if;
end Test_04_Tagged_OOP_Dispatch;
