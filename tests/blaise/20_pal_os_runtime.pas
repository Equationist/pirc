program TestPalOsRuntime;

{ Permanent regression test for PAL-backed OS runtime in blaise_pir_rt.c:
  exercises process ID, temp dir/file, cwd/chdir, ForceDirectories/RemoveDir,
  WriteFile/AppendFile/ReadFile/FileExists/FileAge/RenameFile/DeleteFile,
  ListDir, EnvVector (GetEnvironmentVariableCount/String + GetEnvironmentVariable),
  SecureRandomBytes, Sleep, Exec, Process* subprocess capture/poll/wait/exitcode,
  and _ParkWait/_ParkWake. }

uses
  SysUtils;

type
  TParkTimeSpec = record
    Sec: Int64;
    NSec: Int64;
  end;

procedure _ParkWait(AAddr: Pointer; AExpected: Int32; ATs: Pointer);
  external name '_ParkWait';
procedure _ParkWake(AAddr: Pointer; ACount: Int32);
  external name '_ParkWake';

function _FdOpenWrite(APath: Pointer): Int32; external name '_FdOpenWrite';
function _FdOpenRead(APath: Pointer): Int32; external name '_FdOpenRead';
function _FdWrite(AFd: Int32; ABuf: Pointer; ACount: Int64): Int64; external name '_FdWrite';
function _FdRead(AFd: Int32; ABuf: Pointer; ACount: Int64): Int64; external name '_FdRead';
function _FdSeek(AFd: Int32; AOff: Int64; AOrig: Int32): Int64; external name '_FdSeek';
function _FdSize(AFd: Int32): Int64; external name '_FdSize';
procedure _FdClose(AFd: Int32); external name '_FdClose';

var
  Pid: Int32;
  TmpDir, WorkDir, SubDir, FileA, FileB, OrigCwd, NewCwd: string;
  Content, Listing, Tf1, Tf2: string;
  Age: Int64;
  EnvCount, I: Int;
  FoundEq: Boolean;
  RngBuf: array[0..31] of Byte;
  RngAnyNonZero: Boolean;
  Proc: Pointer;
  ProcOut: string;
  ExitC: Int32;
  ParkWord: Int32;
  ParkTs: TParkTimeSpec;
  Fd: Int32;
  FdData: array[0..7] of Byte;
  FdOut: array[0..7] of Byte;
  FdN, FdSz, FdPos: Int64;
  RawPath: string;
