-- Adversarial regression: 08_6_standard_pkg / 08_6_semphase_ice_invalid_std_attr
procedure Leg_Flt_Succ is
   F : Float := Float'Succ (1.0);
begin
   null;
end Leg_Flt_Succ;

-- Also crashes with '*** ABORTING *** Bad parameter for GET_BASE_TYPE':
procedure Leg_Int_Min is
   I : Integer := Integer'Min (1, 2);
begin
   null;
end Leg_Int_Min;
