-- ISO/IEC 8652:1995 13.11
with Ada.Finalization;
with System.Storage_Elements;

package System.Storage_Pools is
   pragma Preelaborate (System.Storage_Pools);

   type Root_Storage_Pool is abstract new Ada.Finalization.Limited_Controlled with private;

   procedure Allocate
     (Pool                     : in out Root_Storage_Pool;
      Storage_Address          : out Address;
      Size_In_Storage_Elements : in System.Storage_Elements.Storage_Count;
      Alignment                : in System.Storage_Elements.Storage_Count) is abstract;

   procedure Deallocate
     (Pool                     : in out Root_Storage_Pool;
      Storage_Address          : in Address;
      Size_In_Storage_Elements : in System.Storage_Elements.Storage_Count;
      Alignment                : in System.Storage_Elements.Storage_Count) is abstract;

   function Storage_Size
     (Pool : Root_Storage_Pool) return System.Storage_Elements.Storage_Count is abstract;

private
   type Root_Storage_Pool is abstract new Ada.Finalization.Limited_Controlled with null record;
end System.Storage_Pools;
