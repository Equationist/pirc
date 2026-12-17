{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit cpunode;

{$i fpcdefs.inc}

interface

uses
  node, ncnv, ninl;

type
  TPirTypeConvNode = class(ttypeconvnode)
  protected
    function first_int_to_real: tnode; override;
  end;

  TPirInlineNode = class(tinlinenode)
  public
    function first_abs_real: tnode; override;
    function first_sqr_real: tnode; override;
    function first_sqrt_real: tnode; override;
    function first_round_real: tnode; override;
    function first_trunc_real: tnode; override;
  end;

implementation

uses
  cgbase,
  rgcpu,
  symcpu,
  aasmdef;

function TPirTypeConvNode.first_int_to_real: tnode;
begin
  expectloc := LOC_MMREGISTER;
  result := nil;
end;

function TPirInlineNode.first_abs_real: tnode;
begin
  expectloc := LOC_MMREGISTER;
  result := nil;
end;

function TPirInlineNode.first_sqr_real: tnode;
begin
  expectloc := LOC_MMREGISTER;
  result := nil;
end;

function TPirInlineNode.first_sqrt_real: tnode;
begin
  expectloc := LOC_MMREGISTER;
  result := nil;
end;

function TPirInlineNode.first_round_real: tnode;
begin
  expectloc := LOC_REGISTER;
  result := nil;
end;

function TPirInlineNode.first_trunc_real: tnode;
begin
  expectloc := LOC_REGISTER;
  result := nil;
end;

initialization
  ctypeconvnode := TPirTypeConvNode;
  cinlinenode := TPirInlineNode;
end.
