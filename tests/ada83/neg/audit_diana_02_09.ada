-- A83-02-09: premature .all dereference of access-to-incomplete type (RM83 3.8.1(4)-(5))
procedure Audit_Diana_02_09 is
   type Node;
   type Node_Ptr is access Node;
   P : Node_Ptr := null;
   X : Integer := P.all'Size;
   type Node is record
      V : Integer;
   end record;
begin
   null;
end Audit_Diana_02_09;
