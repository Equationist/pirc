with Ada.Text_IO; use Ada.Text_IO;
with Reg_Base;
with Reg_Base.Pub;
with Reg_Ichild;
with Reg_Helper;
with Reg_Elab_A;
with Reg_Ibox;
with Reg_Sub_P;
with Reg_Conc_Pkg;

procedure Multi_Ch10_Main is
begin
   Reg_Base.Add_Global (5);
   Put_Line ("base_global=" & Integer'Image (Reg_Base.Get_Global));
   Put_Line ("pub_secret=" & Integer'Image (Reg_Base.Pub.Secret_Plus (7)));
   Put_Line ("pub_combined=" & Integer'Image (Reg_Base.Pub.Combined));

   Put_Line ("helper_init=" & Integer'Image (Reg_Helper (4)));
   Reg_Base.Exported_Val := 88;
   Put_Line ("helper_mut=" & Integer'Image (Reg_Helper (4)));

   Put_Line ("elab_a=" & Integer'Image (Reg_Elab_A.Get_Computed));

   Put_Line ("ibox_init=" & Integer'Image (Reg_Ibox.Get));
   Reg_Ibox.Put (99);
   Put_Line ("ibox_after=" & Integer'Image (Reg_Ibox.Get));
   Put_Line ("gchild=" & Integer'Image (Reg_Ichild.Scale_Secret (15)));

   Put_Line ("sub_div_ok=" & Integer'Image (Reg_Sub_P.Safe_Div (42, 6)));
   Put_Line ("sub_div_zero=" & Integer'Image (Reg_Sub_P.Safe_Div (42, 0)));
   Put_Line ("sub_cnt1=" & Integer'Image (Reg_Sub_P.Next_Count (10)));
   Put_Line ("sub_cnt2=" & Integer'Image (Reg_Sub_P.Next_Count (5)));

   Reg_Conc_Pkg.Run_Job (15);
   Put_Line ("conc_res=" & Integer'Image (Reg_Conc_Pkg.Result));
   Reg_Conc_Pkg.Shutdown;
end Multi_Ch10_Main;
