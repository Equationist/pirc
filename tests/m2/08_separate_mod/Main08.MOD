MODULE Main08;
  FROM InOut IMPORT WriteString, WriteInt, WriteLn;
  IMPORT Counter;

  VAR h1, h2: Counter.Handle;
BEGIN
  WriteString("init_glb="); WriteInt(Counter.GlobalCount, 0);
  h1 := Counter.New(10);
  h2 := Counter.New(20);
  Counter.Bump(h1, 5);
  Counter.Bump(h2, 7);
  WriteString(" h1="); WriteInt(Counter.Get(h1), 0);
  WriteString(" h2="); WriteInt(Counter.Get(h2), 0);
  WriteString(" glb="); WriteInt(Counter.GlobalCount, 0); WriteLn;
  Counter.Free(h1);
  Counter.Free(h2);
END Main08.
