-- W9.8: OUT-parameter read bypasses in subtype slices, .all'Size, indexed 'Size, agg choices (LRM 6.2(5)).
procedure N71_P6_Out_Read_Slice_Attr_Agg is
   type Int_Ptr is access Integer;
   type Arr is array (1 .. 5) of Integer;
   procedure P1 (K : out Integer; S : in out String) is
   begin
      S (Integer range 1 .. K) := "a";
   end P1;
   procedure P2 (Ptr : out Int_Ptr; N : out Integer) is
   begin
      N := Ptr.all'Size;
   end P2;
   procedure P3 (K : out Integer; A : Arr; N : out Integer) is
   begin
      N := A (K)'Size;
   end P3;
   procedure P4 (K : out Integer; A : out Arr) is
   begin
      A := (K => 1);
   end P4;
begin
   null;
end N71_P6_Out_Read_Slice_Attr_Agg;
