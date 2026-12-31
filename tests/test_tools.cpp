#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent/permissions.h"
#include "auth/secrets.h"
#include "base/arena.h"
#include "base/file_io.h"
#include "base/str.h"
#include "base/sysinfo.h"
#include "base/thread.h"
#include "base/win32_utf8.h"
#include "check.h"
#include "tools/exec.h"
#include "tools/fs.h"
#include "tools/imagemime.h"
#include "tools/shell_capture.h"
#include "tools/tools.h"
#include "tools/truncate.h"
#include "tests.h"

#if defined(_WIN32)
#include <direct.h>
#include <windows.h>
#define CLIPPI_RMDIR _rmdir
#else
#include <errno.h>
#if defined(__linux__)
#include <pwd.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#endif
#include <unistd.h>
#define CLIPPI_RMDIR rmdir
#endif

static StrView Slurp(Arena* a, const char* path) {
  FILE* f = fopen(path, "rb");
  if (!f) return StrView{};
  StrBuf b = StrBuf_Make(a, 256);
  char buf[1024];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) StrBuf_Append(&b, StrView{buf, (u32)n});
  fclose(f);
  return StrBuf_View(&b);
}

static bool RunTool(const Tool& t, Arena* a, StrView argsJson, ToolResult* out,
                    StrBuf* err, const ToolUpdateSink* updates = nullptr,
                    volatile i32* abort = nullptr, bool approved = false) {
  JsonSchema schema = {};
  if (!JsonSchema_Compile(a, t.ParamsJsonSchema, &schema, err)) return false;
  JsonValue* root = Json_Parse(a, argsJson);
  if (!root) {
    StrBuf_AppendCStr(err, "invalid JSON");
    return false;
  }
  if (t.PrepareArguments) {
    JsonValue* prepared = root;
    if (!t.PrepareArguments(t.Ctx, a, root, &prepared, err)) return false;
    root = prepared;
  }
  if (!JsonSchema_Validate(a, &schema, root, err)) return false;
  StrBuf canonical = StrBuf_Make(a, argsJson.Length + 32);
  Json_WriteValue(&canonical, root);
  ToolArgs args = {root, StrBuf_View(&canonical), approved};
  return t.Execute(t.Ctx, a, SV("id"), &args, abort, updates, out, err);
}

#if !defined(_WIN32)
static bool CaptureChunk(void* user, StrView chunk) {
  StrBuf_Append((StrBuf*)user, chunk);
  return true;
}
#endif

static bool DescribeToolPermission(Arena* a, const Tool& tool,
                                   StrView argsJson, StrView workingDirectory,
                                   ToolPermissionInfo* out, StrBuf* err,
                                   StrView writableRoot = {}) {
  JsonValue* root = Json_ParseCopy(a, argsJson);
  if (!root) {
    StrBuf_AppendCStr(err, "invalid JSON");
    return false;
  }
  StrBuf canonical = StrBuf_Make(a, argsJson.Length + 32);
  Json_WriteValue(&canonical, root);
  ToolArgs args = {root, StrBuf_View(&canonical)};
  if (!tool.DescribePermission) return false;
  ToolPermissionScope scope = {};
  scope.WorkingDirectory = workingDirectory;
  scope.WritableRoots = writableRoot.Length ? &writableRoot : nullptr;
  scope.WritableRootCount = writableRoot.Length ? 1 : 0;
  return tool.DescribePermission(tool.Ctx, a, &args, &scope, out, err);
}

static void TestToolPermissions(Arena* a) {
  Tool ask = AskUserTool();
  CHECK(ask.PermissionEffect == ToolPermissionEffect::UserInteraction);

  const char* root = "clippi_tool_permission_root";
  Fs_MkdirP(a, SV("clippi_tool_permission_root/sub"));
  StrView workingDirectory = Fs_RealPath(a, SV(root));

  StrView normalized = Fs_PermissionPath(a, workingDirectory, SVL("sub/../new.txt"));
  StrView sameTarget = Fs_PermissionPath(a, workingDirectory, SVL("./new.txt"));
  CHECK_ALL(normalized.Length != 0, StrView_Eq(normalized, sameTarget));

  CHECK(Fs_PathContained(workingDirectory, workingDirectory));
  CHECK(Fs_PathContained(workingDirectory,
                         Fs_Join(a, workingDirectory, SV("sub"))));
  CHECK(!Fs_PathContained(workingDirectory,
                          Fs_Join(a, Fs_Parent(workingDirectory),
                                  SV("sibling"))));

  Tool shell = ShellTool();
  ToolPermissionInfo command = {};
  StrBuf commandErr = StrBuf_Make(a, 64);
  CHECK(DescribeToolPermission(a, shell, SV("{\"command\":\"  git   status  \"}"),
                               workingDirectory, &command, &commandErr));
  CHECK_ALL(command.AutoAllow,
            StrView_Eq(command.Action, SVL("Run git status")),
            StrView_Eq(command.GrantKey, SVL("shell\ngit status")));

  ToolPermissionInfo chain = {};
  StrBuf chainErr = StrBuf_Make(a, 64);
  CHECK(DescribeToolPermission(
      a, shell, SV("{\"command\":\"git status && git diff\"}"),
      workingDirectory, &chain, &chainErr));
  CHECK(chain.AutoAllow);

  ToolPermissionInfo multiline = {};
  StrBuf multilineErr = StrBuf_Make(a, 64);
  CHECK(DescribeToolPermission(
      a, shell, SVL("{\"command\":\"git status\\ngit diff\"}"),
      workingDirectory, &multiline, &multilineErr));
  CHECK_ALL(!multiline.AutoAllow, !multiline.ReviewIncomplete,
            StrView_Eq(multiline.Action, SVL("Run git status\ngit diff")));

  const char* reviewerCommands[] = {
      "git status && rm -rf x", "git status | head", "git status > out",
      "git status; git diff", "git status &", "git status $(pwd)",
      "git status 'x'", "git diff --output=changed.txt",
      "git show --ext-diff", "unknown-command", "git branch",
      "git diff --no-index a", "git diff a ../b", "git diff --stat a /b",
      "git diff a -- b", "git diff -- a -b", "git diff - a"};
  for (u32 i = 0; i < (u32)(sizeof(reviewerCommands) / sizeof(reviewerCommands[0]));
       i++) {
    StrBuf json = StrBuf_Make(a, 128);
    StrBuf_AppendCStr(&json, "{\"command\":\"");
    StrBuf_AppendCStr(&json, reviewerCommands[i]);
    StrBuf_AppendCStr(&json, "\"}");
    ToolPermissionInfo rejected = {};
    StrBuf rejectedErr = StrBuf_Make(a, 64);
    CHECK(DescribeToolPermission(a, shell, StrBuf_View(&json),
                                 workingDirectory, &rejected, &rejectedErr));
    CHECK(!rejected.AutoAllow);
  }

  const char* repositoryDiffs[] = {"git diff --stat -p", "git diff HEAD",
                                   "git diff main..HEAD", "git diff --cached -- a"};
  for (const char* diff : repositoryDiffs) {
    StrBuf json = StrBuf_Make(a, 128);
    StrBuf_AppendCStr(&json, "{\"command\":\"");
    StrBuf_AppendCStr(&json, diff);
    StrBuf_AppendCStr(&json, "\"}");
    ToolPermissionInfo allowed = {};
    StrBuf allowedErr = StrBuf_Make(a, 64);
    CHECK(DescribeToolPermission(a, shell, StrBuf_View(&json), workingDirectory,
                                 &allowed, &allowedErr));
    CHECK(allowed.AutoAllow);
  }

  ToolPermissionInfo help = {};
  StrBuf helpErr = StrBuf_Make(a, 64);
  CHECK(DescribeToolPermission(a, shell, SV("{\"command\":\"python --version\"}"),
                               workingDirectory, &help, &helpErr));
  CHECK(help.AutoAllow);

  ToolPermissionInfo gitHelp = {};
  StrBuf gitHelpErr = StrBuf_Make(a, 64);
  CHECK(DescribeToolPermission(a, shell,
                               SV("{\"command\":\"git --version\"}"),
                               workingDirectory, &gitHelp, &gitHelpErr));
  CHECK(gitHelp.AutoAllow);

  ToolPermissionInfo branch = {};
  StrBuf branchErr = StrBuf_Make(a, 64);
  CHECK(DescribeToolPermission(
      a, shell, SV("{\"command\":\"git branch --show-current\"}"),
      workingDirectory, &branch, &branchErr));
  CHECK(branch.AutoAllow);

  StrBuf longJson = StrBuf_Make(a, 3100);
  StrBuf_AppendCStr(&longJson, "{\"command\":\"echo ");
  for (u32 i = 0; i < 3000; i++) StrBuf_AppendChar(&longJson, 'a');
  StrBuf_AppendCStr(&longJson, "\"}");
  ToolPermissionInfo longCommand = {};
  StrBuf longErr = StrBuf_Make(a, 64);
  CHECK(DescribeToolPermission(a, shell, StrBuf_View(&longJson), workingDirectory,
                               &longCommand, &longErr));
  CHECK(longCommand.Action.Length == sizeof("Run echo ") - 1 + 3000);

  CLIPPI_RMDIR("clippi_tool_permission_root/sub");
  CLIPPI_RMDIR(root);
}

static void TestImageMime() {
  const struct {
    StrView Extension;
    StrView Mime;
  } images[] = {
      {SVL(".png"), SVL("image/png")}, {SVL(".PNG"), SVL("image/png")},
      {SVL(".jpg"), SVL("image/jpeg")}, {SVL(".JpEg"), SVL("image/jpeg")},
      {SVL(".GIF"), SVL("image/gif")}, {SVL(".WeBp"), SVL("image/webp")},
      {SVL(".BMP"), SVL("image/bmp")}, {StrView{}, StrView{}},
      {SVL(".png-extra"), StrView{}}, {SVL(".svg"), StrView{}},
  };
  for (u32 i = 0; i < sizeof(images) / sizeof(images[0]); i++)
    CHECK(StrView_Eq(Img_MimeForExt(images[i].Extension), images[i].Mime));
}

struct CaptureFileTest {
  u64 Bytes;
  u64 Hash = 14695981039346656037ull;
  u32 Opens;
  u32 Writes;
  u32 Closes;
  bool FailOpen;
  u32 FailWrite;
  bool FailClose;
};

static u64 CaptureHash(u64 hash, StrView bytes) {
  for (u32 i = 0; i < bytes.Length; i++)
    hash = (hash ^ (u8)bytes.Data[i]) * 1099511628211ull;
  return hash;
}

static ShellCaptureIo CaptureTestIo(CaptureFileTest* file) {
  ShellCaptureIo io = {};
  io.User = file;
  io.Open = [](void* user, Arena*, StrView, StrView* path) -> void* {
    CaptureFileTest* f = (CaptureFileTest*)user;
    f->Opens++;
    if (f->FailOpen) return nullptr;
    *path = SVL("injected-shell.log");
    return f;
  };
  io.Write = [](void*, void* handle, StrView bytes) {
    CaptureFileTest* f = (CaptureFileTest*)handle;
    f->Writes++;
    if (f->Writes == f->FailWrite) return false;
    f->Bytes += bytes.Length;
    f->Hash = CaptureHash(f->Hash, bytes);
    return true;
  };
  io.Close = [](void*, void* handle) {
    CaptureFileTest* f = (CaptureFileTest*)handle;
    f->Closes++;
    return !f->FailClose;
  };
  return io;
}

