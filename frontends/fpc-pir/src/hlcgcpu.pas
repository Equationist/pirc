{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
{ PIR high-level code generator hook.
  Replaces upstream aarch64/hlcgcpu.pas via unit search path priority (zero upstream edits)
  so interface wrapper thunks (g_intf_wrapper) are emitted directly as portable PIR v1.0.0 HIR
  procedures instead of raw AArch64 assembly. }
unit hlcgcpu;

{$i fpcdefs.inc}

interface

uses
  symtype, aasmdata, symdef, cgbase, cgutils, hlcgobj, hlcg2ll;

type
  thlcgpir = class(thlcg2ll)
    procedure g_intf_wrapper(list: TAsmList; procdef: tprocdef; const labelname: string; ioffset: longint); override;
  end;

procedure create_hlcodegen;

implementation

uses
  cgcpu, fpc_pir_codegen;

procedure thlcgpir.g_intf_wrapper(list: TAsmList; procdef: tprocdef; const labelname: string; ioffset: longint);
begin
  if (PirCG <> nil) and PirCG.Enabled then
    PirCG.EmitIntfWrapper(procdef, labelname, ioffset);
end;

procedure create_hlcodegen;
begin
  hlcg := thlcgpir.create;
  create_codegen;
end;

end.
