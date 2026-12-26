-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr; use Cg_Expr;
with Cg_Expr_Composite;
with Cg_Expr_Scalar;
with Cg_Expr_Call;
with Cg_Stmt_Decls;
with Cg_Stmt_Generics;
with Cg_Stmt_Subps;

package body Cg_Stmt is

   -- Forwarding wrappers to domain child packages (Cg_Stmt_Generics, Cg_Stmt_Decls, Cg_Stmt_Subps)
   function Find_Gen_Subunit_Body (Ctx : Context; Item : TREE) return TREE is
   begin
      return Cg_Stmt_Generics.Find_Gen_Subunit_Body (Ctx, Item);
   end Find_Gen_Subunit_Body;

   function Is_Gen_Subunit_Stub (Ctx : Context; Item : TREE) return Boolean is
   begin
      return Cg_Stmt_Generics.Is_Gen_Subunit_Stub (Ctx, Item);
   end Is_Gen_Subunit_Stub;

   function Is_RTL_Generic (Gen_Id : TREE) return Boolean is
   begin
      return Cg_Stmt_Generics.Is_RTL_Generic (Gen_Id);
   end Is_RTL_Generic;

   function Tree_Uses_SS
     (Ctx               : Context;
      Node              : TREE;
      Skip_Self_Managed : Boolean := False) return Boolean is
   begin
      return Cg_Stmt_Generics.Tree_Uses_SS (Ctx, Node, Skip_Self_Managed);
   end Tree_Uses_SS;

   procedure Map_Decl_List_Ids (Ctx : Context; Gen_DS : TREE; Inst_DS : TREE) is
   begin
      Cg_Stmt_Generics.Map_Decl_List_Ids (Ctx, Gen_DS, Inst_DS);
   end Map_Decl_List_Ids;

   procedure Scan_Tree_For_Captures
     (Ctx           : Context;
      Node          : TREE;
      Current_Subp  : Unsigned_32;
      Owner_Map     : Var_Maps.Map;
      Parent_Map    : in out Subp_Maps.Map;
      Captured_Vars : in out Cap_Vecs.Vector;
      Nested_Subps  : in out U32_Vecs.Vector;
      Target_Owner  : Unsigned_32)
   is
   begin
      Cg_Stmt_Generics.Scan_Tree_For_Captures
        (Ctx, Node, Current_Subp, Owner_Map, Parent_Map, Captured_Vars, Nested_Subps, Target_Owner);
   end Scan_Tree_For_Captures;

   procedure Emit_Generic_Instantiation
     (Ctx        : Context;
      Inst_Decl  : TREE;
      Export_All : Boolean;
      Has_Dyn    : in out Boolean;
      Body_Only  : Boolean := False)
   is
   begin
      Cg_Stmt_Generics.Emit_Generic_Instantiation (Ctx, Inst_Decl, Export_All, Has_Dyn, Body_Only);
   end Emit_Generic_Instantiation;

   procedure Pre_Register_Subp
     (Ctx            : Context;
      Subp_Id        : TREE;
      Spec_Node      : TREE;
      Parent_Subp    : Unsigned_32;
      Is_Subunit     : Boolean := False;
      Force_Remangle : Boolean := False)
   is
   begin
      Cg_Stmt_Decls.Pre_Register_Subp (Ctx, Subp_Id, Spec_Node, Parent_Subp, Is_Subunit, Force_Remangle);
   end Pre_Register_Subp;

   procedure Pre_Reg_Nested_Items
     (Ctx                  : Context;
      DS                   : TREE;
      Force_Subunit_Extern : Boolean := False;
      Use_Zero_Parent      : Boolean := False)
   is
   begin
      Cg_Stmt_Decls.Pre_Reg_Nested_Items (Ctx, DS, Force_Subunit_Extern, Use_Zero_Parent);
   end Pre_Reg_Nested_Items;

   procedure Emit_Decl_Items
     (Ctx        : Context;
      Item_S     : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : out Boolean;
      Only_Item  : TREE := CONST_VOID)
   is
   begin
      Cg_Stmt_Decls.Emit_Decl_Items (Ctx, Item_S, Is_Global, Export_All, Has_Dyn, Only_Item);
   end Emit_Decl_Items;

   procedure Emit_Subprogram_Body
     (Ctx              : Context;
      Body_Node        : TREE;
      Override_Id      : TREE := CONST_VOID;
      Override_Spec    : TREE := CONST_VOID;
      Is_Exported      : Boolean := False;
      Is_Subunit       : Boolean := False;
      Extern_Elab_Flag : String := "")
   is
   begin
      Cg_Stmt_Subps.Emit_Subprogram_Body
        (Ctx, Body_Node, Override_Id, Override_Spec, Is_Exported, Is_Subunit, Extern_Elab_Flag);
   end Emit_Subprogram_Body;

   procedure Emit_Task_Body
     (Ctx       : Context;
      Body_Node : TREE)
   is
   begin
      Cg_Stmt_Subps.Emit_Task_Body (Ctx, Body_Node);
   end Emit_Task_Body;

   procedure Emit_Compilation (Ctx : Context; Comp_Node : TREE; Only_CU : Natural := 0) is
   begin
      Cg_Stmt_Subps.Emit_Compilation (Ctx, Comp_Node, Only_CU);
   end Emit_Compilation;

   -- =========================================================================
   -- Shared Symbol Naming and Frame Helpers
   -- =========================================================================

   function Strip_At_Prefix (Sym : String) return String is
   begin
      if Sym'Length > 1 and then Sym (Sym'First) = '@' then
         return Sym (Sym'First + 1 .. Sym'Last);
      end if;
      return Sym;
   end Strip_At_Prefix;

   function Should_Export_Global
     (Ctx        : Context;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Def        : TREE) return Boolean
   is
      Is_Gen_B : constant Boolean :=
        Length (Ctx.Gen_Inst_Tag) > 0 and then not Is_Library_Level (Def);
   begin
      return Is_Global and then Export_All and then not Is_Gen_B;
   end Should_Export_Global;

   function Is_Gen_Body_Export
     (Ctx        : Context;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Def        : TREE) return Boolean
   is
   begin
      return Is_Global and then Export_All
        and then Length (Ctx.Gen_Export_Pfx) > 0
        and then not Is_Library_Level (Def);
   end Is_Gen_Body_Export;

   function Gen_Body_Export_Sym
     (Exp_Pfx : String;
      Tail    : String;
      Kind    : Gen_Body_Sym_Kind := GBK_Obj_Or_Subp) return String
   is
   begin
      case Kind is
         when GBK_Obj_Or_Subp => return "@ada_gb__" & Exp_Pfx & Tail;
         when GBK_Exc         => return "@__ada_exc_gb__" & Exp_Pfx & Tail;
         when GBK_Task_Elab   => return "@ada_telab_gb__" & Exp_Pfx & Tail;
         when GBK_Task_Body   => return "@ada_task_gb__" & Exp_Pfx & Tail;
      end case;
   end Gen_Body_Export_Sym;

   procedure Resolve_Global_Object_Sym
     (Ctx        : Context;
      Def        : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Sym        : out Unbounded_String;
      Link       : out Unbounded_String)
   is
      Is_Gb     : constant Boolean := Is_Gen_Body_Export (Ctx, Is_Global, Export_All, Def);
      Do_Export : constant Boolean := Should_Export_Global (Ctx, Is_Global, Export_All, Def) or else Is_Gb;
      QName     : constant String := Qualified_Ada_Name (Def);
   begin
      if Is_Gb then
         Sym := To_Unbounded_String (Gen_Body_Export_Sym (To_String (Ctx.Gen_Export_Pfx), QName));
      elsif Do_Export then
         Sym := To_Unbounded_String ("@ada_g__" & QName);
      else
         Sym := To_Unbounded_String ("@ada_g__" & QName & "_" & Tree_Key_Str (Def) & To_String (Ctx.Gen_Inst_Tag));
      end if;
      Link := To_Unbounded_String (A83_Strings.Sel_Str (Do_Export, "export ", ""));
   end Resolve_Global_Object_Sym;

   function Subp_Elab_Flag_Sym
     (Ctx      : Context;
      Subp_Id  : TREE;
      Pir_Name : String := "";
      Lib_Sep  : Boolean := False) return String
   is
   begin
      if Lib_Sep then
         return "@ada_selab__" & Qualified_Ada_Name (Subp_Id);
      elsif Pir_Name'Length > 0 then
         return "@ada_selab_" & Strip_At_Prefix (Pir_Name);
      else
         return "@ada_selab_" & Tree_Key_Str (Subp_Id) & To_String (Ctx.Gen_Inst_Tag);
      end if;
   end Subp_Elab_Flag_Sym;

   procedure Map_Generic_Pkg_Spec_Ids
     (Ctx       : Context;
      Gen_Id    : TREE;
      Inst_Spec : TREE)
   is
      GSp : TREE := CONST_VOID;
   begin
      if not Is_Void_Tree (Gen_Id) and then KIND (Gen_Id) = DN_GENERIC_ID then
         GSp := D (SM_SPEC, Gen_Id);
      end if;
      if Is_Void_Tree (Inst_Spec) or else KIND (Inst_Spec) /= DN_PACKAGE_SPEC then
         return;
      end if;
      if not Is_Void_Tree (GSp) and then KIND (GSp) = DN_PACKAGE_SPEC then
         Map_Decl_List_Ids (Ctx, D (AS_DECL_S1, GSp), D (AS_DECL_S1, Inst_Spec));
         Map_Decl_List_Ids (Ctx, D (AS_DECL_S2, GSp), D (AS_DECL_S2, Inst_Spec));
      end if;
      if not Is_Void_Tree (Gen_Id) and then Tree_Maps.Contains (Ctx.Generic_Decls, Tree_Key (Gen_Id)) then
         declare
            OGD : constant TREE := Tree_Maps.Element (Ctx.Generic_Decls, Tree_Key (Gen_Id));
            OSp : TREE := CONST_VOID;
         begin
            if not Is_Void_Tree (OGD) and then KIND (OGD) = DN_GENERIC_DECL then
               OSp := D (AS_HEADER, OGD);
            end if;
            if not Is_Void_Tree (OSp) and then OSp /= GSp and then KIND (OSp) = DN_PACKAGE_SPEC then
               Map_Decl_List_Ids (Ctx, D (AS_DECL_S1, OSp), D (AS_DECL_S1, Inst_Spec));
               Map_Decl_List_Ids (Ctx, D (AS_DECL_S2, OSp), D (AS_DECL_S2, Inst_Spec));
            end if;
         end;
      end if;
   end Map_Generic_Pkg_Spec_Ids;

   procedure Collect_Enclosing_Gen_Insts
     (Start_Id : TREE;
      Regs     : out Enclosing_Inst_Array;
      Count    : out Natural)
   is
      Cur_R : TREE := CONST_VOID;
      Cnt   : Natural := 0;
   begin
      if not Is_Void_Tree (Start_Id) and then KIND (Start_Id) in CLASS_SOURCE_NAME then
         Cur_R := D (XD_REGION, Canonical_Def (Start_Id));
      end if;
      Regs  := (others => CONST_VOID);
      for Hop in Regs'Range loop
         exit when Is_Void_Tree (Cur_R) or else KIND (Cur_R) not in CLASS_SOURCE_NAME;
         if KIND (Cur_R) = DN_PACKAGE_ID then
            declare
               UD : constant TREE := D (SM_UNIT_DESC, Cur_R);
            begin
               if not Is_Void_Tree (UD) and then KIND (UD) = DN_INSTANTIATION then
                  Cnt := Cnt + 1;
                  Regs (Cnt) := Cur_R;
               end if;
            end;
         end if;
         Cur_R := D (XD_REGION, Cur_R);
      end loop;
      Count := Cnt;
   end Collect_Enclosing_Gen_Insts;

   function Lookup_Captured_Slot
     (Ctx        : Context;
      Key        : Unsigned_32;
      Owner_Subp : Unsigned_32 := 0) return Natural
   is
      Eff_Owner : Unsigned_32 := Ctx.Cur_Subp_Key;
   begin
      if Owner_Subp /= 0 then
         Eff_Owner := Owner_Subp;
      end if;
      if Var_Maps.Contains (Ctx.Vars, Key) then
         declare
            V : constant Var_Info := Var_Maps.Element (Ctx.Vars, Key);
         begin
            if V.Owner_Subp = Eff_Owner and then V.Captured_Slot > 0 then
               return Natural (V.Captured_Slot);
            end if;
         end;
      end if;
      return 0;
   end Lookup_Captured_Slot;

   function Lookup_Con_Captured_Slot
     (Ctx        : Context;
      Key        : Unsigned_32;
      Owner_Subp : Unsigned_32 := 0) return Natural
   is
      Eff_Owner : Unsigned_32 := Ctx.Cur_Subp_Key;
   begin
      if Owner_Subp /= 0 then
         Eff_Owner := Owner_Subp;
      end if;
      if Var_Maps.Contains (Ctx.Vars, Key) then
         declare
            V : constant Var_Info := Var_Maps.Element (Ctx.Vars, Key);
         begin
            if V.Owner_Subp = Eff_Owner and then V.Con_Captured_Slot > 0 then
               return Natural (V.Con_Captured_Slot);
            end if;
         end;
      end if;
      return 0;
   end Lookup_Con_Captured_Slot;

   procedure Maybe_Spill_To_Frame (Ctx : Context; Slot : Integer; Ptr_Reg : String) is
   begin
      if Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 and then Subp_Maps.Contains (Ctx.Subps, Ctx.Cur_Subp_Key) then
         declare
            FSI : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Ctx.Cur_Subp_Key);
            FP  : constant String := Next_Reg (Ctx.E, "cfp");
         begin
            Emit_Inst (Ctx.E,
              FP & " = field_ptr " & To_String (FSI.Frame_Type) & ", " &
              To_String (Ctx.Cur_Frame_Reg) & ", " & Img (Slot));
            Emit_Inst (Ctx.E, "store.ptr " & Ptr_Reg & ", " & FP & ", align " & Al_Ptr (Ctx));
         end;
      end if;
   end Maybe_Spill_To_Frame;

   procedure Maybe_Spill_Arr_Desc_To_Frame
     (Ctx      : Context;
      Slot     : Integer;
      Data_Ptr : String;
      Firsts   : Str_Array_4;
      Lasts    : Str_Array_4;
      NDims    : Natural;
      Has_Desc : in out Boolean;
      Bit_Off  : String := "";
      Pfx      : String := "cdesc")
   is
   begin
      if Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
         declare
            DR : constant String := Next_Reg (Ctx.E, Pfx);
         begin
            Emit_Entry_Alloca (Ctx.E, DR & " = alloca @__ada_arr_desc, align " & Al_Arr_Desc (Ctx));
            Emit_Store_Arr_Desc (Ctx, DR, Data_Ptr, Firsts, Lasts, NDims, Bit_Off => Bit_Off);
            Maybe_Spill_To_Frame (Ctx, Slot, DR);
            Has_Desc := True;
         end;
      end if;
   end Maybe_Spill_Arr_Desc_To_Frame;

   procedure Maybe_Spill_Con_Flag_To_Frame
     (Ctx     : Context;
      Slot    : Integer;
      Con_Reg : Unbounded_String;
      Pfx     : String := "pcs")
   is
   begin
      if Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 and then Length (Con_Reg) > 0 then
         declare
            CSp : constant String := Next_Reg (Ctx.E, Pfx);
         begin
            Emit_Entry_Alloca (Ctx.E, CSp & " = alloca i8, align 1");
            Emit_Inst (Ctx.E, "store.i8 " & To_String (Con_Reg) & ", " & CSp & ", align 1");
            Maybe_Spill_To_Frame (Ctx, Slot, CSp);
         end;
      end if;
   end Maybe_Spill_Con_Flag_To_Frame;

   procedure Maybe_Spill_Scalar_To_Frame
     (Ctx      : Context;
      Slot     : Integer;
      Val_Reg  : String;
      Pir_Type : String;
      Align    : Natural;
      Ada_Type : TREE;
      V        : in out Var_Info;
      Pfx      : String := "pspl")
   is
   begin
      if Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
         declare
            Eff_Al : constant Natural := Max_Int (1, Align);
            Sp     : constant String := Next_Reg (Ctx.E, Pfx);
         begin
            Emit_Entry_Alloca (Ctx.E, Sp & " = alloca " & Pir_Type & ", align " & Img (Eff_Al));
            Cg_Expr_Scalar.Emit_Store_Scalar_Encoded (Ctx, Val_Reg, Pir_Type, Ada_Type, Sp, Eff_Al);
            Maybe_Spill_To_Frame (Ctx, Slot, Sp);
            V.Kind     := VK_Local_Alloca;
            V.Pir_Name := To_Unbounded_String (Sp);
         end;
      end if;
   end Maybe_Spill_Scalar_To_Frame;

   procedure Push_Handler
     (Ctx        : Context;
      Lbl        : String;
      SS_Mark    : Unbounded_String := Null_Unbounded_String;
      SP_Mark    : Unbounded_String := Null_Unbounded_String;
      Is_Cleanup : Boolean := False)
   is
   begin
      Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Lbl),
          Current_Exn   => Null_Unbounded_String,
          In_Handler    => False,
          SS_Mark       => SS_Mark,
          SP_Mark       => SP_Mark,
          Is_Cleanup    => Is_Cleanup));
   end Push_Handler;

   procedure Emit_Try_With_Handlers
     (Ctx          : Context;
      Stm_S        : TREE;
      Alt_S        : TREE;
      Label_Pfx    : String := "exc";
      Save_SP      : Boolean := True;
      Save_SS      : Boolean := False;
      Activate_Mst : Unbounded_String := Null_Unbounded_String;
      Activate_Gid : Integer_64 := 0)
   is
      Has_Hdl   : constant Boolean := not Is_Void_Tree (Alt_S) and then not IS_EMPTY (LIST (Alt_S));
      Hdl_Lbl   : Unbounded_String;
      After_Lbl : Unbounded_String;
      Dummy     : Unbounded_String;
   begin
      if Is_Terminated (Ctx.E) then
         return;
      end if;
      if Has_Hdl then
         Hdl_Lbl   := To_Unbounded_String (Next_Label (Ctx.E, Label_Pfx & "_h"));
         After_Lbl := To_Unbounded_String (Next_Label (Ctx.E, Label_Pfx & "_end"));
         declare
            H_Mark : Unbounded_String := Null_Unbounded_String;
            H_SP   : Unbounded_String := Null_Unbounded_String;
         begin
            if Save_SP then
               declare
                  SP_R : constant String := Next_Reg (Ctx.E, Label_Pfx & "sp");
               begin
                  -- Take fresh SP & SS marks AFTER Emit_Decl_Items so entering a handler never
                  -- frees enclosing scope's or this scope's local dynamic/unconstrained arrays!
                  Emit_Inst (Ctx.E, SP_R & " = stacksave");
                  H_SP := To_Unbounded_String (SP_R);
               end;
            end if;
            if Save_SS and then not Ctx.Cur_Ret_Uncon and then Tree_Uses_SS (Ctx, Stm_S) then
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", H_Mark, Nounwind => True);
            end if;
            Push_Handler (Ctx, To_String (Hdl_Lbl), SS_Mark => H_Mark, SP_Mark => H_SP);
         end;
      end if;
      if Activate_Gid /= 0 then
         -- LRM 9.3(2): activate ONLY tasks belonging to this package's group_id!
         declare
            Mst_R : Unbounded_String := Activate_Mst;
         begin
            if Length (Mst_R) = 0 then
               Emit_Call_Or_Invoke (Ctx, "@__ada_global_master", "", "ptr", Mst_R, Nounwind => True);
            end if;
            Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate_group",
              To_String (Mst_R) & ", " & Img (Long_Integer (Activate_Gid)), "", Dummy);
         end;
      elsif Length (Activate_Mst) > 0 then
         -- Activate all dependent tasks declared in this master scope right at `begin` (LRM 9.3)
         Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate", To_String (Activate_Mst), "", Dummy);
      end if;
      if not Is_Terminated (Ctx.E) then
         Emit_Stm_List (Ctx, Stm_S);
      end if;
      if Has_Hdl then
         if not Is_Terminated (Ctx.E) then
            Emit_Term (Ctx.E, "jmp " & To_String (After_Lbl));
         end if;
         Emit_Exception_Handlers (Ctx, Alt_S, To_String (Hdl_Lbl), To_String (After_Lbl));
         Handler_Vecs.Delete_Last (Ctx.Handlers);
         Emit_Label (Ctx.E, To_String (After_Lbl));
      end if;
   end Emit_Try_With_Handlers;

   procedure Parse_Entry_Name
     (Ctx       : Context;
      Name_Node : TREE;
      Task_Exp  : out TREE;
      Entry_Id  : out TREE;
      Fam_Exp   : out TREE)
   is
      N : TREE := Name_Node;
   begin
      Task_Exp := CONST_VOID;
      Entry_Id := CONST_VOID;
      Fam_Exp  := CONST_VOID;
      if Is_Void_Tree (N) then
         return;
      end if;
      if KIND (N) = DN_INDEXED then
         declare
            EL : SEQ_TYPE := LIST (D (AS_EXP_S, N));
         begin
            if not IS_EMPTY (EL) then
               POP (EL, Fam_Exp);
            end if;
         end;
         N := D (AS_NAME, N);
      end if;
      if not Is_Void_Tree (N) and then KIND (N) = DN_SELECTED then
         Task_Exp := D (AS_NAME, N);
         Entry_Id := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_DESIGNATOR, N))));
      elsif not Is_Void_Tree (N) then
         Entry_Id := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (N)));
      end if;
   end Parse_Entry_Name;

   procedure Resolve_Task_Target_Ptr
     (Ctx      : Context;
      Task_Exp : TREE;
      Entry_Id : TREE;
      Task_Ptr : out Unbounded_String)
   is
   begin
      if not Is_Void_Tree (Task_Exp) then
         declare
            TV : constant Expr_Val := Emit_Expr (Ctx, Task_Exp);
            TT : constant TREE := Subst_Resolve_Type (Ctx, TV.Ada_Type);
         begin
            if Is_Access_Type (TT) then
               Emit_Null_Check (Ctx, To_String (TV.Reg));
               declare
                  LP : constant String := Next_Reg (Ctx.E, "atp");
               begin
                  Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (TV.Reg) & ", align " & Al_Ptr (Ctx));
                  Task_Ptr := To_Unbounded_String (LP);
               end;
               Register_Task_Spec (Ctx, D (SM_DESIG_TYPE, TT), Ctx.Cur_Subp_Key);
            else
               Task_Ptr := TV.Reg;
               Register_Task_Spec (Ctx, TT, Ctx.Cur_Subp_Key);
            end if;
         end;
      else
         declare
            TK_T : Unsigned_32 := 0;
         begin
            if not Is_Void_Tree (Entry_Id) and then Entry_Maps.Contains (Ctx.Entries, Tree_Key (Entry_Id)) then
               TK_T := Entry_Maps.Element (Ctx.Entries, Tree_Key (Entry_Id)).Task_Key;
            end if;
            Task_Ptr := To_Unbounded_String (Emit_Enclosing_Task_Self_By_Key (Ctx, TK_T));
         end;
      end if;
   end Resolve_Task_Target_Ptr;

   procedure Emit_Store_Entry_Pair
     (Ctx       : Context;
      Pair_Ptr  : String;
      Task_Ptr  : String;
      EIdx_Reg  : String;
      Off_I_Out : out Unbounded_String)
   is
      Off8  : constant String := Next_Reg (Ctx.E, "ren8");
      Off_I : constant String := Next_Reg (Ctx.E, "reni");
   begin
      Emit_Inst (Ctx.E, "store.ptr " & Task_Ptr & ", " & Pair_Ptr & ", align " & Al_Ptr (Ctx));
      Emit_Inst (Ctx.E, Off8 & " = const.i64 8");
      Emit_Inst (Ctx.E, Off_I & " = ptr_add.i64 " & Pair_Ptr & ", " & Off8);
      Emit_Inst (Ctx.E, "store.i32 " & EIdx_Reg & ", " & Off_I & ", align " & Al_I32 (Ctx));
      Off_I_Out := To_Unbounded_String (Off_I);
   end Emit_Store_Entry_Pair;

   procedure Emit_Load_Entry_Pair
     (Ctx      : Context;
      Pair_Ptr : String;
      Task_Out : out Unbounded_String;
      EIdx_Out : out Unbounded_String)
   is
      TV    : constant String := Next_Reg (Ctx.E, "rtpv");
      Off8  : constant String := Next_Reg (Ctx.E, "rei8");
      Off_I : constant String := Next_Reg (Ctx.E, "reio");
      IV    : constant String := Next_Reg (Ctx.E, "reiv");
   begin
      Emit_Inst (Ctx.E, TV & " = load.ptr " & Pair_Ptr & ", align " & Al_Ptr (Ctx));
      Emit_Inst (Ctx.E, Off8 & " = const.i64 8");
      Emit_Inst (Ctx.E, Off_I & " = ptr_add.i64 " & Pair_Ptr & ", " & Off8);
      Emit_Inst (Ctx.E, IV & " = load.i32 " & Off_I & ", align " & Al_I32 (Ctx));
      Task_Out := To_Unbounded_String (TV);
      EIdx_Out := To_Unbounded_String (IV);
   end Emit_Load_Entry_Pair;

   function Extract_Task_Spec_From_Decl
     (Ctx         : Context;
      Src         : TREE;
      Apply_Subst : Boolean := True;
      Resolve     : Boolean := True) return TREE
   is
      Raw : TREE := CONST_VOID;
   begin
      if Is_Void_Tree (Src) then
         return CONST_VOID;
      end if;
      if KIND (Src) = DN_TASK_BODY_ID or else KIND (Src) in CLASS_TYPE_NAME then
         Raw := D (SM_TYPE_SPEC, Src);
      elsif KIND (Src) = DN_VARIABLE_ID then
         Raw := D (SM_OBJ_TYPE, Src);
      end if;
      if Is_Void_Tree (Raw) then
         return CONST_VOID;
      end if;
      if Apply_Subst then
         if Resolve then
            return Subst_Resolve_Type (Ctx, Raw);
         else
            return Subst_Tree (Ctx, Raw);
         end if;
      else
         if Resolve then
            return Resolve_Type_Spec (Raw);
         else
            return Raw;
         end if;
      end if;
   end Extract_Task_Spec_From_Decl;

   procedure Build_Constrained_Array_Target
     (Ctx    : Context;
      Ada_T  : TREE;
      TI     : Type_Info;
      ND     : Natural;
      Firsts : out Str_Array_4;
      Lasts  : out Str_Array_4;
      Tgt_V  : out Expr_Val)
   is
      Fs, Ls : Str_Array_4;
      Res    : Expr_Val;
   begin
      Res.Kind     := EK_Slice;
      Res.Ada_Type := Ada_T;
      Res.NDims    := ND;
      for D_I in 1 .. ND loop
         Emit_Index_Bounds (Ctx, TI.Dims (D_I).Idx_Type, Fs (D_I), Ls (D_I));
         Res.First_Regs (D_I) := Fs (D_I);
         Res.Last_Regs (D_I)  := Ls (D_I);
      end loop;
      Firsts := Fs;
      Lasts  := Ls;
      Tgt_V  := Res;
   end Build_Constrained_Array_Target;

   procedure Emit_Constrained_Array_Slide_Copy
     (Ctx        : Context;
      Dst_Ptr    : String;
      Ada_T      : TREE;
      TI         : Type_Info;
      Src_Exp    : TREE;
      Use_Base_T : Boolean := False;
      Has_Bounds : Boolean := False;
      Firsts     : Str_Array_4 := (others => Null_Unbounded_String);
      Lasts      : Str_Array_4 := (others => Null_Unbounded_String);
      ND_In      : Natural := 0;
      No_Alias   : Boolean := False)
   is
      ND     : Natural;
      EvalT  : TREE;
      Src    : Expr_Val;
      Tgt    : Expr_Val;
      Fs, Ls : Str_Array_4;
   begin
      if ND_In > 0 then
         ND := ND_In;
      else
         ND := Max_Int (1, Min_Int (TI.NDims, Max_Array_Dims));
      end if;
      if Use_Base_T then
         EvalT := Subst_Base_Type (Ctx, Ada_T);
      else
         EvalT := Ada_T;
      end if;
      if No_Alias and then not Use_Base_T then
         Src := Emit_Expr_Into (Ctx, Src_Exp, EvalT, Dst_Ptr, Dest_Align => TI.Align);
         if To_String (Src.Reg) = Dst_Ptr then
            return;
         end if;
      else
         Src := Emit_Expr (Ctx, Src_Exp, EvalT);
      end if;
      if Has_Bounds then
         Tgt.Kind       := EK_Slice;
         Tgt.Reg        := To_Unbounded_String (Dst_Ptr);
         Tgt.Ada_Type   := Ada_T;
         Tgt.NDims      := ND;
         Tgt.First_Regs := Firsts;
         Tgt.Last_Regs  := Lasts;
      else
         Build_Constrained_Array_Target (Ctx, Ada_T, TI, ND, Fs, Ls, Tgt);
         Tgt.Reg := To_Unbounded_String (Dst_Ptr);
      end if;
      Emit_Array_Length_Check (Ctx, Tgt, Src, ND);
      Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Ada_T, No_Alias => No_Alias);
   end Emit_Constrained_Array_Slide_Copy;

   -- =========================================================================
   -- AST Queries & Generic Resolution Helpers
   -- =========================================================================

   -- P6-W7.6: Recursively detect any external DN_STUB nested inside declarative parts, local packages,
   -- local subprograms, blocks, or tasks (skipping uninstantiated generic bodies and inlined generic subunits).
   function Contains_Ext_Stub (Ctx : Context; Node : TREE) return Boolean is
      K : NODE_NAME;
   begin
      if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 then
         return False;
      end if;
      K := KIND (Node);
      if K not in CLASS_ALL_SOURCE then
         return False;
      end if;
      if (K = DN_SUBPROGRAM_BODY or else K = DN_PACKAGE_BODY or else K = DN_TASK_BODY) then
         declare
            SN  : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Node));
            Bdy : constant TREE := D (AS_BODY, Node);
         begin
            if not Is_Void_Tree (SN) and then KIND (SN) = DN_GENERIC_ID then
               if not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_STUB then
                  return not Is_Gen_Subunit_Stub (Ctx, Node);
               end if;
               return False;
            end if;
            if not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_STUB then
               return not Is_Gen_Subunit_Stub (Ctx, Node);
            end if;
            return Contains_Ext_Stub (Ctx, Bdy);
         end;
      end if;
      if ARITY (Node) = ARBITRARY then
         declare
            L  : SEQ_TYPE := LIST (Node);
            It : TREE;
         begin
            while not IS_EMPTY (L) loop
               POP (L, It);
               if Contains_Ext_Stub (Ctx, It) then
                  return True;
               end if;
            end loop;
         end;
      else
         for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
            if Contains_Ext_Stub (Ctx, DABS (I, Node)) then
               return True;
            end if;
         end loop;
      end if;
      return False;
   end Contains_Ext_Stub;

   -- P6-W7.9: Unified generic body lookup (Ctx.Generic_Body / SM_BODY / XD_BODY + Find_Gen_Subunit_Body)
   function Resolve_Generic_Body (Ctx : Context; Gen_Id : TREE) return TREE is
      GK : constant Unsigned_32 := Tree_Key (Gen_Id);
      GB : TREE := CONST_VOID;
   begin
      if Is_Void_Tree (Gen_Id) then
         return CONST_VOID;
      end if;
      if Tree_Maps.Contains (Ctx.Generic_Body, GK) then
         GB := Tree_Maps.Element (Ctx.Generic_Body, GK);
      elsif KIND (Gen_Id) = DN_GENERIC_ID then
         GB := D (SM_BODY, Gen_Id);
         if Is_Void_Tree (GB) then
            GB := D (XD_BODY, Gen_Id);
         end if;
      end if;
      if Is_Void_Tree (GB) and then KIND (Gen_Id) = DN_GENERIC_ID then
         -- Multi-CU same-file / nested instantiation fallback: find nested generic body inside enclosing template body
         declare
            Reg : constant TREE := D (XD_REGION, Gen_Id);
         begin
            if not Is_Void_Tree (Reg) and then KIND (Reg) = DN_PACKAGE_ID then
               declare
                  UD : constant TREE := D (SM_UNIT_DESC, Reg);
               begin
                  if not Is_Void_Tree (UD) and then KIND (UD) = DN_INSTANTIATION then
                     declare
                        OGen : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UD)));
                        OGB  : TREE := CONST_VOID;
                        OBlk : TREE := CONST_VOID;
                        Want : constant String := Sym_Name (Gen_Id);
                     begin
                        if not Is_Void_Tree (OGen) and then OGen /= Gen_Id then
                           OGB := Resolve_Generic_Body (Ctx, OGen);
                        end if;
                        if not Is_Void_Tree (OGB) and then KIND (OGB) = DN_PACKAGE_BODY then
                           OBlk := D (AS_BODY, OGB);
                        end if;
                        if not Is_Void_Tree (OBlk) and then KIND (OBlk) = DN_BLOCK_BODY and then not Is_Void_Tree (D (AS_ITEM_S, OBlk)) then
                           declare
                              IL : SEQ_TYPE := LIST (D (AS_ITEM_S, OBlk));
                              It : TREE;
                           begin
                              while not IS_EMPTY (IL) loop
                                 POP (IL, It);
                                 if (KIND (It) = DN_PACKAGE_BODY or else KIND (It) = DN_SUBPROGRAM_BODY)
                                   and then not Is_Void_Tree (D (AS_SOURCE_NAME, It))
                                   and then Sym_Name (D (AS_SOURCE_NAME, It)) = Want
                                 then
                                    GB := It;
                                    exit;
                                 end if;
                              end loop;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
      if not Is_Void_Tree (GB) and then (KIND (GB) = DN_SUBPROGRAM_BODY or else KIND (GB) = DN_PACKAGE_BODY) then
         declare
            Sub_B : constant TREE := Find_Gen_Subunit_Body (Ctx, GB);
         begin
            if not Is_Void_Tree (Sub_B) then
               GB := Sub_B;
            end if;
         end;
      end if;
      return GB;
   end Resolve_Generic_Body;

   function Get_Generic_Param_List (Ctx : Context; Gen_Id : TREE) return TREE is
      GK : constant Unsigned_32 := Tree_Key (Gen_Id);
   begin
      if Is_Void_Tree (Gen_Id) then
         return CONST_VOID;
      end if;
      if Tree_Maps.Contains (Ctx.Generic_Decls, GK) then
         declare
            GDecl : constant TREE := Tree_Maps.Element (Ctx.Generic_Decls, GK);
         begin
            if not Is_Void_Tree (GDecl) and then KIND (GDecl) = DN_GENERIC_DECL then
               return D (AS_ITEM_S, GDecl);
            end if;
         end;
      end if;
      if KIND (Gen_Id) = DN_GENERIC_ID then
         return D (SM_GENERIC_PARAM_S, Gen_Id);
      end if;
      return CONST_VOID;
   end Get_Generic_Param_List;

   -- Sound Ada 83 LRM 3.9 elaboration-order analysis: returns True if elaborating Node
   -- might execute any user subprogram outside a self-contained local package body.
   -- Handles RTL generic instantiations, user generic package instantiations whose bodies
   -- have no elaboration calls, and self-contained nested package bodies (e.g. Floating_Characteristics).
   function Stmt_Tree_Can_Exec_User_Code
     (Ctx   : Context;
      Node  : TREE;
      Depth : Natural := 0) return Boolean
   is
      K : NODE_NAME;

      function Pkg_Body_Can_Call_External
        (PB_Node   : TREE;
         Bdy_Block : TREE;
         Next_D    : Natural) return Boolean
      is
         PID          : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, PB_Node));
         Local_Bodies : Tree_Maps.Map;
         Visited      : U32_Sets.Set;

         function Walk_Local (N : TREE; WD : Natural) return Boolean is
            NK : NODE_NAME;
         begin
            if Is_Void_Tree (N) or else N.TPG <= 0 or else N.TLN = 0 then
               return False;
            end if;
            if WD > 8 then
               return True;
            end if;
            NK := KIND (N);
            if NK not in CLASS_ALL_SOURCE
              or else NK = DN_SUBPROGRAM_BODY
              or else NK = DN_TASK_BODY
              or else NK = DN_GENERIC_DECL
            then
               return False;
            end if;
            if NK = DN_ENTRY_CALL
              or else NK = DN_QUALIFIED_ALLOCATOR
              or else NK = DN_SUBTYPE_ALLOCATOR
              or else NK = DN_TASK_DECL
              or else NK = DN_TASK_SPEC
              or else NK = DN_STUB
              or else NK = DN_INSTANTIATION
              or else NK = DN_PACKAGE_BODY
            then
               return True;
            end if;
            if NK = DN_PACKAGE_DECL or else NK = DN_SUBPROG_ENTRY_DECL then
               declare
                  UK : constant TREE := D (AS_UNIT_KIND, N);
               begin
                  if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                     declare
                        GId : constant TREE :=
                          Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, UK))));
                     begin
                        if Is_Void_Tree (GId) or else not Is_RTL_Generic (GId) then
                           return True;
                        end if;
                        if Walk_Local (D (AS_GENERAL_ASSOC_S, UK), WD + 1)
                          or else Walk_Local (Get_Generic_Param_List (Ctx, GId), WD + 1)
                        then
                           return True;
                        end if;
                        if NK = DN_PACKAGE_DECL then
                           declare
                              IID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, N));
                              ISp : TREE := CONST_VOID;
                           begin
                              if not Is_Void_Tree (IID) and then KIND (IID) = DN_PACKAGE_ID then
                                 ISp := D (SM_SPEC, IID);
                              end if;
                              if not Is_Void_Tree (ISp) and then KIND (ISp) = DN_PACKAGE_SPEC then
                                 return Walk_Local (D (AS_DECL_S1, ISp), WD + 1)
                                   or else Walk_Local (D (AS_DECL_S2, ISp), WD + 1);
                              end if;
                           end;
                        end if;
                        return False;
                     end;
                  end if;
               end;
            elsif NK = DN_VARIABLE_DECL or else NK = DN_CONSTANT_DECL then
               -- Guard against default component initializers on non-scalar outer types (c39006a)
               declare
                  NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, N));
                  ID : TREE;
               begin
                  while not IS_EMPTY (NS) loop
                     POP (NS, ID);
                     declare
                        OT  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, ID));
                        OTK : NODE_NAME;
                     begin
                        if Is_Void_Tree (OT) then
                           return True;
                        end if;
                        OTK := KIND (OT);
                        if OTK = DN_RECORD then
                           if Walk_Local (OT, WD + 1) then
                              return True;
                           end if;
                        elsif OTK /= DN_INTEGER
                          and then OTK /= DN_ENUMERATION
                          and then OTK /= DN_FLOAT
                          and then OTK /= DN_FIXED
                          and then OTK /= DN_ACCESS
                        then
                           return True;
                        end if;
                     end;
                  end loop;
               end;
            elsif NK = DN_PROCEDURE_CALL or else NK = DN_FUNCTION_CALL or else NK = DN_NULLARY_CALL then
               declare
                  Callee : constant TREE :=
                    Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, N))));
               begin
                  if Is_Void_Tree (Callee) then
                     return True;
                  end if;
                  if NK /= DN_NULLARY_CALL then
                     declare
                        NP : constant TREE := D (SM_NORMALIZED_PARAM_S, N);
                     begin
                        if not Is_Void_Tree (NP) then
                           if Walk_Local (NP, WD) then
                              return True;
                           end if;
                        elsif Walk_Local (D (AS_GENERAL_ASSOC_S, N), WD) then
                           return True;
                        end if;
                     end;
                  end if;
                  if KIND (Callee) = DN_BLTN_OPERATOR_ID then
                     return False;
                  elsif Tree_Maps.Contains (Local_Bodies, Tree_Key (Callee)) then
                     declare
                        CK : constant Unsigned_32 := Tree_Key (Callee);
                        CB : constant TREE := Tree_Maps.Element (Local_Bodies, CK);
                     begin
                        if not U32_Sets.Contains (Visited, CK) then
                           U32_Sets.Include (Visited, CK);
                           -- Check spec & body formal default expressions (c39006d)
                           if (KIND (Callee) = DN_PROCEDURE_ID
                               or else KIND (Callee) = DN_FUNCTION_ID
                               or else KIND (Callee) = DN_OPERATOR_ID)
                             and then Walk_Local (D (SM_SPEC, Callee), WD + 1)
                           then
                              return True;
                           end if;
                           if Walk_Local (D (AS_HEADER, CB), WD + 1)
                             or else Walk_Local (D (AS_BODY, CB), WD + 1)
                           then
                              return True;
                           end if;
                        end if;
                        return False;
                     end;
                  else
                     return True;
                  end if;
               end;
            end if;

            if ARITY (N) = ARBITRARY then
               declare
                  L  : SEQ_TYPE := LIST (N);
                  It : TREE;
               begin
                  while not IS_EMPTY (L) loop
                     POP (L, It);
                     if Walk_Local (It, WD) then
                        return True;
                     end if;
                  end loop;
               end;
            else
               for I in 1 .. ARITIES'Pos (ARITY (N)) loop
                  if Walk_Local (DABS (I, N), WD) then
                     return True;
                  end if;
               end loop;
            end if;
            return False;
         end Walk_Local;
      begin
         if not Is_Void_Tree (PID) and then KIND (PID) = DN_PACKAGE_ID then
            declare
               PSp : constant TREE := D (SM_SPEC, PID);
            begin
               if not Is_Void_Tree (PSp) and then KIND (PSp) = DN_PACKAGE_SPEC then
                  if Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_DECL_S1, PSp), Next_D)
                    or else Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_DECL_S2, PSp), Next_D)
                  then
                     return True;
                  end if;
               end if;
            end;
         end if;

         -- Collect direct non-stub subprogram bodies defined inside this package body
         if not Is_Void_Tree (D (AS_ITEM_S, Bdy_Block)) then
            declare
               L  : SEQ_TYPE := LIST (D (AS_ITEM_S, Bdy_Block));
               It : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, It);
                  if KIND (It) = DN_SUBPROGRAM_BODY
                    and then not Is_Void_Tree (D (AS_BODY, It))
                    and then KIND (D (AS_BODY, It)) /= DN_STUB
                  then
                     declare
                        SID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, It));
                     begin
                        if not Is_Void_Tree (SID) and then KIND (SID) /= DN_GENERIC_ID then
                           Tree_Maps.Include (Local_Bodies, Tree_Key (SID), It);
                        end if;
                     end;
                  end if;
               end loop;
            end;
         end if;

         return Walk_Local (D (AS_ITEM_S, Bdy_Block), 0)
           or else Walk_Local (D (AS_STM_S, Bdy_Block), 0)
           or else Walk_Local (D (AS_ALTERNATIVE_S, Bdy_Block), 0);
      end Pkg_Body_Can_Call_External;
   begin
      if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 then
         return False;
      end if;
      if Depth > 6 then
         return True;
      end if;
      K := KIND (Node);
      if K not in CLASS_ALL_SOURCE
        or else K = DN_SUBPROGRAM_BODY
        or else K = DN_TASK_BODY
        or else K = DN_GENERIC_DECL
      then
         return False;
      end if;
      if K = DN_NULLARY_CALL
        or else K = DN_PROCEDURE_CALL
        or else K = DN_ENTRY_CALL
        or else K = DN_QUALIFIED_ALLOCATOR
        or else K = DN_SUBTYPE_ALLOCATOR
        or else K = DN_INSTANTIATION
        or else K = DN_TASK_DECL
        or else K = DN_TASK_SPEC
        or else K = DN_STUB
      then
         return True;
      end if;
      if K = DN_PACKAGE_BODY then
         declare
            Bdy : constant TREE := D (AS_BODY, Node);
         begin
            if Is_Void_Tree (Bdy) or else KIND (Bdy) /= DN_BLOCK_BODY then
               return True;
            end if;
            return Pkg_Body_Can_Call_External (Node, Bdy, Depth + 1);
         end;
      end if;
      if K = DN_PACKAGE_DECL or else K = DN_SUBPROG_ENTRY_DECL then
         declare
            UK : constant TREE := D (AS_UNIT_KIND, Node);
         begin
            if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
               declare
                  GId : constant TREE :=
                    Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, UK))));
               begin
                  if Is_Void_Tree (GId) then
                     return True;
                  end if;
                  if Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_GENERAL_ASSOC_S, UK), Depth + 1)
                    or else Stmt_Tree_Can_Exec_User_Code (Ctx, Get_Generic_Param_List (Ctx, GId), Depth + 1)
                  then
                     return True;
                  end if;
                  if Is_RTL_Generic (GId) then
                     if K = DN_PACKAGE_DECL then
                        declare
                           IID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Node));
                           ISp : TREE := CONST_VOID;
                        begin
                           if not Is_Void_Tree (IID) and then KIND (IID) = DN_PACKAGE_ID then
                              ISp := D (SM_SPEC, IID);
                           end if;
                           if Is_Void_Tree (ISp) or else KIND (ISp) /= DN_PACKAGE_SPEC then
                              return True;
                           end if;
                           return Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_DECL_S1, ISp), Depth + 1)
                             or else Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_DECL_S2, ISp), Depth + 1);
                        end;
                     end if;
                     return False;
                  elsif K = DN_PACKAGE_DECL then
                     declare
                        IID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Node));
                        ISp : TREE := CONST_VOID;
                        GB  : constant TREE := Resolve_Generic_Body (Ctx, GId);
                     begin
                        if not Is_Void_Tree (IID) and then KIND (IID) = DN_PACKAGE_ID then
                           ISp := D (SM_SPEC, IID);
                        end if;
                        if Is_Void_Tree (ISp) or else KIND (ISp) /= DN_PACKAGE_SPEC then
                           return True;
                        end if;
                        if Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_DECL_S1, ISp), Depth + 1)
                          or else Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_DECL_S2, ISp), Depth + 1)
                        then
                           return True;
                        end if;
                        declare
                           GB_Blk : TREE := CONST_VOID;
                        begin
                           if not Is_Void_Tree (GB) then
                              if KIND (GB) = DN_PACKAGE_BODY then
                                 GB_Blk := D (AS_BODY, GB);
                              elsif KIND (GB) = DN_BLOCK_BODY then
                                 GB_Blk := GB;
                              end if;
                           end if;
                           if Is_Void_Tree (GB_Blk) or else KIND (GB_Blk) /= DN_BLOCK_BODY then
                              return True;
                           end if;
                           return Stmt_Tree_Can_Exec_User_Code (Ctx, GB_Blk, Depth + 1);
                        end;
                     end;
                  else
                     return True;
                  end if;
               end;
            end if;
         end;
      end if;
      if K = DN_FUNCTION_CALL then
         declare
            Des_N  : TREE := D (AS_NAME, Node);
            FN_Def : TREE;
            NP     : constant TREE := D (SM_NORMALIZED_PARAM_S, Node);
         begin
            while not Is_Void_Tree (Des_N) and then KIND (Des_N) = DN_SELECTED loop
               Des_N := D (AS_DESIGNATOR, Des_N);
            end loop;
            if not Is_Void_Tree (Des_N) and then KIND (Des_N) = DN_ATTRIBUTE then
               if not Is_Void_Tree (NP) then
                  return Stmt_Tree_Can_Exec_User_Code (Ctx, NP, Depth);
               end if;
               return Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_GENERAL_ASSOC_S, Node), Depth);
            end if;
            FN_Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, Node))));
            if Is_Void_Tree (FN_Def) or else KIND (FN_Def) /= DN_BLTN_OPERATOR_ID then
               return True;
            end if;
            if not Is_Void_Tree (NP) then
               return Stmt_Tree_Can_Exec_User_Code (Ctx, NP, Depth);
            end if;
            return Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_GENERAL_ASSOC_S, Node), Depth);
         end;
      end if;
      if ARITY (Node) = ARBITRARY then
         declare
            L    : SEQ_TYPE := LIST (Node);
            Item : TREE;
         begin
            while not IS_EMPTY (L) loop
               POP (L, Item);
               if Stmt_Tree_Can_Exec_User_Code (Ctx, Item, Depth) then
                  return True;
               end if;
            end loop;
         end;
      else
         for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
            if Stmt_Tree_Can_Exec_User_Code (Ctx, DABS (I, Node), Depth) then
               return True;
            end if;
         end loop;
      end if;
      return False;
   end Stmt_Tree_Can_Exec_User_Code;

   procedure Bind_One_Formal_Type_Subst
     (Ctx   : Context;
      FItem : TREE;
      ADecl : TREE)
   is
      F_Tid : constant TREE := D (AS_SOURCE_NAME, FItem);
      F_Ts  : constant TREE := D (SM_TYPE_SPEC, F_Tid);
      A_Sid : constant TREE := D (AS_SOURCE_NAME, ADecl);
      A_Ts  : constant TREE := D (SM_TYPE_SPEC, A_Sid);
   begin
      -- Map formal private/limited-private discriminant IDs to actual record discriminant IDs (RM83 12.3.2(4))
      if not Is_Void_Tree (F_Ts) and then not Is_Void_Tree (A_Ts)
        and then (KIND (F_Ts) = DN_PRIVATE or else KIND (F_Ts) = DN_L_PRIVATE)
      then
         declare
            F_DS : constant TREE := D (SM_DISCRIMINANT_S, F_Ts);
            A_BT : constant TREE := Subst_Base_Type (Ctx, A_Ts);
            A_DS : TREE := CONST_VOID;
         begin
            if not Is_Void_Tree (A_BT)
              and then (KIND (A_BT) = DN_RECORD or else KIND (A_BT) = DN_PRIVATE or else KIND (A_BT) = DN_L_PRIVATE)
            then
               A_DS := D (SM_DISCRIMINANT_S, A_BT);
            end if;
            if not Is_Void_Tree (F_DS) and then not IS_EMPTY (LIST (F_DS))
              and then not Is_Void_Tree (A_DS) and then not IS_EMPTY (LIST (A_DS))
            then
               declare
                  FL       : SEQ_TYPE := LIST (F_DS);
                  AL       : SEQ_TYPE := LIST (A_DS);
                  FD, AD   : TREE;
                  FNS, ANS : SEQ_TYPE := MAKE;
                  FID, AID : TREE;
               begin
                  loop
                     if IS_EMPTY (FNS) then
                        exit when IS_EMPTY (FL);
                        POP (FL, FD);
                        FNS := LIST (D (AS_SOURCE_NAME_S, FD));
                     end if;
                     if IS_EMPTY (ANS) then
                        exit when IS_EMPTY (AL);
                        POP (AL, AD);
                        ANS := LIST (D (AS_SOURCE_NAME_S, AD));
                     end if;
                     POP (FNS, FID);
                     POP (ANS, AID);
                     Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (Canonical_Def (FID)), Canonical_Def (AID));
                     Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (FID), Canonical_Def (AID));
                  end loop;
               end;
            end if;
         end;
      end if;
      Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (F_Tid), A_Sid);
      if not Is_Void_Tree (F_Ts) and then not Is_Void_Tree (A_Ts) then
         Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (F_Ts), A_Ts);
         declare
            F_BT : constant TREE := Base_Type_Spec (F_Ts);
            A_BT : constant TREE := Base_Type_Spec (A_Ts);
         begin
            if not Is_Void_Tree (F_BT) and then F_BT /= F_Ts and then not Is_Void_Tree (A_BT) then
               Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (F_BT), A_BT);
            end if;
         end;
      end if;
   end Bind_One_Formal_Type_Subst;

   procedure Bind_One_Formal_Subp_Subst
     (Ctx             : Context;
      FItem           : TREE;
      ADecl           : TREE;
      Resolve_Renamed : Boolean := True)
   is
      F_Sid  : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, FItem));
      A_Unit : constant TREE := D (AS_UNIT_KIND, ADecl);
   begin
      if not Is_Void_Tree (A_Unit) and then KIND (A_Unit) = DN_RENAMES_UNIT then
         declare
            RN    : constant TREE := D (AS_NAME, A_Unit);
            A_Sid : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, ADecl));
            A_Sub : TREE := CONST_VOID;
         begin
            if not Resolve_Renamed then
               Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (F_Sid), A_Sid);
               return;
            end if;
            if not Is_Void_Tree (RN) and then KIND (RN) /= DN_ATTRIBUTE then
               A_Sub := Canonical_Def (Get_Name_Defn (RN));
            end if;
            if (not Is_Void_Tree (RN) and then KIND (RN) = DN_ATTRIBUTE)
              or else (not Is_Void_Tree (A_Sid) and then Renamed_Entry_Maps.Contains (Ctx.Renamed_Entries, Tree_Key (A_Sid)))
              or else (not Is_Void_Tree (A_Sub) and then KIND (A_Sub) = DN_ENTRY_ID)
            then
               Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (F_Sid), A_Sid);
            else
               Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (F_Sid), A_Sub);
            end if;
         end;
      end if;
   end Bind_One_Formal_Subp_Subst;

   procedure Bind_Generic_Formals_Subst
     (Ctx        : Context;
      Gen_Id     : TREE;
      UK         : TREE;
      Types_Only : Boolean := False)
   is
      Param_S  : constant TREE := Get_Generic_Param_List (Ctx, Gen_Id);
      ADecls_N : TREE := CONST_VOID;
   begin
      if not Is_Void_Tree (UK) then
         ADecls_N := D (SM_DECL_S, UK);
      end if;
      if Is_Void_Tree (Param_S) or else Is_Void_Tree (ADecls_N) then
         return;
      end if;
      declare
         FL : SEQ_TYPE := LIST (Param_S);
         AL : SEQ_TYPE := LIST (ADecls_N);
         FI, AD : TREE;
      begin
         while not IS_EMPTY (FL) and then not IS_EMPTY (AL) loop
            POP (FL, FI);
            if KIND (FI) = DN_PRAGMA then
               null;
            elsif (KIND (FI) = DN_IN or else KIND (FI) = DN_IN_OUT) then
               declare
                  FNS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, FI));
                  F_Id : TREE;
               begin
                  while not IS_EMPTY (FNS) and then not IS_EMPTY (AL) loop
                     POP (FNS, F_Id);
                     POP (AL, AD);
                     if not Types_Only then
                        if KIND (FI) = DN_IN and then KIND (AD) = DN_CONSTANT_DECL then
                           Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (Canonical_Def (F_Id)),
                             Canonical_Def (HEAD (LIST (D (AS_SOURCE_NAME_S, AD)))));
                        elsif KIND (FI) = DN_IN_OUT and then KIND (AD) = DN_RENAMES_OBJ_DECL then
                           Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (Canonical_Def (F_Id)),
                             Canonical_Def (D (AS_SOURCE_NAME, AD)));
                        end if;
                     end if;
                  end loop;
               end;
            else
               POP (AL, AD);
               if KIND (FI) = DN_TYPE_DECL and then KIND (AD) = DN_SUBTYPE_DECL then
                  Bind_One_Formal_Type_Subst (Ctx, FI, AD);
               elsif not Types_Only and then KIND (FI) = DN_SUBPROG_ENTRY_DECL and then KIND (AD) = DN_SUBPROG_ENTRY_DECL then
                  Bind_One_Formal_Subp_Subst (Ctx, FI, AD, Resolve_Renamed => False);
               end if;
            end if;
         end loop;
      end;
   end Bind_Generic_Formals_Subst;

   procedure Register_Generic_Body_Node (Ctx : Context; Gen_Id : TREE; Body_Node : TREE) is
      GK  : constant Unsigned_32 := Tree_Key (Gen_Id);
      Bdy : TREE := CONST_VOID;
   begin
      if not Is_Void_Tree (Body_Node) then
         Bdy := D (AS_BODY, Body_Node);
      end if;
      if Is_Void_Tree (Gen_Id) then
         return;
      end if;
      if not Tree_Maps.Contains (Ctx.Generic_Body, GK)
        or else Is_Void_Tree (Bdy)
        or else KIND (Bdy) /= DN_STUB
      then
         Tree_Maps.Include (Ctx.Generic_Body, GK, Body_Node);
      end if;
   end Register_Generic_Body_Node;

   procedure Emit_Check_Elab_Flag_Ptr (Ctx : Context; Flag_Ptr : String; Pfx : String) is
      FV    : constant String := Next_Reg (Ctx.E, Pfx & "v");
      NE    : constant String := Next_Reg (Ctx.E, Pfx & "n");
      L_Bad : constant String := Next_Label (Ctx.E, Pfx & "b");
      L_Ok  : constant String := Next_Label (Ctx.E, Pfx & "o");
   begin
      Emit_Inst (Ctx.E, FV & " = load.i8 " & Flag_Ptr & ", align 1");
      Emit_Inst (Ctx.E, NE & " = cmp_eq.i8 " & FV & ", 0");
      Emit_Term (Ctx.E, "br " & NE & ", " & L_Bad & ", " & L_Ok);
      Emit_Label (Ctx.E, L_Bad);
      Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
      Emit_Label (Ctx.E, L_Ok);
   end Emit_Check_Elab_Flag_Ptr;

   procedure Emit_Pkg_Body_Stms_And_Activate
     (Ctx        : Context;
      Bdy_Block  : TREE;
      Task_Gid   : Integer_64;
      Master_Reg : Unbounded_String := Null_Unbounded_String;
      Label_Pfx  : String := "pexc";
      Save_Marks : Boolean := True)
   is
      Alt_S : constant TREE := D (AS_ALTERNATIVE_S, Bdy_Block);
      Stm_S : constant TREE := D (AS_STM_S, Bdy_Block);
   begin
      if Is_Terminated (Ctx.E) then
         return;
      end if;
      Scan_Label_Cleanup_Depths (Ctx, Stm_S, Cleanup_Depth (Ctx));
      Scan_Label_Cleanup_Depths (Ctx, Alt_S, Cleanup_Depth (Ctx));
      Emit_Try_With_Handlers
        (Ctx          => Ctx,
         Stm_S        => Stm_S,
         Alt_S        => Alt_S,
         Label_Pfx    => Label_Pfx,
         Save_SP      => Save_Marks,
         Save_SS      => Save_Marks,
         Activate_Mst => Master_Reg,
         Activate_Gid => Task_Gid);
   end Emit_Pkg_Body_Stms_And_Activate;

   procedure Emit_Subp_Copy_Outs
     (Ctx             : Context;
      Leave_Masters   : Boolean := False;
      Release_Subp_SS : Boolean := True)
   is
      Saved_Handlers : Handler_Vecs.Vector;
      N_CO           : constant Natural := Natural (Copy_Out_Vecs.Length (Ctx.Copy_Outs));
      CO_Vals        : array (0 .. Max_Int (0, N_CO - 1)) of Unbounded_String;
   begin
      Handler_Vecs.Copy_Vector (Saved_Handlers, Ctx.Handlers);
      if Leave_Masters then
         Emit_Unwind_To (Ctx, 0, Leave_Masters => True, Release_SS => False, Restore_SP => False);
      end if;
      -- Load scalar copy-out values before restoring subunit display globals
      for I in 0 .. N_CO - 1 loop
         declare
            CO : constant Copy_Out_Entry := Copy_Out_Vecs.Element (Ctx.Copy_Outs, I);
            V  : constant String := Next_Reg (Ctx.E, "co");
         begin
            Emit_Inst (Ctx.E,
              V & " = load." & To_String (CO.Pir_Type) & " " &
              To_String (CO.Loc_Reg) & ", align " & Img (CO.Align));
            CO_Vals (I) := To_Unbounded_String (V);
         end;
      end loop;
      -- Restore subunit display globals and release SS BEFORE copy-out checks
      Emit_Stub_Restores (Ctx);
      if Release_Subp_SS then
         Emit_Unwind_To (Ctx, 0, Leave_Masters => False, Release_SS => True, Restore_SP => False);
      end if;
      -- LRM 6.4.1 / 11.4.1: copy-out constraint checks propagate to caller, not callee handlers
      Handler_Vecs.Clear (Ctx.Handlers);
      for I in 0 .. N_CO - 1 loop
         declare
            CO    : constant Copy_Out_Entry := Copy_Out_Vecs.Element (Ctx.Copy_Outs, I);
            Chk_V : constant String :=
              Emit_Mem_Decode_Scalar (Ctx, To_String (CO_Vals (I)), To_String (CO.Pir_Type), CO.Ada_Type);
            RT_CO : constant TREE := Subst_Resolve_Type (Ctx, CO.Ada_Type);
            BT_CO : constant TREE := Base_Of_Type (Ctx, CO.Ada_Type);
            Skip_Uncon_Base : constant Boolean :=
              not Is_Void_Tree (RT_CO) and then not Is_Void_Tree (BT_CO)
              and then RT_CO = BT_CO
              and then (KIND (RT_CO) = DN_ENUMERATION or else KIND (RT_CO) = DN_INTEGER)
              and then not Has_Saved_Type_Range (Ctx, RT_CO);
         begin
            if not Skip_Uncon_Base then
               Emit_Range_Check (Ctx, Chk_V, To_String (CO.Pir_Type), CO.Ada_Type);
            end if;
            Emit_Inst (Ctx.E,
              "store." & To_String (CO.Pir_Type) & " " & To_String (CO_Vals (I)) &
              ", " & To_String (CO.Ptr_Reg) & ", align " & Img (CO.Align));
         end;
      end loop;
      Ctx.Handlers := Saved_Handlers;
   end Emit_Subp_Copy_Outs;

   -- =========================================================================
   -- Cleanup & Secondary-Stack Lifetime Predicates
   -- =========================================================================

   function Tree_Has_Return (Node : TREE) return Boolean is
      K : NODE_NAME;
   begin
      if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 then
         return False;
      end if;
      K := KIND (Node);
      if K not in CLASS_ALL_SOURCE or else K = DN_SUBPROGRAM_BODY or else K = DN_TASK_BODY then
         return False;
      end if;
      if K = DN_RETURN then
         return True;
      end if;
      if ARITY (Node) = ARBITRARY then
         declare
            L    : SEQ_TYPE := LIST (Node);
            Item : TREE;
         begin
            while not IS_EMPTY (L) loop
               POP (L, Item);
               if Tree_Has_Return (Item) then
                  return True;
               end if;
            end loop;
         end;
      else
         for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
            if Tree_Has_Return (DABS (I, Node)) then
               return True;
            end if;
         end loop;
      end if;
      return False;
   end Tree_Has_Return;

   function Block_Needs_SS (Ctx : Context; Block_Node : TREE) return Boolean is
   begin
      return Tree_Uses_SS (Ctx, Block_Node)
        and then not (Ctx.Cur_Ret_Uncon and then Tree_Has_Return (Block_Node));
   end Block_Needs_SS;

   procedure Loop_Needs_SS
     (Ctx     : Context;
      Iter    : TREE;
      BStms   : TREE;
      Cond_SS : out Boolean;
      Loop_SS : out Boolean)
   is
      C_SS : constant Boolean :=
        not Is_Void_Tree (Iter) and then KIND (Iter) = DN_WHILE
        and then Tree_Uses_SS (Ctx, D (AS_EXP, Iter));
   begin
      Cond_SS := C_SS;
      Loop_SS := Tree_Uses_SS (Ctx, BStms, Skip_Self_Managed => not Ctx.Cur_Ret_Uncon) or else C_SS;
   end Loop_Needs_SS;

   -- =========================================================================
   -- Statements & Exception Handlers
   -- =========================================================================

   procedure Emit_Stm_List (Ctx : Context; Stm_S : TREE) is
      L : SEQ_TYPE;
      S : TREE;
   begin
      if Is_Void_Tree (Stm_S) then
         return;
      end if;
      L := LIST (Stm_S);
      while not IS_EMPTY (L) loop
         POP (L, S);
         if not Is_Terminated (Ctx.E) or else KIND (S) = DN_LABELED then
            Emit_Stm (Ctx, S);
         end if;
      end loop;
   end Emit_Stm_List;

   procedure Emit_Exception_Handlers
     (Ctx       : Context;
      Alt_S     : TREE;
      Hdl_Label : String;
      After_Lbl : String)
   is
      Exn_Reg    : constant String := Next_Reg (Ctx.E, "exn");
      Alts       : SEQ_TYPE := LIST (Alt_S);
      Alt        : TREE;
      Has_Others : Boolean := False;
      Top_Idx    : constant Natural := Natural (Handler_Vecs.Length (Ctx.Handlers)) - 1;
   begin
      -- Mark handler entry as In_Handler so calls inside handler propagate to outer handler (not self!)
      declare
         HE : Handler_Entry := Handler_Vecs.Element (Ctx.Handlers, Top_Idx);
      begin
         HE.In_Handler  := True;
         HE.Current_Exn := To_Unbounded_String (Exn_Reg);
         Handler_Vecs.Replace_Element (Ctx.Handlers, Top_Idx, HE);
      end;

      Emit_Label (Ctx.E, Hdl_Label, Exn_Reg & ": ptr");

      -- LRM 9.10(6): beginning of an exception handler is a mandatory abort sync point
      declare
         Dummy_Ab : Unbounded_String;
      begin
         Emit_Call_Or_Invoke (Ctx, "@__ada_check_abort", "", "", Dummy_Ab, Nounwind => True);
      end;

      -- Reclaim any Secondary Stack temporaries & inner alloca_dyn allocations from the failed try body!
      declare
         HE    : constant Handler_Entry := Handler_Vecs.Element (Ctx.Handlers, Top_Idx);
         Dummy : Unbounded_String;
      begin
         if Length (HE.SS_Mark) > 0 then
            Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (HE.SS_Mark), "", Dummy, Nounwind => True);
         end if;
         if Length (HE.SP_Mark) > 0 then
            Emit_Inst (Ctx.E, "stackrestore " & To_String (HE.SP_Mark));
         end if;
      end;

      while not IS_EMPTY (Alts) loop
         POP (Alts, Alt);
         if KIND (Alt) = DN_ALTERNATIVE then
            declare
               CS       : SEQ_TYPE := LIST (D (AS_CHOICE_S, Alt));
               Ch       : TREE;
               Is_Oth   : Boolean := False;
               Cond_Reg : Unbounded_String;
            begin
               while not IS_EMPTY (CS) loop
                  POP (CS, Ch);
                  if KIND (Ch) = DN_CHOICE_OTHERS then
                     Is_Oth := True;
                     Has_Others := True;
                  elsif KIND (Ch) = DN_CHOICE_EXP then
                     declare
                        ED  : constant TREE := Get_Name_Defn (D (AS_EXP, Ch));
                        Tag : constant String := Get_Exc_Tag (Ctx, ED);
                        TA  : constant String := Next_Reg (Ctx.E, "et");
                        Eq  : constant String := Next_Reg (Ctx.E, "eq");
                     begin
                        Emit_Inst (Ctx.E, TA & " = addr " & Tag);
                        Emit_Inst (Ctx.E, Eq & " = cmp_eq.ptr " & Exn_Reg & ", " & TA);
                        if Length (Cond_Reg) = 0 then
                           Cond_Reg := To_Unbounded_String (Eq);
                        else
                           declare
                              OrR : constant String := Next_Reg (Ctx.E, "eor");
                           begin
                              Emit_Inst (Ctx.E, OrR & " = or.i8 " & To_String (Cond_Reg) & ", " & Eq);
                              Cond_Reg := To_Unbounded_String (OrR);
                           end;
                        end if;
                     end;
                  end if;
               end loop;

               if Is_Oth then
                  Emit_Stm_List (Ctx, D (AS_STM_S, Alt));
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & After_Lbl);
                  end if;
               elsif Length (Cond_Reg) > 0 then
                  declare
                     L_Match : constant String := Next_Label (Ctx.E, "eh_m");
                     L_Next  : constant String := Next_Label (Ctx.E, "eh_n");
                  begin
                     Emit_Term (Ctx.E, "br " & To_String (Cond_Reg) & ", " & L_Match & ", " & L_Next);
                     Emit_Label (Ctx.E, L_Match);
                     Emit_Stm_List (Ctx, D (AS_STM_S, Alt));
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & After_Lbl);
                     end if;
                     Emit_Label (Ctx.E, L_Next);
                  end;
               end if;
            end;
         end if;
      end loop;

      -- Unmatched exception: re-propagate to outer handler or caller
      if not Has_Others and then not Is_Terminated (Ctx.E) then
         Emit_Raise_Reg (Ctx, Exn_Reg);
      end if;
   end Emit_Exception_Handlers;

   function Type_Contains_Task (Ctx : Context; Raw_T : TREE; Depth : Natural := 0) return Boolean is
      function Res_T (T : TREE) return TREE is
      begin
         return Subst_Resolve_Type (Ctx, T);
      end Res_T;
      function Bas_T (T : TREE) return TREE is
      begin
         return Subst_Base_Type (Ctx, T);
      end Bas_T;
      function Check_Task is new Type_Contains_Task_Generic (Resolve_T => Res_T, Base_T => Bas_T);
   begin
      return Check_Task (Raw_T, Depth);
   end Type_Contains_Task;

   function Item_List_Has_Tasks (Ctx : Context; Item_S : TREE) return Boolean is
      L  : SEQ_TYPE;
      It : TREE;
   begin
      if Is_Void_Tree (Item_S) then
         return False;
      end if;
      L := LIST (Item_S);
      while not IS_EMPTY (L) loop
         POP (L, It);
         case KIND (It) is
            when DN_TASK_DECL | DN_TASK_BODY =>
               return True;
            when DN_TYPE_DECL =>
               declare
                  TID : constant TREE := D (AS_SOURCE_NAME, It);
                  TS  : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (TID) and then KIND (TID) in CLASS_TYPE_NAME then
                     TS := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, TID));
                  end if;
                  if not Is_Void_Tree (TS) and then (KIND (TS) = DN_ACCESS or else KIND (TS) = DN_CONSTRAINED_ACCESS)
                    and then Type_Contains_Task (Ctx, D (SM_DESIG_TYPE, TS))
                  then
                     return True;
                  end if;
               end;
            when DN_VARIABLE_DECL =>
               declare
                  VID : constant TREE := HEAD (LIST (D (AS_SOURCE_NAME_S, It)));
               begin
                  if Type_Contains_Task (Ctx, D (SM_OBJ_TYPE, VID)) then
                     return True;
                  end if;
               end;
            when DN_PACKAGE_DECL =>
               declare
                  UK  : constant TREE := D (AS_UNIT_KIND, It);
                  Hdr : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                     Hdr := D (SM_SPEC, Canonical_Def (D (AS_SOURCE_NAME, It)));
                  else
                     Hdr := D (AS_HEADER, It);
                  end if;
                  if not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC then
                     if Item_List_Has_Tasks (Ctx, D (AS_DECL_S1, Hdr))
                       or else Item_List_Has_Tasks (Ctx, D (AS_DECL_S2, Hdr))
                     then
                        return True;
                     end if;
                  end if;
                  if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                     declare
                        Gen_Id : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UK)));
                        GB     : constant TREE := Resolve_Generic_Body (Ctx, Gen_Id);
                     begin
                        if not Is_Void_Tree (GB) then
                           declare
                              BB        : TREE := GB;
                              Saved_Sub : Tree_Maps.Map;
                              Res_Has   : Boolean := False;
                           begin
                              if KIND (GB) = DN_PACKAGE_BODY then
                                 BB := D (AS_BODY, GB);
                              end if;
                              Tree_Maps.Copy_Map (Saved_Sub, Ctx.Generic_Subst);
                              -- Temporarily map formal types -> actual types so tasks via formal limited private types are detected!
                              Bind_Generic_Formals_Subst (Ctx, Gen_Id, UK, Types_Only => True);
                              if not Is_Void_Tree (BB) and then KIND (BB) = DN_BLOCK_BODY then
                                 Res_Has := Item_List_Has_Tasks (Ctx, D (AS_ITEM_S, BB));
                              end if;
                              Ctx.Generic_Subst := Saved_Sub;
                              if Res_Has then
                                 return True;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            when DN_PACKAGE_BODY =>
               declare
                  Bdy : constant TREE := D (AS_BODY, It);
               begin
                  if not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_BLOCK_BODY then
                     if Item_List_Has_Tasks (Ctx, D (AS_ITEM_S, Bdy)) then
                        return True;
                     end if;
                  elsif not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_STUB then
                     -- P3-4.9: Separate local package body subunit may declare tasks attached to enclosing master
                     return True;
                  end if;
               end;
            when others =>
               null;
         end case;
      end loop;
      return False;
   end Item_List_Has_Tasks;

   procedure Scan_Label_Cleanup_Depths
     (Ctx   : Context;
      Node  : TREE;
      Depth : Natural)
   is
      K : NODE_NAME;
   begin
      if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 then
         return;
      end if;
      K := KIND (Node);
      if K not in CLASS_ALL_SOURCE or else K = DN_SUBPROGRAM_BODY or else K = DN_TASK_BODY then
         return;
      end if;
      if K = DN_LABELED then
         declare
            LS  : constant TREE := D (AS_SOURCE_NAME_S, Node);
            LL  : SEQ_TYPE;
            LID : TREE;
         begin
            if not Is_Void_Tree (LS) then
               LL := LIST (LS);
               while not IS_EMPTY (LL) loop
                  POP (LL, LID);
                  I64_Maps.Include (Ctx.Label_Cleanup_Depths, Tree_Key (LID), Integer_64 (Depth));
               end loop;
            end if;
         end;
         Scan_Label_Cleanup_Depths (Ctx, D (AS_STM, Node), Depth);
         return;
      elsif K = DN_BLOCK then
         declare
            BB    : constant TREE := D (AS_BLOCK_BODY, Node);
            NextD : Natural := Depth + 1; -- CK_SP_Mark pushed for every non-subp DN_BLOCK
         begin
            if not Is_Void_Tree (BB) then
               if Block_Needs_SS (Ctx, BB) then
                  NextD := NextD + 1;
               end if;
               if Item_List_Has_Tasks (Ctx, D (AS_ITEM_S, BB)) then
                  NextD := NextD + 1;
               end if;
               Scan_Label_Cleanup_Depths (Ctx, D (AS_STM_S, BB), NextD);
               Scan_Label_Cleanup_Depths (Ctx, D (AS_ALTERNATIVE_S, BB), NextD);
            end if;
         end;
         return;
      elsif K = DN_LOOP then
         declare
            BStms   : constant TREE := D (AS_STM_S, Node);
            Cond_SS : Boolean;
            Loop_SS : Boolean;
         begin
            Loop_Needs_SS (Ctx, D (AS_ITERATION, Node), BStms, Cond_SS, Loop_SS);
            pragma Unreferenced (Cond_SS);
            Scan_Label_Cleanup_Depths (Ctx, BStms, Depth + Sel_Int (Loop_SS, 1, 0));
         end;
         return;
      end if;
      if ARITY (Node) = ARBITRARY then
         declare
            L    : SEQ_TYPE := LIST (Node);
            Item : TREE;
         begin
            while not IS_EMPTY (L) loop
               POP (L, Item);
               Scan_Label_Cleanup_Depths (Ctx, Item, Depth);
            end loop;
         end;
      else
         for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
            Scan_Label_Cleanup_Depths (Ctx, DABS (I, Node), Depth);
         end loop;
      end if;
   end Scan_Label_Cleanup_Depths;

   procedure Emit_Block_Body
     (Ctx        : Context;
      Block_Node : TREE;
      Is_Subp    : Boolean;
      Has_Stubs  : Boolean := False)
   is
      Item_S    : constant TREE := D (AS_ITEM_S, Block_Node);
      Stm_S     : constant TREE := D (AS_STM_S, Block_Node);
      Alt_S     : constant TREE := D (AS_ALTERNATIVE_S, Block_Node);
      Has_Tasks : constant Boolean := Item_List_Has_Tasks (Ctx, Item_S);
      Saved_SP  : Unbounded_String;
      Has_Dyn   : Boolean := False;
      Has_SS    : Boolean := False;
      Saved_SS  : Unbounded_String;
      Saved_Mst : constant Unbounded_String := Ctx.Cur_Master_Reg;
      Local_Mst : Unbounded_String;
   begin
      if not Is_Subp then
         declare
            SP : constant String := Next_Reg (Ctx.E, "sp");
         begin
            Emit_Inst (Ctx.E, SP & " = stacksave");
            Saved_SP := To_Unbounded_String (SP);
            Push_Cleanup (Ctx, CK_SP_Mark, SP);
         end;
         if Block_Needs_SS (Ctx, Block_Node) then
            Has_SS := True;
            Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", Saved_SS, Nounwind => True);
            Push_Cleanup (Ctx, CK_SS_Mark, To_String (Saved_SS));
         end if;
      end if;

      declare
         MDec_Exc : Unbounded_String;
         Mst_Exc  : Unbounded_String;
         Mst_Done : Unbounded_String;
      begin
         if Has_Tasks then
            Emit_Call_Or_Invoke (Ctx, "@__ada_master_enter", "", "ptr", Local_Mst);
            Ctx.Cur_Master_Reg := Local_Mst;
            Push_Cleanup (Ctx, CK_Master, To_String (Local_Mst));
            MDec_Exc := To_Unbounded_String (Next_Label (Ctx.E, "mdec_exc"));
            Mst_Exc  := To_Unbounded_String (Next_Label (Ctx.E, "mst_exc"));
            Mst_Done := To_Unbounded_String (Next_Label (Ctx.E, "mst_done"));
            -- If an exception occurs during declaration elaboration, abort unactivated tasks and re-raise (LRM 9.3)
            Push_Handler (Ctx, To_String (MDec_Exc));
         end if;

         declare
            Block_Has_Stubs : constant Boolean := Is_Subp and then Has_Stubs;
            Saved_Has_Stubs : constant Boolean := Ctx.Has_Stubs;
         begin
            if Block_Has_Stubs then
               Ctx.Has_Stubs := True;
            end if;
            Emit_Decl_Items (Ctx, Item_S, Is_Global => Block_Has_Stubs, Export_All => Block_Has_Stubs, Has_Dyn => Has_Dyn);
            Ctx.Has_Stubs := Saved_Has_Stubs;
            if Has_Tasks and then Block_Has_Stubs then
               declare
                  Dummy_D : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_master_set_display", To_String (Local_Mst), "", Dummy_D, Nounwind => True);
               end;
            end if;
         end;

         if Has_Tasks then
            Handler_Vecs.Delete_Last (Ctx.Handlers);
            -- Outer cleanup handler so ANY unhandled exception leaving the block waits for dependent tasks (LRM 9.4)
            Push_Handler (Ctx, To_String (Mst_Exc));
         end if;

         Emit_Try_With_Handlers
           (Ctx          => Ctx,
            Stm_S        => Stm_S,
            Alt_S        => Alt_S,
            Label_Pfx    => "exc",
            Save_SP      => True,
            Save_SS      => True,
            Activate_Mst => Sel_UStr (Has_Tasks, Local_Mst, Null_Unbounded_String));

         if Has_Tasks then
            Handler_Vecs.Delete_Last (Ctx.Handlers);
            if not Is_Terminated (Ctx.E) then
               declare
                  Dummy : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_master_leave", To_String (Local_Mst), "", Dummy);
                  Emit_Term (Ctx.E, "jmp " & To_String (Mst_Done));
               end;
            end if;
            declare
               Dex_R : constant String := Next_Reg (Ctx.E, "mdex");
               Mex_R : constant String := Next_Reg (Ctx.E, "msex");
               Dummy : Unbounded_String;
            begin
               Emit_Label (Ctx.E, To_String (MDec_Exc), Dex_R & ": ptr");
               Emit_Call_Or_Invoke (Ctx, "@__ada_master_abort_unactivated", To_String (Local_Mst), "", Dummy, Nounwind => True);
               Emit_Raise_Reg (Ctx, Dex_R);

               Emit_Label (Ctx.E, To_String (Mst_Exc), Mex_R & ": ptr");
               Emit_Call_Or_Invoke (Ctx, "@__ada_master_leave", To_String (Local_Mst), "", Dummy, Nounwind => True);
               Emit_Raise_Reg (Ctx, Mex_R);

               Emit_Label (Ctx.E, To_String (Mst_Done));
            end;
            Ctx.Cur_Master_Reg := Saved_Mst;
            Pop_Cleanup (Ctx, CK_Master);
         end if;
      end;

      if Has_SS then
         if not Is_Terminated (Ctx.E) then
            declare
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (Saved_SS), "", Dummy, Nounwind => True);
            end;
         end if;
         Pop_Cleanup (Ctx, CK_SS_Mark);
      end if;

      if not Is_Subp then
         if Has_Dyn and then not Is_Terminated (Ctx.E) then
            Emit_Inst (Ctx.E, "stackrestore " & To_String (Saved_SP));
         end if;
         Pop_Cleanup (Ctx, CK_SP_Mark);
      end if;
   end Emit_Block_Body;

   procedure Emit_Case_Stm (Ctx : Context; Stm : TREE) is
      Sel    : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Stm));
      -- P6-W6.3: Always dispatch in canonical signed i64 so unsigned narrow selectors (U8/U16/U32)
      -- never alias negative choices (`when -1 =>` vs `255`) or emit out-of-width constants (`when 256 =>`)!
      Sel64   : constant String :=
        Emit_Widen_To_I64 (Ctx, To_String (Sel.Reg), To_String (Sel.Pir_Type), Sel.Ada_Type);
      Sel_Uns : constant Boolean :=
        Is_Unsigned_Scalar (Subst_Resolve_Type (Ctx, Sel.Ada_Type), To_String (Sel.Pir_Type));
      Alts   : SEQ_TYPE := LIST (D (AS_ALTERNATIVE_S, Stm));
      Alt    : TREE;
      L_End  : constant String := Next_Label (Ctx.E, "cas_end");
      L_Def  : constant String := Next_Label (Ctx.E, "cas_def");

      type Case_Arm is record
         Lbl  : Unbounded_String;
         Node : TREE;
      end record;
      package Arm_Vecs is new A83_Vectors (Natural, Case_Arm);
      Arms     : Arm_Vecs.Vector;
      Sw_Cases : Unbounded_String;
      Has_Sw   : Boolean := False;
      Def_Arm  : TREE := CONST_VOID;

      procedure Resolve_Range_Attr_Static
        (RA  : TREE;
         OK  : out Boolean;
         RLo : out Integer_64;
         RHi : out Integer_64)
      is
         Pfx_N : constant TREE := D (AS_NAME, RA);
         Dim_E : constant TREE := D (AS_EXP, RA);
         Dim_N : Natural := 1;
         Pfx_T : TREE := CONST_VOID;
      begin
         OK  := False;
         RLo := 0;
         RHi := 0;
         if not Is_Void_Tree (Dim_E) and then Has_Static_Val (Safe_SM_Value (Dim_E)) then
            Dim_N := Max_Int (1, Natural (Eval_Int64 (Safe_SM_Value (Dim_E))));
         end if;
         if not Is_Void_Tree (Pfx_N) then
            declare
               PDef : constant TREE := Get_Name_Defn (Pfx_N);
            begin
               if not Is_Void_Tree (PDef) and then KIND (PDef) in CLASS_TYPE_NAME then
                  Pfx_T := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, PDef));
               elsif KIND (Pfx_N) in CLASS_EXP then
                  Pfx_T := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_N));
               elsif not Is_Void_Tree (PDef) and then KIND (PDef) in CLASS_OBJECT_NAME then
                  Pfx_T := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, PDef));
               end if;
            end;
         end if;
         if not Is_Void_Tree (Pfx_T) and then KIND (Pfx_T) = DN_CONSTRAINED_ARRAY
           and then not Is_Void_Tree (D (SM_INDEX_SUBTYPE_S, Pfx_T))
         then
            declare
               IL   : SEQ_TYPE := LIST (D (SM_INDEX_SUBTYPE_S, Pfx_T));
               IdxT : TREE := CONST_VOID;
               K_D  : Natural := 0;
            begin
               while not IS_EMPTY (IL) and then K_D < Dim_N loop
                  POP (IL, IdxT);
                  K_D := K_D + 1;
               end loop;
               if K_D = Dim_N and then not Is_Void_Tree (IdxT) then
                  Get_Discrete_Bounds (Subst_Tree (Ctx, IdxT), OK, RLo, RHi);
               end if;
            end;
         end if;
      end Resolve_Range_Attr_Static;
   begin
      while not IS_EMPTY (Alts) loop
         POP (Alts, Alt);
         if KIND (Alt) = DN_ALTERNATIVE then
            declare
               AL     : constant String := Next_Label (Ctx.E, "cas_a");
               CS     : SEQ_TYPE := LIST (D (AS_CHOICE_S, Alt));
               Ch     : TREE;
               Is_Oth : Boolean := False;
            begin
               while not IS_EMPTY (CS) loop
                  POP (CS, Ch);
                  if KIND (Ch) = DN_CHOICE_OTHERS then
                     Is_Oth := True;
                     Def_Arm := Alt;
                  elsif KIND (Ch) = DN_CHOICE_EXP then
                     declare
                        V : constant Integer_64 := Eval_Int64 (Safe_SM_Value (D (AS_EXP, Ch)));
                     begin
                        Has_Sw := True;
                        Append (Sw_Cases, "        .case " & Img (Long_Integer (V)) & ", " & AL & ASCII.LF);
                     end;
                  elsif KIND (Ch) = DN_CHOICE_RANGE then
                     declare
                        DR     : constant TREE := D (AS_DISCRETE_RANGE, Ch);
                        Lo, Hi : Integer_64 := 0;
                        St     : Boolean := False;
                     begin
                        if KIND (DR) = DN_RANGE then
                           if Has_Static_Val (Safe_SM_Value (D (AS_EXP1, DR))) and then
                              Has_Static_Val (Safe_SM_Value (D (AS_EXP2, DR)))
                           then
                              Lo := Eval_Int64 (Safe_SM_Value (D (AS_EXP1, DR)));
                              Hi := Eval_Int64 (Safe_SM_Value (D (AS_EXP2, DR)));
                              St := True;
                           end if;
                        elsif KIND (DR) = DN_DISCRETE_SUBTYPE then
                           declare
                              SI : constant TREE := D (AS_SUBTYPE_INDICATION, DR);
                           begin
                              if KIND (SI) = DN_SUBTYPE_INDICATION and then not Is_Void_Tree (D (AS_CONSTRAINT, SI))
                                and then KIND (D (AS_CONSTRAINT, SI)) = DN_RANGE
                              then
                                 declare
                                    R : constant TREE := D (AS_CONSTRAINT, SI);
                                 begin
                                    if Has_Static_Val (Safe_SM_Value (D (AS_EXP1, R))) and then
                                       Has_Static_Val (Safe_SM_Value (D (AS_EXP2, R)))
                                    then
                                       Lo := Eval_Int64 (Safe_SM_Value (D (AS_EXP1, R)));
                                       Hi := Eval_Int64 (Safe_SM_Value (D (AS_EXP2, R)));
                                       St := True;
                                    end if;
                                 end;
                              elsif KIND (SI) = DN_SUBTYPE_INDICATION and then not Is_Void_Tree (D (AS_CONSTRAINT, SI))
                                and then KIND (D (AS_CONSTRAINT, SI)) = DN_RANGE_ATTRIBUTE
                              then
                                 Resolve_Range_Attr_Static (D (AS_CONSTRAINT, SI), St, Lo, Hi);
                              else
                                 declare
                                    Def : TREE;
                                 begin
                                    if KIND (SI) = DN_SUBTYPE_INDICATION then
                                       Def := Get_Name_Defn (D (AS_NAME, SI));
                                    else
                                       Def := Get_Name_Defn (SI);
                                    end if;
                                    if not Is_Void_Tree (Def) and then KIND (Def) in CLASS_TYPE_NAME then
                                       Get_Discrete_Bounds (Subst_Tree (Ctx, D (SM_TYPE_SPEC, Def)), St, Lo, Hi);
                                    end if;
                                 end;
                              end if;
                           end;
                        elsif KIND (DR) = DN_RANGE_ATTRIBUTE then
                           Resolve_Range_Attr_Static (DR, St, Lo, Hi);
                        end if;
                        if St and then Hi >= Lo then
                           Has_Sw := True;
                           if Hi = Lo then
                              Append (Sw_Cases, "        .case " & Img (Long_Integer (Lo)) & ", " & AL & ASCII.LF);
                           elsif Sel_Uns and then Lo >= 0 then
                              Append (Sw_Cases,
                                "        .range_u " & Img (Long_Integer (Lo)) & ", " &
                                Img (Long_Integer (Hi)) & ", " & AL & ASCII.LF);
                           else
                              Append (Sw_Cases,
                                "        .range_s " & Img (Long_Integer (Lo)) & ", " &
                                Img (Long_Integer (Hi)) & ", " & AL & ASCII.LF);
                           end if;
                        end if;
                     end;
                  end if;
               end loop;
               if not Is_Oth then
                  Arm_Vecs.Append (Arms, (Lbl => To_Unbounded_String (AL), Node => Alt));
               end if;
            end;
         end if;
      end loop;

      if Has_Sw then
         Emit_Term (Ctx.E,
           "switch.i64 " & Sel64 & ", " & L_Def & ASCII.LF &
           To_String (Sw_Cases) &
           "    .endswitch");
      else
         Emit_Term (Ctx.E, "jmp " & L_Def);
      end if;

      for I in 0 .. Arm_Vecs.Length (Arms) - 1 loop
         declare
            A : constant Case_Arm := Arm_Vecs.Element (Arms, I);
         begin
            Emit_Label (Ctx.E, To_String (A.Lbl));
            Emit_Stm_List (Ctx, D (AS_STM_S, A.Node));
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & L_End);
            end if;
         end;
      end loop;

      Emit_Label (Ctx.E, L_Def);

      if not Is_Void_Tree (Def_Arm) then
         Emit_Stm_List (Ctx, D (AS_STM_S, Def_Arm));
      end if;
      if not Is_Terminated (Ctx.E) then
         Emit_Term (Ctx.E, "jmp " & L_End);
      end if;
      Emit_Label (Ctx.E, L_End);
   end Emit_Case_Stm;

   procedure Emit_Loop_Stm (Ctx : Context; Stm : TREE) is
      Iter      : constant TREE := D (AS_ITERATION, Stm);
      Loop_Id   : constant TREE := D (AS_SOURCE_NAME, Stm);
      L_Key     : Unsigned_32 := 0;
      L_End     : constant String := Next_Label (Ctx.E, "lp_end");
      Body_Stms : constant TREE := D (AS_STM_S, Stm);
      Cond_SS   : Boolean;
      Loop_SS   : Boolean;

      procedure Emit_Body_With_SS is
         Mark  : Unbounded_String;
         Dummy : Unbounded_String;
      begin
         if Loop_SS then
            Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", Mark, Nounwind => True);
            Push_Cleanup (Ctx, CK_SS_Mark, To_String (Mark));
         end if;
         Emit_Stm_List (Ctx, Body_Stms);
         if Loop_SS then
            if not Is_Terminated (Ctx.E) then
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (Mark), "", Dummy, Nounwind => True);
            end if;
            Pop_Cleanup (Ctx, CK_SS_Mark);
         end if;
      end Emit_Body_With_SS;
   begin
      if not Is_Void_Tree (Loop_Id) then
         L_Key := Tree_Key (Loop_Id);
      end if;
      Loop_Needs_SS (Ctx, Iter, Body_Stms, Cond_SS, Loop_SS);
      Loop_Vecs.Append (Ctx.Loops, (Label_Key     => L_Key,
                         Exit_Label    => To_Unbounded_String (L_End),
                         Cleanup_Depth => Cleanup_Depth (Ctx)));

      if Is_Void_Tree (Iter) then
         -- Infinite loop
         declare
            L_Top : constant String := Next_Label (Ctx.E, "lp_top");
         begin
            Emit_Term (Ctx.E, "jmp " & L_Top);
            Emit_Label (Ctx.E, L_Top);
            Emit_Body_With_SS;
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & L_Top);
            end if;
         end;

      elsif KIND (Iter) = DN_WHILE then
         declare
            L_Cond : constant String := Next_Label (Ctx.E, "wh_c");
            L_Body : constant String := Next_Label (Ctx.E, "wh_b");
         begin
            Emit_Term (Ctx.E, "jmp " & L_Cond);
            Emit_Label (Ctx.E, L_Cond);
            declare
               CMark : Unbounded_String;
               Dummy : Unbounded_String;
            begin
               if Cond_SS then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", CMark, Nounwind => True);
               end if;
               declare
                  C  : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Iter));
                  CR : constant String := Emit_Scalar_Coerce (Ctx, To_String (C.Reg), To_String (C.Pir_Type), "i8");
               begin
                  if Cond_SS then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (CMark), "", Dummy, Nounwind => True);
                  end if;
                  Emit_Term (Ctx.E, "br " & CR & ", " & L_Body & ", " & L_End);
               end;
            end;
            Emit_Label (Ctx.E, L_Body);
            Emit_Body_With_SS;
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & L_Cond);
            end if;
         end;

      elsif KIND (Iter) = DN_FOR or else KIND (Iter) = DN_REVERSE then
         declare
            Is_Rev          : constant Boolean := KIND (Iter) = DN_REVERSE;
            Iter_Id         : constant TREE := D (AS_SOURCE_NAME, Iter);
            Rng_Node        : constant TREE := D (AS_DISCRETE_RANGE, Iter);
            PT, Lo_R, Hi_R  : Unbounded_String;
            Start_R, Stop_R : Unbounded_String;
            Empty_C         : constant String := Next_Reg (Ctx.E, "femp");
            L_Body          : constant String := Next_Label (Ctx.E, "for_b");
            L_Step          : constant String := Next_Label (Ctx.E, "for_s");
            Var_Reg         : constant String := Next_Reg (Ctx.E, "iv");
            Cur_V           : constant String := Next_Reg (Ctx.E, "fv");
            Done_C          : constant String := Next_Reg (Ctx.E, "fdone");
            Next_V          : constant String := Next_Reg (Ctx.E, "fnx");
            Ada_T           : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Iter_Id));
            Iter_Al         : Natural := 1;
            VInfo           : Var_Info;
         begin
            Emit_Discrete_Range (Ctx, Rng_Node, PT, Lo_R, Hi_R);
            -- Allocate loop variable in entry (promotable to SSA register by mem2reg!)
            Iter_Al := Max_Int (1, Int_Bits_Of_Pir (To_String (PT)) / 8);
            Emit_Entry_Alloca (Ctx.E, Var_Reg & " = alloca " & To_String (PT) & ", align " & Img (Iter_Al));
            Emit_Dbg_Var (Ctx, Iter_Id, Ada_T, Var_Reg, Is_Addr => True);
            VInfo.Kind       := VK_Local_Alloca;
            VInfo.Pir_Name   := To_Unbounded_String (Var_Reg);
            VInfo.Pir_Type   := PT;
            VInfo.Ada_Type   := Ada_T;
            VInfo.Align      := Iter_Al;
            VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
            -- Record static & dynamic array-bound provenance on read-only Ada loop parameter
            -- for sound bounds-check elimination!
            declare
               procedure Infer_Arr_Bound
                 (E       : TREE;
                  Want_Lo : Boolean;
                  Arr_Key : out Unsigned_32;
                  Arr_Dim : out Natural;
                  Depth   : Natural := 0)
               is
               begin
                  Arr_Key := 0;
                  Arr_Dim := 0;
                  if Is_Void_Tree (E) or else Depth > 4 then
                     return;
                  end if;
                  if KIND (E) = DN_PARENTHESIZED then
                     Infer_Arr_Bound (D (AS_EXP, E), Want_Lo, Arr_Key, Arr_Dim, Depth + 1);
                     return;
                  elsif KIND (E) = DN_ATTRIBUTE then
                     declare
                        AID : constant TREE := D (AS_USED_NAME_ID, E);
                        Pfx : constant TREE := D (AS_NAME, E);
                        Arg : constant TREE := D (AS_EXP, E);
                        Dim : Natural := 1;
                        K   : Unsigned_32;
                     begin
                        if not Is_Void_Tree (AID) then
                           declare
                              AName : constant String := Sym_Name (AID);
                           begin
                              if (Want_Lo and then AName = "FIRST")
                                or else (not Want_Lo and then AName = "LAST")
                              then
                                 if not Is_Void_Tree (Arg) then
                                    if Has_Static_Val (Safe_SM_Value (Arg)) then
                                       declare
                                          DV : constant Integer_64 := Eval_Int64 (Safe_SM_Value (Arg));
                                       begin
                                          if DV >= 1 and then DV <= Integer_64 (Max_Array_Dims) then
                                             Dim := Natural (DV);
                                          else
                                             return;
                                          end if;
                                       end;
                                    else
                                       return;
                                    end if;
                                 end if;
                                 K := Extract_Immut_Arr_Key (Ctx, Pfx);
                                 if K /= 0 then
                                    Arr_Key := K;
                                    Arr_Dim := Dim;
                                 end if;
                              end if;
                           end;
                        end if;
                     end;
                  elsif KIND (E) = DN_USED_OBJECT_ID then
                     declare
                        DK : constant Unsigned_32 :=
                          Tree_Key (Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, E))));
                     begin
                        if Var_Maps.Contains (Ctx.Vars, DK) then
                           declare
                              VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, DK);
                           begin
                              if Want_Lo and then VI.Lo_Arr_Key /= 0 then
                                 Arr_Key := VI.Lo_Arr_Key;
                                 Arr_Dim := VI.Lo_Arr_Dim;
                              elsif not Want_Lo and then VI.Hi_Arr_Key /= 0 then
                                 Arr_Key := VI.Hi_Arr_Key;
                                 Arr_Dim := VI.Hi_Arr_Dim;
                              end if;
                           end;
                        end if;
                     end;
                  elsif Ctx.Enable_Checks and then KIND (E) = DN_FUNCTION_CALL then
                     declare
                        FN_Def : constant TREE :=
                          Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, E))));
                        ET     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, E));
                     begin
                        if not Is_Void_Tree (FN_Def)
                          and then KIND (FN_Def) = DN_BLTN_OPERATOR_ID
                          and then not Is_Void_Tree (ET)
                          and then Is_Integer_Type (ET)
                        then
                           declare
                              Op_P   : constant Integer := DI (SM_OPERATOR, FN_Def);
                              NP     : constant TREE := D (SM_NORMALIZED_PARAM_S, E);
                              PL     : SEQ_TYPE;
                              A1, A2 : TREE := CONST_VOID;
                              CV     : Integer_64;
                              Ovf    : Boolean;
                           begin
                              if (Want_Lo and then Op_P = 13) or else (not Want_Lo and then Op_P = 14) then
                                 if not Is_Void_Tree (NP) and then not IS_EMPTY (LIST (NP)) then
                                    PL := LIST (NP);
                                 else
                                    PL := LIST (D (AS_GENERAL_ASSOC_S, E));
                                 end if;
                                 if not IS_EMPTY (PL) then POP (PL, A1); end if;
                                 if not IS_EMPTY (PL) then POP (PL, A2); end if;
                                 if not Is_Void_Tree (A1) and then (KIND (A1) = DN_ASSOC or else KIND (A1) = DN_NAMED) then
                                    A1 := D (AS_EXP, A1);
                                 end if;
                                 if not Is_Void_Tree (A2) and then (KIND (A2) = DN_ASSOC or else KIND (A2) = DN_NAMED) then
                                    A2 := D (AS_EXP, A2);
                                 end if;
                                 if not Is_Void_Tree (A1) and then not Is_Void_Tree (A2) then
                                    if Has_Static_Val (Safe_SM_Value (A2)) then
                                       Eval_Int64_Checked (Safe_SM_Value (A2), CV, Ovf);
                                       if not Ovf and then CV >= 0 then
                                          Infer_Arr_Bound (A1, Want_Lo, Arr_Key, Arr_Dim, Depth + 1);
                                       end if;
                                    elsif Want_Lo and then Op_P = 13 and then Has_Static_Val (Safe_SM_Value (A1)) then
                                       Eval_Int64_Checked (Safe_SM_Value (A1), CV, Ovf);
                                       if not Ovf and then CV >= 0 then
                                          Infer_Arr_Bound (A2, Want_Lo, Arr_Key, Arr_Dim, Depth + 1);
                                       end if;
                                    end if;
                                 end if;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end Infer_Arr_Bound;
            begin
               if KIND (Rng_Node) = DN_RANGE then
                  declare
                     E1 : constant TREE := D (AS_EXP1, Rng_Node);
                     E2 : constant TREE := D (AS_EXP2, Rng_Node);
                     V1 : constant TREE := Safe_SM_Value (E1);
                     V2 : constant TREE := Safe_SM_Value (E2);
                  begin
                     if Has_Static_Val (V1) and then Has_Static_Val (V2) then
                        VInfo.Has_Static_Rng := True;
                        VInfo.Rng_Lo := Eval_Int64 (V1);
                        VInfo.Rng_Hi := Eval_Int64 (V2);
                     end if;
                     Infer_Arr_Bound (E1, True, VInfo.Lo_Arr_Key, VInfo.Lo_Arr_Dim);
                     Infer_Arr_Bound (E2, False, VInfo.Hi_Arr_Key, VInfo.Hi_Arr_Dim);
                  end;
               elsif KIND (Rng_Node) = DN_RANGE_ATTRIBUTE then
                  declare
                     Pfx : constant TREE := D (AS_NAME, Rng_Node);
                     Arg : constant TREE := D (AS_EXP, Rng_Node);
                     Dim : Natural := 1;
                     OkD : Boolean := True;
                     K   : Unsigned_32;
                  begin
                     if not Is_Void_Tree (Arg) then
                        if Has_Static_Val (Safe_SM_Value (Arg)) then
                           declare
                              DV : constant Integer_64 := Eval_Int64 (Safe_SM_Value (Arg));
                           begin
                              if DV >= 1 and then DV <= Integer_64 (Max_Array_Dims) then
                                 Dim := Natural (DV);
                              else
                                 OkD := False;
                              end if;
                           end;
                        else
                           OkD := False;
                        end if;
                     end if;
                     if OkD then
                        K := Extract_Immut_Arr_Key (Ctx, Pfx);
                        if K /= 0 then
                           VInfo.Lo_Arr_Key := K;
                           VInfo.Lo_Arr_Dim := Dim;
                           VInfo.Hi_Arr_Key := K;
                           VInfo.Hi_Arr_Dim := Dim;
                        end if;
                     end if;
                  end;
               elsif KIND (Rng_Node) = DN_DISCRETE_SUBTYPE then
                  declare
                     SI : constant TREE := D (AS_SUBTYPE_INDICATION, Rng_Node);
                     CN : TREE := CONST_VOID;
                  begin
                     if not Is_Void_Tree (SI) and then KIND (SI) = DN_SUBTYPE_INDICATION then
                        CN := D (AS_CONSTRAINT, SI);
                     end if;
                     if not Is_Void_Tree (CN) and then KIND (CN) = DN_RANGE then
                        declare
                           V1 : constant TREE := Safe_SM_Value (D (AS_EXP1, CN));
                           V2 : constant TREE := Safe_SM_Value (D (AS_EXP2, CN));
                        begin
                           if Has_Static_Val (V1) and then Has_Static_Val (V2) then
                              VInfo.Has_Static_Rng := True;
                              VInfo.Rng_Lo := Eval_Int64 (V1);
                              VInfo.Rng_Hi := Eval_Int64 (V2);
                           end if;
                        end;
                     elsif Is_Void_Tree (CN) and then not Is_Void_Tree (SI) then
                        declare
                           NM     : TREE := SI;
                           Def    : TREE := CONST_VOID;
                           TS     : TREE := CONST_VOID;
                           RTS    : TREE := CONST_VOID;
                           St     : Boolean := False;
                           Lo, Hi : Integer_64 := 0;
                           SR_Inf : Saved_Range_Info;
                           SR_Fnd : Boolean := False;
                        begin
                           if KIND (SI) = DN_SUBTYPE_INDICATION then
                              NM := D (AS_NAME, SI);
                           end if;
                           if not Is_Void_Tree (NM) then
                              Def := Get_Name_Defn (NM);
                           end if;
                           if not Is_Void_Tree (Def) then
                              TS := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Def));
                              RTS := Resolve_Type_Spec (TS);
                           end if;
                           if not Is_Void_Tree (RTS) then
                              Try_Lookup_Saved_Range (Ctx, RTS, SR_Inf, SR_Fnd);
                              if not SR_Fnd then
                                 Get_Discrete_Bounds_Ctx (Ctx, TS, St, Lo, Hi);
                                 if St then
                                    VInfo.Has_Static_Rng := True;
                                    VInfo.Rng_Lo := Lo;
                                    VInfo.Rng_Hi := Hi;
                                 end if;
                              end if;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
            VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Tree_Key (Iter_Id));
            Var_Maps.Include (Ctx.Vars, Tree_Key (Iter_Id), VInfo);
            Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Var_Reg);

            if Is_Rev then
               Start_R := Hi_R;
            else
               Start_R := Lo_R;
            end if;
            if Is_Rev then
               Stop_R := Lo_R;
            else
               Stop_R := Hi_R;
            end if;

            -- Check if upper/lower bound is statically safe from wrap (enables canonical 2-block loop for loop_vec/rotate!)
            declare
               Can_Fast  : Boolean := False;
               Widen_I64 : Boolean := False;
               Has_Lim   : Boolean := False;
               Limit_V   : Integer_64 := 0;
               Is_Uns    : constant Boolean := Is_Unsigned_Scalar (Ada_T, To_String (PT));
               Step_Fl   : constant String := A83_Strings.Sel_Str (Is_Uns, "", " [unsafe_s]");
               -- P6-W6.4: Use emitted PIR type width, not Ada_T width (Emit_Discrete_Range may widen PT!)
               Bits      : constant Natural := Int_Bits_Of_Pir (To_String (PT));
            begin
               if VInfo.Has_Static_Rng then
                  Has_Lim := True;
                  if Is_Rev then
                     Limit_V := VInfo.Rng_Lo;
                  else
                     Limit_V := VInfo.Rng_Hi;
                  end if;
               elsif KIND (Rng_Node) = DN_RANGE then
                  declare
                     Bound_N  : TREE;
                     RLo, RHi : Integer_64 := 0;
                  begin
                     if Is_Rev then
                        Bound_N := D (AS_EXP1, Rng_Node);
                     else
                        Bound_N := D (AS_EXP2, Rng_Node);
                     end if;
                     Infer_Static_Int_Range (Ctx, Bound_N, Has_Lim, RLo, RHi);
                     if Has_Lim then
                        if Is_Rev then
                           Limit_V := RLo;
                        else
                           Limit_V := RHi;
                        end if;
                     end if;
                  end;
               end if;
               if Has_Lim then
                  if Is_Uns then
                     if not Is_Rev then
                        if (Bits = 8 and then Limit_V < 255)
                          or else (Bits = 16 and then Limit_V < 65535)
                          or else (Bits = 32 and then Limit_V < 2147483647)
                        then
                           Can_Fast := True;
                        end if;
                     else
                        if Limit_V > 0 then
                           Can_Fast := True;
                        end if;
                     end if;
                  elsif not Is_Rev then
                     if (Bits = 32 and then Limit_V < 2147483647)
                       or else (Bits = 64 and then Limit_V < Integer_64'Last)
                       or else (Bits = 16 and then Limit_V < 32767)
                       or else (Bits = 8 and then Limit_V < 127)
                     then
                        Can_Fast := True;
                     end if;
                  else
                     if (Bits = 32 and then Limit_V > -2147483648)
                       or else (Bits = 64 and then Limit_V > Integer_64'First)
                       or else (Bits = 16 and then Limit_V > -32768)
                       or else (Bits = 8 and then Limit_V > -128)
                     then
                        Can_Fast := True;
                     end if;
                  end if;
               end if;

               -- On 64-bit targets, widen <64-bit loop IVs to i64 so dynamic bounds cannot wrap
               -- and array indices A(I) avoid per-iteration trunc+sxtw; keep native width on <=32-bit targets!
               if Target_Ptr_Bytes (Ctx) = 8 and then Bits > 0 and then Bits < 64 then
                  Widen_I64 := True;
                  Can_Fast  := True;
               elsif not Can_Fast then
                  if Bits = 64 and then not Is_Uns
                    and then not Is_Void_Tree (Ada_T) and then Is_Discrete_Type (Ada_T)
                    and then Scalar_Bits (Subst_Base_Type (Ctx, Ada_T)) <= 32
                  then
                     Can_Fast := True;
                  end if;
               end if;

               if Can_Fast then
                  declare
                     L_Hdr     : constant String := Next_Label (Ctx.E, "for_h");
                     Cmp_C     : constant String := Next_Reg (Ctx.E, "fcmp");
                     IV_PT     : constant String := A83_Strings.Sel_Str (Widen_I64, "i64", To_String (PT));
                     IV_Uns    : constant Boolean := (not Widen_I64) and then Is_Uns;
                     IV_Step_F : constant String := A83_Strings.Sel_Str (IV_Uns, "", " [unsafe_s]");
                     Cmp_Op    : constant String :=
                       A83_Strings.Sel_Str
                         (IV_Uns,
                          A83_Strings.Sel_Str (Is_Rev, "cmp_ge_u.", "cmp_le_u."),
                          A83_Strings.Sel_Str (Is_Rev, "cmp_ge_s.", "cmp_le_s."));
                     IV_Start  : Unbounded_String;
                     IV_Stop   : Unbounded_String;
                  begin
                     if Widen_I64 then
                        IV_Start := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Start_R), To_String (PT), "i64", Is_Unsigned => Is_Uns));
                        IV_Stop  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Stop_R), To_String (PT), "i64", Is_Unsigned => Is_Uns));
                        VInfo.Loop_I64_Reg := To_Unbounded_String (Cur_V);
                        Var_Maps.Include (Ctx.Vars, Tree_Key (Iter_Id), VInfo);
                     else
                        IV_Start := Start_R;
                        IV_Stop  := Stop_R;
                     end if;
                     Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & To_String (IV_Start) & ")");
                     Emit_Label (Ctx.E, L_Hdr, Cur_V & ": " & IV_PT);
                     Emit_Inst (Ctx.E, Cmp_C & " = " & Cmp_Op & IV_PT & " " & Cur_V & ", " & To_String (IV_Stop));
                     Emit_Term (Ctx.E, "br " & Cmp_C & ", " & L_Body & ", " & L_End);
                     Emit_Label (Ctx.E, L_Body);
                     declare
                        Store_V : Unbounded_String;
                     begin
                        if Widen_I64 then
                           Store_V := To_Unbounded_String (Emit_Int_Convert (Ctx, Cur_V, "i64", To_String (PT)));
                        else
                           Store_V := To_Unbounded_String (Cur_V);
                        end if;
                        declare
                           Enc_I : constant String := Emit_Mem_Encode_Scalar (Ctx, To_String (Store_V), To_String (PT), Ada_T);
                        begin
                           Emit_Inst (Ctx.E, "store." & To_String (PT) & " " & Enc_I & ", " & Var_Reg & ", align " & Img (Iter_Al));
                        end;
                     end;
                     Emit_Body_With_SS;
                     if not Is_Terminated (Ctx.E) then
                        if Is_Rev then
                           Emit_Inst (Ctx.E, Next_V & " = sub." & IV_PT & " " & Cur_V & ", 1" & IV_Step_F);
                        else
                           Emit_Inst (Ctx.E, Next_V & " = add." & IV_PT & " " & Cur_V & ", 1" & IV_Step_F);
                        end if;
                        Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Next_V & ")");
                     end if;
                  end;
               else
                  -- For dynamic loops bounded by a live array object (A'Range / A'First..A'Last)
                  -- on <=32-bit targets, use a canonical 2-block 0-based trip counter `k in 0 .. Len-1`
                  -- with `Cur = Lo + k` (or `Hi - k` for reverse). This is 100% wrap-safe even at
                  -- Type'Last / Type'First AND lets pirc GVN/BCE/unroll prove exact bounds & unroll!
                  declare
                     Use_Zero_Based : constant Boolean :=
                       Target_Ptr_Bytes (Ctx) <= 4
                       and then not Is_Uns
                       and then (To_String (PT) = "i32" or else To_String (PT) = "i16")
                       and then VInfo.Lo_Arr_Key /= 0
                       and then VInfo.Lo_Arr_Key = VInfo.Hi_Arr_Key
                       and then VInfo.Lo_Arr_Dim = VInfo.Hi_Arr_Dim;
                  begin
                     if Use_Zero_Based then
                        declare
                           PT_S  : constant String := To_String (PT);
                           Ge_C  : constant String := Next_Reg (Ctx.E, "fge");
                           Dif   : constant String := Next_Reg (Ctx.E, "fdif");
                           Cnt1  : constant String := Next_Reg (Ctx.E, "fc1");
                           Len_R : constant String := Next_Reg (Ctx.E, "flen");
                           L_Hdr : constant String := Next_Label (Ctx.E, "for_h");
                           K_Reg : constant String := Next_Reg (Ctx.E, "fk");
                           Cmp_C : constant String := Next_Reg (Ctx.E, "fcmp");
                        begin
                           Emit_Inst (Ctx.E, Ge_C  & " = cmp_ge_s." & PT_S & " " & To_String (Hi_R) & ", " & To_String (Lo_R));
                           Emit_Inst (Ctx.E, Dif   & " = sub." & PT_S & " " & To_String (Hi_R) & ", " & To_String (Lo_R));
                           Emit_Inst (Ctx.E, Cnt1  & " = add." & PT_S & " " & Dif & ", 1");
                           Emit_Inst (Ctx.E, Len_R & " = select." & PT_S & " " & Ge_C & ", " & Cnt1 & ", 0");
                           Emit_Term (Ctx.E, "jmp " & L_Hdr & "(0)");
                           Emit_Label (Ctx.E, L_Hdr, K_Reg & ": " & PT_S);
                           Emit_Inst (Ctx.E, Cmp_C & " = cmp_lt_s." & PT_S & " " & K_Reg & ", " & Len_R);
                           Emit_Term (Ctx.E, "br " & Cmp_C & ", " & L_Body & ", " & L_End);
                           Emit_Label (Ctx.E, L_Body);
                           if Is_Rev then
                              Emit_Inst (Ctx.E, Cur_V & " = sub." & PT_S & " " & To_String (Hi_R) & ", " & K_Reg & " [unsafe_s]");
                           else
                              Emit_Inst (Ctx.E, Cur_V & " = add." & PT_S & " " & To_String (Lo_R) & ", " & K_Reg & " [unsafe_s]");
                           end if;
                           declare
                              Enc_I : constant String := Emit_Mem_Encode_Scalar (Ctx, Cur_V, PT_S, Ada_T);
                           begin
                              Emit_Inst (Ctx.E, "store." & PT_S & " " & Enc_I & ", " & Var_Reg & ", align " & Img (Iter_Al));
                           end;
                           Emit_Body_With_SS;
                           if not Is_Terminated (Ctx.E) then
                              Emit_Inst (Ctx.E, Next_V & " = add." & PT_S & " " & K_Reg & ", 1 [unsafe_s]");
                              Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Next_V & ")");
                           end if;
                        end;
                     else
                        -- Wrap-safe loop when bound is dynamic or equals Type'Last / Type'First!
                        declare
                           Gt_Op : constant String := A83_Strings.Sel_Str (Is_Uns, "cmp_gt_u.", "cmp_gt_s.");
                        begin
                           Emit_Inst (Ctx.E, Empty_C & " = " & Gt_Op & To_String (PT) & " " & To_String (Lo_R) & ", " & To_String (Hi_R));
                           Emit_Term (Ctx.E, "br " & Empty_C & ", " & L_End & ", " & L_Body & "(" & To_String (Start_R) & ")");

                           Emit_Label (Ctx.E, L_Body, Cur_V & ": " & To_String (PT));
                           declare
                              Enc_I : constant String := Emit_Mem_Encode_Scalar (Ctx, Cur_V, To_String (PT), Ada_T);
                           begin
                              Emit_Inst (Ctx.E, "store." & To_String (PT) & " " & Enc_I & ", " & Var_Reg & ", align " & Img (Iter_Al));
                           end;
                           Emit_Body_With_SS;
                           if not Is_Terminated (Ctx.E) then
                              -- Use ordered continuation check (Cur < Stop / Cur > Stop) instead of cmp_eq
                              -- so wrap-safety at Type'Last/Type'First is preserved AND pirc GVN/BCE/unroll
                              -- can prove exact inductive [Lo, Hi] bounds on the loop variable!
                              declare
                                 Cont_Op : constant String :=
                                   A83_Strings.Sel_Str
                                     (Is_Uns,
                                      A83_Strings.Sel_Str (Is_Rev, "cmp_gt_u.", "cmp_lt_u."),
                                      A83_Strings.Sel_Str (Is_Rev, "cmp_gt_s.", "cmp_lt_s."));
                              begin
                                 Emit_Inst (Ctx.E, Done_C & " = " & Cont_Op & To_String (PT) & " " & Cur_V & ", " & To_String (Stop_R));
                                 Emit_Term (Ctx.E, "br " & Done_C & ", " & L_Step & ", " & L_End);
                              end;
                              Emit_Label (Ctx.E, L_Step);
                              if Is_Rev then
                                 Emit_Inst (Ctx.E, Next_V & " = sub." & To_String (PT) & " " & Cur_V & ", 1" & Step_Fl);
                              else
                                 Emit_Inst (Ctx.E, Next_V & " = add." & To_String (PT) & " " & Cur_V & ", 1" & Step_Fl);
                              end if;
                              Emit_Term (Ctx.E, "jmp " & L_Body & "(" & Next_V & ")");
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end;
      end if;

      Loop_Vecs.Delete_Last (Ctx.Loops);
      Emit_Label (Ctx.E, L_End);
   end Emit_Loop_Stm;

   -- =========================================================================
   -- Per-Statement Emission Procedures (Decomposed from Emit_Stm)
   -- =========================================================================

   procedure Emit_Assign_Stm (Ctx : Context; Stm : TREE) is
      LHS_Node : constant TREE := D (AS_NAME, Stm);
      RHS_Node : constant TREE := D (AS_EXP, Stm);

      -- Check if RHS is an aggregate containing `others` (within array dims only!) assigned to an
      -- unconstrained/dynamic array LHS (needs LHS's bounds in a temp buffer
      -- to preserve LRM 5.2 exception safety & non-aliasing!).
      function Agg_Has_Others (AN : TREE; Rem_D : Natural) return Boolean is
      begin
         if Rem_D = 0 or else Is_Void_Tree (AN) or else KIND (AN) /= DN_AGGREGATE then
            return False;
         end if;
         declare
            AL : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, AN));
            IT : TREE;
         begin
            while not IS_EMPTY (AL) loop
               POP (AL, IT);
               if KIND (IT) = DN_ASSOC or else KIND (IT) = DN_NAMED then
                  declare
                     CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, IT));
                     Ch : TREE;
                  begin
                     while not IS_EMPTY (CS) loop
                        POP (CS, Ch);
                        if KIND (Ch) = DN_CHOICE_OTHERS then
                           return True;
                        end if;
                     end loop;
                  end;
                  if Rem_D > 1 and then Agg_Has_Others (D (AS_EXP, IT), Rem_D - 1) then
                     return True;
                  end if;
               else
                  if Rem_D > 1 and then Agg_Has_Others (IT, Rem_D - 1) then
                     return True;
                  end if;
               end if;
            end loop;
         end;
         return False;
      end Agg_Has_Others;

      function Tree_Refs_Var_Or_Renaming (Node : TREE; Target_Key : Unsigned_32) return Boolean is
         K : NODE_NAME;
      begin
         if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 then
            return False;
         end if;
         K := KIND (Node);
         if K not in CLASS_ALL_SOURCE then
            return False;
         end if;
         if K = DN_USED_OBJECT_ID or else K = DN_USED_NAME_ID then
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Node)));
            begin
               if not Is_Void_Tree (Def) then
                  if Tree_Key (Def) = Target_Key then
                     return True;
                  end if;
                  if KIND (Def) = DN_VARIABLE_ID and then DB (SM_RENAMES_OBJ, Def) then
                     return True;
                  end if;
               end if;
            end;
            return False;
         end if;
         if ARITY (Node) = ARBITRARY then
            declare
               L  : SEQ_TYPE := LIST (Node);
               It : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, It);
                  if Tree_Refs_Var_Or_Renaming (It, Target_Key) then
                     return True;
                  end if;
               end loop;
            end;
         else
            for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
               if Tree_Refs_Var_Or_Renaming (DABS (I, Node), Target_Key) then
                  return True;
               end if;
            end loop;
         end if;
         return False;
      end Tree_Refs_Var_Or_Renaming;

      function Subp_Takes_Var_Address (Node : TREE; Target_Key : Unsigned_32) return Boolean is
         K : NODE_NAME;
      begin
         if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 then
            return False;
         end if;
         K := KIND (Node);
         if K not in CLASS_ALL_SOURCE then
            return False;
         end if;
         if K = DN_ATTRIBUTE then
            declare
               AN : constant TREE := D (AS_USED_NAME_ID, Node);
            begin
               if not Is_Void_Tree (AN) and then Sym_Name (AN) = "ADDRESS" then
                  if Tree_Refs_Var_Or_Renaming (D (AS_NAME, Node), Target_Key) then
                     return True;
                  end if;
               end if;
            end;
         end if;
         if ARITY (Node) = ARBITRARY then
            declare
               L  : SEQ_TYPE := LIST (Node);
               It : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, It);
                  if Subp_Takes_Var_Address (It, Target_Key) then
                     return True;
                  end if;
               end loop;
            end;
         else
            for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
               if Subp_Takes_Var_Address (DABS (I, Node), Target_Key) then
                  return True;
               end if;
            end loop;
         end if;
         return False;
      end Subp_Takes_Var_Address;

      function Can_Elide_Assign_Retbuf return Boolean is
         Unw_RHS : TREE := RHS_Node;
      begin
         if Has_User_Handler (Ctx) or else Ctx.Cur_Subp_Key = 0 then
            return False;
         end if;
         while not Is_Void_Tree (Unw_RHS) and then KIND (Unw_RHS) = DN_PARENTHESIZED loop
            Unw_RHS := D (AS_EXP, Unw_RHS);
         end loop;
         if Is_Void_Tree (Unw_RHS)
           or else (KIND (Unw_RHS) /= DN_FUNCTION_CALL and then KIND (Unw_RHS) /= DN_NULLARY_CALL)
         then
            return False;
         end if;
         if Is_Void_Tree (LHS_Node) or else KIND (LHS_Node) /= DN_USED_OBJECT_ID then
            return False;
         end if;
         declare
            LDef : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (LHS_Node)));
         begin
            if Is_Void_Tree (LDef) or else KIND (LDef) /= DN_VARIABLE_ID
              or else DB (SM_RENAMES_OBJ, LDef)
              or else not Is_Void_Tree (D (SM_ADDRESS, LDef))
            then
               return False;
            end if;
            declare
               LKey : constant Unsigned_32 := Tree_Key (LDef);
            begin
               if not Var_Maps.Contains (Ctx.Vars, LKey) then
                  return False;
               end if;
               declare
                  LV : constant Var_Info := Var_Maps.Element (Ctx.Vars, LKey);
               begin
                  if LV.Kind /= VK_Local_Alloca
                    or else LV.Owner_Subp /= Ctx.Cur_Subp_Key
                    or else LV.Captured_Slot > 0
                    or else LV.Is_Shared or else LV.Is_Bitfield
                    or else LV.Is_Bit_Elem or else LV.Has_Bit_Off
                    or else LV.Is_Display_Sym
                  then
                     return False;
                  end if;
               end;
               if Tree_Refs_Var_Or_Renaming (RHS_Node, LKey) then
                  return False;
               end if;
               if Subp_Takes_Var_Address (Ctx.Cur_Subp_Node, LKey) then
                  return False;
               end if;
               return True;
            end;
         end;
      end Can_Elide_Assign_Retbuf;

      procedure Emit_Record_Assign_Disc_Checks (LHS : Expr_Val; RHS : Expr_Val) is
         Rec_Ov : Var_Saved_Overlay;
      begin
         Push_Var_Saved_Overlay (Ctx, LHS_Node, LHS.Ada_Type, Rec_Ov);
         Emit_Discriminant_Check (Ctx, To_String (RHS.Reg), LHS.Ada_Type, Is_Access => False);
         Pop_Var_Saved_Overlay (Ctx, Rec_Ov);
         -- LRM 3.7.2(4) / 5.2(4) (P3-3.1, P3-3.3): DN_ALL dereference, constrained record components
         -- (including discriminant-dependent O.Inner := Bad!), records without default discriminants,
         -- and constrained IN OUT/OUT/renamed records must preserve LHS's existing discriminants!
         if not Ctx.Enable_Checks then
            return;
         end if;
         declare
            LHS_RT      : constant TREE := Subst_Resolve_Type (Ctx, LHS.Ada_Type);
            BT          : constant TREE := Subst_Base_Type (Ctx, LHS.Ada_Type);
            DS          : TREE := CONST_VOID;
            Must_Match  : Boolean :=
              KIND (LHS_Node) = DN_ALL
              or else (not Is_Void_Tree (LHS_RT) and then KIND (LHS_RT) = DN_CONSTRAINED_RECORD);
            Dyn_Con_Reg : Unbounded_String;
         begin
            if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
               DS := D (SM_DISCRIMINANT_S, BT);
            end if;
            if not Must_Match and then Is_Non_Component_Object_Name (Ctx, LHS_Node) then
               declare
                  LDef : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (LHS_Node)));
               begin
                  if not Is_Void_Tree (LDef) and then Var_Maps.Contains (Ctx.Vars, Tree_Key (LDef)) then
                     declare
                        LVInfo : constant Var_Info := Var_Maps.Element (Ctx.Vars, Tree_Key (LDef));
                     begin
                        if LVInfo.Owner_Subp = Ctx.Cur_Subp_Key and then Length (LVInfo.Constrained_Reg) > 0 then
                           Dyn_Con_Reg := LVInfo.Constrained_Reg;
                        elsif Length (LVInfo.Con_Global) > 0 then
                           declare
                              CGA : constant String := Emit_Sym_Addr (Ctx, To_String (LVInfo.Con_Global), LVInfo.Is_Display_Sym, "dcga");
                              CGV : constant String := Next_Reg (Ctx.E, "dcgv");
                           begin
                              Emit_Inst (Ctx.E, CGV & " = load.i8 " & CGA & ", align 1");
                              Dyn_Con_Reg := To_Unbounded_String (CGV);
                           end;
                        elsif LVInfo.Con_Captured_Slot > 0 and then LVInfo.Owner_Subp /= 0 and then LVInfo.Owner_Subp /= Ctx.Cur_Subp_Key then
                           declare
                              CFP : constant String := Emit_Captured_Slot_Ptr (Ctx, LVInfo.Owner_Subp, LVInfo.Con_Captured_Slot);
                              CCP : constant String := Next_Reg (Ctx.E, "dccp");
                              CCV : constant String := Next_Reg (Ctx.E, "dccv");
                           begin
                              Emit_Inst (Ctx.E, CCP & " = load.ptr " & CFP & ", align " & Al_Ptr (Ctx));
                              Emit_Inst (Ctx.E, CCV & " = load.i8 " & CCP & ", align 1");
                              Dyn_Con_Reg := To_Unbounded_String (CCV);
                           end;
                        end if;
                     end;
                  elsif not Is_Void_Tree (LDef)
                    and then ((KIND (LDef) = DN_VARIABLE_ID and then DB (SM_RENAMES_OBJ, LDef)
                               and then (Is_Library_Level (LDef) or else Ctx.In_Subunit))
                              or else (KIND (LDef) = DN_OUT_ID or else KIND (LDef) = DN_IN_OUT_ID))
                  then
                     -- Cross-unit library renaming (@ada_rnc__) or subunit parent record formal (@ada_con__)
                     Dyn_Con_Reg := To_Unbounded_String (Emit_Actual_Constrained (Ctx, LHS_Node));
                  end if;
               end;
            end if;
            if not Must_Match and then Length (Dyn_Con_Reg) = 0
              and then not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS))
            then
               -- Records without default discriminants are always constrained
               declare
                  DL : SEQ_TYPE := LIST (DS);
                  DD : TREE;
               begin
                  POP (DL, DD);
                  if KIND (DD) = DN_DSCRMT_DECL and then Is_Void_Tree (D (AS_EXP, DD)) then
                     declare
                        NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                        DID : TREE;
                     begin
                        if not IS_EMPTY (NS) then
                           POP (NS, DID);
                           if Is_Void_Tree (D (SM_INIT_EXP, DID)) then
                              Must_Match := True;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;
            if (Must_Match or else Length (Dyn_Con_Reg) > 0)
              and then not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS))
            then
               declare
                  RTI    : constant Type_Info := Get_Type_Info (Ctx, BT);
                  DL     : SEQ_TYPE := LIST (DS);
                  DD     : TREE;
                  FIdx   : Natural := 0;
                  L_Skip : Unbounded_String;
               begin
                  if not Must_Match and then Length (Dyn_Con_Reg) > 0 then
                     declare
                        L_Do : constant String := Next_Label (Ctx.E, "dcd");
                     begin
                        L_Skip := To_Unbounded_String (Next_Label (Ctx.E, "dcs"));
                        Emit_Term (Ctx.E, "br " & To_String (Dyn_Con_Reg) & ", " & L_Do & ", " & To_String (L_Skip));
                        Emit_Label (Ctx.E, L_Do);
                     end;
                  end if;
                  while not IS_EMPTY (DL) loop
                     POP (DL, DD);
                     if KIND (DD) = DN_DSCRMT_DECL then
                        declare
                           NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                           DID : TREE;
                        begin
                           while not IS_EMPTY (NS) loop
                              POP (NS, DID);
                              declare
                                 DT    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, DID));
                                 DTI_D : constant Type_Info := Get_Type_Info (Ctx, DT);
                                 DK_D  : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, BT, DID);
                                 DFE   : Field_Entry;
                                 LV    : Unbounded_String;
                                 RV    : Unbounded_String;
                                 Neq   : constant String := Next_Reg (Ctx.E, "dne");
                              begin
                                 if Field_Maps.Contains (Ctx.Fields, DK_D) then
                                    DFE := Field_Maps.Element (Ctx.Fields, DK_D);
                                 else
                                    DFE.Field_Idx := FIdx;
                                 end if;
                                 LV := To_Unbounded_String
                                   (Emit_Load_Field_Scalar (Ctx, To_String (LHS.Reg), To_String (RTI.Pir_Type), DFE, DT, DTI_D, "dlv"));
                                 RV := To_Unbounded_String
                                   (Emit_Load_Field_Scalar (Ctx, To_String (RHS.Reg), To_String (RTI.Pir_Type), DFE, DT, DTI_D, "drv"));
                                 Emit_Inst (Ctx.E, Neq & " = cmp_ne." & To_String (DTI_D.Pir_Type) & " " & To_String (LV) & ", " & To_String (RV));
                                 Emit_Check_Fail_If (Ctx, Neq);
                              end;
                              FIdx := FIdx + 1;
                           end loop;
                        end;
                     end if;
                  end loop;
                  if Length (L_Skip) > 0 then
                     Emit_Term (Ctx.E, "jmp " & To_String (L_Skip));
                     Emit_Label (Ctx.E, To_String (L_Skip));
                  end if;
               end;
            end if;
         end;
      end Emit_Record_Assign_Disc_Checks;
   begin
      -- Route all scalar LHS targets (bitfields, bit-packed elements, SM_REP enums, pragma Shared,
      -- multi-component overlays, discriminant-dependent access components) through one unified pipeline.
      if not Is_Void_Tree (LHS_Node) and then KIND (LHS_Node) in CLASS_EXP
        and then Get_Type_Info (Ctx, Subst_Tree (Ctx, D (SM_EXP_TYPE, LHS_Node))).Kind = TK_Scalar
      then
         declare
            Tgt : constant Scalar_Target := Resolve_Scalar_Target (Ctx, LHS_Node);
            RHS : constant Expr_Val := Emit_Expr (Ctx, RHS_Node, Tgt.Inner_T);
         begin
            Emit_Store_Scalar_Target
              (Ctx, Tgt, To_String (RHS.Reg), To_String (RHS.Pir_Type), RHS.Ada_Type, Val_Exp => RHS_Node);
         end;
         return;
      end if;

      declare
         LHS : constant Expr_Val := Emit_LValue (Ctx, LHS_Node);
         DTI : constant Type_Info := Get_Type_Info (Ctx, LHS.Ada_Type);
         RHS : Expr_Val;
      begin
         if KIND (RHS_Node) = DN_AGGREGATE
           and then (DTI.Kind = TK_Unconstrained_Array
                     or else (DTI.Kind = TK_Constrained_Array and then DTI.Is_Dynamic))
           and then Agg_Has_Others (RHS_Node, Max_Int (1, DTI.NDims))
           and then not (DTI.Kind = TK_Constrained_Array
                         and then Is_Named_No_Others_Agg (RHS_Node, Max_Int (1, Min_Int (DTI.NDims, Max_Array_Dims))))
         then
            -- Allocate temp buffer with LHS's bounds, initialize temp, then copy to LHS
            declare
               ETI      : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
               EAl      : constant Natural := Elem_Storage_Align (Ctx, ETI);
               ESz      : constant Natural := Elem_Storage_Size (Ctx, ETI);
               ND       : constant Natural := Max_Int (1, Min_Int (DTI.NDims, Max_Array_Dims));
               LFs, LLs : Str_Array_4;
               Tot64    : Unbounded_String;
               Byt      : Unbounded_String;
               Buf_U    : Unbounded_String;
            begin
               for D_I in 1 .. ND loop
                  Get_Array_Dim_Bounds (Ctx, LHS, D_I, LFs (D_I), LLs (D_I));
               end loop;
               Emit_Array_Byte_Size_I64 (Ctx, LFs, LLs, ND, ESz, Tot64, Byt, Is_Bit_Packed => DTI.Is_Bit_Packed);
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Byt) & ", " & Img (EAl), "ptr", Buf_U);
               Emit_Init_Composite (Ctx, To_String (Buf_U), LHS.Ada_Type, RHS_Node, LFs, LLs, No_Alias => True);
               RHS.Kind          := EK_Slice;
               RHS.Reg           := Buf_U;
               RHS.Pir_Type      := To_Unbounded_String ("ptr");
               RHS.Ada_Type      := LHS.Ada_Type;
               RHS.Align         := EAl;
               RHS.NDims         := ND;
               RHS.First_Regs    := LFs;
               RHS.Last_Regs     := LLs;
               RHS.Is_Bit_Packed := DTI.Is_Bit_Packed;
               RHS.Is_Fresh_Tmp  := True;
            end;
         elsif KIND (RHS_Node) = DN_AGGREGATE
           and then DTI.Kind = TK_Constrained_Array and then DTI.Is_Dynamic
           and then Expr_Has_Unbound_Discr (Ctx, LHS.Ada_Type)
           and then not Agg_Has_Others (RHS_Node, Max_Int (1, DTI.NDims))
         then
            RHS := Emit_Expr (Ctx, RHS_Node, Subst_Base_Type (Ctx, LHS.Ada_Type));
         elsif KIND (RHS_Node) = DN_STRING_LITERAL
           and then (DTI.Kind = TK_Unconstrained_Array
                     or else (DTI.Kind = TK_Constrained_Array and then DTI.Is_Dynamic))
         then
            declare
               LF1, LL1 : Unbounded_String;
            begin
               Get_Array_Dim_Bounds (Ctx, LHS, 1, LF1, LL1);
               RHS := Emit_String_Literal_Expr (Ctx, RHS_Node, LHS.Ada_Type,
                 Has_Target_Bounds => True, Tgt_Lo => To_String (LF1), Tgt_Hi => To_String (LL1));
            end;
         elsif Can_Elide_Assign_Retbuf then
            RHS := Emit_Expr_Into (Ctx, RHS_Node, LHS.Ada_Type, To_String (LHS.Reg), Dest_Align => LHS.Align);
            if To_String (RHS.Reg) = To_String (LHS.Reg) then
               return;
            end if;
         else
            RHS := Emit_Expr (Ctx, RHS_Node, LHS.Ada_Type);
         end if;

         -- Length check across ALL dimensions (with Ada 83 null-to-null allowance)
         if DTI.Kind = TK_Constrained_Array or else DTI.Kind = TK_Unconstrained_Array then
            Emit_Array_Length_Check (Ctx, LHS, RHS, Max_Int (1, DTI.NDims));
         end if;
         if DTI.Kind = TK_Record then
            Emit_Record_Assign_Disc_Checks (LHS, RHS);
         end if;
         declare
            RHS_No_Alias : Boolean := False;
            Unw_R        : TREE := RHS_Node;
         begin
            while not Is_Void_Tree (Unw_R) and then KIND (Unw_R) = DN_PARENTHESIZED loop
               Unw_R := D (AS_EXP, Unw_R);
            end loop;
            if not Is_Void_Tree (Unw_R) and then KIND (Unw_R) = DN_USED_OBJECT_ID then
               declare
                  RDef : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Unw_R)));
               begin
                  if not Is_Void_Tree (RDef) then
                     if KIND (RDef) = DN_CONSTANT_ID
                       and then not DB (SM_RENAMES_OBJ, RDef)
                       and then Is_Void_Tree (D (SM_ADDRESS, RDef))
                     then
                        RHS_No_Alias := True;
                     elsif Var_Maps.Contains (Ctx.Vars, Tree_Key (RDef))
                       and then Var_Maps.Element (Ctx.Vars, Tree_Key (RDef)).Is_RO_Global
                     then
                        RHS_No_Alias := True;
                     end if;
                  end if;
               end;
            end if;
            Emit_Copy_Composite (Ctx, To_String (LHS.Reg), RHS, LHS.Ada_Type,
              Dst_Bit_Off => To_String (LHS.Bit_Idx_Reg),
              No_Alias    => RHS_No_Alias);
         end;
      end;
   end Emit_Assign_Stm;

   procedure Emit_If_Stm (Ctx : Context; Stm : TREE) is
      Clauses : SEQ_TYPE := LIST (D (AS_TEST_CLAUSE_ELEM_S, Stm));
      Clause  : TREE;
      Else_S  : constant TREE := D (AS_STM_S, Stm);
      L_End   : constant String := Next_Label (Ctx.E, "if_end");
   begin
      while not IS_EMPTY (Clauses) loop
         POP (Clauses, Clause);
         if KIND (Clause) = DN_COND_CLAUSE then
            declare
               Cond  : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Clause));
               CondR : constant String := Emit_Scalar_Coerce (Ctx, To_String (Cond.Reg), To_String (Cond.Pir_Type), "i8");
               L_T   : constant String := Next_Label (Ctx.E, "if_t");
               L_F   : constant String := Next_Label (Ctx.E, "if_f");
            begin
               Emit_Term (Ctx.E, "br " & CondR & ", " & L_T & ", " & L_F);
               Emit_Label (Ctx.E, L_T);
               Emit_Stm_List (Ctx, D (AS_STM_S, Clause));
               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & L_End);
               end if;
               Emit_Label (Ctx.E, L_F);
            end;
         end if;
      end loop;
      Emit_Stm_List (Ctx, Else_S);
      if not Is_Terminated (Ctx.E) then
         Emit_Term (Ctx.E, "jmp " & L_End);
      end if;
      Emit_Label (Ctx.E, L_End);
   end Emit_If_Stm;

   procedure Emit_Exit_Stm (Ctx : Context; Stm : TREE) is
      Target_Loop : constant TREE := D (SM_STM, Stm);
      Cond_Exp    : constant TREE := D (AS_EXP, Stm);
      Exit_Lbl    : Unbounded_String;
      Exit_Depth  : Natural := Cleanup_Depth (Ctx);
   begin
      if not Is_Void_Tree (Target_Loop) then
         declare
            LID : constant TREE := D (AS_SOURCE_NAME, Target_Loop);
            LK  : Unsigned_32 := 0;
         begin
            if not Is_Void_Tree (LID) then
               LK := Tree_Key (LID);
            end if;
            for I in reverse 0 .. Natural (Loop_Vecs.Length (Ctx.Loops)) - 1 loop
               if LK /= 0 and then Loop_Vecs.Element (Ctx.Loops, I).Label_Key = LK then
                  Exit_Lbl   := Loop_Vecs.Element (Ctx.Loops, I).Exit_Label;
                  Exit_Depth := Loop_Vecs.Element (Ctx.Loops, I).Cleanup_Depth;
                  exit;
               end if;
            end loop;
         end;
      end if;
      if Length (Exit_Lbl) = 0 and then not Loop_Vecs.Is_Empty (Ctx.Loops) then
         Exit_Lbl   := Loop_Vecs.Last_Element (Ctx.Loops).Exit_Label;
         Exit_Depth := Loop_Vecs.Last_Element (Ctx.Loops).Cleanup_Depth;
      end if;

      if Is_Void_Tree (Cond_Exp) then
         Emit_Unwind_To (Ctx, Exit_Depth);
         Emit_Term (Ctx.E, "jmp " & To_String (Exit_Lbl));
      else
         declare
            C     : constant Expr_Val := Emit_Expr (Ctx, Cond_Exp);
            CR    : constant String := Emit_Scalar_Coerce (Ctx, To_String (C.Reg), To_String (C.Pir_Type), "i8");
            L_Ex  : constant String := Next_Label (Ctx.E, "ex_t");
            L_Cnt : constant String := Next_Label (Ctx.E, "ex_c");
         begin
            if Needs_Unwind_To (Ctx, Exit_Depth) then
               Emit_Term (Ctx.E, "br " & CR & ", " & L_Ex & ", " & L_Cnt);
               Emit_Label (Ctx.E, L_Ex);
               Emit_Unwind_To (Ctx, Exit_Depth);
               Emit_Term (Ctx.E, "jmp " & To_String (Exit_Lbl));
               Emit_Label (Ctx.E, L_Cnt);
            else
               Emit_Term (Ctx.E, "br " & CR & ", " & To_String (Exit_Lbl) & ", " & L_Cnt);
               Emit_Label (Ctx.E, L_Cnt);
            end if;
         end;
      end if;
   end Emit_Exit_Stm;

   procedure Emit_Return_Stm (Ctx : Context; Stm : TREE) is
      Exp : constant TREE := D (AS_EXP, Stm);
   begin
      if Is_Void_Tree (Exp) then
         if not Accept_Vecs.Is_Empty (Ctx.Accept_Frames) then
            declare
               AF : constant Accept_Frame := Accept_Vecs.Last_Element (Ctx.Accept_Frames);
            begin
               Emit_Unwind_To (Ctx, AF.Cleanup_Depth);
               Emit_Term (Ctx.E, "jmp " & To_String (AF.End_Label));
            end;
         else
            Emit_Subp_Copy_Outs (Ctx, Leave_Masters => True, Release_Subp_SS => True);
            Emit_Term (Ctx.E, "ret");
         end if;
      elsif Ctx.Cur_Ret_Uncon then
         -- Unconstrained or dynamic-bound array return -> allocate result on Secondary Stack
         -- and populate caller's descriptor { ptr data, i32 f1, i32 l1, ... } at %__ret!
         declare
            RTI              : constant Type_Info := Get_Type_Info (Ctx, Ctx.Cur_Ret_Type);
            ETI              : constant Type_Info := Get_Type_Info (Ctx, RTI.Elem_Type);
            EAl              : constant Natural := Elem_Storage_Align (Ctx, ETI);
            ESz              : constant Natural := Elem_Storage_Size (Ctx, ETI);
            ND               : constant Natural := Max_Int (1, Min_Int (Max_Int (1, RTI.NDims), Max_Array_Dims));
            Desc_Ty          : constant String := Get_Arr_Desc_Type (Ctx, ND);
            Firsts           : Str_Array_4;
            Lasts            : Str_Array_4;
            Tot64            : Unbounded_String;
            SS_Ptr           : Unbounded_String;
            Unw_Exp          : TREE := Exp;
            Ret_Tmp_Rng_Keys : U32_Vecs.Vector;
            Ret_Tmp_Exp_Keys : U32_Vecs.Vector;
         begin
            -- P3-3.6: Do NOT strip DN_QUALIFIED (so `return S2'(others => 42)` enforces S2's bounds!)
            while not Is_Void_Tree (Unw_Exp) and then KIND (Unw_Exp) = DN_PARENTHESIZED loop
               Unw_Exp := D (AS_EXP, Unw_Exp);
            end loop;

            -- P3-3.7: For constrained return of named aggregate without `others`, fall into general branch to slide!
            if KIND (Unw_Exp) = DN_AGGREGATE
              and then not (RTI.Kind = TK_Constrained_Array and then Is_Named_No_Others_Agg (Unw_Exp, ND))
            then
               if RTI.Kind = TK_Constrained_Array then
                  for Dim in 1 .. ND loop
                     Emit_Index_Bounds (Ctx, RTI.Dims (Dim).Idx_Type, Firsts (Dim), Lasts (Dim));
                  end loop;
               else
                  declare
                     Base_RT  : constant TREE := Subst_Base_Type (Ctx, Ctx.Cur_Ret_Type);
                     Base_RTI : Type_Info := RTI;
                  begin
                     if not Is_Void_Tree (Base_RT) then
                        Base_RTI := Get_Type_Info (Ctx, Base_RT);
                     end if;
                     Emit_Agg_Pass1_Bounds (Ctx, Unw_Exp, RTI, Base_RTI, ND, Firsts, Lasts, Ret_Tmp_Rng_Keys, Ret_Tmp_Exp_Keys);
                  end;
               end if;

               declare
                  Byt     : Unbounded_String;
                  Fit_I32 : Boolean := False;
               begin
                  if ND = 1 and then RTI.NDims >= 1 and then not Is_Void_Tree (RTI.Dims (1).Idx_Type) then
                     declare
                        IBT : constant TREE := Subst_Base_Type (Ctx, RTI.Dims (1).Idx_Type);
                     begin
                        Fit_I32 := not Is_Void_Tree (IBT) and then Is_Discrete_Type (IBT) and then Scalar_Bits (IBT) <= 32;
                     end;
                  end if;
                  Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt, Is_Bit_Packed => RTI.Is_Bit_Packed, Idx_Fits_I32 => Fit_I32);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Byt) & ", " & Img (EAl), "ptr", SS_Ptr);
               end;
               Emit_Init_Composite (Ctx, To_String (SS_Ptr), Ctx.Cur_Ret_Type, Unw_Exp, Firsts, Lasts, No_Alias => True);
               Release_Agg_Pass1_Cache (Ctx, Ret_Tmp_Rng_Keys, Ret_Tmp_Exp_Keys);
            else
               -- General array expression: evaluate, check/slide if constrained return type, allocate on SS, copy!
               declare
                  Eval_RT : TREE := Ctx.Cur_Ret_Type;
                  Src     : Expr_Val;
                  Byt     : Unbounded_String;
               begin
                  if KIND (Unw_Exp) = DN_AGGREGATE and then RTI.Kind = TK_Constrained_Array then
                     Eval_RT := Subst_Base_Type (Ctx, Ctx.Cur_Ret_Type);
                  end if;
                  Src := Emit_Expr (Ctx, Exp, Eval_RT);
                  if RTI.Kind = TK_Constrained_Array then
                     declare
                        Tgt_V : Expr_Val;
                     begin
                        Build_Constrained_Array_Target (Ctx, Ctx.Cur_Ret_Type, RTI, ND, Firsts, Lasts, Tgt_V);
                        Emit_Array_Length_Check (Ctx, Tgt_V, Src, ND);
                     end;
                  else
                     for D_Idx in 1 .. ND loop
                        Get_Array_Dim_Bounds (Ctx, Src, D_Idx, Firsts (D_Idx), Lasts (D_Idx));
                     end loop;
                  end if;
                  declare
                     Is_NRVO : Boolean := False;
                  begin
                     if not Is_Void_Tree (Unw_Exp) and then KIND (Unw_Exp) = DN_USED_OBJECT_ID then
                        declare
                           RD : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Unw_Exp)));
                        begin
                           if not Is_Void_Tree (RD) and then Var_Maps.Contains (Ctx.Vars, Tree_Key (RD)) then
                              declare
                                 VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, Tree_Key (RD));
                              begin
                                 Is_NRVO := VI.Is_NRVO_SS and then VI.Owner_Subp = Ctx.Cur_Subp_Key;
                              end;
                           end if;
                        end;
                     end if;
                     if (Src.Is_Fresh_SS or else Is_NRVO)
                       and then Src.Is_Bit_Packed = RTI.Is_Bit_Packed
                       and then Length (Src.Bit_Idx_Reg) = 0
                       and then Src.Align >= EAl
                       and then not Is_Void_Tree (Src.Ada_Type)
                       and then Subst_Base_Type (Ctx, Src.Ada_Type) = Subst_Base_Type (Ctx, Ctx.Cur_Ret_Type)
                       and then (not Ctx.Enable_Checks
                                 or else Subst_Resolve_Type (Ctx, Get_Type_Info (Ctx, Src.Ada_Type).Elem_Type)
                                         = Subst_Resolve_Type (Ctx, RTI.Elem_Type))
                     then
                        SS_Ptr := Src.Reg;
                     else
                        declare
                           Fit_I32 : Boolean := False;
                        begin
                           if ND = 1 and then RTI.NDims >= 1 and then not Is_Void_Tree (RTI.Dims (1).Idx_Type) then
                              declare
                                 IBT : constant TREE := Subst_Base_Type (Ctx, RTI.Dims (1).Idx_Type);
                              begin
                                 Fit_I32 := not Is_Void_Tree (IBT) and then Is_Discrete_Type (IBT) and then Scalar_Bits (IBT) <= 32;
                              end;
                           end if;
                           Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt, Is_Bit_Packed => RTI.Is_Bit_Packed, Idx_Fits_I32 => Fit_I32);
                        end;
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Byt) & ", " & Img (EAl), "ptr", SS_Ptr);
                        if not RTI.Is_Bit_Packed and then not Src.Is_Bit_Packed
                          and then Length (Src.Bit_Idx_Reg) = 0
                          and then not (ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic)
                          and then not Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, RTI.Elem_Type)
                        then
                           declare
                              Mem_Al : constant Natural := Max_Nat (1, Min_Nat (EAl, Max_Nat (1, Src.Align)));
                           begin
                              Emit_Inst (Ctx.E,
                                "memcpy " & To_String (SS_Ptr) & ", " & To_String (Src.Reg) & ", " &
                                To_String (Byt) & ", align " & Img (Mem_Al));
                           end;
                        else
                           Emit_Copy_Composite (Ctx, To_String (SS_Ptr), Src, Ctx.Cur_Ret_Type, No_Alias => True);
                        end if;
                     end if;
                  end;
               end;
            end if;

            -- Populate caller's descriptor struct at %__ret
            Emit_Store_Arr_Desc (Ctx, To_String (Ctx.Cur_Ret_Ptr), To_String (SS_Ptr), Firsts, Lasts, ND, Desc_Ty => Desc_Ty);
            Emit_Subp_Copy_Outs (Ctx, Leave_Masters => True, Release_Subp_SS => False);
            -- Do NOT release SS here: returned buffer lives on caller's Secondary Stack!
            Emit_Term (Ctx.E, "ret");
         end;
      elsif Ctx.Cur_Ret_Comp then
         declare
            Ret_T        : constant TREE := Ctx.Cur_Ret_Type;
            Ret_TI       : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
            Unw_E        : TREE := Exp;
            Is_Comp_NRVO : Boolean := False;
         begin
            while not Is_Void_Tree (Unw_E) and then KIND (Unw_E) = DN_PARENTHESIZED loop
               Unw_E := D (AS_EXP, Unw_E);
            end loop;
            if not Is_Void_Tree (Unw_E) and then KIND (Unw_E) = DN_USED_OBJECT_ID then
               declare
                  RD : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Unw_E)));
               begin
                  if not Is_Void_Tree (RD) and then Var_Maps.Contains (Ctx.Vars, Tree_Key (RD)) then
                     declare
                        VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, Tree_Key (RD));
                     begin
                        Is_Comp_NRVO := VI.Is_NRVO_Comp and then VI.Owner_Subp = Ctx.Cur_Subp_Key;
                     end;
                  end if;
               end;
            end if;
            if Is_Comp_NRVO then
               null; -- Already constructed directly in %__ret!
            elsif Ret_TI.Kind = TK_Constrained_Array
              and then not Is_Void_Tree (Unw_E) and then KIND (Unw_E) = DN_AGGREGATE
              and then Is_Named_No_Others_Agg (Unw_E, Max_Int (1, Min_Int (Ret_TI.NDims, Max_Array_Dims)))
            then
               -- LRM 5.8(4) & 5.2.1(2): slide named array aggregate without `others` into static return array
               Emit_Constrained_Array_Slide_Copy (Ctx, To_String (Ctx.Cur_Ret_Ptr), Ret_T, Ret_TI, Exp, No_Alias => True);
            else
               Emit_Init_Composite (Ctx, To_String (Ctx.Cur_Ret_Ptr), Ret_T, Exp, No_Alias => True);
               if Ret_TI.Kind = TK_Record then
                  Emit_Discriminant_Check (Ctx, To_String (Ctx.Cur_Ret_Ptr), Ret_T, Is_Access => False);
               end if;
            end if;
         end;
         Emit_Subp_Copy_Outs (Ctx, Leave_Masters => True, Release_Subp_SS => True);
         Emit_Term (Ctx.E, "ret");
      else
         declare
            RTI : constant Type_Info := Get_Type_Info (Ctx, Ctx.Cur_Ret_Type);
            V   : constant Expr_Val := Emit_Expr (Ctx, Exp, Ctx.Cur_Ret_Type);
            DP  : constant String := To_String (RTI.Pir_Type);
            VR  : constant String :=
              Emit_Typed_Scalar_Convert
                (Ctx, To_String (V.Reg), V.Ada_Type, To_String (V.Pir_Type),
                 Ctx.Cur_Ret_Type, DP, Check_Range => True, Src_Exp => Exp);
         begin
            Emit_Discriminant_Check (Ctx, VR, Ctx.Cur_Ret_Type, Is_Access => True);
            declare
               Is_C_Exp_Ret : constant Boolean :=
                 Subp_Maps.Contains (Ctx.Subps, Ctx.Cur_Subp_Key)
                 and then Subp_Maps.Element (Ctx.Subps, Ctx.Cur_Subp_Key).Is_C_Export;
               Ret_Val      : Unbounded_String;
            begin
               if Is_C_Exp_Ret then
                  Ret_Val := To_Unbounded_String (Emit_Mem_Encode_Scalar (Ctx, VR, DP, Ctx.Cur_Ret_Type));
               else
                  Ret_Val := To_Unbounded_String (VR);
               end if;
               Emit_Subp_Copy_Outs (Ctx, Leave_Masters => True, Release_Subp_SS => True);
               Emit_Term (Ctx.E, "ret " & To_String (Ret_Val));
            end;
         end;
      end if;
   end Emit_Return_Stm;

   procedure Emit_Abort_Stm (Ctx : Context; Stm : TREE) is
      -- LRM 9.10(6): evaluate ALL task names first, then abort all (aborting Self last)
      NS : constant TREE := D (AS_NAME_S, Stm);
   begin
      if Is_Void_Tree (NS) then
         return;
      end if;
      declare
         NL   : SEQ_TYPE := LIST (NS);
         TN   : TREE;
         Regs : Str_Vecs.Vector;
      begin
         while not IS_EMPTY (NL) loop
            POP (NL, TN);
            declare
               TV : constant Expr_Val := Emit_Expr (Ctx, TN);
            begin
               Str_Vecs.Append (Regs, TV.Reg);
            end;
         end loop;
         if Natural (Str_Vecs.Length (Regs)) = 1 then
            declare
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_abort", To_String (Str_Vecs.Element (Regs, 0)), "", Dummy, Nounwind => True);
            end;
         elsif not Str_Vecs.Is_Empty (Regs) then
            declare
               Cnt   : constant Natural := Natural (Str_Vecs.Length (Regs));
               Arr   : constant String := Next_Reg (Ctx.E, "abarr");
               Dummy : Unbounded_String;
            begin
               Emit_Entry_Alloca (Ctx.E, Arr & " = alloca array(" & Img (Cnt) & ", ptr), align " & Al_Ptr (Ctx));
               for I in 0 .. Cnt - 1 loop
                  declare
                     EP : constant String := Next_Reg (Ctx.E, "abep");
                  begin
                     Emit_Inst (Ctx.E, EP & " = elem_ptr ptr, " & Arr & ", " & Img (I));
                     Emit_Inst (Ctx.E, "store.ptr " & To_String (Str_Vecs.Element (Regs, I)) & ", " & EP & ", align " & Al_Ptr (Ctx));
                  end;
               end loop;
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_abort_list", Arr & ", " & Img (Cnt), "", Dummy, Nounwind => True);
            end;
         end if;
      end;
   end Emit_Abort_Stm;

   procedure Emit_Entry_Call_Stm (Ctx : Context; Stm : TREE) is
      K : constant NODE_NAME := KIND (Stm);

      -- P3-4.11: Resolve cross-unit & chained renamed task entries (for normal, conditional, and timed entry calls!)
      function Try_Bind_Cross_Unit_Renamed_Entry (PDef : TREE) return Boolean is
      begin
         if Is_Void_Tree (PDef) then
            return False;
         end if;
         if Renamed_Entry_Maps.Contains (Ctx.Renamed_Entries, Tree_Key (PDef)) then
            return True;
         end if;
         if KIND (PDef) = DN_PROCEDURE_ID
           and then not Is_Void_Tree (D (SM_UNIT_DESC, PDef))
           and then KIND (D (SM_UNIT_DESC, PDef)) = DN_RENAMES_UNIT
         then
            declare
               Cur_P    : TREE := PDef;
               Leaf_Ren : TREE := PDef;
               Tgt_E    : TREE := CONST_VOID;
               Tsk_T    : TREE := CONST_VOID;
            begin
               for Step in 1 .. 8 loop
                  exit when Is_Void_Tree (Cur_P);
                  if KIND (Cur_P) = DN_ENTRY_ID then
                     Tgt_E := Cur_P;
                     exit;
                  elsif KIND (Cur_P) = DN_PROCEDURE_ID
                    and then not Is_Void_Tree (D (SM_UNIT_DESC, Cur_P))
                    and then KIND (D (SM_UNIT_DESC, Cur_P)) = DN_RENAMES_UNIT
                  then
                     Leaf_Ren := Cur_P;
                     declare
                        RN : TREE := D (AS_NAME, D (SM_UNIT_DESC, Cur_P));
                     begin
                        if not Is_Void_Tree (RN) and then KIND (RN) = DN_INDEXED then
                           RN := D (AS_NAME, RN);
                        end if;
                        if not Is_Void_Tree (RN) and then KIND (RN) = DN_SELECTED then
                           Cur_P := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_DESIGNATOR, RN))));
                           if not Is_Void_Tree (Cur_P) and then KIND (Cur_P) = DN_ENTRY_ID
                             and then not Is_Void_Tree (D (AS_NAME, RN))
                             and then KIND (D (AS_NAME, RN)) in CLASS_EXP
                             and then KIND (D (AS_NAME, RN)) /= DN_USED_NAME_ID
                           then
                              Tsk_T := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, D (AS_NAME, RN)));
                           end if;
                        elsif not Is_Void_Tree (RN) then
                           Cur_P := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (RN)));
                        else
                           exit;
                        end if;
                     end;
                  else
                     exit;
                  end if;
               end loop;
               if not Is_Void_Tree (Tgt_E) then
                  if not Is_Void_Tree (Tsk_T) then
                     if Is_Access_Type (Tsk_T) then
                        Register_Task_Spec (Ctx, D (SM_DESIG_TYPE, Tsk_T), Ctx.Cur_Subp_Key);
                     else
                        Register_Task_Spec (Ctx, Tsk_T, Ctx.Cur_Subp_Key);
                     end if;
                  elsif KIND (Tgt_E) in CLASS_SOURCE_NAME and then not Is_Void_Tree (D (XD_REGION, Tgt_E)) then
                     declare
                        TR : constant TREE := D (XD_REGION, Tgt_E);
                        TS : constant TREE := Extract_Task_Spec_From_Decl (Ctx, TR, Apply_Subst => False, Resolve => False);
                     begin
                        if not Is_Void_Tree (TS) then
                           Register_Task_Spec (Ctx, TS, Ctx.Cur_Subp_Key);
                        end if;
                     end;
                  end if;
                  declare
                     RQName : constant String := Qualified_Ada_Name (Leaf_Ren);
                     TSym   : constant String := "@ada_rent_t__" & RQName;
                     ISym   : constant String := "@ada_rent_i__" & RQName;
                  begin
                     Add_Global_Decl (Ctx.E, TSym, Format_Extern_Data (TSym, "ptr", Target_Ptr_Align (Ctx)));
                     Add_Global_Decl (Ctx.E, ISym, Format_Extern_Data (ISym, "i32", Target_Scalar_Align (Ctx, 4)));
                     Renamed_Entry_Maps.Include (Ctx.Renamed_Entries, Tree_Key (PDef),
                       (Task_Sym      => To_Unbounded_String (TSym),
                        Idx_Sym       => To_Unbounded_String (ISym),
                        Entry_Id      => Tgt_E,
                        Is_Local      => False,
                        Owner_Subp    => 0,
                        Fallback_TSym => Null_Unbounded_String,
                        Fallback_ISym => Null_Unbounded_String));
                     return True;
                  end;
               end if;
            end;
         end if;
         return False;
      end Try_Bind_Cross_Unit_Renamed_Entry;

      -- Helper: emit entry call (Mode: 0=normal, 1=cond, 2=timed)
      procedure Emit_Entry_Call_Core
        (EC_Node   : TREE;
         Mode      : Natural;
         Delay_Exp : TREE := CONST_VOID;
         Taken_Out : out Unbounded_String;
         MS        : in out Cg_Expr_Call.Call_Marshal_State)
      is
         Name_N   : constant TREE := D (AS_NAME, EC_Node);
         Fam_Exp  : TREE := CONST_VOID;
         Task_Exp : TREE := CONST_VOID;
         Entry_Id : TREE := CONST_VOID;
         Task_Ptr : Unbounded_String;
         EIdx_Reg : Unbounded_String := To_Unbounded_String ("0");
         EI       : Entry_Info;
         Has_EI   : Boolean := False;
         Pkt_Reg  : Unbounded_String := To_Unbounded_String ("0");
         Norm_S   : constant TREE := D (SM_NORMALIZED_PARAM_S, EC_Node);
         Param_L  : SEQ_TYPE := MAKE;
         Delay_Ns : Unbounded_String := To_Unbounded_String ("0");
      begin
         Taken_Out := Null_Unbounded_String;
         Cg_Expr_Call.CB_Vecs.Clear (MS.Copy_Backs);
         if not Is_Void_Tree (Norm_S) then
            Param_L := LIST (Norm_S);
         elsif not Is_Void_Tree (D (AS_GENERAL_ASSOC_S, EC_Node)) then
            Param_L := LIST (D (AS_GENERAL_ASSOC_S, EC_Node));
         end if;
         declare
            Call_Def   : TREE := CONST_VOID;
            Is_Ren_Ent : Boolean;
         begin
            if KIND (Name_N) /= DN_INDEXED then
               Call_Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Name_N)));
            end if;
            Is_Ren_Ent := Try_Bind_Cross_Unit_Renamed_Entry (Call_Def);
            if Is_Ren_Ent then
               declare
                  REI : constant Renamed_Entry_Info := Renamed_Entry_Maps.Element (Ctx.Renamed_Entries, Tree_Key (Call_Def));
               begin
                  if REI.Is_Local then
                     declare
                        Base_P   : Unbounded_String := REI.Task_Sym;
                        Found_SL : Boolean := (REI.Owner_Subp = Ctx.Cur_Subp_Key);
                        Cap_Sl   : constant Natural := Lookup_Captured_Slot (Ctx, Tree_Key (Call_Def), Owner_Subp => REI.Owner_Subp);
                     begin
                        if not Found_SL and then Cap_Sl > 0 then
                           declare
                              FP : constant String := Emit_Captured_Slot_Ptr (Ctx, REI.Owner_Subp, Cap_Sl);
                           begin
                              if FP /= "0" then
                                 declare
                                    LP : constant String := Next_Reg (Ctx.E, "rslv");
                                 begin
                                    Emit_Inst (Ctx.E, LP & " = load.ptr " & FP & ", align " & Al_Ptr (Ctx));
                                    Base_P   := To_Unbounded_String (LP);
                                    Found_SL := True;
                                 end;
                              end if;
                           end;
                        end if;
                        if Found_SL then
                           Emit_Load_Entry_Pair (Ctx, To_String (Base_P), Task_Ptr, EIdx_Reg);
                        else
                           declare
                              TA : constant String := Next_Reg (Ctx.E, "rtpa");
                              IA : constant String := Next_Reg (Ctx.E, "reia");
                              TV : constant String := Next_Reg (Ctx.E, "rtpv");
                              IV : constant String := Next_Reg (Ctx.E, "reiv");
                           begin
                              Emit_Inst (Ctx.E, TA & " = addr " & To_String (REI.Fallback_TSym));
                              Emit_Inst (Ctx.E, TV & " = load.ptr " & TA & ", align " & Al_Ptr (Ctx));
                              Emit_Inst (Ctx.E, IA & " = addr " & To_String (REI.Fallback_ISym));
                              Emit_Inst (Ctx.E, IV & " = load.i32 " & IA & ", align " & Al_I32 (Ctx));
                              Task_Ptr := To_Unbounded_String (TV);
                              EIdx_Reg := To_Unbounded_String (IV);
                           end;
                        end if;
                     end;
                  else
                     declare
                        TA : constant String := Next_Reg (Ctx.E, "rtpa");
                        IA : constant String := Next_Reg (Ctx.E, "reia");
                        TV : constant String := Next_Reg (Ctx.E, "rtpv");
                        IV : constant String := Next_Reg (Ctx.E, "reiv");
                     begin
                        Emit_Inst (Ctx.E, TA & " = addr " & To_String (REI.Task_Sym));
                        Emit_Inst (Ctx.E, TV & " = load.ptr " & TA & ", align " & Al_Ptr (Ctx));
                        Emit_Inst (Ctx.E, IA & " = addr " & To_String (REI.Idx_Sym));
                        Emit_Inst (Ctx.E, IV & " = load.i32 " & IA & ", align " & Al_I32 (Ctx));
                        Task_Ptr := To_Unbounded_String (TV);
                        EIdx_Reg := To_Unbounded_String (IV);
                     end;
                  end if;
                  Entry_Id := REI.Entry_Id;
                  if not Is_Void_Tree (Entry_Id) and then Entry_Maps.Contains (Ctx.Entries, Tree_Key (Entry_Id)) then
                     EI := Entry_Maps.Element (Ctx.Entries, Tree_Key (Entry_Id));
                     Has_EI := True;
                  end if;
               end;
            else
               Parse_Entry_Name (Ctx, Name_N, Task_Exp, Entry_Id, Fam_Exp);
               Resolve_Task_Target_Ptr (Ctx, Task_Exp, Entry_Id, Task_Ptr);
               if not Is_Void_Tree (Entry_Id) and then Entry_Maps.Contains (Ctx.Entries, Tree_Key (Entry_Id)) then
                  EI := Entry_Maps.Element (Ctx.Entries, Tree_Key (Entry_Id));
                  Has_EI := True;
                  EIdx_Reg := To_Unbounded_String (Emit_Entry_Index_Reg (Ctx, EI, Fam_Exp));
               end if;
            end if;
         end;

         if Has_EI and then EI.Has_Params and then not Is_Void_Tree (EI.Entry_Header)
           and then not Is_Void_Tree (D (AS_PARAM_S, EI.Entry_Header))
         then
            -- Marshal parameters into stack packet struct via shared Cg_Expr_Call pipeline (evaluating actuals BEFORE delay!)
            declare
               PR : constant String := Next_Reg (Ctx.E, "epkt");
            begin
               Emit_Entry_Alloca (Ctx.E, PR & " = alloca " & To_String (EI.Pkt_Type) & ", align " & Al_Arr_Desc (Ctx));
               Pkt_Reg := To_Unbounded_String (PR);
               Cg_Expr_Call.Marshal_Entry_Params (Ctx, EI.Entry_Header, Param_L, PR, To_String (EI.Pkt_Type), MS);
            end;
         end if;

         -- For timed entry calls, evaluate delay expression AFTER entry name & parameters (LRM 9.7.3)
         if Mode = 2 and then not Is_Void_Tree (Delay_Exp) then
            Delay_Ns := To_Unbounded_String (Emit_Duration_Ns (Ctx, Delay_Exp));
         end if;

         declare
            RV : Unbounded_String;
         begin
            if Mode = 0 then
               Emit_Call_Or_Invoke (Ctx, "@__ada_entry_call",
                 To_String (Task_Ptr) & ", " & To_String (EIdx_Reg) & ", " & To_String (Pkt_Reg), "", RV);
            elsif Mode = 1 then
               Emit_Call_Or_Invoke (Ctx, "@__ada_entry_call_cond",
                 To_String (Task_Ptr) & ", " & To_String (EIdx_Reg) & ", " & To_String (Pkt_Reg), "i8", RV);
               Taken_Out := RV;
            else
               Emit_Call_Or_Invoke (Ctx, "@__ada_entry_call_timed",
                 To_String (Task_Ptr) & ", " & To_String (EIdx_Reg) & ", " & To_String (Pkt_Reg) & ", " & To_String (Delay_Ns), "i8", RV);
               Taken_Out := RV;
            end if;
         end;
      end Emit_Entry_Call_Core;

      procedure Emit_Remaining_Stms (SL : in out SEQ_TYPE) is
         S2 : TREE;
      begin
         while not IS_EMPTY (SL) loop
            POP (SL, S2);
            if not Is_Terminated (Ctx.E) or else KIND (S2) = DN_LABELED then
               Emit_Stm (Ctx, S2);
            end if;
         end loop;
      end Emit_Remaining_Stms;
   begin
      if K = DN_PROCEDURE_CALL then
         declare
            PDef : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, Stm))));
         begin
            if not Try_Bind_Cross_Unit_Renamed_Entry (PDef) then
               declare
                  Dummy : constant Expr_Val := Emit_Subp_Call (Ctx, Stm, Is_Func => False);
                  pragma Unreferenced (Dummy);
               begin
                  null;
               end;
               return;
            end if;
         end;
      end if;

      if K = DN_ENTRY_CALL or else K = DN_PROCEDURE_CALL then
         declare
            Taken : Unbounded_String;
            MS    : Cg_Expr_Call.Call_Marshal_State;
         begin
            Emit_Entry_Call_Core (Stm, 0, CONST_VOID, Taken, MS);
            Cg_Expr_Call.Emit_Call_Copy_Backs (Ctx, MS);
         end;
      else
         -- Unified DN_COND_ENTRY (Mode=1) & DN_TIMED_ENTRY (Mode=2)
         declare
            Is_Timed : constant Boolean := (K = DN_TIMED_ENTRY);
            L1       : SEQ_TYPE := LIST (D (AS_STM_S1, Stm));
            L2       : SEQ_TYPE := MAKE;
            EC_S     : TREE := CONST_VOID;
            DL_S     : TREE := CONST_VOID;
            D_Exp    : TREE := CONST_VOID;
            Pfx      : constant String := A83_Strings.Sel_Str (Is_Timed, "te", "ce");
            L_Tkn    : constant String := Next_Label (Ctx.E, Pfx & "_t");
            L_Alt    : constant String := Next_Label (Ctx.E, Pfx & A83_Strings.Sel_Str (Is_Timed, "_d", "_e"));
            L_End    : constant String := Next_Label (Ctx.E, Pfx & "_end");
            Taken    : Unbounded_String;
            MS       : Cg_Expr_Call.Call_Marshal_State;
         begin
            if Is_Timed then
               L2 := LIST (D (AS_STM_S2, Stm));
            end if;
            while not IS_EMPTY (L1) loop
               POP (L1, EC_S);
               exit when (KIND (EC_S) = DN_ENTRY_CALL or else KIND (EC_S) = DN_PROCEDURE_CALL);
            end loop;
            if Is_Timed then
               while not IS_EMPTY (L2) loop
                  POP (L2, DL_S);
                  exit when KIND (DL_S) = DN_DELAY;
               end loop;
               if not Is_Void_Tree (DL_S) and then KIND (DL_S) = DN_DELAY then
                  D_Exp := D (AS_EXP, DL_S);
               end if;
            end if;
            if not Is_Void_Tree (EC_S) and then (KIND (EC_S) = DN_ENTRY_CALL or else KIND (EC_S) = DN_PROCEDURE_CALL) then
               Emit_Entry_Call_Core (EC_S, Sel_Int (Is_Timed, 2, 1), D_Exp, Taken, MS);
               Emit_Term (Ctx.E, "br " & To_String (Taken) & ", " & L_Tkn & ", " & L_Alt);
               Emit_Label (Ctx.E, L_Tkn);
               Cg_Expr_Call.Emit_Call_Copy_Backs (Ctx, MS);
               Emit_Remaining_Stms (L1);
               if not Is_Terminated (Ctx.E) then Emit_Term (Ctx.E, "jmp " & L_End); end if;
               Emit_Label (Ctx.E, L_Alt);
               if Is_Timed then
                  Emit_Remaining_Stms (L2);
               else
                  Emit_Stm_List (Ctx, D (AS_STM_S2, Stm));
               end if;
               if not Is_Terminated (Ctx.E) then Emit_Term (Ctx.E, "jmp " & L_End); end if;
               Emit_Label (Ctx.E, L_End);
            end if;
         end;
      end if;
   end Emit_Entry_Call_Stm;

   procedure Emit_Accept_Or_Select_Stm (Ctx : Context; Stm : TREE) is
      K      : constant NODE_NAME := KIND (Stm);
      Self_R : Unbounded_String := Ctx.Cur_Task_Reg;

      procedure Emit_Accept_Core
        (Acc_Node : TREE;
         Self_Reg : String;
         Pkt_Ptr  : String;
         Call_Reg : String)
      is
         Task_Unused   : TREE;
         E_Def         : TREE;
         Fam_Unused    : TREE;
         pragma Warnings (Off, Task_Unused);
         pragma Warnings (Off, Fam_Unused);
         Acc_Var_Scope : Temp_Var_Scope;
         Dummy         : Unbounded_String;
         Acc_PS        : constant TREE := D (AS_PARAM_S, Acc_Node);
         Acc_SS        : constant TREE := D (AS_STM_S, Acc_Node);
         Has_Body      : constant Boolean := not Is_Void_Tree (Acc_SS) and then not IS_EMPTY (LIST (Acc_SS));
      begin
         Parse_Entry_Name (Ctx, D (AS_NAME, Acc_Node), Task_Unused, E_Def, Fam_Unused);
         if Has_Body and then not Is_Void_Tree (E_Def) and then Entry_Maps.Contains (Ctx.Entries, Tree_Key (E_Def)) then
            declare
               EI   : constant Entry_Info := Entry_Maps.Element (Ctx.Entries, Tree_Key (E_Def));
               FIdx : Natural := 0;
            begin
               if EI.Has_Params and then not Is_Void_Tree (Acc_PS) then
                  declare
                     PL : SEQ_TYPE := LIST (Acc_PS);
                     P  : TREE;
                  begin
                     while not IS_EMPTY (PL) loop
                        POP (PL, P);
                        declare
                           PMode : constant NODE_NAME := KIND (P);
                           NS    : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, P));
                           PID   : TREE;
                        begin
                           while not IS_EMPTY (NS) loop
                              POP (NS, PID);
                              declare
                                 Can_P : constant TREE := Canonical_Def (PID);
                                 PK    : constant Unsigned_32 := Tree_Key (Can_P);
                                 PT    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, PID));
                                 PTI   : constant Type_Info := Get_Type_Info (Ctx, PT);
                                 Fld   : constant String := Next_Reg (Ctx.E, "apf");
                                 VI    : Var_Info;
                              begin
                                 VI.Ada_Type   := PT;
                                 VI.Pir_Type   := PTI.Pir_Type;
                                 VI.Align      := PTI.Align;
                                 VI.Owner_Subp := Ctx.Cur_Subp_Key;
                                 if PTI.Kind = TK_Unconstrained_Array
                                   or else (PTI.Kind = TK_Constrained_Array and then PTI.Is_Dynamic)
                                 then
                                    declare
                                       DP : constant String := Next_Reg (Ctx.E, "apd");
                                       ND : constant Natural := Max_Int (1, Min_Int (PTI.NDims, Max_Array_Dims));
                                    begin
                                       Emit_Inst (Ctx.E, Fld & " = field_ptr " & To_String (EI.Pkt_Type) & ", " & Pkt_Ptr & ", " & Img (FIdx));
                                       Emit_Inst (Ctx.E, DP & " = load.ptr " & Fld & ", align " & Al_Ptr (Ctx));
                                       FIdx := FIdx + 1;
                                       VI.Kind     := VK_Uncon_Array_Param;
                                       VI.Pir_Name := To_Unbounded_String (DP);
                                       VI.NDims    := ND;
                                       for D_I in 1 .. ND loop
                                          declare
                                             FF : constant String := Next_Reg (Ctx.E, "apff");
                                             FV : constant String := Next_Reg (Ctx.E, "apfv");
                                             LF : constant String := Next_Reg (Ctx.E, "aplf");
                                             LV : constant String := Next_Reg (Ctx.E, "aplv");
                                          begin
                                             Emit_Inst (Ctx.E, FF & " = field_ptr " & To_String (EI.Pkt_Type) & ", " & Pkt_Ptr & ", " & Img (FIdx));
                                             Emit_Inst (Ctx.E, FV & " = load.i64 " & FF & ", align " & Al_I64 (Ctx));
                                             FIdx := FIdx + 1;
                                             Emit_Inst (Ctx.E, LF & " = field_ptr " & To_String (EI.Pkt_Type) & ", " & Pkt_Ptr & ", " & Img (FIdx));
                                             Emit_Inst (Ctx.E, LV & " = load.i64 " & LF & ", align " & Al_I64 (Ctx));
                                             FIdx := FIdx + 1;
                                             VI.First_Regs (D_I) := To_Unbounded_String (FV);
                                             VI.Last_Regs (D_I)  := To_Unbounded_String (LV);
                                          end;
                                       end loop;
                                    end;
                                 elsif PTI.Kind /= TK_Scalar then
                                    declare
                                       PV : constant String := Next_Reg (Ctx.E, "app");
                                    begin
                                       Emit_Inst (Ctx.E, Fld & " = field_ptr " & To_String (EI.Pkt_Type) & ", " & Pkt_Ptr & ", " & Img (FIdx));
                                       Emit_Inst (Ctx.E, PV & " = load.ptr " & Fld & ", align " & Al_Ptr (Ctx));
                                       FIdx := FIdx + 1;
                                       VI.Kind     := VK_Param_Ptr;
                                       VI.Pir_Name := To_Unbounded_String (PV);
                                       if Needs_Constrained_Param (Ctx, PT, PMode) then
                                          declare
                                             CFld : constant String := Next_Reg (Ctx.E, "apcf");
                                             CVal : constant String := Next_Reg (Ctx.E, "apcv");
                                          begin
                                             Emit_Inst (Ctx.E, CFld & " = field_ptr " & To_String (EI.Pkt_Type) & ", " & Pkt_Ptr & ", " & Img (FIdx));
                                             Emit_Inst (Ctx.E, CVal & " = load.i8 " & CFld & ", align 1");
                                             FIdx := FIdx + 1;
                                             VI.Constrained_Reg := To_Unbounded_String (CVal);
                                          end;
                                       end if;
                                    end;
                                 elsif PMode = DN_OUT or else PMode = DN_IN_OUT then
                                    -- Copy-in/copy-out scalar param: formal points directly into packet slot!
                                    Emit_Inst (Ctx.E, Fld & " = field_ptr " & To_String (EI.Pkt_Type) & ", " & Pkt_Ptr & ", " & Img (FIdx));
                                    FIdx := FIdx + 1;
                                    VI.Kind     := VK_Param_Ptr;
                                    VI.Pir_Name := To_Unbounded_String (Fld);
                                 else
                                    declare
                                       SV : constant String := Next_Reg (Ctx.E, "apv");
                                    begin
                                       Emit_Inst (Ctx.E, Fld & " = field_ptr " & To_String (EI.Pkt_Type) & ", " & Pkt_Ptr & ", " & Img (FIdx));
                                       Emit_Inst (Ctx.E, SV & " = load." & To_String (PTI.Pir_Type) & " " & Fld & ", align " & Img (PTI.Align));
                                       FIdx := FIdx + 1;
                                       VI.Kind     := VK_Param_Val;
                                       VI.Pir_Name := To_Unbounded_String (SV);
                                    end;
                                 end if;
                                 VI.Captured_Slot     := Lookup_Captured_Slot (Ctx, PK);
                                 VI.Con_Captured_Slot := Lookup_Con_Captured_Slot (Ctx, PK);
                                 if VI.Kind = VK_Param_Val then
                                    Maybe_Spill_Scalar_To_Frame
                                      (Ctx, VI.Captured_Slot, To_String (VI.Pir_Name), To_String (PTI.Pir_Type),
                                       PTI.Align, PT, VI, Pfx => "asp");
                                 elsif VI.Kind = VK_Param_Ptr then
                                    Maybe_Spill_To_Frame (Ctx, VI.Captured_Slot, To_String (VI.Pir_Name));
                                 elsif VI.Kind = VK_Uncon_Array_Param then
                                    Maybe_Spill_Arr_Desc_To_Frame
                                      (Ctx, VI.Captured_Slot, To_String (VI.Pir_Name),
                                       VI.First_Regs, VI.Last_Regs, VI.NDims, VI.Has_Desc, Pfx => "apdr");
                                 end if;
                                 -- P6-W6.6: Also spill Constrained_Reg into Con_Captured_Slot for captured unconstrained-record entry params!
                                 Maybe_Spill_Con_Flag_To_Frame (Ctx, VI.Con_Captured_Slot, VI.Constrained_Reg, Pfx => "apcs");
                                 Bind_Temp_Var (Ctx, Acc_Var_Scope, PK, VI);
                                 if Tree_Key (PID) /= PK then
                                    Bind_Temp_Var (Ctx, Acc_Var_Scope, Tree_Key (PID), VI);
                                 end if;
                              end;
                           end loop;
                        end;
                     end loop;
                  end;
               end if;
            end;
         end if;

         if Has_Body then
            -- Wrap accept body so unhandled exception propagates to BOTH caller and acceptor (LRM 11.5)
            declare
               H_Lbl : constant String := Next_Label (Ctx.E, "acc_exc");
               R_Lbl : constant String := Next_Label (Ctx.E, "acc_ret");
               E_Lbl : constant String := Next_Label (Ctx.E, "acc_end");
               Exn_R : constant String := Next_Reg (Ctx.E, "aex");
            begin
               Push_Handler (Ctx, H_Lbl);
               Accept_Vecs.Append (Ctx.Accept_Frames, (End_Label     => To_Unbounded_String (R_Lbl),
                                          Cleanup_Depth => Cleanup_Depth (Ctx)));
               Emit_Stm_List (Ctx, Acc_SS);
               Accept_Vecs.Delete_Last (Ctx.Accept_Frames);
               Handler_Vecs.Delete_Last (Ctx.Handlers);
               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & R_Lbl);
               end if;
               Emit_Label (Ctx.E, R_Lbl);
               Emit_Call_Or_Invoke (Ctx, "@__ada_accept_end", Self_Reg & ", " & Call_Reg & ", 0", "", Dummy, Nounwind => True);
               Emit_Term (Ctx.E, "jmp " & E_Lbl);
               Emit_Label (Ctx.E, H_Lbl, Exn_R & ": ptr");
               Emit_Call_Or_Invoke (Ctx, "@__ada_accept_end", Self_Reg & ", " & Call_Reg & ", " & Exn_R, "", Dummy, Nounwind => True);
               Emit_Raise_Reg (Ctx, Exn_R);
               Emit_Label (Ctx.E, E_Lbl);
            end;
         else
            Emit_Call_Or_Invoke (Ctx, "@__ada_accept_end", Self_Reg & ", " & Call_Reg & ", 0", "", Dummy, Nounwind => True);
         end if;

         Restore_Temp_Vars (Ctx, Acc_Var_Scope);
      end Emit_Accept_Core;

      function Compute_Accept_EIdx (Acc_Node : TREE) return String is
         Task_Unused : TREE;
         E_Def       : TREE;
         Fam_E       : TREE;
         pragma Warnings (Off, Task_Unused);
      begin
         Parse_Entry_Name (Ctx, D (AS_NAME, Acc_Node), Task_Unused, E_Def, Fam_E);
         if not Is_Void_Tree (E_Def) and then Entry_Maps.Contains (Ctx.Entries, Tree_Key (E_Def)) then
            declare
               EI : constant Entry_Info := Entry_Maps.Element (Ctx.Entries, Tree_Key (E_Def));
            begin
               return Emit_Entry_Index_Reg (Ctx, EI, Fam_E);
            end;
         end if;
         declare
            C : constant String := Next_Reg (Ctx.E, "aez");
         begin
            Emit_Inst (Ctx.E, C & " = const.i32 0");
            return C;
         end;
      end Compute_Accept_EIdx;
   begin
      if Length (Self_R) = 0 then
         Emit_Call_Or_Invoke (Ctx, "@__ada_task_self", "", "ptr", Self_R, Nounwind => True);
      end if;
      if K = DN_ACCEPT then
         declare
            EIdx     : constant String := Compute_Accept_EIdx (Stm);
            Pkt_Slot : constant String := Next_Reg (Ctx.E, "apks");
            Call_R   : Unbounded_String;
            Pkt_R    : constant String := Next_Reg (Ctx.E, "apkr");
         begin
            Emit_Entry_Alloca (Ctx.E, Pkt_Slot & " = alloca ptr, align " & Al_Ptr (Ctx));
            Emit_Call_Or_Invoke (Ctx, "@__ada_accept_begin",
              To_String (Self_R) & ", " & EIdx & ", " & Pkt_Slot, "ptr", Call_R);
            Emit_Inst (Ctx.E, Pkt_R & " = load.ptr " & Pkt_Slot & ", align " & Al_Ptr (Ctx));
            Emit_Accept_Core (Stm, To_String (Self_R), Pkt_R, To_String (Call_R));
         end;
      else -- DN_SELECTIVE_WAIT
         declare
            Clauses : SEQ_TYPE := LIST (D (AS_TEST_CLAUSE_ELEM_S, Stm));
            C_Node  : TREE;
            type Sel_Arm is record
               Alt_Kind : Natural := 0; -- 1=accept, 2=delay, 3=terminate
               Guard    : TREE := CONST_VOID;
               First_S  : TREE := CONST_VOID;
               Stm_S    : TREE := CONST_VOID;
               Arm_Lbl  : Unbounded_String;
            end record;
            package Sel_Arm_Vecs is new A83_Vectors (Natural, Sel_Arm);
            Arms     : Sel_Arm_Vecs.Vector;
            NArm     : Natural := 0;
            Else_SS  : constant TREE := D (AS_STM_S, Stm);
            Has_Else : constant Boolean := not Is_Void_Tree (Else_SS) and then not IS_EMPTY (LIST (Else_SS));
         begin
            while not IS_EMPTY (Clauses) loop
               POP (Clauses, C_Node);
               if KIND (C_Node) = DN_SELECT_ALTERNATIVE then
                  declare
                     SS : constant TREE := D (AS_STM_S, C_Node);
                     SL : SEQ_TYPE := MAKE;
                     FS : TREE := CONST_VOID;
                     A  : Sel_Arm;
                  begin
                     if not Is_Void_Tree (SS) then
                        SL := LIST (SS);
                     end if;
                     while not IS_EMPTY (SL) loop
                        POP (SL, FS);
                        exit when KIND (FS) /= DN_STM_PRAGMA;
                     end loop;
                     A.Guard   := D (AS_EXP, C_Node);
                     A.First_S := FS;
                     A.Stm_S   := SS;
                     A.Arm_Lbl := To_Unbounded_String (Next_Label (Ctx.E, "sw_a"));
                     if not Is_Void_Tree (FS) then
                        if KIND (FS) = DN_ACCEPT then A.Alt_Kind := 1;
                        elsif KIND (FS) = DN_DELAY then A.Alt_Kind := 2;
                        elsif KIND (FS) = DN_TERMINATE then A.Alt_Kind := 3;
                        end if;
                     end if;
                     Sel_Arm_Vecs.Append (Arms, A);
                     NArm := NArm + 1;
                  end;
               end if;
            end loop;

            declare
               Alloc_N  : constant Natural := Max_Int (1, NArm);
               AK_Arr   : constant String := Next_Reg (Ctx.E, "swk");
               EI_Arr   : constant String := Next_Reg (Ctx.E, "swe");
               DL_Arr   : constant String := Next_Reg (Ctx.E, "swd");
               Pkt_Slot : constant String := Next_Reg (Ctx.E, "swps");
               Cal_Slot : constant String := Next_Reg (Ctx.E, "swcs");
               Chosen   : Unbounded_String;
               L_End    : constant String := Next_Label (Ctx.E, "sw_end");
               L_Else   : constant String := Next_Label (Ctx.E, "sw_els");
               L_Term   : constant String := Next_Label (Ctx.E, "sw_trm");
               Sw_Str   : Unbounded_String;
            begin
               Emit_Entry_Alloca (Ctx.E, AK_Arr & " = alloca array(" & Img (Alloc_N) & ", i32), align " & Al_I32 (Ctx));
               Emit_Entry_Alloca (Ctx.E, EI_Arr & " = alloca array(" & Img (Alloc_N) & ", i32), align " & Al_I32 (Ctx));
               Emit_Entry_Alloca (Ctx.E, DL_Arr & " = alloca array(" & Img (Alloc_N) & ", i64), align " & Al_I64 (Ctx));
               Emit_Entry_Alloca (Ctx.E, Pkt_Slot & " = alloca ptr, align " & Al_Ptr (Ctx));
               Emit_Entry_Alloca (Ctx.E, Cal_Slot & " = alloca ptr, align " & Al_Ptr (Ctx));

               -- P3-4.15: LRM 9.7.1(5) Pass 1: evaluate ALL guards before any delay/entry-family index expressions
               for I in 0 .. NArm - 1 loop
                  declare
                     Arm : constant Sel_Arm := Sel_Arm_Vecs.Element (Arms, I);
                     KP  : constant String := Next_Reg (Ctx.E, "swkp");
                     EP  : constant String := Next_Reg (Ctx.E, "swep");
                     DP  : constant String := Next_Reg (Ctx.E, "swdp");
                  begin
                     Emit_Inst (Ctx.E, KP & " = elem_ptr i32, " & AK_Arr & ", " & Img (I));
                     Emit_Inst (Ctx.E, EP & " = elem_ptr i32, " & EI_Arr & ", " & Img (I));
                     Emit_Inst (Ctx.E, DP & " = elem_ptr i64, " & DL_Arr & ", " & Img (I));
                     Emit_Inst (Ctx.E, "store.i32 0, " & EP & ", align " & Al_I32 (Ctx));
                     Emit_Inst (Ctx.E, "store.i64 0, " & DP & ", align " & Al_I64 (Ctx));
                     if not Is_Void_Tree (Arm.Guard) then
                        declare
                           GV  : constant Expr_Val := Emit_Expr (Ctx, Arm.Guard);
                           GR  : constant String := Emit_Scalar_Coerce (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i8");
                           Sel : constant String := Next_Reg (Ctx.E, "swks");
                        begin
                           Emit_Inst (Ctx.E, Sel & " = select.i32 " & GR & ", " & Img (Arm.Alt_Kind) & ", 0");
                           Emit_Inst (Ctx.E, "store.i32 " & Sel & ", " & KP & ", align " & Al_I32 (Ctx));
                        end;
                     else
                        Emit_Inst (Ctx.E, "store.i32 " & Img (Arm.Alt_Kind) & ", " & KP & ", align " & Al_I32 (Ctx));
                     end if;
                  end;
               end loop;

               -- Pass 2: evaluate entry-family indices and delay durations ONLY for open alternatives
               for I in 0 .. NArm - 1 loop
                  declare
                     Arm : constant Sel_Arm := Sel_Arm_Vecs.Element (Arms, I);
                  begin
                     if Arm.Alt_Kind = 1 or else Arm.Alt_Kind = 2 then
                        declare
                           KP : constant String := Next_Reg (Ctx.E, "swk2");
                           EP : constant String := Next_Reg (Ctx.E, "swe2");
                           DP : constant String := Next_Reg (Ctx.E, "swd2");
                        begin
                           Emit_Inst (Ctx.E, KP & " = elem_ptr i32, " & AK_Arr & ", " & Img (I));
                           Emit_Inst (Ctx.E, EP & " = elem_ptr i32, " & EI_Arr & ", " & Img (I));
                           Emit_Inst (Ctx.E, DP & " = elem_ptr i64, " & DL_Arr & ", " & Img (I));
                           if not Is_Void_Tree (Arm.Guard) then
                              declare
                                 KV    : constant String := Next_Reg (Ctx.E, "swkv");
                                 Is_Op : constant String := Next_Reg (Ctx.E, "swop");
                                 L_Opn : constant String := Next_Label (Ctx.E, "swg_o");
                                 L_Cls : constant String := Next_Label (Ctx.E, "swg_c");
                              begin
                                 Emit_Inst (Ctx.E, KV & " = load.i32 " & KP & ", align " & Al_I32 (Ctx));
                                 Emit_Inst (Ctx.E, Is_Op & " = cmp_ne.i32 " & KV & ", 0");
                                 Emit_Term (Ctx.E, "br " & Is_Op & ", " & L_Opn & ", " & L_Cls);
                                 Emit_Label (Ctx.E, L_Opn);
                                 if Arm.Alt_Kind = 1 then
                                    Emit_Inst (Ctx.E, "store.i32 " & Compute_Accept_EIdx (Arm.First_S) & ", " & EP & ", align " & Al_I32 (Ctx));
                                 else
                                    Emit_Inst (Ctx.E, "store.i64 " & Emit_Duration_Ns (Ctx, D (AS_EXP, Arm.First_S)) & ", " & DP & ", align " & Al_I64 (Ctx));
                                 end if;
                                 Emit_Term (Ctx.E, "jmp " & L_Cls);
                                 Emit_Label (Ctx.E, L_Cls);
                              end;
                           else
                              if Arm.Alt_Kind = 1 then
                                 Emit_Inst (Ctx.E, "store.i32 " & Compute_Accept_EIdx (Arm.First_S) & ", " & EP & ", align " & Al_I32 (Ctx));
                              else
                                 Emit_Inst (Ctx.E, "store.i64 " & Emit_Duration_Ns (Ctx, D (AS_EXP, Arm.First_S)) & ", " & DP & ", align " & Al_I64 (Ctx));
                              end if;
                           end if;
                        end;
                     end if;
                  end;
               end loop;

               Emit_Call_Or_Invoke (Ctx, "@__ada_select_wait",
                 To_String (Self_R) & ", " & Img (NArm) & ", " &
                 AK_Arr & ", " & EI_Arr & ", " & DL_Arr & ", " &
                 A83_Strings.Sel_Str (Has_Else, "1", "0") & ", " & Pkt_Slot & ", " & Cal_Slot,
                 "i32", Chosen);

               Append (Sw_Str, "        .case -2, " & L_Term & ASCII.LF);
               if Has_Else then
                  Append (Sw_Str, "        .case -1, " & L_Else & ASCII.LF);
               end if;
               for I in 0 .. NArm - 1 loop
                  Append (Sw_Str, "        .case " & Img (I) & ", " & To_String (Sel_Arm_Vecs.Element (Arms, I).Arm_Lbl) & ASCII.LF);
               end loop;
               Emit_Term (Ctx.E, "switch.i32 " & To_String (Chosen) & ", " & L_End & ASCII.LF & To_String (Sw_Str) & "    .endswitch");

               Emit_Label (Ctx.E, L_Term);
               if Length (Ctx.Cur_Task_Exit_Lbl) > 0 then
                  Emit_Unwind_To (Ctx, Ctx.Cur_Task_Base_Cleanup_Depth);
                  Emit_Term (Ctx.E, "jmp " & To_String (Ctx.Cur_Task_Exit_Lbl));
               else
                  Emit_Term (Ctx.E, "ret");
               end if;

               if Has_Else then
                  Emit_Label (Ctx.E, L_Else);
                  Emit_Stm_List (Ctx, Else_SS);
                  if not Is_Terminated (Ctx.E) then Emit_Term (Ctx.E, "jmp " & L_End); end if;
               end if;

               for I in 0 .. NArm - 1 loop
                  declare
                     Arm        : constant Sel_Arm := Sel_Arm_Vecs.Element (Arms, I);
                     SL         : SEQ_TYPE := MAKE;
                     S_It       : TREE;
                     Past_First : Boolean := False;
                  begin
                     Emit_Label (Ctx.E, To_String (Arm.Arm_Lbl));
                     if not Is_Void_Tree (Arm.Stm_S) then
                        SL := LIST (Arm.Stm_S);
                     end if;
                     while not IS_EMPTY (SL) loop
                        POP (SL, S_It);
                        if not Past_First then
                           if S_It = Arm.First_S then
                              Past_First := True;
                              if Arm.Alt_Kind = 1 then
                                 declare
                                    PR : constant String := Next_Reg (Ctx.E, "swpr");
                                    CR : constant String := Next_Reg (Ctx.E, "swcr");
                                 begin
                                    Emit_Inst (Ctx.E, PR & " = load.ptr " & Pkt_Slot & ", align " & Al_Ptr (Ctx));
                                    Emit_Inst (Ctx.E, CR & " = load.ptr " & Cal_Slot & ", align " & Al_Ptr (Ctx));
                                    Emit_Accept_Core (Arm.First_S, To_String (Self_R), PR, CR);
                                 end;
                              end if;
                           end if;
                        else
                           if not Is_Terminated (Ctx.E) or else KIND (S_It) = DN_LABELED then
                              Emit_Stm (Ctx, S_It);
                           end if;
                        end if;
                     end loop;
                  end;
                  if not Is_Terminated (Ctx.E) then Emit_Term (Ctx.E, "jmp " & L_End); end if;
               end loop;
               Emit_Label (Ctx.E, L_End);
            end;
         end;
      end if;
   end Emit_Accept_Or_Select_Stm;

   -- =========================================================================
   -- Top-Level Statement Dispatcher
   -- =========================================================================

   procedure Emit_Stm (Ctx : Context; Stm : TREE) is
      K : constant NODE_NAME := KIND (Stm);
   begin
      if K /= DN_LABELED and then K /= DN_NULL_STM and then K /= DN_STM_PRAGMA then
         Emit_Dbg_Loc (Ctx, Stm);
      end if;
      case K is
         when DN_NULL_STM | DN_STM_PRAGMA =>
            null;

         when DN_LABELED =>
            declare
               LS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, Stm));
               LID : TREE;
            begin
               while not IS_EMPTY (LS) loop
                  POP (LS, LID);
                  declare
                     Lbl : constant String := "ada_lbl_" & Tree_Key_Str (LID) & To_String (Ctx.Gen_Inst_Tag);
                  begin
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & Lbl);
                     end if;
                     Emit_Label (Ctx.E, Lbl);
                  end;
               end loop;
               Emit_Stm (Ctx, D (AS_STM, Stm));
            end;

         when DN_GOTO =>
            declare
               LDef : constant TREE := Get_Name_Defn (D (AS_NAME, Stm));
               LK   : constant Unsigned_32 := Tree_Key (LDef);
            begin
               if I64_Maps.Contains (Ctx.Label_Cleanup_Depths, LK) then
                  Emit_Unwind_To (Ctx, Natural (I64_Maps.Element (Ctx.Label_Cleanup_Depths, LK)));
               end if;
               Emit_Term (Ctx.E, "jmp ada_lbl_" & Tree_Key_Str (LDef) & To_String (Ctx.Gen_Inst_Tag));
            end;

         when DN_ASSIGN =>
            Emit_Assign_Stm (Ctx, Stm);

         when DN_IF =>
            Emit_If_Stm (Ctx, Stm);

         when DN_CASE =>
            Emit_Case_Stm (Ctx, Stm);

         when DN_LOOP =>
            Emit_Loop_Stm (Ctx, Stm);

         when DN_EXIT =>
            Emit_Exit_Stm (Ctx, Stm);

         when DN_BLOCK =>
            Emit_Block_Body (Ctx, D (AS_BLOCK_BODY, Stm), Is_Subp => False);

         when DN_RETURN =>
            Emit_Return_Stm (Ctx, Stm);

         when DN_RAISE =>
            declare
               EN : constant TREE := D (AS_NAME, Stm);
            begin
               if Is_Void_Tree (EN) then
                  -- Bare "raise;" inside exception handler: re-raise current caught exception
                  for I in reverse 0 .. Natural (Handler_Vecs.Length (Ctx.Handlers)) - 1 loop
                     if Handler_Vecs.Element (Ctx.Handlers, I).In_Handler then
                        Emit_Raise_Reg (Ctx, To_String (Handler_Vecs.Element (Ctx.Handlers, I).Current_Exn));
                        return;
                     end if;
                  end loop;
                  Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
               else
                  Emit_Raise_Tag (Ctx, Get_Exc_Tag (Ctx, Get_Name_Defn (EN)));
               end if;
            end;

         when DN_DELAY =>
            declare
               Ns    : constant String := Emit_Duration_Ns (Ctx, D (AS_EXP, Stm));
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_delay", Ns, "", Dummy, Nounwind => True);
            end;

         when DN_ABORT =>
            Emit_Abort_Stm (Ctx, Stm);

         when DN_TERMINATE =>
            if Length (Ctx.Cur_Task_Exit_Lbl) > 0 then
               -- Unwind any nested block masters/SS/SP inside the task body (task's own master is left at Cur_Task_Exit_Lbl)
               Emit_Unwind_To (Ctx, Ctx.Cur_Task_Base_Cleanup_Depth);
               Emit_Term (Ctx.E, "jmp " & To_String (Ctx.Cur_Task_Exit_Lbl));
            else
               Emit_Term (Ctx.E, "ret");
            end if;

         when DN_PROCEDURE_CALL | DN_ENTRY_CALL | DN_COND_ENTRY | DN_TIMED_ENTRY =>
            Emit_Entry_Call_Stm (Ctx, Stm);

         when DN_ACCEPT | DN_SELECTIVE_WAIT =>
            Emit_Accept_Or_Select_Stm (Ctx, Stm);

         when others =>
            Emit_Comment (Ctx.E, "Unhandled statement: " & NODE_IMAGE (K));
      end case;
   end Emit_Stm;

end Cg_Stmt;