static void TestShellCapture() {
  Arena source = ArenaCreate((usize)1 << 20);
  Arena retained = ArenaCreate((usize)256 << 10);
  Arena snapshot = ArenaCreate((usize)256 << 10);
  Arena oracle = ArenaCreate((usize)1 << 20);
  const u32 lengths[] = {0, 1, 1999, 2000, 2001, 51199, 51200, 51201, 150003};
  const u32 chunks[] = {1, 7, 4096, 65536};
  const StrView patterns[] = {
      SVL("x"), SVL("\n"), SVL("abc\r\n"), SVL("\xF0\x9F\x98\x80"),
      SVL("\nabcdefghijklmnopqrstuvwxyz"), SVL("x\n\n\r"),
  };
  for (StrView pattern : patterns) {
    for (u32 length : lengths) {
      ArenaReset(&source);
      char* bytes = ArenaPushArray(&source, char, length + 1);
      for (u32 i = 0; i < length; i++) bytes[i] = pattern.Data[i % pattern.Length];
      bytes[length] = '\0';
      StrView input = {bytes, length};
      ArenaReset(&oracle);
      TruncResult expected = Trunc_Tail(&oracle, input, TRUNC_MAX_LINES, TRUNC_MAX_BYTES);
      for (u32 chunkSize : chunks) {
        ArenaReset(&retained);
        CaptureFileTest file = {};
        ShellCaptureIo io = CaptureTestIo(&file);
        ShellCapture capture = {};
        ShellCapture_Init(&capture, &retained, {}, &io);
        usize initial = retained.Used;
        bool fed = true;
        for (u32 offset = 0; offset < length;) {
          u32 count = ClippiMin(chunkSize, length - offset);
          fed = ShellCapture_Feed(&capture, StrView{bytes + offset, count}) && fed;
          offset += count;
        }
        CHECK(fed);
        CHECK(ShellCapture_Finish(&capture));
        ArenaReset(&snapshot);
        bool byBytes = false;
        StrView actual = ShellCapture_Tail(&snapshot, &capture, &byBytes);
        CHECK_ALL(StrView_Eq(actual, expected.Content), byBytes == expected.ByBytes,
                  capture.TotalBytes == length,
                  ShellCapture_LineCount(&capture) == expected.TotalLines,
                  retained.Used == initial,
                  retained.Used + snapshot.Used <= (256u << 10));
        CHECK(ShellCapture_Finish(&capture));
        CHECK_ALL(file.Opens == (expected.Truncated ? 1u : 0u),
                  file.Closes == file.Opens,
                  file.Bytes == (expected.Truncated ? length : 0u));
        if (expected.Truncated)
          CHECK(file.Hash == CaptureHash(14695981039346656037ull, input));
      }
    }
  }

  char block[4096];
  memset(block, 'x', sizeof(block));
  block[sizeof(block) - 1] = '\n';
  ArenaReset(&retained);
  CaptureFileTest file = {};
  ShellCaptureIo io = CaptureTestIo(&file);
  ShellCapture capture = {};
  ShellCapture_Init(&capture, &retained, {}, &io);
  usize initial = retained.Used;
  bool fed = true;
  usize peak = 0;
  for (u32 i = 0; i < 6400; i++) {
    fed = ShellCapture_Feed(&capture, StrView{block, sizeof(block)}) && fed;
    ArenaReset(&snapshot);
    ShellCapture_Tail(&snapshot, &capture);
    usize used = retained.Used + snapshot.Used;
    if (used > peak) peak = used;
  }
  CHECK_ALL(fed, capture.TotalBytes == (u64)6400 * sizeof(block),
            retained.Used == initial, peak <= (256u << 10));
  CHECK(ShellCapture_Finish(&capture));
  CHECK(file.Bytes == capture.TotalBytes);

  ArenaReset(&retained);
  file = CaptureFileTest{};
  io = CaptureTestIo(&file);
  ShellCapture_Init(&capture, &retained, {}, &io);
  CHECK(ShellCapture_Feed(&capture, StrView{(const char*)source.Base, 60000}));
  capture.TotalBytes += (u64)1 << 32;
  capture.Newlines += (u64)1 << 32;
  u64 previousLines = ShellCapture_LineCount(&capture);
  CHECK(ShellCapture_Feed(&capture, SVL("\nx")));
  CHECK(ShellCapture_Finish(&capture));
  CHECK_ALL(capture.TotalBytes == ((u64)1 << 32) + 60002,
            ShellCapture_LineCount(&capture) == previousLines + 1);

  for (u32 failure = 0; failure < 4; failure++) {
    ArenaReset(&retained);
    file = CaptureFileTest{};
    file.FailOpen = failure == 0;
    file.FailWrite = failure == 1 ? 1u : failure == 2 ? 2u : 0u;
    file.FailClose = failure == 3;
    io = CaptureTestIo(&file);
    ShellCapture_Init(&capture, &retained, {}, &io);
    CHECK(ShellCapture_Feed(&capture, SVL("prefix\n")));
    StrView large = {(const char*)source.Base, 60000};
    bool accepted = ShellCapture_Feed(&capture, large);
    CHECK(accepted == (failure == 3));
    CHECK(!ShellCapture_Finish(&capture));
    CHECK_ALL(capture.Error.Length > 0, file.Closes == (failure == 0 ? 0u : 1u),
              (capture.Path.Length > 0) == (failure != 0));
    CHECK(!ShellCapture_Finish(&capture));
    CHECK(file.Closes <= 1);
  }
  ArenaRelease(&oracle);
  ArenaRelease(&snapshot);
  ArenaRelease(&retained);
  ArenaRelease(&source);
}

static void TestShellCaptureRedactsSplitSecrets() {
  Arena retained = ArenaCreate((usize)256 << 10);
  Arena snapshot = ArenaCreate((usize)256 << 10);
  SecretRegistry_ClearForTest();
  SecretRegistry_RegisterValue(SVL("registered-secret-42"));
  StrView input = SVL("a registered-secret-42 b ghp_abcdefghijklmnop c registered-sec");
  for (u32 chunkSize = 1; chunkSize <= input.Length; chunkSize++) {
    ArenaReset(&retained);
    ArenaReset(&snapshot);
    ShellCapture capture = {};
    ShellCapture_Init(&capture, &retained, {}, nullptr);
    for (u32 offset = 0; offset < input.Length; offset += chunkSize)
      CHECK(ShellCapture_Feed(
          &capture, StrView{input.Data + offset,
                            ClippiMin(chunkSize, input.Length - offset)}));
    CHECK(ShellCapture_Finish(&capture));
    CHECK(StrView_EqCStr(ShellCapture_Tail(&snapshot, &capture),
                         "a [REDACTED] b [REDACTED] c registered-sec"));
  }
  SecretRegistry_ClearForTest();
  ArenaRelease(&snapshot);
  ArenaRelease(&retained);
}

static bool TestUsesPowerShell() {
  return StrView_Contains(Exec_ShellLabel(), "PowerShell");
}

static StrView ShellTestCommand(Arena* arena, const char* subcommand,
                                const char* argument) {
  StrView exe = Fs_RealPath(arena, SV(g_test_executable));
  StrBuf command = StrBuf_Make(arena, exe.Length + 64);
  if (TestUsesPowerShell()) {
    StrBuf_AppendCStr(&command, "& \"");
    StrBuf_Append(&command, exe);
  } else {
    StrBuf_AppendChar(&command, '"');
    for (u32 i = 0; i < exe.Length; i++)
      StrBuf_AppendChar(&command, exe.Data[i] == '\\' ? '/' : exe.Data[i]);
  }
  StrBuf_AppendCStr(&command, "\" ");
  StrBuf_AppendCStr(&command, subcommand);
  StrBuf_AppendChar(&command, ' ');
  StrBuf_AppendCStr(&command, argument);
  return StrBuf_View(&command);
}

struct ShellProcessTest {
  Arena Mem;
  ShellCapture Capture;
  ExecResult Result;
  StrView Command;
  StrView Directory;
};

static void RunShellProcessTest(void* user) {
  ShellProcessTest* test = (ShellProcessTest*)user;
  test->Mem = ArenaCreate((usize)256 << 10);
  ShellCapture_Init(&test->Capture, &test->Mem, test->Directory);
  test->Result = Exec_RunStreaming(
      &test->Mem, {}, test->Command, 30000, nullptr,
      [](void* ctx, StrView chunk) {
        return ShellCapture_Feed((ShellCapture*)ctx, chunk);
      }, &test->Capture);
  ShellCapture_Finish(&test->Capture);
}

static void TestShellStreamingProcess(Arena* arena) {
  StrBuf directory = StrBuf_Make(arena, 80);
  StrBuf_AppendCStr(&directory, "out/clippi-shell-stream-");
  StrBuf_AppendU64(&directory, MonotonicMillis());
  StrView flood = ShellTestCommand(arena, "--flood-stdout", "4000");
  ShellProcessTest processes[2] = {};
  Thread threads[2] = {};
  bool started[2] = {};
  for (u32 i = 0; i < 2; i++) {
    processes[i].Command = flood;
    processes[i].Directory = StrBuf_View(&directory);
    started[i] = Thread_Start(&threads[i], RunShellProcessTest, &processes[i]);
    CHECK(started[i]);
  }
  for (u32 i = 0; i < 2; i++) {
    if (!started[i]) continue;
    Thread_Join(&threads[i]);
    ShellProcessTest* test = &processes[i];
    CHECK_ALL(test->Result.Spawned, test->Result.ExitCode == 0,
              test->Result.Output.Length == 0, !test->Capture.Error.Length,
              ShellCapture_LineCount(&test->Capture) == 4000,
              test->Mem.Used < (256u << 10), test->Capture.Path.Length > 0);
    FILE* file = fopen(StrView_DupCStr(arena, test->Capture.Path), "rb");
    CHECK(file != nullptr);
    if (file) {
      u64 bytes = 0;
      u64 lines = 0;
      bool valid = true;
      char block[4096];
      size_t count;
      const char* pattern =
#if defined(_WIN32)
          "0123456789012345678901234567890123456789012345678901234567890123\r\n";
#else
          "0123456789012345678901234567890123456789012345678901234567890123\n";
#endif
      u32 patternLength = (u32)strlen(pattern);
      while ((count = fread(block, 1, sizeof(block), file)) != 0) {
        for (u32 j = 0; j < count; j++) {
          valid = valid && block[j] == pattern[(bytes + j) % patternLength];
          if (block[j] == '\n') lines++;
        }
        bytes += count;
      }
      CHECK_ALL(valid, bytes == test->Capture.TotalBytes, lines == 4000,
                ferror(file) == 0);
      CHECK(fclose(file) == 0);
    }
  }
  if (started[0] && started[1])
    CHECK(!StrView_Eq(processes[0].Capture.Path, processes[1].Capture.Path));
  for (u32 i = 0; i < 2; i++) {
    if (!started[i]) continue;
    if (processes[i].Capture.Path.Length)
      CHECK(remove(StrView_DupCStr(arena, processes[i].Capture.Path)) == 0);
    ArenaRelease(&processes[i].Mem);
  }
  if (Fs_IsDir(StrBuf_View(&directory)))
    CHECK(CLIPPI_RMDIR(StrBuf_CStr(&directory)) == 0);

  StrBuf arguments = StrBuf_Make(arena, flood.Length + 32);
  StrBuf_AppendCStr(&arguments, "{\"command\":");
  Json_WriteString(&arguments, flood);
  StrBuf_AppendChar(&arguments, '}');
  for (u32 failure = 0; failure < 3; failure++) {
    CaptureFileTest file = {};
    file.FailOpen = failure == 0;
    file.FailWrite = failure == 1 ? 1u : 0u;
    file.FailClose = failure == 2;
    ShellCaptureIo io = CaptureTestIo(&file);
    ShellToolContext context = {};
    context.OutputIo = &io;
    ToolResult result = {};
    StrBuf error = StrBuf_Make(arena, 64);
    CHECK(!RunTool(ShellTool(&context), arena, StrBuf_View(&arguments), &result, &error));
    CHECK_ALL(result.Content.Count == 0,
              StrView_Contains(StrBuf_View(&error), "shell output log"),
              !StrView_Contains(StrBuf_View(&error), "Full output: "),
              StrView_Contains(StrBuf_View(&error), "Incomplete output: injected-shell.log") ==
                  (failure != 0),
              file.Closes == (failure == 0 ? 0u : 1u));
  }

  StrView hang = ShellTestCommand(arena, "--hang", "10000");
  u64 start = MonotonicMillis();
  ExecResult timed = Exec_RunStreaming(arena, {}, hang, 100, nullptr, nullptr, nullptr);
  CHECK_ALL(timed.Spawned, timed.TimedOut, MonotonicMillis() - start < 5000);

  volatile i32 abort = 0;
  Thread canceller = {};
  bool cancelStarted = Thread_Start(&canceller, [](void* user) {
    Sleep_Ms(100);
    Atomic_StoreI32((volatile i32*)user, 1);
  }, (void*)&abort);
  CHECK(cancelStarted);
  if (cancelStarted) {
    start = MonotonicMillis();
    ExecResult cancelled =
        Exec_RunStreaming(arena, {}, hang, 3000, &abort, nullptr, nullptr);
    Thread_Join(&canceller);
    CHECK_ALL(cancelled.Spawned, !cancelled.TimedOut,
              MonotonicMillis() - start < 5000);
  }
  u32 calls = 0;
  ExecResult stopped = Exec_RunStreaming(
      arena, {}, ShellTestCommand(arena, "--flood-stdout", "1000000"),
      5000, nullptr, [](void* user, StrView) {
        (*(u32*)user)++;
        return false;
      }, &calls);
  CHECK_ALL(stopped.Spawned, !stopped.TimedOut, calls == 1);

#if !defined(_WIN32)
  start = MonotonicMillis();
  ExecResult closedPipe = Exec_RunStreaming(
      arena, {}, SVL("exec 1>&- 2>&-; sleep 10"), 100, nullptr, nullptr, nullptr);
  CHECK_ALL(closedPipe.Spawned, closedPipe.TimedOut, MonotonicMillis() - start < 5000);
#endif
}

