-- W9.9: DN_SUBTYPE_ALLOCATOR for uncompleted incomplete type (LRM 3.8.1(4)).
procedure N72_P6_Subtype_Alloc_Incomplete is
   type T;
   type Acc is access T;
   X : Acc := new T;
   type T is new Integer;
begin
   null;
end N72_P6_Subtype_Alloc_Incomplete;
