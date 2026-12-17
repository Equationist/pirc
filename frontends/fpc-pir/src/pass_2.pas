{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit pass_2;

{$i fpcdefs.inc}

interface

uses
  node;

type
  tenumflowcontrol = (
    fc_exit,
    fc_break,
    fc_continue,
    fc_inflowcontrol,
    fc_gotolabel,
    fc_catching_exceptions,
    fc_unwind_exit,
    fc_unwind_loop,
    fc_lefthandled,
    fc_no_direct_exit
  );
  tflowcontrol = set of tenumflowcontrol;

var
  flowcontrol: tflowcontrol;

function do_secondpass(var p: tnode): boolean;
procedure secondpass(p: tnode);

implementation

uses
  globtype, globals, nbas, procinfo, psub, aasmbase, aasmtai, aasmdata,
  fpc_pir_codegen;

procedure mark_asmnode(n: tasmnode);
var
  m: tai_marker;
begin
  if assigned(n) and not assigned(n.currenttai) then
  begin
    m := tai_marker.create(mark_Position);
    current_asmdata.CurrAsmList.concat(m);
    n.currenttai := m;
  end;
end;

function do_secondpass(var p: tnode): boolean;
var
  cgpi: tcgprocinfo;
begin
  flowcontrol := [];
  if assigned(current_procinfo) then
  begin
    cgpi := tcgprocinfo(current_procinfo);
    mark_asmnode(cgpi.entry_asmnode);
    mark_asmnode(cgpi.loadpara_asmnode);
    mark_asmnode(cgpi.stackcheck_asmnode);
    mark_asmnode(cgpi.init_asmnode);
    mark_asmnode(cgpi.final_asmnode);
    mark_asmnode(cgpi.exitlabel_asmnode);
    if pi_needs_implicit_finally in cgpi.flags then
      include(cgpi.flags, pi_has_implicit_finally);
    if (PirCG <> nil) and PirCG.Enabled then
      PirCG.EmitProcedure(current_procinfo, p);
  end;
  result := false;
end;

procedure secondpass(p: tnode);
begin
  do_secondpass(p);
end;

end.
