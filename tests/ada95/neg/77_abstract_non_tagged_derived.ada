-- RM 3.9.3(2): Abstract type must be tagged
procedure Neg_77_Abstract_Non_Tagged_Derived is
   type D is abstract new Integer;
begin
   null;
end Neg_77_Abstract_Non_Tagged_Derived;