static StrView ReportedOverflowPath(StrView text) {
  const char* marker = "Full output: ";
  u32 markerLength = (u32)strlen(marker);
  if (text.Length < markerLength) return StrView{};
  for (u32 i = 0; i + markerLength <= text.Length; i++) {
    if (memcmp(text.Data + i, marker, markerLength) != 0) continue;
    u32 start = i + markerLength;
    for (u32 end = start; end < text.Length; end++)
      if (text.Data[end] == ']') return StrView{text.Data + start, end - start};
    return StrView{};
  }
  return StrView{};
}

static void RemoveEmptyDir(const char* path) {
  CLIPPI_RMDIR(path);
}

static void TestShellWorkingDirectory(Arena* a) {
  StrView parent = Sys_CurrentDir(a);
  StrView dir = Fs_Join(a, parent, SVL("clippi shell cwd"));
  CHECK(Fs_MkdirP(a, dir));
  StrView marker = Fs_Join(a, dir, SVL("clippi-cwd.txt"));
  CHECK(File_WriteAll(a, marker, SVL("child-marker\n")) == FileIoResult::Success);

  ShellToolContext shell = {};
  shell.Directory = Fs_Join(a, dir, SVL("artifacts"));
  shell.WorkingDirectory = dir;
  PersistentShellToolContext persistent = {PersistentShellManager_Create(), &shell};
  Tool tools[] = {ShellTool(&shell), PersistentShellTool(&persistent)};
  StrView args[] = {SVL("{\"command\":\"cat clippi-cwd.txt\"}"),
                    SVL("{\"action\":\"start\",\"command\":\"cat clippi-cwd.txt\","
                        "\"wait_ms\":10000}")};
  for (u32 i = 0; i < 2; i++) {
    shell.WorkingDirectory = dir;
    shell.SandboxEnabled = i == 0;
    ToolResult out = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(RunTool(tools[i], a, args[i], &out, &err));
    CHECK(out.Content.Count == 1 &&
          StrView_Contains(out.Content.Data[0].Text, "child-marker"));
    CHECK(StrView_Eq(Sys_CurrentDir(a), parent));

    shell.WorkingDirectory = marker;
    out = {};
    StrBuf_Clear(&err);
    CHECK(!RunTool(tools[i], a, args[i], &out, &err));
    CHECK_ALL(err.Length > 0, StrView_Eq(Sys_CurrentDir(a), parent));
  }
  PersistentShellManager_Destroy(persistent.Manager);
  CHECK(Fs_Remove(a, marker));
  CHECK(Fs_Remove(a, dir));
}

static void TestShellOverflow(Arena* a) {
  const char* source = "clippi_tool_shell_big.txt";
  {
    FILE* f = fopen(source, "wb");
    CHECK(f != nullptr);
    if (!f) return;
    for (u32 i = 0; i < 3000; i++) fprintf(f, "line %u padding padding\n", i);
    fclose(f);
  }
  StrView command = TestUsesPowerShell()
                        ? SVL("{\"command\":\"type clippi_tool_shell_big.txt\"}")
                        : SVL("{\"command\":\"cat clippi_tool_shell_big.txt\"}");

  const char* sessionDir = "clippi_tool_shell_session";
  ShellToolContext context = {};
  context.Directory = SV(sessionDir);
  Tool scoped = ShellTool(&context);

  ToolResult small = {};
  StrBuf smallErr = StrBuf_Make(a, 64);
  CHECK(RunTool(scoped, a, SVL("{\"command\":\"echo small\"}"), &small, &smallErr));
  CHECK(!Fs_Exists(SV(sessionDir)));

  ToolResult out = {};
  StrBuf err = StrBuf_Make(a, 64);
  CHECK(RunTool(scoped, a, command, &out, &err));
  CHECK(out.Content.Count == 1);
  StrView notice = out.Content.Data[0].Text;
  StrView logPath = ReportedOverflowPath(notice);
  CHECK_ALL(StrView_Contains(notice, "Showing lines"), logPath.Length > 0,
            StrView_Contains(logPath, sessionDir),
            StrView_Contains(logPath, "shell-"), Fs_IsDir(SV(sessionDir)));

  StrBuf logNative = StrBuf_Make(a, logPath.Length + 1);
  StrBuf_Append(&logNative, logPath);
  StrView spilled = Slurp(a, StrBuf_CStr(&logNative));
  CHECK_ALL(spilled.Length > TRUNC_MAX_BYTES,
            StrView_Contains(spilled, "line 0 padding"),
            StrView_Contains(spilled, "line 2999 padding"));
  remove(StrBuf_CStr(&logNative));
  RemoveEmptyDir(sessionDir);
  CHECK(!Fs_Exists(SV(sessionDir)));

  ShellToolContext blocked = {};
  blocked.Directory = SV(source);
  ToolResult failed = {};
  StrBuf failedErr = StrBuf_Make(a, 64);
  CHECK(!RunTool(ShellTool(&blocked), a, command, &failed, &failedErr));
  CHECK_ALL(failed.Content.Count == 0,
            StrView_Contains(StrBuf_View(&failedErr), "failed to create shell output log"),
            !StrView_Contains(StrBuf_View(&failedErr), "Full output: "));

  Tool unscoped = ShellTool();
  ToolResult fallback = {};
  StrBuf fallbackErr = StrBuf_Make(a, 64);
  CHECK(RunTool(unscoped, a, command, &fallback, &fallbackErr));
  StrView fallbackPath = ReportedOverflowPath(fallback.Content.Data[0].Text);
  CHECK_ALL(fallbackPath.Length > 0,
            !StrView_Contains(fallbackPath, sessionDir),
            StrView_Contains(fallbackPath, "clippi-shell-"));
  StrBuf fallbackNative = StrBuf_Make(a, fallbackPath.Length + 1);
  StrBuf_Append(&fallbackNative, fallbackPath);
  CHECK(Fs_Exists(StrBuf_View(&fallbackNative)));
  remove(StrBuf_CStr(&fallbackNative));

  remove(source);
}

static void TestShell(Arena* a) {
  TestShellCapture();
  TestShellCaptureRedactsSplitSecrets();
  TestShellStreamingProcess(a);
  Tool shell = ShellTool();
  CHECK_ALL(StrView_Eq(shell.Name, SVL("shell")), StrView_Eq(shell.Label, SVL("Shell")));

  ToolResult out = {};
  StrBuf err = StrBuf_Make(a, 32);
  bool ok = RunTool(shell, a, SV("{\"command\":\"echo hello123\"}"), &out, &err);
  CHECK_ALL(ok, out.Content.Count == 1,
            StrView_Contains(out.Content.Data[0].Text, "hello123"),
            !StrView_Contains(out.Content.Data[0].Text, "exit code"),
            out.Process.State == ProcessState::Exited, out.Process.HasExitCode,
            out.Process.ExitCode == 0);

  struct UpdateCapture {
    StrBuf Last;
    u32 Count;
    bool SawEmpty;
  } capture = {StrBuf_Make(a, 64), 0, false};
  bool accepting = true;
  ToolUpdateSink updates = {};
  updates.User = &capture;
  updates.Accepting = &accepting;
  updates.OnUpdate = [](void* user, const ToolResult* partial) {
    UpdateCapture* cap = (UpdateCapture*)user;
    cap->Count++;
    StrBuf_Clear(&cap->Last);
    StrView text = {};
    if (partial->Content.Count) text = partial->Content.Data[0].Text;
    if (text.Length == 0) cap->SawEmpty = true;
    StrBuf_Append(&cap->Last, text);
  };
  ToolResult streamed = {};
  StrBuf streamedErr = StrBuf_Make(a, 32);
  CHECK(RunTool(shell, a, SV("{\"command\":\"echo stream123\"}"),
                &streamed, &streamedErr, &updates));
  CHECK_ALL(capture.Count >= 2, capture.SawEmpty,
            StrView_Contains(StrBuf_View(&capture.Last), "stream123"));

  ToolResult o2 = {};
  StrBuf e2 = StrBuf_Make(a, 32);
  bool ok2 = RunTool(shell, a, SV("{\"command\":\"exit 3\"}"), &o2, &e2);
  CHECK_ALL(!ok2, StrView_Contains(StrBuf_View(&e2), "exited with code 3"),
            o2.Process.State == ProcessState::Exited, o2.Process.HasExitCode,
            o2.Process.ExitCode == 3);

  {
    ToolResult negOut = {};
    StrBuf negErr = StrBuf_Make(a, 64);
    bool negOk = RunTool(shell, a, SVL("{\"command\":\"echo hi\",\"timeout_ms\":-1}"),
                         &negOut, &negErr);
    CHECK_ALL(!negOk, StrView_Contains(StrBuf_View(&negErr), "timeout_ms"));

    ToolResult overOut = {};
    StrBuf overErr = StrBuf_Make(a, 64);
    bool overOk = RunTool(shell, a, SVL("{\"command\":\"echo hi\",\"timeout_ms\":3600001}"),
                          &overOut, &overErr);
    CHECK_ALL(!overOk, StrView_Contains(StrBuf_View(&overErr), "timeout_ms"));

    ToolResult toOut = {};
    StrBuf toErr = StrBuf_Make(a, 64);
    StrView sleepCmd =
        TestUsesPowerShell()
            ? SVL("{\"command\":\"Start-Sleep -Seconds 10\",\"timeout_ms\":500}")
            : SVL("{\"command\":\"sleep 10\",\"timeout_ms\":500}");
    bool toOk = RunTool(shell, a, sleepCmd, &toOut, &toErr);
    CHECK_ALL(!toOk, StrView_Contains(StrBuf_View(&toErr), "timed out after 500 ms"),
              toOut.Process.State == ProcessState::Killed, !toOut.Process.HasExitCode);

    ToolResult zeroOut = {};
    StrBuf zeroErr = StrBuf_Make(a, 64);
    CHECK(RunTool(shell, a, SVL("{\"command\":\"echo no_timeout_ok\",\"timeout_ms\":0}"),
                  &zeroOut, &zeroErr));
    CHECK(zeroOut.Content.Count == 1 &&
          StrView_Contains(zeroOut.Content.Data[0].Text, "no_timeout_ok"));

    ToolResult badTypeOut = {};
    StrBuf badTypeErr = StrBuf_Make(a, 64);
    CHECK(!RunTool(shell, a, SVL("{\"command\":\"echo hi\",\"timeout_ms\":\"bad\"}"),
                   &badTypeOut, &badTypeErr));
    CHECK(StrView_Contains(StrBuf_View(&badTypeErr), "timeout_ms"));
  }

#if !defined(_WIN32)
  {
    ToolResult bgOut = {};
    StrBuf bgErr = StrBuf_Make(a, 64);
    bool bgOk = RunTool(
        shell, a,
        SVL("{\"command\":\"(sleep 5 &) && echo daemon_done\",\"timeout_ms\":2000}"),
        &bgOut, &bgErr);
    CHECK_ALL(bgOk, bgOut.Content.Count == 1,
              StrView_Contains(bgOut.Content.Data[0].Text, "daemon_done"));
  }
#endif

#if defined(_WIN32)
  {
    ToolResult nativeFail = {};
    StrBuf nativeErr = StrBuf_Make(a, 64);
    bool nativeOk = RunTool(shell, a, SVL("{\"command\":\"cmd /c exit 7\"}"),
                            &nativeFail, &nativeErr);
    CHECK_ALL(!nativeOk, StrView_Contains(StrBuf_View(&nativeErr), "exited with code 7"));

    ToolResult recovered = {};
    StrBuf recoveredErr = StrBuf_Make(a, 64);
    StrView recoveredCmd =
        TestUsesPowerShell()
            ? SVL("{\"command\":\"cmd /c exit 7; Write-Output recovered\"}")
            : SVL("{\"command\":\"cmd /c exit 7; echo recovered\"}");
    bool recoveredOk = RunTool(shell, a, recoveredCmd, &recovered, &recoveredErr);
    CHECK_ALL(recoveredOk, recovered.Content.Count == 1,
              StrView_Contains(recovered.Content.Data[0].Text, "recovered"));

    ToolResult utf8 = {};
    StrBuf utf8Err = StrBuf_Make(a, 64);
    StrView utf8Cmd =
        TestUsesPowerShell()
            ? SVL("{\"command\":\"Write-Output 'caf\\u00e9 \\u4e2d\\u6587'\"}")
            : SVL("{\"command\":\"printf '%s\\n' 'caf\\u00e9 \\u4e2d\\u6587'\"}");
    bool utf8Ok = RunTool(shell, a, utf8Cmd, &utf8, &utf8Err);
    CHECK_ALL(utf8Ok, utf8.Content.Count == 1,
              StrView_Contains(utf8.Content.Data[0].Text, "caf\xc3\xa9 \xe4\xb8\xad\xe6\x96\x87"));

    if (!TestUsesPowerShell()) {
      ToolResult multi = {};
      StrBuf multiErr = StrBuf_Make(a, 64);
      CHECK(RunTool(shell, a,
                    SVL("{\"command\":\"x=alpha\\ny=beta\\necho $x-$y\"}"),
                    &multi, &multiErr));
      CHECK(multi.Content.Count == 1 &&
            StrView_Contains(multi.Content.Data[0].Text, "alpha-beta"));

      StrBuf hugeCmd = StrBuf_Make(a, 10000);
      StrBuf_AppendCStr(&hugeCmd, "{\"command\":\"# ");
      for (u32 i = 0; i < 8500; i++) StrBuf_AppendChar(&hugeCmd, 'a');
      StrBuf_AppendCStr(&hugeCmd, "\\necho huge_script_ok\"}");
      ToolResult huge = {};
      StrBuf hugeErr = StrBuf_Make(a, 64);
      CHECK(RunTool(shell, a, StrBuf_View(&hugeCmd), &huge, &hugeErr));
      CHECK(huge.Content.Count == 1 &&
            StrView_Contains(huge.Content.Data[0].Text, "huge_script_ok"));
    }

    wchar_t savedShell[MAX_PATH];
    DWORD savedLen = GetEnvironmentVariableW(L"CLIPPI_SHELL", savedShell, MAX_PATH);
    bool hadSaved = savedLen > 0 && savedLen < MAX_PATH;
    SetEnvironmentVariableW(L"CLIPPI_SHELL", L"powershell");
    CHECK(StrView_Eq(Exec_ShellLabel(), SVL("Windows (PowerShell)")));
    ToolResult psOut = {};
    StrBuf psErr = StrBuf_Make(a, 64);
    CHECK(RunTool(shell, a, SVL("{\"command\":\"Write-Output 'ps_override_ok'\"}"),
                  &psOut, &psErr));
    CHECK(psOut.Content.Count == 1 &&
          StrView_Contains(psOut.Content.Data[0].Text, "ps_override_ok"));
    SetEnvironmentVariableW(L"CLIPPI_SHELL", hadSaved ? savedShell : nullptr);
  }
#endif

  StrView spawnDir = Fs_Join(a, SVL("out"), SVL("clippi-spawn-\xc3\xa9\xe4\xb8\xad"));
  Fs_RemoveTree(a, spawnDir);
  CHECK(Fs_MkdirP(a, spawnDir));
  spawnDir = Fs_RealPath(a, spawnDir);
#if defined(_WIN32)
  const char* comspec = getenv("ComSpec");
  StrView spawnProgram = SV(comspec && *comspec ? comspec : "C:\\Windows\\System32\\cmd.exe");
  StrView spawnArgs[] = {SVL("/c"), SVL("echo spawned>marker.txt")};
#else
  StrView spawnProgram = SVL("/bin/sh");
  StrView spawnArgs[] = {SVL("-c"), SVL("echo spawned > marker.txt")};
#endif
  CHECK(Exec_SpawnDetached(a, spawnProgram, spawnArgs, 2, spawnDir));
  StrView marker = Fs_Join(a, spawnDir, SVL("marker.txt"));
  StrView spawned = {};
  for (u32 i = 0; i < 400 && !StrView_Contains(spawned, "spawned"); i++) {
    Sleep_Ms(25);
    File_ReadAll(a, marker, &spawned);
  }
  CHECK(StrView_Contains(spawned, "spawned"));
  bool spawnRemoved = false;
  for (u32 i = 0; i < 80 && !spawnRemoved; i++) {
    spawnRemoved = Fs_RemoveTree(a, spawnDir);
    if (!spawnRemoved) Sleep_Ms(25);
  }
  CHECK(spawnRemoved);
}

