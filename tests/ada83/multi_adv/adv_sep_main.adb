with Text_IO; use Text_IO;
with Adv_Sep_Helper;
with Adv_Sep_Pkg; use Adv_Sep_Pkg;
with Adv_Sep_Rec_Parent;
with Adv_Sep_Gen_Inst;
pragma Elaborate (Adv_Sep_Pkg);
procedure Adv_Sep_Main is
   Failed : Boolean := False;
   procedure Fail (Msg : String) is
   begin
      Put_Line ("FAIL: " & Msg);
      Failed := True;
   end Fail;
begin
   -- 036-04: frozen dynamic array subtype bounds across units
   declare
      X : Adv_Sep_Pkg.Dyn_Row;
   begin
      if Adv_Sep_Helper.Calls /= 1 or else Adv_Sep_Pkg.Dyn_Row'Last /= 3 or else X'Last /= 3 then
         Fail ("036-04");
      end if;
   end;

   -- 03_7-03 & 05_1_2_002: cross-unit renaming of constrained heap record
   if not Adv_Sep_Pkg.Ren_P'Constrained then
      Fail ("03_7-03 constrained attr");
   end if;
   declare
      Got_CE : Boolean := False;
   begin
      begin
         Adv_Sep_Pkg.Ren_P := (D => 4, A => (1, 2, 3, 4));
      exception
         when Constraint_Error => Got_CE := True;
      end;
      if not Got_CE or else Adv_Sep_Pkg.P_Rec.D /= 2 then
         Fail ("03_7-03 / 05_1_2_002");
      end if;
   end;

   -- 05_1_2_003 & ADV-06-003: separate subunit parent in-out record 'Constrained
   declare
      CR : Rec (2);
      UR : Rec;
      GC : Boolean := False;
      Got_CE : Boolean := False;
   begin
      Adv_Sep_Rec_Parent (CR, GC, 2);
      if not GC or else CR.D /= 2 or else CR.A (2) /= 99 then
         Fail ("05_1_2_003 / ADV-06-003 constrained attr");
      end if;
      begin
         Adv_Sep_Rec_Parent (CR, GC, 4);
      exception
         when Constraint_Error => Got_CE := True;
      end;
      if not Got_CE or else CR.D /= 2 then
         Fail ("05_1_2_003 / ADV-06-003 constrained CE");
      end if;
      Adv_Sep_Rec_Parent (UR, GC, 4);
      if GC or else UR.D /= 4 or else UR.A (4) /= 99 then
         Fail ("05_1_2_003 / ADV-06-003 unconstrained");
      end if;
   end;

   -- 05_1_2_004: cross-unit dynamic scalar range & access constraint
   Adv_Sep_Pkg.Limit := 100;
   declare
      Got_S : Boolean := False;
      Got_A : Boolean := False;
   begin
      begin
         Adv_Sep_Pkg.V_Dyn := 50;
      exception
         when Constraint_Error => Got_S := True;
      end;
      begin
         Adv_Sep_Pkg.P_Arr := new Int_Arr'(1 .. 100 => 9);
      exception
         when Constraint_Error => Got_A := True;
      end;
      if not Got_S or else not Got_A then
         Fail ("05_1_2_004");
      end if;
   end;

   -- ADV-8.5-01: cross-unit bitfield component renaming
   if R_Val /= 6 then
      Fail ("ADV-8.5-01 read");
   end if;
   R_Val := 3;
   if G_Bf.Tag /= 2 or else not G_Bf.Flag or else G_Bf.Val /= 3 then
      Fail ("ADV-8.5-01 write");
   end if;

   -- ADV-8.5-05: cross-unit dynamic scalar renaming
   Adv_Sep_Pkg.Lo_B := 100;
   Adv_Sep_Pkg.Hi_B := 200;
   declare
      Got_CE : Boolean := False;
   begin
      Adv_Sep_Pkg.R_Dyn := 7;
      if Adv_Sep_Pkg.G_Dyn /= 7 then
         Fail ("ADV-8.5-05 valid assign");
      end if;
      begin
         Adv_Sep_Pkg.R_Dyn := 150;
      exception
         when Constraint_Error => Got_CE := True;
      end;
      if not Got_CE then
         Fail ("ADV-8.5-05 range check");
      end if;
   end;

   -- 10_1_2-006: separately compiled generic subprogram subunit
   declare
      procedure Int_Swap is new Adv_Sep_Pkg.Swap_Sep (Integer);
      A : Integer := 1;
      B : Integer := 2;
   begin
      Int_Swap (A, B);
      if A /= 2 or else B /= 1 then
         Fail ("10_1_2-006");
      end if;
   end;

   -- 10_3_5_05: separately compiled generic package subunit
   declare
      package GI is new Adv_Sep_Pkg.Gen_Sub_Pkg;
   begin
      if GI.Val /= 42 then
         Fail ("10_3_5_05");
      end if;
   end;

   -- GEN-12-3-04: nested generic from separately compiled library instance
   declare
      package I1 is new Adv_Sep_Gen_Inst.Inner (1);
   begin
      if I1.Get /= 101 then
         Fail ("GEN-12-3-04");
      end if;
   end;

   if Failed then
      raise Program_Error;
   end if;
   Put_Line ("ADV_MULTI_SEP_OK");
end Adv_Sep_Main;
