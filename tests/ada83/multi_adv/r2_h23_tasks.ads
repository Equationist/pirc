package R2_H23_Tasks is
   task type Base_T is
      entry Ping (V : out Integer);
   end Base_T;
   type Der_T is new Base_T;
end R2_H23_Tasks;