#if !defined(_WIN32)
static void RunSleeper(void* user) {
  Arena arena = ArenaCreate();
  Exec_RunStreaming(&arena, {}, SVL("sleep 1"), 10000, nullptr, nullptr, nullptr);
  ArenaRelease(&arena);
  Atomic_StoreI32((volatile i32*)user, 1);
}

static u32 ChildDescriptorCount(Arena* a) {
  StrBuf out = StrBuf_Make(a, 32);
  Exec_RunStreaming(a, {}, SVL("ls /dev/fd | wc -l"), 10000, nullptr, CaptureChunk, &out);
  return (u32)atoi(StrView_DupCStr(a, StrView_Trim(StrBuf_View(&out))));
}
#endif

static void TestSpawnIsolation(Arena* a) {
#if defined(_WIN32)
  (void)a;
#else
  u32 alone = ChildDescriptorCount(a);
  volatile i32 done = 0;
  Thread sleeper = {};
  CHECK(Thread_Start(&sleeper, RunSleeper, (void*)&done));
  Sleep_Ms(200);
  u32 alongside = ChildDescriptorCount(a);
  CHECK(!Atomic_LoadI32(&done));
  Thread_Join(&sleeper);
  CHECK_ALL(alone > 0, alongside == alone);
#endif
}

struct FakeAsk {
  StrView SeenQuestion;
  u32 SeenChoiceCount;
  bool SeenAllowFreeText;
  u32 Calls;
  AgentAskStatus Reply;
  u32 ReplyIndex;
  StrView ReplyText;
  bool Fail;
};

static bool FakeAskFn(void* user, Arena* arena, const AgentAskRequest* request,
                      AgentAskResponse* out) {
  FakeAsk* fake = (FakeAsk*)user;
  fake->Calls++;
  fake->SeenQuestion = StrView_Dup(arena, request->Question);
  fake->SeenChoiceCount = request->ChoiceCount;
  fake->SeenAllowFreeText = request->AllowFreeText;
  if (fake->Fail) return false;
  out->Status = fake->Reply;
  out->ChoiceIndex = fake->ReplyIndex;
  out->Answer = StrView_Dup(
      arena, request->ChoiceCount && fake->Reply == AgentAskStatus::Answered
                 ? request->Choices[fake->ReplyIndex]
                 : fake->ReplyText);
  return true;
}

static void TestAskUser(Arena* a) {
  {
    Tool tool = AskUserTool(nullptr);
    ToolResult result = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"question\":\"Ship it?\"}"), &result, &err));
    CHECK(StrView_Contains(StrBuf_View(&err), "no user is available"));
  }

  FakeAsk fake = {};
  AskUserToolContext context = {};
  context.Ask.User = &fake;
  context.Ask.Ask = FakeAskFn;
  Tool tool = AskUserTool(&context);

  {
    fake.Reply = AgentAskStatus::Answered;
    fake.ReplyText = SVL("use postgres");
    ToolResult result = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"question\":\"Which database?\"}"), &result, &err));
    CHECK_ALL(fake.Calls == 1, fake.SeenChoiceCount == 0,
              StrView_Eq(fake.SeenQuestion, SVL("Which database?")));
    CHECK(result.Content.Count == 1);
    CHECK(StrView_Eq(result.Content.Data[0].Text, SVL("use postgres")));
  }

  {
    fake = FakeAsk{};
    fake.Reply = AgentAskStatus::Answered;
    fake.ReplyIndex = 1;
    ToolResult result = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a,
                  SVL("{\"question\":\"Pick one\",\"choices\":[\"a\",\"b\"]}"),
                  &result, &err));
    CHECK_ALL(fake.SeenChoiceCount == 2, fake.SeenAllowFreeText);
    CHECK(result.Content.Count == 1);
    CHECK(StrView_Eq(result.Content.Data[0].Text, SVL("b")));
  }

  {
    fake = FakeAsk{};
    fake.Reply = AgentAskStatus::Declined;
    ToolResult result = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"question\":\"Ship it?\"}"), &result, &err));
    CHECK(StrView_Contains(StrBuf_View(&err), "dismissed"));

    fake = FakeAsk{};
    fake.Fail = true;
    StrBuf failErr = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"question\":\"Ship it?\"}"), &result, &failErr));
    CHECK(StrView_Contains(StrBuf_View(&failErr), "no user is available"));
  }

  {
    fake = FakeAsk{};
    ToolResult result = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"question\":\"\"}"), &result, &err));
    StrBuf err2 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"question\":\"q\",\"choices\":[\"a\",\"\"]}"),
                   &result, &err2));
    StrBuf err3 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"question\":\"q\",\"choices\":\"a\"}"), &result,
                   &err3));
    StrBuf err4 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"choices\":[\"a\"]}"), &result, &err4));
    StrBuf err5 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a,
                   SVL("{\"permission_request_id\":\"pending\",\"question\":\"q\"}"),
                   &result, &err5));
    CHECK(fake.Calls == 0);
  }

  {
    fake = FakeAsk{};
    fake.Reply = AgentAskStatus::Answered;
    fake.ReplyText = SVL("sqlite");
    ToolResult result = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a,
                  SVL("{\"question\":\"Which database?\",\"choices\":null,"
                      "\"permission_request_id\":null}"),
                  &result, &err));
    CHECK_ALL(fake.Calls == 1, fake.SeenChoiceCount == 0,
              StrView_Eq(fake.SeenQuestion, SVL("Which database?")));
    CHECK(result.Content.Count == 1);
    CHECK(StrView_Eq(result.Content.Data[0].Text, SVL("sqlite")));

    fake = FakeAsk{};
    StrBuf idErr = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a,
                   SVL("{\"permission_request_id\":\"abc\",\"question\":null,"
                       "\"choices\":null}"),
                   &result, &idErr));
    CHECK(StrView_Contains(StrBuf_View(&idErr), "no permission engine"));
    CHECK(fake.Calls == 0);
  }

  CHECK(tool.ExecMode == ToolExecMode::Sequential);
}

#if defined(__linux__)
static StrView SandboxTestHome() {
  const char* home = getenv("HOME");
  if (!home || home[0] != '/') {
    struct passwd* pw = getpwuid(getuid());
    home = pw ? pw->pw_dir : nullptr;
  }
  StrView path = SV(home);
  // The sandbox always allows writes below the temporary directories.
  if (!Fs_IsDir(path) || Fs_PathContained(SVL("/tmp"), path) ||
      Fs_PathContained(SVL("/var/tmp"), path) || Fs_PathContained(SV(getenv("TMPDIR")), path))
    return {};
  return path;
}
#endif

