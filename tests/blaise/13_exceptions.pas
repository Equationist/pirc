program TestExceptions;

uses
  SysUtils;

type
  TMyBaseErr = class(Exception)
  public
    Code: Int32;
    constructor CreateCode(ACode: Int32; const AMsg: string);
  end;

  TMySubErr = class(TMyBaseErr)
  end;

constructor TMyBaseErr.CreateCode(ACode: Int32; const AMsg: string);
begin
  inherited Create(AMsg);
  Code := ACode;
end;

procedure Risky(Mode: Int32);
begin
  try
    WriteLn('enter ', Mode);
    if Mode = 1 then
      raise TMySubErr.CreateCode(404, 'not found')
    else if Mode = 2 then
      raise TMyBaseErr.CreateCode(500, 'server err');
    WriteLn('normal ', Mode);
  finally
    WriteLn('finally ', Mode);
  end;
end;

begin
  Risky(0);

  try
    Risky(1);
  except
    on E: TMySubErr do
      WriteLn('caught-sub:', E.Code, ':', E.Message);
    on E: TMyBaseErr do
      WriteLn('caught-base:', E.Code);
  end;

  try
    try
      Risky(2);
    except
      on E: TMySubErr do
        WriteLn('wrong');
      on E: TMyBaseErr do
      begin
        WriteLn('rethrow:', E.Code);
        raise;
      end;
    end;
  except
    on E: TMyBaseErr do
      WriteLn('outer-caught:', E.Code, ':', E.Message);
  end;
end.
