package body R2_H23_Tasks is
   task body Base_T is
   begin
      accept Ping (V : out Integer) do
         V := 55;
      end Ping;
   end Base_T;
end R2_H23_Tasks;