static void TestExecSandbox(Arena* arena) {
  StrView roots[] = {SVL("/work/a\"b\\c"), SVL("/mem/pages")};
  StrView denied[] = {SVL("/home/.clippi/auth.json"), SVL("/home/.ssh")};
  ExecSandbox strict = {};
  strict.Enabled = true;
  strict.AllowNetwork = false;
  strict.WritableRoots = roots;
  strict.WritableRootCount = 2;
  strict.DeniedReadPaths = denied;
  strict.DeniedReadPathCount = 2;
  StrView sbpl = Exec_BuildMacOSSandboxProfile(arena, &strict);
  CHECK_ALL(StrView_Contains(sbpl, "(deny file-write*)"),
            StrView_Contains(sbpl, "(subpath \"/work/a\\\"b\\\\c\")"),
            StrView_Contains(sbpl, "(subpath \"/mem/pages\")"),
            StrView_Contains(sbpl, "(deny file-read*"),
            StrView_Contains(sbpl, "(subpath \"/home/.clippi/auth.json\")"),
            StrView_Contains(sbpl, "(subpath \"/home/.ssh\")"),
            StrView_Contains(sbpl, "(deny network-outbound)"));

  ExecSandbox net = strict;
  net.AllowNetwork = true;
  StrView sbplNet = Exec_BuildMacOSSandboxProfile(arena, &net);
  CHECK(!StrView_Contains(sbplNet, "(deny network-outbound)"));

  AgentPermissionEngine perms = {};
  AgentPermissionEngine_Init(&perms, AgentPermissionMode::Auto, SVL("."),
                             nullptr, {});
  ShellToolContext ctx = {};
  ctx.SandboxEnabled = true;
  ctx.Permissions = &perms;
  Tool shell = ShellTool(&ctx);
  ToolResult out = {};
  StrBuf err = StrBuf_Make(arena, 256);
  StrView probeCmd =
      TestUsesPowerShell()
          ? SVL("{\"command\":\"Write-Output \\\"sb=$env:CLIPPI_SANDBOX\\\"\"}")
          : SVL("{\"command\":\"echo sb=$CLIPPI_SANDBOX\"}");
  CHECK(RunTool(shell, arena, probeCmd, &out, &err));
  CHECK(out.Content.Count == 1 &&
        StrView_Contains(out.Content.Data[0].Text, "sb=1"));

  AgentPermissionEngine_SetMode(&perms, AgentPermissionMode::Yolo);
  out = {};
  StrBuf_Clear(&err);
  CHECK(RunTool(shell, arena, probeCmd, &out, &err));
  CHECK(out.Content.Count == 1 &&
        !StrView_Contains(out.Content.Data[0].Text, "sb=1"));
  AgentPermissionEngine_Close(&perms);

#if defined(__APPLE__)
  StrBuf baseDir = StrBuf_Make(arena, 96);
  StrBuf_AppendCStr(&baseDir, "/tmp/clippi-sb-test-");
  StrBuf_AppendU64(&baseDir, MonotonicMillis());
  StrView allowedDir = Fs_Join(arena, StrBuf_View(&baseDir), SVL("allowed"));
  StrView blockedDir = Fs_Join(arena, StrBuf_View(&baseDir), SVL("blocked"));
  StrView secretDir = Fs_Join(arena, StrBuf_View(&baseDir), SVL("secret"));
  CHECK(Fs_MkdirP(arena, allowedDir));
  CHECK(Fs_MkdirP(arena, blockedDir));
  CHECK(Fs_MkdirP(arena, secretDir));
  StrView secretFile = Fs_Join(arena, secretDir, SVL("token.txt"));
  CHECK(File_WriteAll(arena, secretFile, SVL("top-secret")) ==
        FileIoResult::Success);

  StrView sbRoots[] = {allowedDir};
  StrView sbDenied[] = {secretDir};
  ExecSandbox live = {};
  live.Enabled = true;
  live.AllowNetwork = false;
  live.WritableRoots = sbRoots;
  live.WritableRootCount = 1;
  live.DeniedReadPaths = sbDenied;
  live.DeniedReadPathCount = 1;

  StrBuf readSecret = StrBuf_Make(arena, 128);
  StrBuf_AppendCStr(&readSecret, "cat \"");
  StrBuf_Append(&readSecret, secretFile);
  StrBuf_AppendChar(&readSecret, '"');
  ExecResult deniedRead = Exec_RunStreaming(
      arena, {}, StrBuf_View(&readSecret), 5000, nullptr, nullptr, nullptr, &live);
  CHECK_ALL(deniedRead.Spawned, deniedRead.ExitCode != 0);

  Fs_RemoveTree(arena, StrBuf_View(&baseDir));
#elif defined(__linux__) && defined(__NR_landlock_create_ruleset)
  if (syscall(__NR_landlock_create_ruleset, nullptr, 0, 1u) >= 1) {
    StrView home = SandboxTestHome();
    if (home.Length) {
      StrBuf baseDir = StrBuf_Make(arena, 128);
      StrBuf_Append(&baseDir, home);
      StrBuf_AppendCStr(&baseDir, "/.clippi-sb-test-");
      StrBuf_AppendU64(&baseDir, MonotonicMillis());
      StrView allowedDir = Fs_Join(arena, StrBuf_View(&baseDir), SVL("allowed"));
      StrView blockedDir = Fs_Join(arena, StrBuf_View(&baseDir), SVL("blocked"));
      CHECK(Fs_MkdirP(arena, allowedDir));
      CHECK(Fs_MkdirP(arena, blockedDir));

      StrView sbRoots[] = {allowedDir};
      ExecSandbox live = {};
      live.Enabled = true;
      live.AllowNetwork = false;
      live.WritableRoots = sbRoots;
      live.WritableRootCount = 1;

      StrView okFile = Fs_Join(arena, allowedDir, SVL("ok.txt"));
      StrBuf writeOk = StrBuf_Make(arena, 160);
      StrBuf_AppendCStr(&writeOk, "echo ok > \"");
      StrBuf_Append(&writeOk, okFile);
      StrBuf_AppendChar(&writeOk, '"');
      ExecResult allowedWrite = Exec_RunStreaming(
          arena, {}, StrBuf_View(&writeOk), 5000, nullptr, nullptr, nullptr, &live);
      CHECK_ALL(allowedWrite.Spawned, allowedWrite.ExitCode == 0,
                Fs_Exists(okFile));

      StrView noFile = Fs_Join(arena, blockedDir, SVL("no.txt"));
      StrBuf writeBlocked = StrBuf_Make(arena, 160);
      StrBuf_AppendCStr(&writeBlocked, "echo no > \"");
      StrBuf_Append(&writeBlocked, noFile);
      StrBuf_AppendChar(&writeBlocked, '"');
      ExecResult blockedWrite = Exec_RunStreaming(
          arena, {}, StrBuf_View(&writeBlocked), 5000, nullptr, nullptr, nullptr,
          &live);
      CHECK_ALL(blockedWrite.Spawned, blockedWrite.ExitCode != 0,
                !Fs_Exists(noFile));

      Fs_RemoveTree(arena, StrBuf_View(&baseDir));
    }
  }
#endif
}

#if defined(__linux__) && defined(__NR_landlock_create_ruleset)
static void WriteTestFile(Arena* arena, StrView directory, const char* name, StrView text) {
  CHECK(File_WriteAll(arena, Fs_Join(arena, directory, SV(name)), text) == FileIoResult::Success);
}

static StrView SandboxProbeResult(Arena* arena, StrView work) {
  StrView done = Fs_Join(arena, work, SVL("done.txt"));
  for (u32 i = 0; i < 200 && !Fs_Exists(done); i++) Sleep_Ms(50);
  StrView result = StrView_Trim(Slurp(arena, StrView_DupCStr(arena, done)));
  Fs_Remove(arena, done);
  return result;
}

