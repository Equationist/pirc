{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit agpir;

{$i fpcdefs.inc}

interface

uses
  globtype, globals, systems, aasmbase, aasmtai, aasmdata, assemble, link, import, export, expunix;

type
  TPirAssembler = class(TExternalAssembler)
  public
    function MakeCmdLine: TCmdStr; override;
    procedure WriteTree(p: TAsmList); override;
    procedure WriteAsmList; override;
    procedure MakeObject; override;
  end;

  TPirLinker = class(TExternalLinker)
  public
    constructor Create; override;
    procedure SetDefaultInfo; override;
    function MakeExecutable: boolean; override;
    function MakeSharedLibrary: boolean; override;
    procedure InitSysInitUnitName; override;
  end;

  TPirImportLib = class(timportlib)
  public
    procedure generatelib; override;
  end;

  TPirExportLib = class(texportlibunix)
  public
    procedure setinitname(list: TAsmList; const s: string); override;
    procedure setfininame(list: TAsmList; const s: string); override;
  end;

implementation

uses
  fmodule, i_darwin, fpc_pir_codegen;

function TPirAssembler.MakeCmdLine: TCmdStr;
begin
  result := '';
end;

procedure TPirAssembler.WriteTree(p: TAsmList);
begin
end;

procedure TPirAssembler.WriteAsmList;
begin
  if (PirCG <> nil) and PirCG.Enabled then
    PirCG.FinishModule(current_module);
end;

procedure TPirAssembler.MakeObject;
begin
  WriteAsmList;
end;

constructor TPirLinker.Create;
begin
  inherited Create;
end;

procedure TPirLinker.SetDefaultInfo;
begin
end;

function TPirLinker.MakeExecutable: boolean;
begin
  result := true;
end;

function TPirLinker.MakeSharedLibrary: boolean;
begin
  result := true;
end;

procedure TPirLinker.InitSysInitUnitName;
begin
  sysinitunit := 'si_c';
end;

procedure TPirImportLib.generatelib;
begin
end;

procedure TPirExportLib.setinitname(list: TAsmList; const s: string);
begin
end;

procedure TPirExportLib.setfininame(list: TAsmList; const s: string);
begin
end;

const
  as_pir_darwin_info: tasminfo = (
    id          : as_darwin;
    idtxt       : 'PIR';
    asmbin      : '';
    asmcmd      : '';
    supported_targets : [system_aarch64_darwin, system_x86_64_darwin, system_aarch64_linux, system_x86_64_linux];
    flags       : [af_needar, af_smartlink_sections];
    labelprefix : 'L';
    comment     : '; ';
    dollarsign  : '$'
  );

  as_pir_clang_darwin_info: tasminfo = (
    id          : as_clang_asdarwin;
    idtxt       : 'PIR';
    asmbin      : '';
    asmcmd      : '';
    supported_targets : [system_aarch64_darwin, system_x86_64_darwin, system_aarch64_linux, system_x86_64_linux];
    flags       : [af_needar, af_smartlink_sections];
    labelprefix : 'L';
    comment     : '; ';
    dollarsign  : '$'
  );

  as_pir_gas_info: tasminfo = (
    id          : as_gas;
    idtxt       : 'PIR';
    asmbin      : '';
    asmcmd      : '';
    supported_targets : [system_aarch64_darwin, system_x86_64_darwin, system_aarch64_linux, system_x86_64_linux];
    flags       : [af_needar, af_smartlink_sections];
    labelprefix : '.L';
    comment     : '; ';
    dollarsign  : '$'
  );

initialization
  RegisterAssembler(as_pir_darwin_info, TPirAssembler);
  RegisterAssembler(as_pir_clang_darwin_info, TPirAssembler);
  RegisterAssembler(as_pir_gas_info, TPirAssembler);
  RegisterImport(system_aarch64_darwin, TPirImportLib);
  RegisterExport(system_aarch64_darwin, TPirExportLib);
  RegisterTarget(system_aarch64_darwin_info);
  RegisterLinker(ld_darwin, TPirLinker);
  RegisterLinker(ld_linux, TPirLinker);
end.
