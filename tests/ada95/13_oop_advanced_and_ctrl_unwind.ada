with Ada.Text_IO; use Ada.Text_IO;
with Ada.Tags;    use Ada.Tags;

procedure Test_13_OOP_Advanced is
   package Hierarchy is
      type Animal is abstract tagged record
         Age : Integer := 0;
      end record;
      function Legs (A : Animal) return Integer is abstract;
      function Score (A : Animal) return Integer;

      type Dog is new Animal with record
         Good : Integer := 1;
      end record;
      function Legs (A : Dog) return Integer;

      type Bird is new Animal with record
         Wings : Integer := 2;
      end record;
      function Legs (A : Bird) return Integer;

      function Describe (A : Animal'Class) return Integer;
   end Hierarchy;

   package body Hierarchy is
      function Score (A : Animal) return Integer is
      begin
         return A.Age * 10 + Legs (Animal'Class (A)); -- redispatching!
      end Score;

      function Legs (A : Dog) return Integer is
      begin
         return 4 + A.Good * 0;
      end Legs;

      function Legs (A : Bird) return Integer is
      begin
         return A.Wings;
      end Legs;

      function Describe (A : Animal'Class) return Integer is
      begin
         return Score (A);
      end Describe;
   end Hierarchy;

   use Hierarchy;
   type Animal_Ptr is access all Animal'Class;

   D : Animal_Ptr := new Dog'(Age => 3, Good => 1);
   B : Animal_Ptr := new Bird'(Age => 5, Wings => 2);
begin
   Put_Line ("REDISPATCH_D=" & Integer'Image (Describe (D.all)));
   Put_Line ("REDISPATCH_B=" & Integer'Image (Describe (B.all)));

   if D.all in Dog then
      Put_Line ("IN_DOG=TRUE");
   end if;
   if D.all in Animal'Class and then not (D.all in Bird) then
      Put_Line ("IN_CLASS=TRUE");
   end if;
   if D.all'Tag = Dog'Tag then
      Put_Line ("TAG_EQ=TRUE");
   end if;

   -- Narrowing conversion with wrong tag must raise Constraint_Error (RM 4.6)
   begin
      declare
         Bad : Bird := Bird (D.all);
      begin
         Put_Line ("BAD=" & Integer'Image (Bad.Wings));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("TAG_CHK=OK");
   end;
end Test_13_OOP_Advanced;
