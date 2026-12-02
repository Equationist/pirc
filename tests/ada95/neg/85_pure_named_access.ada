-- RM 10.2.1(15): Named access-to-object type not allowed in pragma Pure package
package Neg_85_Pure_Named_Access is
   pragma Pure;
   type Int_Ptr is access Integer;
end Neg_85_Pure_Named_Access;
