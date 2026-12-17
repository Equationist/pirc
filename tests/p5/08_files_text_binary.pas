program FilesTextBinary(output);
type
  Rec = record
    k: integer;
    c: char
  end;
var
  tf: text;
  bf: file of Rec;
  a, b, lines: integer;
  ch: char;
  r: Rec;
begin
  { Text file round-trip }
  rewrite(tf);
  writeln(tf, 123:1, ' ', -456:1);
  writeln(tf, 'AB');
  reset(tf);
  readln(tf, a, b);
  write('text_nums=', a:1, ',', b:1);
  lines := 0;
  write(' chars=');
  while not eof(tf) do begin
    if eoln(tf) then begin
      readln(tf);
      lines := lines + 1
    end else begin
      ch := tf^;
      get(tf);
      write(ch)
    end
  end;
  writeln(' lines=', lines:1);

  { Binary typed file round-trip }
  rewrite(bf);
  r.k := 10; r.c := 'X'; write(bf, r);
  r.k := 20; r.c := 'Y'; bf^ := r; put(bf);
  r.k := 30; r.c := 'Z'; write(bf, r);
  reset(bf);
  write('bin=');
  while not eof(bf) do begin
    read(bf, r);
    write(r.k:1, r.c, ';')
  end;
  writeln
end.
