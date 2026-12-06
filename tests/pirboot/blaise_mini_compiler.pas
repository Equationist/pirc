program BlaiseMiniCompiler;

{ A self-contained expression compiler + bytecode VM written in Blaise.
  Demonstrates bootstrapping real compiler code (lexer, recursive-descent parser,
  bytecode emitter, and stack VM) through pirboot + boot/blaise.pml -> PIR v1.0.0. }

type
  TTokKind = (tkEof, tkNum, tkPlus, tkMinus, tkStar, tkSlash, tkLParen, tkRParen);
  TOpCode  = (opPush, opAdd, opSub, opMul, opDiv, opNeg, opHalt);

  TInst = record
    Op: TOpCode;
    Arg: Int64;
  end;

  TCompiler = record
    Src: PChar;
    Pos: Int64;
    Tok: TTokKind;
    TokVal: Int64;
    Code: array[0..255] of TInst;
    CodeLen: Int64;
    procedure NextTok;
    procedure Emit(Op: TOpCode; Arg: Int64);
    procedure ParseFactor;
    procedure ParseTerm;
    procedure ParseExpr;
    function RunVM: Int64;
  end;

procedure TCompiler.NextTok;
var
  c: Byte;
  v: Int64;
begin
  while (Src[Pos] = 32) or (Src[Pos] = 9) do
    Pos := Pos + 1;
  c := Src[Pos];
  if c = 0 then
  begin
    Tok := tkEof;
    Exit;
  end;
  if (c >= 48) and (c <= 57) then
  begin
    v := 0;
    while (Src[Pos] >= 48) and (Src[Pos] <= 57) do
    begin
      v := v * 10 + Int64(Src[Pos] - 48);
      Pos := Pos + 1;
    end;
    Tok := tkNum;
    TokVal := v;
    Exit;
  end;
  Pos := Pos + 1;
  case c of
    43: Tok := tkPlus;
    45: Tok := tkMinus;
    42: Tok := tkStar;
    47: Tok := tkSlash;
    40: Tok := tkLParen;
    41: Tok := tkRParen;
  else
    Tok := tkEof;
  end;
end;

procedure TCompiler.Emit(Op: TOpCode; Arg: Int64);
begin
  Code[CodeLen].Op := Op;
  Code[CodeLen].Arg := Arg;
  CodeLen := CodeLen + 1;
end;

procedure TCompiler.ParseFactor;
var
  v: Int64;
begin
  if Tok = tkMinus then
  begin
    Self.NextTok();
    Self.ParseFactor();
    Self.Emit(opNeg, 0);
  end
  else if Tok = tkLParen then
  begin
    Self.NextTok();
    Self.ParseExpr();
    if Tok = tkRParen then
      Self.NextTok();
  end
  else if Tok = tkNum then
  begin
    v := TokVal;
    Self.NextTok();
    Self.Emit(opPush, v);
  end;
end;

procedure TCompiler.ParseTerm;
var
  op: TTokKind;
begin
  Self.ParseFactor();
  while (Tok = tkStar) or (Tok = tkSlash) do
  begin
    op := Tok;
    Self.NextTok();
    Self.ParseFactor();
    if op = tkStar then
      Self.Emit(opMul, 0)
    else
      Self.Emit(opDiv, 0);
  end;
end;

procedure TCompiler.ParseExpr;
var
  op: TTokKind;
begin
  Self.ParseTerm();
  while (Tok = tkPlus) or (Tok = tkMinus) do
  begin
    op := Tok;
    Self.NextTok();
    Self.ParseTerm();
    if op = tkPlus then
      Self.Emit(opAdd, 0)
    else
      Self.Emit(opSub, 0);
  end;
end;

function TCompiler.RunVM: Int64;
var
  stack: array[0..127] of Int64;
  sp, pc: Int64;
  inst: TInst;
begin
  sp := 0;
  pc := 0;
  while pc < CodeLen do
  begin
    inst := Code[pc];
    pc := pc + 1;
    case inst.Op of
      opPush: begin
        stack[sp] := inst.Arg;
        sp := sp + 1;
      end;
      opAdd: begin
        sp := sp - 1;
        stack[sp - 1] := stack[sp - 1] + stack[sp];
      end;
      opSub: begin
        sp := sp - 1;
        stack[sp - 1] := stack[sp - 1] - stack[sp];
      end;
      opMul: begin
        sp := sp - 1;
        stack[sp - 1] := stack[sp - 1] * stack[sp];
      end;
      opDiv: begin
        sp := sp - 1;
        stack[sp - 1] := stack[sp - 1] div stack[sp];
      end;
      opNeg: begin
        stack[sp - 1] := -stack[sp - 1];
      end;
      opHalt: Break;
    end;
  end;
  Result := stack[0];
end;

function EvalExpr(const s: string): Int64;
var
  c: TCompiler;
begin
  c.Src := PChar(s);
  c.Pos := 0;
  c.CodeLen := 0;
  c.NextTok();
  c.ParseExpr();
  c.Emit(opHalt, 0);
  Result := c.RunVM();
end;

begin
  WriteLn('e1=', EvalExpr('1 + 2 * 3'));
  WriteLn('e2=', EvalExpr('(10 + 20) * (7 - 2) / 5'));
  WriteLn('e3=', EvalExpr('-4 * (3 - 10) + 100 / (2 + 3)'));
end.
