with Ada.Text_IO; use Ada.Text_IO;
with System;      use type System.Address;
with W2_Rbr_Root;
with W2_Rbr_Ext;
with W2_Rbr_Inst;

procedure Multi_W2_CW_Rbr_Main is
   procedure Check (Cond : Boolean; Label : String) is
   begin
      if Cond then
         Put_Line (Label & "=OK");
      else
         Put_Line (Label & "=FAIL");
      end if;
   end Check;
begin
   -- 1. Cross-unit Root'Class'Output / 'Input dispatching to Ext compiled in separate unit
   declare
      E : W2_Rbr_Ext.Ext;
      R : Integer;
   begin
      E.Id    := 10;
      E.Extra := 20;
      E.C.K   := 5;
      R := W2_Rbr_Root.Class_Stream_Roundtrip (E);
      Check (R = 35
             and then W2_Rbr_Ext.Ext_Stream_W_Hits = 1
             and then W2_Rbr_Ext.Ext_Stream_R_Hits = 1,
             "XUNIT_CW_STREAM");
   end;

   -- 2. Cross-unit controlled extension of non-controlled Root: Adjust & Finalize via Root'Class
   declare
      Adj_Before : constant Integer := W2_Rbr_Root.Ext_Adj_Hits;
      Fin_Before : constant Integer := W2_Rbr_Root.Ext_Fin_Hits;
      E          : W2_Rbr_Ext.Ext;
   begin
      E.Id    := 1;
      E.Extra := 2;
      E.C.K   := 3;
      W2_Rbr_Root.Copy_Class_Object (E);
      Check (W2_Rbr_Root.Ext_Adj_Hits > Adj_Before
             and then W2_Rbr_Root.Ext_Fin_Hits > Fin_Before,
             "XUNIT_CW_CTRL");
   end;

   -- 3. Default T'Output / T'Input invoking user T'Write / T'Read
   declare
      V : constant Integer := W2_Rbr_Root.Test_Default_Output_Calls_Write (55);
   begin
      Check (V = 55
             and then W2_Rbr_Root.Custom_Write_Hits = 1
             and then W2_Rbr_Root.Custom_Read_Hits = 1,
             "DEF_OUT_CALLS_WRITE");
   end;

   -- 4. Return-by-reference identity (RM 6.5(11-20)): limited record, tagged limited, protected
   declare
      R_Lim  : W2_Rbr_Root.Lim_Rec  renames W2_Rbr_Root.Get_Global_Lim;
      R_TLim : W2_Rbr_Root.Tag_Lim  renames W2_Rbr_Root.Get_Global_TLim;
      R_Prot : W2_Rbr_Root.Prot_Box renames W2_Rbr_Root.Get_Global_Prot;
      Got_PE : Boolean := False;
   begin
      Check (R_Lim'Address = W2_Rbr_Root.Global_Lim'Address
             and then R_Lim.Tag_Num = 42,
             "RBR_LIM_REC_ID");
      Check (R_TLim'Address = W2_Rbr_Root.Global_TLim'Address
             and then R_TLim.Val = 99,
             "RBR_TAG_LIM_ID");
      Check (R_Prot'Address = W2_Rbr_Root.Global_Prot'Address
             and then W2_Rbr_Root.Get_Global_Prot.Get = 77,
             "RBR_PROT_ID");
      begin
         if W2_Rbr_Root.Get_Bad_Local_Lim.Tag_Num = 0 then
            null;
         end if;
      exception
         when Program_Error => Got_PE := True;
      end;
      Check (Got_PE, "RBR_LOCAL_PE");
   end;

   -- 5. Controlled record-with-discriminant-array deep copy before Adjust
   declare
      H1 : W2_Rbr_Root.Disc_Holder (Len => 3);
      H2 : W2_Rbr_Root.Disc_Holder;
   begin
      H1.A := (10, 20, 30);
      H1.T.V := 7;
      H2 := H1;
      Check (H2.Len = 3 and then H2.A (2) = 20 and then H2.T.V = 8,
             "CTRL_DISC_ARR_COPY");
   end;

   -- 6. Library-level generic subprogram instantiation & C-exported nested capturer
   Check (W2_Rbr_Inst (23) = 1023, "LIB_GEN_SUBP_INST");
   Check (W2_Rbr_Root.C_Exported_Adder (7) = 19, "C_EXPORT_NESTED");
end Multi_W2_CW_Rbr_Main;