// Runs with 16 Landlock layers, the kernel's limit, or without spare file descriptors.
static int RunWithBrokenLandlock(Arena* arena, ShellToolContext* ctx, bool exhaustLayers) {
  if (exhaustLayers) {
    u64 access = 1ull << 9;
    int rules = (int)syscall(__NR_landlock_create_ruleset, &access, sizeof(access), 0);
    if (rules < 0 || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return 1;
    while (syscall(__NR_landlock_restrict_self, rules, 0) == 0) {}
    close(rules);
  } else {
    struct rlimit files = {0, 0};
    if (getrlimit(RLIMIT_NOFILE, &files) != 0) return 1;
    files.rlim_cur = 3;
    if (setrlimit(RLIMIT_NOFILE, &files) != 0) return 1;
  }
  const char* step = exhaustLayers ? "(enforcing Landlock rules: " : "(creating Landlock rules: ";
  ToolResult out = {};
  StrBuf err = StrBuf_Make(arena, 256);
  Tool shell = ShellTool(ctx);
  if (RunTool(shell, arena, SVL("{\"command\":\"echo ran > unprotected.txt\"}"), &out, &err))
    return 2;
  if (!StrView_Contains(StrBuf_View(&err), step) ||
      !StrView_Contains(StrBuf_View(&err), "the command was not run") ||
      !StrView_Contains(StrBuf_View(&err), "/permissions yolo"))
    return 3;

  PersistentShellManager* manager = PersistentShellManager_Create();
  PersistentShellToolContext persistentCtx = {manager, ctx};
  Tool persistent = PersistentShellTool(&persistentCtx);
  StrBuf_Clear(&err);
  if (RunTool(persistent, arena,
              SVL("{\"action\":\"start\",\"command\":\"echo ran > unprotected.txt\"}"), &out,
              &err))
    return 4;
  if (!StrView_Contains(StrBuf_View(&err), step)) return 5;

  if (exhaustLayers) {
    ShellToolContext open = *ctx;
    open.SandboxEnabled = false;
    if (!RunTool(ShellTool(&open), arena, SVL("{\"command\":\"echo ran\"}"), &out, &err)) return 6;
  }
  return 0;
}

static void TestLinuxSandboxReads(Arena* arena) {
  StrView home = SandboxTestHome();
  if (syscall(__NR_landlock_create_ruleset, nullptr, 0, 1u) < 1 || !home.Length) return;
  StrBuf name = StrBuf_Make(arena, 64);
  StrBuf_AppendCStr(&name, ".clippi-sb-read-");
  StrBuf_AppendU64(&name, MonotonicMillis());
  StrView base = Fs_Join(arena, home, StrBuf_View(&name));
  StrView work = Fs_Join(arena, base, SVL("work"));
  StrView secrets = Fs_Join(arena, base, SVL("secrets"));
  StrView keys = Fs_Join(arena, base, SVL("keys"));
  StrView linked = Fs_Join(arena, base, SVL("linked"));
  StrView link = Fs_Join(arena, base, SVL("link"));
  StrView late = Fs_Join(arena, base, SVL("late"));
  StrView dangling = Fs_Join(arena, base, SVL("dangling"));
  StrView danglingTarget = Fs_Join(arena, base, SVL("dangling-target"));
  CHECK(Fs_MkdirP(arena, work));
  CHECK(Fs_MkdirP(arena, secrets));
  CHECK(Fs_MkdirP(arena, keys));
  CHECK(Fs_MkdirP(arena, linked));
  WriteTestFile(arena, secrets, "auth.json", SVL("secret"));
  WriteTestFile(arena, secrets, "auth.json.tmp-1-1", SVL("secret"));
  WriteTestFile(arena, secrets, "open.txt", SVL("open"));
  WriteTestFile(arena, keys, "id", SVL("secret"));
  WriteTestFile(arena, linked, "id", SVL("secret"));
  WriteTestFile(arena, base, "open.txt", SVL("open"));
  CHECK(symlink("linked", StrView_DupCStr(arena, link)) == 0);
  CHECK(symlink("dangling-target", StrView_DupCStr(arena, dangling)) == 0);
  WriteTestFile(arena, work, "probe.sh", SVL(R"(
exec > out.txt 2>/dev/null
probe() { if cat "$1" > /dev/null; then echo "$1 read"; else echo "$1 denied"; fi; }
for f in secrets/auth.json secrets/auth.json.tmp-1-1 keys/id linked/id link/id late/id \
         dangling-target/id dangling/id secrets/open.txt open.txt; do
  probe "../$f"
done
cp ../secrets/auth.json copy; probe copy
mv ../secrets/auth.json moved; probe moved
ln ../secrets/auth.json hard; probe hard
ln -s ../secrets/auth.json soft; probe soft
ls ../secrets | grep -qx auth.json && ls ../keys | grep -qx id && echo listed
mkdir -p made/deep && echo x > made/deep/a && mv made/deep/a b && cat b > c && cat c
echo x > ../secrets/new || echo readonly
rm -rf copy moved hard soft made b c
mv out.txt done.txt
)"));
  StrView expected = SVL(
      "../secrets/auth.json denied\n../secrets/auth.json.tmp-1-1 denied\n../keys/id denied\n"
      "../linked/id denied\n../link/id denied\n../late/id denied\n../dangling-target/id denied\n"
      "../dangling/id denied\n../secrets/open.txt read\n../open.txt read\ncopy denied\n"
      "moved denied\nhard denied\nsoft denied\nlisted\nx\nreadonly");

  StrView denied[] = {Fs_Join(arena, secrets, SVL("auth.json")), keys, link, late, dangling};
  ShellToolContext ctx = {};
  ctx.WorkingDirectory = work;
  ctx.SandboxEnabled = true;
  ctx.WritableRoots = &work;
  ctx.WritableRootCount = 1;
  ctx.DeniedReadPaths = denied;
  ctx.DeniedReadPathCount = 5;

  PersistentShellManager* manager = PersistentShellManager_Create();
  PersistentShellToolContext persistentCtx = {manager, &ctx};
  Tool persistent = PersistentShellTool(&persistentCtx);
  ToolResult out = {};
  StrBuf err = StrBuf_Make(arena, 256);
  CHECK(RunTool(persistent, arena, SVL("{\"action\":\"start\",\"wait_ms\":0}"), &out, &err));
  // Denied paths created after a shell has started stay hidden from it.
  CHECK(Fs_MkdirP(arena, late));
  CHECK(Fs_MkdirP(arena, danglingTarget));
  WriteTestFile(arena, late, "id", SVL("secret"));
  WriteTestFile(arena, danglingTarget, "id", SVL("secret"));
  CHECK(RunTool(persistent, arena,
                SVL("{\"action\":\"write\",\"session_id\":\"ps-1\","
                    "\"input\":\"bash probe.sh\\n\",\"wait_ms\":0}"),
                &out, &err));
  CHECK(StrView_Eq(SandboxProbeResult(arena, work), expected));
  PersistentShellManager_Destroy(manager);

  Tool shell = ShellTool(&ctx);
  CHECK(RunTool(shell, arena, SVL("{\"command\":\"bash probe.sh\"}"), &out, &err));
  CHECK(StrView_Eq(SandboxProbeResult(arena, work), expected));

  ExecSandbox sandbox = {};
  CHECK(ShellSandbox_Resolve(arena, &ctx, false, &sandbox));
  CHECK(!StrView_Contains(Exec_SandboxWarning(arena, &sandbox), "Shell commands can read"));

  for (u32 i = 0; i < 2; i++) {
    fflush(nullptr);
    pid_t pid = fork();
    if (pid == 0) _exit(RunWithBrokenLandlock(arena, &ctx, i == 0));
    int status = -1;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }
  CHECK(!Fs_Exists(Fs_Join(arena, work, SVL("unprotected.txt"))));

  // A project that contains a denied path keeps it readable and says so, but new files work and
  // denied paths elsewhere stay hidden.
  ctx.WritableRoots = &secrets;
  CHECK(ShellSandbox_Resolve(arena, &ctx, false, &sandbox));
  StrView warning = Exec_SandboxWarning(arena, &sandbox);
  CHECK_ALL(StrView_Contains(warning, StrView_DupCStr(arena, denied[0])),
            !StrView_Contains(warning, StrView_DupCStr(arena, keys)));
  ctx.WorkingDirectory = secrets;
  CHECK(RunTool(shell, arena,
                SVL("{\"command\":\"cat auth.json; echo -fresh > new; cat new; "
                    "cat ../keys/id 2>/dev/null || echo hidden\"}"),
                &out, &err));
  CHECK(out.Content.Count == 1 &&
        StrView_Contains(out.Content.Data[0].Text, "secret-fresh\nhidden"));

  Fs_RemoveTree(arena, base);
}
#endif

#if !defined(_WIN32)
static void TestWritableStartupWarning(Arena* arena) {
  StrView base = SVL("clippi_startup_warning_test");
  StrView home = Fs_Join(arena, base, SVL("home"));
  StrView data = Fs_Join(arena, home, SVL(".clippi"));
  StrView project = Fs_Join(arena, home, SVL("project"));
  CHECK(Fs_MkdirP(arena, data));
  CHECK(Fs_MkdirP(arena, project));
  StrView oldHome = Sys_HomeDir(arena);
  setenv("HOME", StrView_DupCStr(arena, home), 1);

  ExecSandbox sandbox = {};
  sandbox.Enabled = true;
  sandbox.WritableRootCount = 1;
  auto warning = [&](StrView root) {
    sandbox.WritableRoots = &root;
    return Exec_SandboxWarning(arena, &sandbox);
  };
  if (!StrView_Contains(warning(home), "no file or network limits")) {
    CHECK_ALL(StrView_Contains(warning(home), "hooks and your shell startup files"),
              StrView_Contains(warning(base), "hooks and your shell startup files"),
              StrView_Contains(warning(data), "Clippi's hooks, which"),
              !StrView_Contains(warning(project), "Clippi's hooks"));
  }

  if (oldHome.Length)
    setenv("HOME", StrView_DupCStr(arena, oldHome), 1);
  else
    unsetenv("HOME");
  Fs_RemoveTree(arena, base);
}
#endif

static void TestSandboxNetwork(Arena* arena) {
  ShellToolContext ctx = {};
  ctx.SandboxEnabled = true;
  ctx.NetworkOnApproval = true;
  ExecSandbox sandbox = {};
  CHECK(ShellSandbox_Resolve(arena, &ctx, true, &sandbox));
  CHECK(sandbox.AllowNetwork);
  CHECK(ShellSandbox_Resolve(arena, &ctx, false, &sandbox));
  CHECK(!sandbox.AllowNetwork);
  ctx.NetworkOnApproval = false;
  CHECK(ShellSandbox_Resolve(arena, &ctx, true, &sandbox));
  CHECK(!sandbox.AllowNetwork);

  bool limits = Exec_SandboxLimitsNetwork();
  const char* unrestricted = "network is not restricted on this system";
  Tool shell = ShellTool(&ctx);
  ToolPermissionInfo info = {};
  StrBuf err = StrBuf_Make(arena, 128);
  CHECK(DescribeToolPermission(arena, shell, SVL("{\"command\":\"npm install\"}"), {}, &info,
                               &err));
  CHECK_ALL(!info.AutoAllow,
            StrView_EqCStr(info.Network, limits ? "network stays blocked" : unrestricted));
  ctx.NetworkOnApproval = true;
  CHECK(DescribeToolPermission(arena, shell, SVL("{\"command\":\"npm install\"}"), {}, &info,
                               &err));
  CHECK(StrView_EqCStr(info.Network, limits ? "with network access" : unrestricted));

#if !defined(_WIN32)
  if (limits) {
    StrView probe = SVL(
        "{\"command\":\"(exec 3<>/dev/tcp/127.0.0.1/1) 2>&1; echo probed\"}");
    for (u32 i = 0; i < 2; i++) {
      ToolResult out = {};
      CHECK(RunTool(shell, arena, probe, &out, &err, nullptr, nullptr, i == 1));
      CHECK_ALL(out.Content.Count == 1,
                StrView_Contains(out.Content.Data[0].Text, "probed"),
                StrView_Contains(out.Content.Data[0].Text, "refused") == (i == 1));
    }
  }
#endif

  PersistentShellManager* mgr = PersistentShellManager_Create();
  PersistentShellToolContext pctx = {mgr, &ctx};
  Tool persistent = PersistentShellTool(&pctx);
  CHECK(DescribeToolPermission(arena, persistent, SVL("{\"action\":\"start\"}"), {}, &info,
                               &err));
  CHECK_ALL(!info.AutoAllow,
            StrView_EqCStr(info.Network, limits ? "with network access" : unrestricted));
  CHECK(!DescribeToolPermission(
      arena, persistent,
      SVL("{\"action\":\"write\",\"session_id\":\"ps-1\",\"input\":\"x\"}"), {}, &info, &err));
  CHECK(StrView_Contains(StrBuf_View(&err), "ps-1"));

  const char* reach[] = {"this shell has no network access", "this shell has network access",
                         "this shell runs without a sandbox"};
  for (u32 i = 0; i < 3; i++) {
    ctx.SandboxEnabled = i < 2;
    ToolResult started = {};
    CHECK(RunTool(persistent, arena, SVL("{\"action\":\"start\",\"wait_ms\":0}"), &started, &err,
                  nullptr, nullptr, i == 1));
    CHECK(started.Content.Count == 1);
    ctx.SandboxEnabled = true;
    ctx.NetworkOnApproval = i != 1;
    StrBuf write = StrBuf_Make(arena, 96);
    StrBuf_AppendCStr(&write, "{\"action\":\"write\",\"input\":\"x\",\"session_id\":\"ps-");
    StrBuf_AppendU64(&write, i + 1);
    StrBuf_AppendCStr(&write, "\"}");
    CHECK(DescribeToolPermission(arena, persistent, StrBuf_View(&write), {}, &info, &err));
    CHECK_ALL(!info.AutoAllow,
              StrView_EqCStr(info.Network, limits || i == 2 ? reach[i] : unrestricted));
    ctx.NetworkOnApproval = true;
  }
  PersistentShellManager_Destroy(mgr);
}

static StrView ExtractSessionId(StrView text) {
  StrView prefix = SVL("session_id: ");
  if (!StrView_StartsWith(text, prefix)) return {};
  u32 start = prefix.Length;
  u32 end = start;
  while (end < text.Length && text.Data[end] != '\n' && text.Data[end] != '\r')
    end++;
  return StrView{text.Data + start, end - start};
}

static void TestPersistentShell(Arena* a) {
  PersistentShellManager* mgr = PersistentShellManager_Create();
  PersistentShellToolContext pctx = {mgr, nullptr};
  Tool tool = PersistentShellTool(&pctx);

  {
    ToolResult out = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"action\":\"list\"}"), &out, &err));
    CHECK(out.Content.Count == 1);
    CHECK(StrView_Contains(out.Content.Data[0].Text, "(no active sessions)"));
  }

  {
    ToolResult started = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"action\":\"start\",\"wait_ms\":200}"),
                  &started, &err));
    CHECK(started.Content.Count == 1);
    CHECK(StrView_Contains(started.Content.Data[0].Text, "status: running"));
    StrView sid = ExtractSessionId(started.Content.Data[0].Text);
    CHECK(sid.Length > 0);

    StrBuf setArgs = StrBuf_Make(a, 128);
    StrBuf_AppendCStr(&setArgs, "{\"action\":\"write\",\"session_id\":\"");
    StrBuf_Append(&setArgs, sid);
    StrBuf_AppendCStr(
        &setArgs,
        TestUsesPowerShell()
            ? "\",\"input\":\"$clippi_var = 'stateful42'\\n\",\"wait_ms\":500}"
            : "\",\"input\":\"CLIPPI_VAR=stateful42\\n\",\"wait_ms\":500}");
    ToolResult setOut = {};
    StrBuf setErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&setArgs), &setOut, &setErr));

    StrBuf echoArgs = StrBuf_Make(a, 128);
    StrBuf_AppendCStr(&echoArgs, "{\"action\":\"write\",\"session_id\":\"");
    StrBuf_Append(&echoArgs, sid);
    StrBuf_AppendCStr(
        &echoArgs,
        TestUsesPowerShell()
            ? "\",\"input\":\"Write-Output $clippi_var\\n\",\"wait_ms\":3000}"
            : "\",\"input\":\"echo $CLIPPI_VAR\\n\",\"wait_ms\":3000}");
    ToolResult echoOut = {};
    StrBuf echoErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&echoArgs), &echoOut, &echoErr));
    CHECK(echoOut.Content.Count == 1);
    CHECK(StrView_Contains(echoOut.Content.Data[0].Text, "stateful42"));

    StrBuf killArgs = StrBuf_Make(a, 64);
    StrBuf_AppendCStr(&killArgs, "{\"action\":\"kill\",\"session_id\":\"");
    StrBuf_Append(&killArgs, sid);
    StrBuf_AppendCStr(&killArgs, "\"}");
    ToolResult killOut = {};
    StrBuf killErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&killArgs), &killOut, &killErr));
    CHECK(killOut.Content.Count == 1);
    CHECK(StrView_Contains(killOut.Content.Data[0].Text, "status: killed"));
  }

  {
    ToolResult bg = {};
    StrBuf bgErr = StrBuf_Make(a, 128);
    StrView bgStart =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"Start-Sleep -Milliseconds 400; "
                  "Write-Output bg_done\",\"wait_ms\":50}")
            : SVL("{\"action\":\"start\",\"command\":\"sleep 0.4; echo bg_done\","
                  "\"wait_ms\":50}");
    CHECK(RunTool(tool, a, bgStart, &bg, &bgErr));
    CHECK(bg.Content.Count == 1);
    CHECK(StrView_Contains(bg.Content.Data[0].Text, "status: running"));
    StrView sid = ExtractSessionId(bg.Content.Data[0].Text);
    CHECK(sid.Length > 0);

    ToolResult listed = {};
    StrBuf listErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"action\":\"list\"}"), &listed, &listErr));
    CHECK(listed.Content.Count == 1);
    CHECK(StrView_Contains(listed.Content.Data[0].Text, StrView_DupCStr(a, sid)));

    StrBuf readArgs = StrBuf_Make(a, 96);
    StrBuf_AppendCStr(&readArgs, "{\"action\":\"read\",\"session_id\":\"");
    StrBuf_Append(&readArgs, sid);
    StrBuf_AppendCStr(&readArgs, "\",\"wait_ms\":5000}");
    ToolResult rd = {};
    StrBuf rdErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&readArgs), &rd, &rdErr));
    CHECK(rd.Content.Count == 1);
    CHECK_ALL(StrView_Contains(rd.Content.Data[0].Text, "bg_done"),
              StrView_Contains(rd.Content.Data[0].Text, "status: exited (code 0)"));

    ToolResult after = {};
    StrBuf afterErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"action\":\"list\"}"), &after, &afterErr));
    CHECK(after.Content.Count == 1);
    CHECK(StrView_Contains(after.Content.Data[0].Text, "(no active sessions)"));
  }

  {
    ToolResult st = {};
    StrBuf stErr = StrBuf_Make(a, 128);
    StrView multiStart =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"Write-Output chunk1; "
                  "Start-Sleep -Milliseconds 350; Write-Output chunk2\",\"wait_ms\":0}")
            : SVL("{\"action\":\"start\",\"command\":\"echo chunk1; sleep 0.35; "
                  "echo chunk2\",\"wait_ms\":0}");
    CHECK(RunTool(tool, a, multiStart, &st, &stErr));
    CHECK(st.Content.Count == 1);
    StrView sid = ExtractSessionId(st.Content.Data[0].Text);
    CHECK(sid.Length > 0);

    Sleep_Ms(120);

    StrBuf readArgs = StrBuf_Make(a, 96);
    StrBuf_AppendCStr(&readArgs, "{\"action\":\"read\",\"session_id\":\"");
    StrBuf_Append(&readArgs, sid);
    StrBuf_AppendCStr(&readArgs, "\",\"wait_ms\":5000}");
    ToolResult rd = {};
    StrBuf rdErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&readArgs), &rd, &rdErr));
    CHECK(rd.Content.Count == 1);
    CHECK_ALL(StrView_Contains(rd.Content.Data[0].Text, "chunk1"),
              StrView_Contains(rd.Content.Data[0].Text, "chunk2"),
              StrView_Contains(rd.Content.Data[0].Text, "status: exited (code 0)"));
  }

  {
    ToolResult st = {};
    StrBuf stErr = StrBuf_Make(a, 128);
    StrView eofStart =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"$t = [Console]::In.ReadToEnd(); "
                  "Write-Output ('got:' + $t.Trim())\",\"wait_ms\":100}")
            : SVL("{\"action\":\"start\",\"command\":\"read line; echo got:$line\","
                  "\"wait_ms\":100}");
    CHECK(RunTool(tool, a, eofStart, &st, &stErr));
    StrView sid = ExtractSessionId(st.Content.Data[0].Text);
    CHECK(sid.Length > 0);

    StrBuf wrArgs = StrBuf_Make(a, 128);
    StrBuf_AppendCStr(&wrArgs, "{\"action\":\"write\",\"session_id\":\"");
    StrBuf_Append(&wrArgs, sid);
    StrBuf_AppendCStr(
        &wrArgs, "\",\"input\":\"hello_eof\\n\",\"close_stdin\":true,\"wait_ms\":5000}");
    ToolResult wr = {};
    StrBuf wrErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&wrArgs), &wr, &wrErr));
    CHECK(wr.Content.Count == 1);
    CHECK(StrView_Contains(wr.Content.Data[0].Text, "got:hello_eof"));
  }

  {
    ToolResult out = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"action\":\"read\",\"session_id\":\"ps-999\"}"),
                   &out, &err));
    CHECK(StrView_Contains(StrBuf_View(&err), "unknown"));

    StrBuf err2 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"action\":\"start\",\"wait_ms\":3600001}"),
                   &out, &err2));

    StrBuf err3 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"action\":\"write\",\"session_id\":\"ps-1\"}"),
                   &out, &err3));

    StrView sleepStart =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"Start-Sleep -Seconds 30\",\"wait_ms\":50}")
            : SVL("{\"action\":\"start\",\"command\":\"sleep 30\",\"wait_ms\":50}");
    ToolResult s1 = {};
    StrBuf e1 = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, sleepStart, &s1, &e1));
    ToolResult s2 = {};
    StrBuf e2 = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, sleepStart, &s2, &e2));

    PersistentShellManager_KillAll(mgr);

    ToolResult empty = {};
    StrBuf emptyErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"action\":\"list\"}"), &empty, &emptyErr));
    CHECK(empty.Content.Count == 1);
    CHECK(StrView_Contains(empty.Content.Data[0].Text, "(no active sessions)"));
  }

  PersistentShellManager_Destroy(mgr);
}

