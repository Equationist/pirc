-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Containers.Vectors;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;

package Cg_Stmt is

   -- Emit a complete DIANA compilation node (all compilation units, or only Only_CU when > 0)
   Elab_Cycle_Error : exception;

   procedure Emit_Compilation (Ctx : in out Context; Comp_Node : TREE; Only_CU : Natural := 0);

private

   type Cap_Pair is record
      Var_Key   : Unsigned_32 := 0;
      Path_Hash : Unsigned_64 := 0;
      Cap_Key   : Unsigned_64 := 0;
   end record;

   package Cap_Vecs is new Ada.Containers.Vectors
     (Index_Type   => Natural,
      Element_Type => Cap_Pair);

   type Gen_Body_Sym_Kind is
     (GBK_Obj_Or_Subp,
      GBK_Exc,
      GBK_Task_Elab,
      GBK_Task_Body);

   type Enclosing_Inst_Array is array (1 .. 8) of TREE;

   -- Internal cross-domain entry points shared with Cg_Stmt child packages
   procedure Pre_Register_Subp
     (Ctx            : in out Context;
      Subp_Id        : TREE;
      Spec_Node      : TREE;
      Parent_Subp    : Unsigned_32;
      Is_Subunit     : Boolean := False;
      Force_Remangle : Boolean := False);

   procedure Pre_Reg_Nested_Items
     (Ctx                  : in out Context;
      DS                   : TREE;
      Force_Subunit_Extern : Boolean := False;
      Use_Zero_Parent      : Boolean := False);

   procedure Emit_Subprogram_Body
     (Ctx              : in out Context;
      Body_Node        : TREE;
      Override_Id      : TREE := CONST_VOID;
      Override_Spec    : TREE := CONST_VOID;
      Is_Exported      : Boolean := False;
      Is_Subunit       : Boolean := False;
      Extern_Elab_Flag : String := "");

   procedure Emit_Task_Body
     (Ctx       : in out Context;
      Body_Node : TREE);

   procedure Emit_Decl_Items
     (Ctx        : in out Context;
      Item_S     : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : out Boolean;
      Only_Item  : TREE := CONST_VOID);

   procedure Emit_Block_Body
     (Ctx        : in out Context;
      Block_Node : TREE;
      Is_Subp    : Boolean;
      Has_Stubs  : Boolean := False);

   procedure Emit_Stm_List (Ctx : in out Context; Stm_S : TREE);
   procedure Emit_Stm (Ctx : in out Context; Stm : TREE);

   procedure Emit_Exception_Handlers
     (Ctx       : in out Context;
      Alt_S     : TREE;
      Hdl_Label : String;
      After_Lbl : String);

   function Type_Contains_Task (Ctx : in out Context; Raw_T : TREE; Depth : Natural := 0) return Boolean;
   function Item_List_Has_Tasks (Ctx : in out Context; Item_S : TREE) return Boolean;
   procedure Scan_Label_Cleanup_Depths (Ctx : in out Context; Node : TREE; Depth : Natural);

   function Find_Gen_Subunit_Body (Ctx : Context; Item : TREE) return TREE;
   function Is_Gen_Subunit_Stub (Ctx : Context; Item : TREE) return Boolean;
   function Is_RTL_Generic (Gen_Id : TREE) return Boolean;
   function Tree_Uses_SS (Ctx : in out Context; Node : TREE) return Boolean;
   procedure Map_Decl_List_Ids (Ctx : in out Context; Gen_DS : TREE; Inst_DS : TREE);

   procedure Scan_Tree_For_Captures
     (Ctx           : in out Context;
      Node          : TREE;
      Current_Subp  : Unsigned_32;
      Owner_Map     : Var_Maps.Map;
      Parent_Map    : in out Subp_Maps.Map;
      Captured_Vars : in out Cap_Vecs.Vector;
      Nested_Subps  : in out U32_Vecs.Vector;
      Target_Owner  : Unsigned_32);

   procedure Emit_Generic_Instantiation
     (Ctx        : in out Context;
      Inst_Decl  : TREE;
      Export_All : Boolean;
      Has_Dyn    : in out Boolean;
      Body_Only  : Boolean := False);

   -- Shared Dijkstra-display save/restore for subunit-visible globals
   procedure Emit_Save_Stub_Global
     (Ctx          : in out Context;
      Sym          : String;
      Pir_Type     : String;
      Align        : Natural;
      Addr_Reg_Out : out Unbounded_String;
      Guarded      : Boolean := True;
      Byte_Size    : Natural := 0;
      Addr_Reg_In  : String := "";
      Pfx          : String := "sv");

   procedure Emit_Save_Stub_Global
     (Ctx         : in out Context;
      Sym         : String;
      Pir_Type    : String;
      Align       : Natural;
      Guarded     : Boolean := True;
      Byte_Size   : Natural := 0;
      Addr_Reg_In : String := "";
      Pfx         : String := "sv");

   -- Shared symbol naming, TLS storage, and string helpers
   function Strip_At_Prefix (Sym : String) return String;
   function To_Upper (S : String) return String;
   function Global_Storage_Kind (Ctx : Context; Def : TREE) return String;

   function Should_Export_Global
     (Ctx        : Context;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Def        : TREE) return Boolean;

   function Is_Gen_Body_Export
     (Ctx        : Context;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Def        : TREE) return Boolean;

   function Gen_Body_Export_Sym
     (Exp_Pfx : String;
      Tail    : String;
      Kind    : Gen_Body_Sym_Kind := GBK_Obj_Or_Subp) return String;

   procedure Resolve_Global_Object_Sym
     (Ctx        : Context;
      Def        : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Sym        : out Unbounded_String;
      Link       : out Unbounded_String;
      Stor_Kind  : out Unbounded_String);

   function Subp_Elab_Flag_Sym
     (Ctx      : Context;
      Subp_Id  : TREE;
      Pir_Name : String := "";
      Lib_Sep  : Boolean := False) return String;

   -- Shared generic spec ID mapping & enclosing instantiation walk
   procedure Map_Generic_Pkg_Spec_Ids
     (Ctx       : in out Context;
      Gen_Id    : TREE;
      Inst_Spec : TREE);

   procedure Collect_Enclosing_Gen_Insts
     (Start_Id : TREE;
      Regs     : out Enclosing_Inst_Array;
      Count    : out Natural);

   -- Shared capture-slot lookup & frame spilling helpers
   function Lookup_Captured_Slot
     (Ctx        : Context;
      Key        : Unsigned_32;
      Owner_Subp : Unsigned_32 := 0) return Natural;

   function Lookup_Con_Captured_Slot
     (Ctx        : Context;
      Key        : Unsigned_32;
      Owner_Subp : Unsigned_32 := 0) return Natural;

   procedure Maybe_Spill_To_Frame (Ctx : in out Context; Slot : Integer; Ptr_Reg : String);

   procedure Maybe_Spill_Arr_Desc_To_Frame
     (Ctx      : in out Context;
      Slot     : Integer;
      Data_Ptr : String;
      Firsts   : Str_Array_4;
      Lasts    : Str_Array_4;
      NDims    : Natural;
      Has_Desc : in out Boolean;
      Pfx      : String := "cdesc");

   procedure Maybe_Spill_Con_Flag_To_Frame
     (Ctx     : in out Context;
      Slot    : Integer;
      Con_Reg : Unbounded_String;
      Pfx     : String := "pcs");

   procedure Maybe_Spill_Scalar_To_Frame
     (Ctx      : in out Context;
      Slot     : Integer;
      Val_Reg  : String;
      Pir_Type : String;
      Align    : Natural;
      Ada_Type : TREE;
      V        : in out Var_Info;
      Encode   : Boolean := True;
      Pfx      : String := "pspl");

   -- Shared exception, task/entry, and array-slide helpers
   procedure Push_Handler
     (Ctx     : in out Context;
      Lbl     : String;
      SS_Mark : Unbounded_String := Null_Unbounded_String;
      SP_Mark : Unbounded_String := Null_Unbounded_String);

   procedure Emit_Try_With_Handlers
     (Ctx          : in out Context;
      Stm_S        : TREE;
      Alt_S        : TREE;
      Label_Pfx    : String := "exc";
      Save_SP      : Boolean := True;
      Save_SS      : Boolean := False;
      Activate_Mst : Unbounded_String := Null_Unbounded_String;
      Activate_Gid : Integer_64 := 0);

   procedure Parse_Entry_Name
     (Ctx       : Context;
      Name_Node : TREE;
      Task_Exp  : out TREE;
      Entry_Id  : out TREE;
      Fam_Exp   : out TREE);

   procedure Resolve_Task_Target_Ptr
     (Ctx      : in out Context;
      Task_Exp : TREE;
      Entry_Id : TREE;
      Task_Ptr : out Unbounded_String);

   procedure Emit_Store_Entry_Pair
     (Ctx       : in out Context;
      Pair_Ptr  : String;
      Task_Ptr  : String;
      EIdx_Reg  : String;
      Off_I_Out : out Unbounded_String);

   procedure Emit_Load_Entry_Pair
     (Ctx      : in out Context;
      Pair_Ptr : String;
      Task_Out : out Unbounded_String;
      EIdx_Out : out Unbounded_String);

   function Extract_Task_Spec_From_Decl
     (Ctx         : Context;
      Src         : TREE;
      Apply_Subst : Boolean := True;
      Resolve     : Boolean := True) return TREE;

   procedure Emit_Constrained_Array_Slide_Copy
     (Ctx        : in out Context;
      Dst_Ptr    : String;
      Ada_T      : TREE;
      TI         : Type_Info;
      Src_Exp    : TREE;
      Use_Base_T : Boolean := False;
      Has_Bounds : Boolean := False;
      Firsts     : Str_Array_4 := (others => Null_Unbounded_String);
      Lasts      : Str_Array_4 := (others => Null_Unbounded_String);
      ND_In      : Natural := 0);

   function Contains_Ext_Stub (Ctx : Context; Node : TREE) return Boolean;
   function Resolve_Generic_Body (Ctx : Context; Gen_Id : TREE) return TREE;
   function Get_Generic_Param_List (Ctx : Context; Gen_Id : TREE) return TREE;
   procedure Bind_Generic_Formals_Subst
     (Ctx        : in out Context;
      Gen_Id     : TREE;
      UK         : TREE;
      Types_Only : Boolean := False);
   procedure Register_Generic_Body_Node (Ctx : in out Context; Gen_Id : TREE; Body_Node : TREE);
   procedure Emit_Check_Elab_Flag_Ptr (Ctx : in out Context; Flag_Ptr : String; Pfx : String);
   procedure Emit_Pkg_Body_Stms_And_Activate
     (Ctx        : in out Context;
      Bdy_Block  : TREE;
      Task_Gid   : Integer_64;
      Master_Reg : Unbounded_String := Null_Unbounded_String;
      Label_Pfx  : String := "pexc";
      Save_Marks : Boolean := True);
   procedure Emit_Subp_Copy_Outs
     (Ctx             : in out Context;
      Leave_Masters   : Boolean := False;
      Release_Subp_SS : Boolean := True);

end Cg_Stmt;
