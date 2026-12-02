package Reg_Conc_Pkg is
   protected Store is
      procedure Set (V : Integer);
      function Get return Integer;
   private
      Val : Integer := 0;
   end Store;

   task Worker is
      entry Compute (X : Integer);
      entry Done;
   end Worker;

   procedure Run_Job (X : Integer);
   procedure Shutdown;
   function Result return Integer;
end Reg_Conc_Pkg;