static void CheckSession(const ToolResult& result, const char* text, ToolProcess expected) {
  CHECK(result.Content.Count == 1);
  if (result.Content.Count != 1) return;
  StrView actual = result.Content.Data[0].Text;
  StrView header = {actual.Data, result.Process.HeaderBytes};
  CHECK_ALL(StrView_EqCStr(actual, text),
            StrView_Eq(result.Process.SessionId, expected.SessionId),
            result.Process.State == expected.State,
            result.Process.HasExitCode == expected.HasExitCode,
            result.Process.ExitCode == expected.ExitCode,
            header.Length <= actual.Length && StrView_StartsWith(header, SVL("session_id: ")),
            StrView_EndsWith(header, expected.State == ProcessState::Running ? SVL("status: running\n")
                                     : expected.State == ProcessState::Killed
                                         ? SVL("status: killed\n")
                                         : SVL(")\n")));
}

static void TestProcessMetadata(Arena* a) {
  PersistentShellManager* mgr = PersistentShellManager_Create();
  PersistentShellToolContext pctx = {mgr, nullptr};
  Tool tool = PersistentShellTool(&pctx);
  StrBuf err = StrBuf_Make(a, 128);
  auto run = [&](const char* args) {
    ToolResult out = {};
    CHECK(RunTool(tool, a, SV(args), &out, &err));
    return out;
  };
  bool powerShell = TestUsesPowerShell();

  CheckSession(run(powerShell
                       ? "{\"action\":\"start\",\"command\":\"Start-Sleep -Seconds 30\",\"wait_ms\":0}"
                       : "{\"action\":\"start\",\"command\":\"sleep 30\",\"wait_ms\":0}"),
               "session_id: ps-1\nstatus: running\n(no output)",
               {SVL("ps-1"), 0, 0, ProcessState::Running, false});
  CheckSession(run("{\"action\":\"start\",\"command\":\"exit 0\",\"wait_ms\":15000}"),
               "session_id: ps-2\nstatus: exited (code 0)\n(no output)",
               {SVL("ps-2"), 0, 0, ProcessState::Exited, true});
  CheckSession(run(powerShell
                       ? "{\"action\":\"start\",\"command\":\"[Console]::Out.Write('bad'); exit 3\","
                         "\"until\":\"never\",\"wait_ms\":15000}"
                       : "{\"action\":\"start\",\"command\":\"printf bad; exit 3\","
                         "\"until\":\"never\",\"wait_ms\":15000}"),
               "session_id: ps-3\nstatus: exited (code 3)\ntrigger: exited\nbad",
               {SVL("ps-3"), 3, 0, ProcessState::Exited, true});

  ToolResult none = run("{\"action\":\"list\"}");
  CHECK_ALL(none.Process.State == ProcessState::None,
            StrView_StartsWith(none.Content.Data[0].Text, SVL("ps-1 | running | elapsed=")));
  none = run("{\"action\":\"wait_any\",\"wait_ms\":1}");
  CHECK(none.Process.State == ProcessState::None);

  run("{\"action\":\"start\",\"command\":\"exit 0\",\"wait_ms\":0}");
  CheckSession(run("{\"action\":\"wait_any\",\"wait_ms\":15000}"),
               "session_id: ps-4\nstatus: exited (code 0)\ntrigger: exited\n(no output)\n"
               "other watched sessions:\nps-1 | running | unread=0B",
               {SVL("ps-4"), 0, 0, ProcessState::Exited, true});
  CheckSession(run("{\"action\":\"kill\",\"session_id\":\"ps-1\"}"),
               "session_id: ps-1\nstatus: killed\n(no output)",
               {SVL("ps-1"), 0, 0, ProcessState::Killed, false});
#if !defined(_WIN32)
  // A signal leaves no exit code, whatever the text shows.
  ToolResult signalled = run(
      "{\"action\":\"start\",\"command\":\"kill -9 $$\",\"wait_ms\":15000}");
  CHECK_ALL(signalled.Process.State == ProcessState::Exited, !signalled.Process.HasExitCode);
#endif
  PersistentShellManager_Destroy(mgr);
}

static void TestPersistentShellLargeOutput(Arena* a) {
  PersistentShellManager* mgr = PersistentShellManager_Create();
  PersistentShellToolContext pctx = {mgr, nullptr};
  Tool tool = PersistentShellTool(&pctx);
  ToolResult out = {};
  StrBuf err = StrBuf_Make(a, 128);
  StrView cmd =
      TestUsesPowerShell()
          ? SVL("{\"action\":\"start\",\"command\":\"[Console]::Out.Write(('0123456789' + "
                "[Environment]::NewLine) * 30000); Start-Sleep -Seconds 30\","
                "\"until\":\"never\",\"wait_ms\":20000}")
          : SVL("{\"action\":\"start\",\"command\":\"yes 0123456789 | head -c 300000; "
                "sleep 30\",\"until\":\"never\",\"wait_ms\":20000}");
  CHECK(RunTool(tool, a, cmd, &out, &err));
  CHECK(out.Content.Count == 1);
  if (out.Content.Count == 1) {
    StrView text = out.Content.Data[0].Text;
    CHECK_ALL(StrView_Contains(text, "trigger: high_water"),
              StrView_Contains(text, "0123456789"),
              StrView_Contains(text, "[Showing last "));
  }
  PersistentShellManager_Destroy(mgr);
}

static void TestPersistentShellRedactsSecrets(Arena* a) {
  PersistentShellManager* mgr = PersistentShellManager_Create();
  PersistentShellToolContext pctx = {mgr, nullptr};
  Tool tool = PersistentShellTool(&pctx);
  StrBuf err = StrBuf_Make(a, 128);
  SecretRegistry_ClearForTest();
  SecretRegistry_RegisterValue(SVL("split-secret-value-42"));
  auto run = [&](StrView args) {
    ToolResult out = {};
    CHECK(RunTool(tool, a, args, &out, &err));
    CHECK(out.Content.Count == 1);
    return out.Content.Count == 1 ? out.Content.Data[0].Text : StrView{};
  };

  StrView text = run(
      TestUsesPowerShell()
          ? SVL("{\"action\":\"start\",\"command\":\"[Console]::Out.Write('k=split-secret-'); "
                "[void][Console]::In.ReadLine(); "
                "[Console]::Out.Write('value-42 END split-secret-'); Start-Sleep -Seconds 30\","
                "\"until\":\"k=split-secret-\",\"wait_ms\":15000}")
          : SVL("{\"action\":\"start\",\"command\":\"printf k=split-secret-; read -r _; "
                "printf 'value-42 END split-secret-'; sleep 30\","
                "\"until\":\"k=split-secret-\",\"wait_ms\":15000}"));
  CHECK(StrView_EndsWith(text, SVL("\nk=")));
  text = run(SVL("{\"action\":\"write\",\"session_id\":\"ps-1\",\"input\":\"\\n\","
                 "\"until\":\"END split-secret-\",\"wait_ms\":15000}"));
  CHECK(StrView_EndsWith(text, SVL("\n[REDACTED] END ")));
  text = run(SVL("{\"action\":\"read\",\"session_id\":\"ps-1\",\"wait_ms\":0}"));
  CHECK(StrView_EndsWith(text, SVL("\nsplit-secret-")));

  SecretRegistry_ClearForTest();
  PersistentShellManager_Destroy(mgr);
}