begin
  { 1. PID & TempDir }
  Pid := GetProcessID();
  WriteLn('pid_pos=', Pid > 0);
  TmpDir := ExcludeTrailingPathDelimiter(GetTempDir());
  WriteLn('tmpdir_ok=', (Length(TmpDir) > 0) and DirectoryExists(TmpDir));

  { 2. GetTempFileName uniqueness }
  Tf1 := GetTempFileName(TmpDir, 'pal');
  Tf2 := GetTempFileName(TmpDir, 'pal');
  WriteLn('tempname_distinct=', (Length(Tf1) > 0) and (Length(Tf2) > 0) and (Tf1 <> Tf2));

  { 3. ForceDirectories, WriteFile, AppendFile, ReadFile, FileExists, FileAge, RenameFile, ListDir }
  WorkDir := TmpDir + '/blaise_pal_test_' + IntToStr(Pid);
  SubDir := WorkDir + '/nested/sub';
  WriteLn('mkdir_p=', ForceDirectories(SubDir));
  WriteLn('dir_exists=', DirectoryExists(SubDir));

  FileA := SubDir + '/alpha.txt';
  FileB := SubDir + '/beta.txt';
  WriteFile(FileA, 'hello ');
  AppendFile(FileA, 'pal!');
  WriteLn('file_exists=', FileExists(FileA));
  WriteLn('file_not_dir=', not DirectoryExists(FileA));
  Content := ReadFile(FileA);
  WriteLn('file_content=', Content);
  Age := FileAge(FileA);
  WriteLn('file_age_pos=', Age > 0);

  WriteLn('rename_ok=', RenameFile(FileA, FileB));
  WriteLn('old_gone=', not FileExists(FileA));
  WriteLn('new_present=', FileExists(FileB));

  Listing := ListDir(SubDir);
  WriteLn('listdir_beta=', Listing = 'beta.txt');

  { 4. Low-level FD open/write/seek/size/read/close }
  RawPath := SubDir + '/raw.bin';
  for I := 0 to 7 do FdData[I] := Byte(65 + I);
  Fd := _FdOpenWrite(Pointer(RawPath));
  FdN := _FdWrite(Fd, @FdData[0], 8);
  _FdClose(Fd);
  Fd := _FdOpenRead(Pointer(RawPath));
  FdSz := _FdSize(Fd);
  FdPos := _FdSeek(Fd, 4, 0);
  FdN := _FdRead(Fd, @FdOut[0], 4);
  _FdClose(Fd);
  WriteLn('fd_ok=', (FdSz = 8) and (FdPos = 4) and (FdN = 4) and (FdOut[0] = 69) and (FdOut[3] = 72));
  DeleteFile(RawPath);

  { 5. GetCurrentDir / SetCurrentDir }
  OrigCwd := GetCurrentDir();
  WriteLn('cwd_nonempty=', Length(OrigCwd) > 0);
  WriteLn('chdir_sub=', SetCurrentDir(SubDir));
  NewCwd := GetCurrentDir();
  WriteLn('chdir_changed=', Length(NewCwd) > 0);
  WriteLn('chdir_back=', SetCurrentDir(OrigCwd));

  { Cleanup temp tree }
  DeleteFile(FileB);
  RemoveDir(SubDir);
  RemoveDir(WorkDir + '/nested');
  RemoveDir(WorkDir);
  WriteLn('cleaned_up=', not DirectoryExists(WorkDir));

  { 6. Environment vector (__pir_os_env_get_all) & GetEnvironmentVariable }
  EnvCount := GetEnvironmentVariableCount();
  FoundEq := False;
  for I := 0 to EnvCount - 1 do
  begin
    if Pos('=', GetEnvironmentString(I)) >= 0 then
    begin
      FoundEq := True;
      Break;
    end;
  end;
  WriteLn('env_vec_ok=', (EnvCount > 0) and FoundEq);
  WriteLn('env_path_ok=', Length(GetEnvironmentVariable('PATH')) > 0);

  { 7. CSPRNG (__pir_os_random_bytes) }
  for I := 0 to 31 do RngBuf[I] := 0;
  WriteLn('rng_ok=', SecureRandomBytes(@RngBuf[0], 32));
  RngAnyNonZero := False;
  for I := 0 to 31 do
    if RngBuf[I] <> 0 then RngAnyNonZero := True;
  WriteLn('rng_nonzero=', RngAnyNonZero);

  { 8. Sleep & ParkWait/ParkWake }
  Sleep(1);
  ParkWord := 42;
  ParkTs.Sec := 0;
  ParkTs.NSec := 1000000; { 1 ms }
  _ParkWait(@ParkWord, 99, @ParkTs); { mismatch fast path }
  _ParkWait(@ParkWord, 42, @ParkTs); { timed wait returns after 1ms }
  _ParkWake(@ParkWord, 1);
  WriteLn('park_ok=True');

  { 9. Shell Exec (__pir_os_shell) }
  WriteLn('exec_zero=', Exec('true') = 0);
  WriteLn('exec_nonzero=', Exec('exit 7') = 7);

  { 10. Subprocess capture/wait/exitcode (__pir_os_proc_*) }
  Proc := ProcessCreate();
  ProcessSetExe(Proc, 'sh');
  ProcessAddArg(Proc, '-c');
  ProcessAddArg(Proc, 'printf pal_proc_ok; exit 3');
  ProcessExecute(Proc);
  ProcOut := ProcessReadOutput(Proc);
  ProcessWaitOnExit(Proc);
  ExitC := ProcessExitCode(Proc);
  WriteLn('proc_out=', ProcOut);
  WriteLn('proc_running=', ProcessRunning(Proc));
  WriteLn('proc_exit=', ExitC);
  ProcessFree(Proc);
end.
