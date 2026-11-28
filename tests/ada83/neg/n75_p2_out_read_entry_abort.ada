-- Negative test (LRM 6.2(5)): reading OUT parameter in abort / entry call prefix
procedure N75_P2_Out_Read_Entry_Abort is
   task type Worker is
      entry Ping;
   end Worker;

   task body Worker is
   begin
      accept Ping;
   end Worker;

   type Worker_Ptr is access Worker;

   procedure Bad (W : out Worker_Ptr) is
   begin
      abort W.all;
   end Bad;
begin
   null;
end N75_P2_Out_Read_Entry_Abort;