static void TestPersistentShellWaitAndUntil(Arena* a) {
  PersistentShellManager* mgr = PersistentShellManager_Create();
  PersistentShellToolContext pctx = {mgr, nullptr};
  Tool tool = PersistentShellTool(&pctx);

  {
    StrView raw = SVL("{\"action\":\"wait_any\"}");
    JsonValue* parsed = Json_Parse(a, raw);
    ToolArgs args = {parsed, raw};
    ToolPermissionInfo info = {};
    StrBuf err = StrBuf_Make(a, 64);
    CHECK(tool.DescribePermission(tool.Ctx, a, &args, nullptr, &info, &err));
    CHECK(info.AutoAllow);
  }

  {
    ToolResult out = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a, SVL("{\"action\":\"wait_any\"}"), &out, &err));
    CHECK(StrView_Contains(StrBuf_View(&err), "no active"));

    StrBuf err2 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a,
                   SVL("{\"action\":\"start\",\"command\":\"echo x\",\"until\":\"\"}"),
                   &out, &err2));
    StrBuf err3 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a,
                   SVL("{\"action\":\"start\",\"command\":\"echo x\",\"until\":[]}"),
                   &out, &err3));
    StrBuf err4 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a,
                   SVL("{\"action\":\"wait_any\",\"session_ids\":[]}"), &out,
                   &err4));
    StrBuf err5 = StrBuf_Make(a, 128);
    CHECK(!RunTool(tool, a,
                   SVL("{\"action\":\"wait_any\",\"session_ids\":[\"ps-999\"]}"),
                   &out, &err5));
    CHECK(StrView_Contains(StrBuf_View(&err5), "unknown"));
  }

  {
    u64 t0 = MonotonicMillis();
    ToolResult out = {};
    StrBuf err = StrBuf_Make(a, 128);
    StrView cmd =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"Start-Sleep -Milliseconds 150; "
                  "Write-Output READY_NOW; Start-Sleep -Seconds 20\","
                  "\"until\":\"READY_NOW\",\"wait_ms\":15000}")
            : SVL("{\"action\":\"start\",\"command\":\"sleep 0.15; echo READY_NOW; "
                  "sleep 20\",\"until\":\"READY_NOW\",\"wait_ms\":15000}");
    CHECK(RunTool(tool, a, cmd, &out, &err));
    u64 elapsed = MonotonicMillis() - t0;
    CHECK(out.Content.Count == 1);
    StrView txt = out.Content.Data[0].Text;
    CHECK_ALL(StrView_Contains(txt, "status: running"),
              StrView_Contains(txt, "trigger: matched \"READY_NOW\""),
              StrView_Contains(txt, "READY_NOW"),
              elapsed < 10000);
    PersistentShellManager_KillAll(mgr);
  }

  {
    ToolResult st = {};
    StrBuf err = StrBuf_Make(a, 128);
    StrView startCmd =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"[Console]::Out.Write('REA'); "
                  "[Console]::Out.Flush(); Start-Sleep -Milliseconds 200; "
                  "[Console]::Out.WriteLine('DY_SPLIT'); Start-Sleep -Seconds 20\","
                  "\"wait_ms\":0}")
            : SVL("{\"action\":\"start\",\"command\":\"printf REA; sleep 0.2; "
                  "printf 'DY_SPLIT\\n'; sleep 20\",\"wait_ms\":0}");
    CHECK(RunTool(tool, a, startCmd, &st, &err));
    StrView sid = ExtractSessionId(st.Content.Data[0].Text);
    CHECK(sid.Length > 0);

    StrBuf readArgs = StrBuf_Make(a, 160);
    StrBuf_AppendCStr(&readArgs, "{\"action\":\"read\",\"session_id\":\"");
    StrBuf_Append(&readArgs, sid);
    StrBuf_AppendCStr(
        &readArgs,
        "\",\"until\":[\"NOPE\",\"READY_SPLIT\"],\"wait_ms\":15000}");
    u64 t0 = MonotonicMillis();
    ToolResult rd = {};
    StrBuf rdErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&readArgs), &rd, &rdErr));
    u64 elapsed = MonotonicMillis() - t0;
    CHECK(rd.Content.Count == 1);
    StrView txt = rd.Content.Data[0].Text;
    CHECK_ALL(StrView_Contains(txt, "trigger: matched \"READY_SPLIT\""),
              StrView_Contains(txt, "READY_SPLIT"),
              elapsed < 10000);
    PersistentShellManager_KillAll(mgr);
  }

  {
    ToolResult st = {};
    StrBuf err = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"action\":\"start\",\"wait_ms\":200}"), &st,
                  &err));
    StrView sid = ExtractSessionId(st.Content.Data[0].Text);
    CHECK(sid.Length > 0);

    StrBuf wrArgs = StrBuf_Make(a, 256);
    StrBuf_AppendCStr(&wrArgs, "{\"action\":\"write\",\"session_id\":\"");
    StrBuf_Append(&wrArgs, sid);
    StrBuf_AppendCStr(
        &wrArgs,
        TestUsesPowerShell()
            ? "\",\"input\":\"Write-Output step1; Start-Sleep -Milliseconds 300; "
              "Write-Output STEP_DONE\\n\",\"until\":\"STEP_DONE\",\"wait_ms\":10000}"
            : "\",\"input\":\"echo step1; sleep 0.3; echo STEP_DONE\\n\","
              "\"until\":\"STEP_DONE\",\"wait_ms\":10000}");
    ToolResult wr = {};
    StrBuf wrErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&wrArgs), &wr, &wrErr));
    CHECK(wr.Content.Count == 1);
    StrView txt = wr.Content.Data[0].Text;
    CHECK_ALL(StrView_Contains(txt, "trigger: matched \"STEP_DONE\""),
              StrView_Contains(txt, "step1"),
              StrView_Contains(txt, "STEP_DONE"));
    PersistentShellManager_KillAll(mgr);
  }

  {
    ToolResult slow = {};
    ToolResult fast = {};
    StrBuf err = StrBuf_Make(a, 128);
    StrView slowCmd =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"Start-Sleep -Seconds 20\",\"wait_ms\":0}")
            : SVL("{\"action\":\"start\",\"command\":\"sleep 20\",\"wait_ms\":0}");
    StrView fastCmd =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"Start-Sleep -Milliseconds 250; "
                  "Write-Output fast_finished\",\"wait_ms\":0}")
            : SVL("{\"action\":\"start\",\"command\":\"sleep 0.25; echo fast_finished\","
                  "\"wait_ms\":0}");
    CHECK(RunTool(tool, a, slowCmd, &slow, &err));
    StrView slowSid = ExtractSessionId(slow.Content.Data[0].Text);
    CHECK(RunTool(tool, a, fastCmd, &fast, &err));
    StrView fastSid = ExtractSessionId(fast.Content.Data[0].Text);
    CHECK_ALL(slowSid.Length > 0, fastSid.Length > 0);

    u64 t0 = MonotonicMillis();
    ToolResult wa = {};
    StrBuf waErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"action\":\"wait_any\",\"wait_ms\":15000}"),
                  &wa, &waErr));
    u64 elapsed = MonotonicMillis() - t0;
    CHECK(wa.Content.Count == 1);
    StrView txt = wa.Content.Data[0].Text;
    CHECK_ALL(StrView_Contains(txt, StrView_DupCStr(a, fastSid)),
              StrView_Contains(txt, "status: exited (code 0)"),
              StrView_Contains(txt, "trigger: exited"),
              StrView_Contains(txt, "fast_finished"),
              StrView_Contains(txt, "other watched sessions:"),
              StrView_Contains(txt, StrView_DupCStr(a, slowSid)),
              elapsed < 10000);

    ToolResult waTo = {};
    StrBuf toErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, SVL("{\"action\":\"wait_any\",\"wait_ms\":60}"),
                  &waTo, &toErr));
    CHECK(waTo.Content.Count == 1);
    CHECK_ALL(StrView_Contains(waTo.Content.Data[0].Text, "status: timeout"),
              StrView_Contains(waTo.Content.Data[0].Text, "trigger: timeout"),
              StrView_Contains(waTo.Content.Data[0].Text,
                               StrView_DupCStr(a, slowSid)));

    PersistentShellManager_KillAll(mgr);
  }

  {
    ToolResult sa = {};
    ToolResult sb = {};
    StrBuf err = StrBuf_Make(a, 128);
    StrView cmdA =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"Write-Output alpha_buffered; "
                  "Start-Sleep -Seconds 20\",\"wait_ms\":0}")
            : SVL("{\"action\":\"start\",\"command\":\"echo alpha_buffered; sleep 20\","
                  "\"wait_ms\":0}");
    StrView cmdB =
        TestUsesPowerShell()
            ? SVL("{\"action\":\"start\",\"command\":\"Start-Sleep -Milliseconds 300; "
                  "Write-Output SERVER_READY; Start-Sleep -Seconds 20\",\"wait_ms\":0}")
            : SVL("{\"action\":\"start\",\"command\":\"sleep 0.3; echo SERVER_READY; "
                  "sleep 20\",\"wait_ms\":0}");
    CHECK(RunTool(tool, a, cmdA, &sa, &err));
    StrView sidA = ExtractSessionId(sa.Content.Data[0].Text);
    CHECK(RunTool(tool, a, cmdB, &sb, &err));
    StrView sidB = ExtractSessionId(sb.Content.Data[0].Text);

    StrBuf waArgs = StrBuf_Make(a, 160);
    StrBuf_AppendCStr(&waArgs, "{\"action\":\"wait_any\",\"session_ids\":[\"");
    StrBuf_Append(&waArgs, sidA);
    StrBuf_AppendCStr(&waArgs, "\",\"");
    StrBuf_Append(&waArgs, sidB);
    StrBuf_AppendCStr(
        &waArgs,
        "\"],\"until\":[\"SERVER_READY\",\"FATAL\"],\"wait_ms\":15000}");
    ToolResult wa = {};
    StrBuf waErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&waArgs), &wa, &waErr));
    CHECK(wa.Content.Count == 1);
    StrView txt = wa.Content.Data[0].Text;
    CHECK_ALL(StrView_Contains(txt, StrView_DupCStr(a, sidB)),
              StrView_Contains(txt, "trigger: matched \"SERVER_READY\""),
              StrView_Contains(txt, "SERVER_READY"),
              StrView_Contains(txt, StrView_DupCStr(a, sidA)));

    StrBuf waOutArgs = StrBuf_Make(a, 128);
    StrBuf_AppendCStr(&waOutArgs,
                      "{\"action\":\"wait_any\",\"session_ids\":[\"");
    StrBuf_Append(&waOutArgs, sidA);
    StrBuf_AppendCStr(&waOutArgs, "\"],\"on_output\":true,\"wait_ms\":5000}");
    ToolResult waOut = {};
    StrBuf waOutErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&waOutArgs), &waOut, &waOutErr));
    CHECK(waOut.Content.Count == 1);
    CHECK_ALL(StrView_Contains(waOut.Content.Data[0].Text, "trigger: output"),
              StrView_Contains(waOut.Content.Data[0].Text, "alpha_buffered"));

    PersistentShellManager_KillAll(mgr);
  }

#if defined(_WIN32)
  {
    ToolResult st = {};
    StrBuf err = StrBuf_Make(a, 128);
    StrView nestedCmd = SVL(
        "{\"action\":\"start\",\"command\":\"powershell.exe -NoProfile "
        "-Command \\\"Write-Output CHILD_UP; Start-Sleep -Seconds 30\\\"\","
        "\"until\":\"CHILD_UP\",\"wait_ms\":10000}");
    CHECK(RunTool(tool, a, nestedCmd, &st, &err));
    StrView sid = ExtractSessionId(st.Content.Data[0].Text);
    CHECK(sid.Length > 0);

    StrBuf killArgs = StrBuf_Make(a, 64);
    StrBuf_AppendCStr(&killArgs, "{\"action\":\"kill\",\"session_id\":\"");
    StrBuf_Append(&killArgs, sid);
    StrBuf_AppendCStr(&killArgs, "\"}");
    u64 t0 = MonotonicMillis();
    ToolResult killed = {};
    StrBuf killErr = StrBuf_Make(a, 128);
    CHECK(RunTool(tool, a, StrBuf_View(&killArgs), &killed, &killErr));
    u64 elapsed = MonotonicMillis() - t0;
    CHECK_ALL(killed.Content.Count == 1,
              StrView_Contains(killed.Content.Data[0].Text, "status: killed"),
              elapsed < 5000);
  }
#endif

  PersistentShellManager_Destroy(mgr);
}

void TestTools() {
  Arena a = ArenaCreate();
  TestToolPermissions(&a);
  TestImageMime();
  TestShell(&a);
  TestShellWorkingDirectory(&a);
  TestPersistentShell(&a);
  TestProcessMetadata(&a);
  TestPersistentShellLargeOutput(&a);
  TestPersistentShellRedactsSecrets(&a);
  TestPersistentShellWaitAndUntil(&a);
  TestSpawnIsolation(&a);
  TestShellOverflow(&a);
  TestExecSandbox(&a);
#if defined(__linux__) && defined(__NR_landlock_create_ruleset)
  TestLinuxSandboxReads(&a);
#endif
#if !defined(_WIN32)
  TestWritableStartupWarning(&a);
#endif
  TestSandboxNetwork(&a);
  TestAskUser(&a);
  ArenaRelease(&a);
}
