-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 8 scopes, visibility, use/use type, child unit visibility,
-- homograph detection, and overloading symbol tables.

package A95_Sem.Scopes is

   procedure Push_Scope
     (S         : in out Sem_Context;
      Kind      : Scope_Kind;
      Owner     : Node_Id := Nil_Node_Id;
      Bump_Acc  : Boolean := False);

   procedure Pop_Scope (S : in out Sem_Context);

   -- Register a defining name in the current scope (checks homograph legality RM 8.3)
   procedure Enter_Decl
     (S            : in out Sem_Context;
      Def_Name     : Node_Id;
      Allow_Over   : Boolean := False;
      Check_Homo   : Boolean := True);

   -- Record symbol tables on an owning package/record/task/protected node
   procedure Save_Owner_Syms
     (S          : in out Sem_Context;
      Owner      : Node_Id;
      Is_Private : Boolean := False;
      Is_All     : Boolean := False);

   procedure Add_Owner_Sym
     (S          : in out Sem_Context;
      Owner      : Node_Id;
      Def_Name   : Node_Id;
      Is_Private : Boolean := False);

   -- Copy owner symbol maps from Src_Owner to Dst_Owner (for renamings / derived records / instances)
   procedure Copy_Owner_Syms
     (S         : in out Sem_Context;
      Src_Owner : Node_Id;
      Dst_Owner : Node_Id;
      Copy_Priv : Boolean := False);

   -- True if Def_Name is already registered in the innermost active scope
   function Already_In_Current_Scope
     (S        : Sem_Context;
      Def_Name : Node_Id) return Boolean;

   -- True if Unit_U is a descendant compilation unit of Anc_U (following Parent_Unit)
   function Is_Descendant_Unit (Unit_U : Unit_Id; Anc_U : Unit_Id) return Boolean;

   -- Re-open an existing package/record/task/protected scope (e.g. for package body or child unit)
   procedure Open_Owner_Symbols
     (S            : in out Sem_Context;
      Owner        : Node_Id;
      Include_Priv : Boolean := False);

   -- Use clauses (RM 8.4)
   procedure Add_Use_Package (S : in out Sem_Context; Pkg_Decl : Node_Id);
   procedure Add_Use_Type    (S : in out Sem_Context; Type_Decl : Node_Id);

   -- Lookup directly visible declarations matching Name (may return overloaded set!)
   function Lookup_Direct
     (S          : Sem_Context;
      Name       : Name_Id;
      Allow_Ops  : Boolean := True) return Node_Vecs.Vector;

   -- Lookup in current scope ONLY (for homograph / completion matching)
   function Lookup_Current_Scope
     (S    : Sem_Context;
      Name : Name_Id) return Node_Vecs.Vector;

   -- Lookup selected component / expanded name inside Owner (package, record, task, protected, subp)
   function Lookup_Selected
     (S            : Sem_Context;
      Owner        : Node_Id;
      Selector     : Name_Id;
      Include_Priv : Boolean := False) return Node_Vecs.Vector;

   -- True if a defining name is overloadable (subprogram, enum literal, entry)
   function Is_Overloadable (Def_Name : Node_Id) return Boolean;

   -- Follow package renamings and generic instantiations to the symbol-owning declaration
   function Resolve_Owner (S : Sem_Context; Owner : Node_Id) return Node_Id;

   -- Check whether private part of Pkg_Decl is currently visible (same package, body, or child unit)
   function Can_See_Private_Part (S : Sem_Context; Pkg_Decl : Node_Id) return Boolean;

   -- Resolve a simple or dotted name node to its target defining name(s).
   -- The 2-parameter overload defaults to Allow_String_Op => False,
   -- Allow_Enclosing_Scope => True.
   function Resolve_Name_Candidates
     (S         : Sem_Context;
      Name_Node : Node_Id) return Node_Vecs.Vector;

   function Resolve_Name_Candidates
     (S                     : Sem_Context;
      Name_Node             : Node_Id;
      Allow_String_Op       : Boolean;
      Allow_Enclosing_Scope : Boolean := True) return Node_Vecs.Vector;

end A95_Sem.Scopes;
