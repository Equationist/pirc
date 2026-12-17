program t12_exceptions;
{$mode objfpc}
{$H+}

uses SysUtils;

type
  EMyError = class(Exception)
  public
    Code: LongInt;
    constructor CreateCode(const Msg: AnsiString; ACode: LongInt);
  end;

constructor EMyError.CreateCode(const Msg: AnsiString; ACode: LongInt);
begin
  inherited Create(Msg);
  Code := ACode;
end;

procedure InnerThrow(doRaise: Boolean);
begin
  try
    WriteLn('inner_try');
    if doRaise then
      raise EMyError.CreateCode('boom', 77);
    WriteLn('inner_normal');
  finally
    WriteLn('inner_finally');
  end;
end;

begin
  try
    InnerThrow(False);
  except
    WriteLn('unexpected');
  end;

  try
    try
      InnerThrow(True);
    except
      on E: EMyError do
      begin
        WriteLn('caught_my:', E.Message, ':', E.Code);
        raise;
      end;
    end;
  except
    on E: Exception do
      WriteLn('recaught:', E.Message);
  end;
  WriteLn('done');
end.
