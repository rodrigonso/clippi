#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent/harness.h"
#include "app/commands.h"
#include "app/dream.h"
#include "app/extensions.h"
#include "app/freehand_context.h"
#include "app/memory.h"
#include "app/permission_reviewer.h"
#include "app/prompt_context.h"
#include "app/frontend.h"
#include "app/wiki.h"
#include "base/config_file.h"
#include "base/file_io.h"
#include "base/process_file_lock.h"
#include "base/sysinfo.h"
#include "check.h"
#include "json/json.h"
#include "llm/catalog.h"
#include "script_provider.h"
#include "session/jsonl_repository.h"
#include "session/memory_repository.h"
#include "session/metadata.h"
#include "tools/exec.h"
#include "tools/fs.h"
#include "tools/tools.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>

#include "base/win32_utf8.h"
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

bool DenyReads(Arena* arena, StrView path, int* handle) {
#if defined(_WIN32)
  (void)arena;
  wchar_t native[4096];
  return Win32_Path(path, native, 4096) &&
         _wsopen_s(handle, native, _O_RDONLY, _SH_DENYRW, _S_IREAD) == 0;
#else
  *handle = -1;
  return geteuid() != 0 && chmod(StrView_DupCStr(arena, path), 0000) == 0;
#endif
}

void RestoreReads(Arena* arena, StrView path, int handle) {
#if defined(_WIN32)
  (void)arena;
  (void)path;
  _close(handle);
#else
  (void)handle;
  chmod(StrView_DupCStr(arena, path), 0600);
#endif
}

StrView TempRoot(Arena* arena) {
  const char* base = getenv("TEMP");
  if (!base || !*base) base = getenv("TMPDIR");
  if (!base || !*base) base = "/tmp";
  StrBuf name = StrBuf_Make(arena, 64);
  StrBuf_AppendCStr(&name, "clippi-memory-test-");
  StrBuf_AppendU64(&name, NowMillis());
  StrView root = Fs_Join(arena, SV(base), StrBuf_View(&name));
  Fs_MkdirP(arena, root);
  return Fs_RealPath(arena, root);
}

bool Write(Arena* arena, StrView path, StrView content) {
  return Fs_MkdirP(arena, Fs_Parent(path)) &&
         File_WriteAll(arena, path, content) == FileIoResult::Success;
}

StrView Read(Arena* arena, StrView path) {
  StrView content = {};
  File_ReadAll(arena, path, &content);
  return content;
}

u32 CountJournal(Arena* arena, StrView journal, WikiJournalKind kind) {
  Array<WikiJournalEntry> entries = Array_Make<WikiJournalEntry>(arena, 8);
  u64 end = 0;
  WikiJournal_Read(arena, journal, 0, &entries, &end);
  u32 count = 0;
  for (u32 i = 0; i < entries.Count; i++)
    if (entries.Data[i].Kind == kind) count++;
  return count;
}

void TestRepositoryIdentity(Arena* a, StrView root) {
  CHECK_ALL(StrView_EqCStr(Git_CommonDirFromFile(SVL("../..\n")), "../.."),
            StrView_EqCStr(Git_CommonDirFromFile(SVL("  /repo/.git/ \r\n")), "/repo/.git"),
            Git_CommonDirFromFile(SVL("")).Length == 0);

  StrView main = Fs_Join(a, root, SVL("main"));
  StrView gitDir = Fs_Join(a, main, SVL(".git"));
  CHECK(Write(a, Fs_Join(a, gitDir, SVL("HEAD")), SVL("ref: refs/heads/main\n")));
  CHECK(Fs_MkdirP(a, Fs_Join(a, main, SVL("src/deep"))));

  StrView wtAdmin = Fs_Join(a, gitDir, SVL("worktrees/wt"));
  CHECK(Write(a, Fs_Join(a, wtAdmin, SVL("commondir")), SVL("../..\n")));
  CHECK(Write(a, Fs_Join(a, wtAdmin, SVL("HEAD")), SVL("ref: refs/heads/wt\n")));
  StrBuf gitdirLine = StrBuf_Make(a, 256);
  StrBuf_AppendCStr(&gitdirLine, "gitdir: ");
  StrBuf_Append(&gitdirLine, Fs_ToPosix(a, wtAdmin));
  StrBuf_AppendChar(&gitdirLine, '\n');
  StrView wt = Fs_Join(a, root, SVL("wt"));
  CHECK(Write(a, Fs_Join(a, wt, SVL(".git")), StrBuf_View(&gitdirLine)));

  StrView wt2Admin = Fs_Join(a, gitDir, SVL("worktrees/wt2"));
  CHECK(Write(a, Fs_Join(a, wt2Admin, SVL("commondir")), SVL("../..")));
  StrView wt2 = Fs_Join(a, root, SVL("wt2"));
  CHECK(Write(a, Fs_Join(a, wt2, SVL(".git")),
              SVL("gitdir: ../main/.git/worktrees/wt2\n")));

  StrView sub = Fs_Join(a, main, SVL("sub"));
  CHECK(Fs_MkdirP(a, Fs_Join(a, gitDir, SVL("modules/sub"))));
  CHECK(Write(a, Fs_Join(a, sub, SVL(".git")), SVL("gitdir: ../.git/modules/sub\n")));

  StrView plain = Fs_Join(a, root, SVL("plain"));
  CHECK(Fs_MkdirP(a, plain));

  StrView store = Fs_Join(a, root, SVL("store"));
  WikiLocation fromMain = {};
  WikiLocation fromDeep = {};
  WikiLocation fromWt = {};
  WikiLocation fromWt2 = {};
  WikiLocation fromSub = {};
  WikiLocation fromPlain = {};
  CHECK(Wiki_Locate(a, store, main, &fromMain));
  CHECK(Wiki_Locate(a, store, Fs_Join(a, main, SVL("src/deep")), &fromDeep));
  CHECK(Wiki_Locate(a, store, wt, &fromWt));
  CHECK(Wiki_Locate(a, store, wt2, &fromWt2));
  CHECK(Wiki_Locate(a, store, sub, &fromSub));
  CHECK(Wiki_Locate(a, store, plain, &fromPlain));
  CHECK_ALL(Fs_PathEquals(fromMain.Repository, Fs_RealPath(a, main)),
            StrView_Eq(fromMain.Root, fromDeep.Root),
            StrView_Eq(fromMain.Root, fromWt.Root),
            StrView_Eq(fromMain.Root, fromWt2.Root),
            !StrView_Eq(fromMain.Root, fromSub.Root),
            !StrView_Eq(fromMain.Root, fromPlain.Root),
            StrView_Eq(fromMain.Pages, Fs_Join(a, fromMain.Root, SVL("pages"))),
            Fs_PathEquals(fromSub.Repository, Fs_RealPath(a, sub)));
  if (!Sys_GitCommonDir(a, plain).Length)
    CHECK(Fs_PathEquals(fromPlain.Repository, Fs_RealPath(a, plain)));
}

void TestMemoryBlock(Arena* a, StrView root) {
  StrView pages = Fs_Join(a, root, SVL("mem-pages"));
  CHECK(Fs_MkdirP(a, pages));

  StrBuf emptyBlock = StrBuf_Make(a, 512);
  MemoryStats emptyStats = {};
  Wiki_CountPages(a, pages, &emptyStats);
  Wiki_AppendPromptBlock(a, &emptyBlock, pages);
  CHECK_ALL(emptyStats.FileCount == 0, !emptyStats.HasIndex,
            StrView_Contains(StrBuf_View(&emptyBlock), "<memory path=\""),
            StrView_Contains(StrBuf_View(&emptyBlock), "INDEX.md"),
            StrView_Contains(StrBuf_View(&emptyBlock), "</memory>\n"));

  CHECK(Write(a, Fs_Join(a, pages, SVL("INDEX.md")),
              SVL("# Index\n- build.md: use tools/build.ps1\n")));
  CHECK(Write(a, Fs_Join(a, pages, SVL("build.md")), SVL("Always run tools/build.ps1.\n")));
  CHECK(Write(a, Fs_Join(a, pages, SVL("notes.txt")), SVL("ignored")));

  StrBuf block = StrBuf_Make(a, 1024);
  MemoryStats stats = {};
  Wiki_CountPages(a, pages, &stats);
  Wiki_AppendPromptBlock(a, &block, pages);
  StrView text = StrBuf_View(&block);
  CHECK_ALL(stats.FileCount == 2, stats.HasIndex, stats.IndexBytes > 0,
            StrView_Contains(text, "<memory path=\""),
            StrView_Contains(text, "- build.md: use tools/build.ps1"),
            StrView_Contains(text, "</memory>\n"));

  StrBuf huge = StrBuf_Make(a, MEMORY_INDEX_MAX_BYTES + 256);
  for (u32 i = 0; i < MEMORY_INDEX_MAX_BYTES + 100; i++) StrBuf_AppendChar(&huge, 'a');
  CHECK(Write(a, Fs_Join(a, pages, SVL("INDEX.md")), StrBuf_View(&huge)));
  StrBuf truncBlock = StrBuf_Make(a, MEMORY_INDEX_MAX_BYTES + 1024);
  Wiki_AppendPromptBlock(a, &truncBlock, pages);
  CHECK(StrView_Contains(StrBuf_View(&truncBlock), "[INDEX.md truncated at 4 KB]"));
}

void TestPromptBlock(Arena* a, StrView root) {
  StrView store = Fs_Join(a, root, SVL("prompt-store"));
  StrView work = Fs_Join(a, root, SVL("prompt-work"));
  CHECK(Fs_MkdirP(a, work));
  Tool shell = {};
  shell.Name = SVL("shell");
  Tool ask = {};
  ask.Name = SVL("ask_user");
  Tool tools[] = {shell, ask};
  PromptContextOptions options = {};
  options.WorkingDirectory = work;
  options.Tools = tools;
  options.ToolCount = 2;
  options.NoContextFiles = true;
  options.NoSkills = true;
  options.NoPromptTemplates = true;
  options.ProjectTrusted = true;

  PromptContext off = {};
  StrBuf error = StrBuf_Make(a, 128);
  CHECK(PromptContext_Build(&options, &off, &error));
  CHECK_ALL(!StrView_Contains(off.SystemPrompt, "<memory path="), !off.MemoryPages.Length);

  options.MemoryStore = store;
  PromptContext on = {};
  CHECK(PromptContext_Build(&options, &on, &error));
  i32 blockAt = -1;
  StrView needle = SVL("\n\n<memory path=\"");
  for (u32 i = 0; i + needle.Length <= on.SystemPrompt.Length && blockAt < 0; i++)
    if (memcmp(on.SystemPrompt.Data + i, needle.Data, needle.Length) == 0) blockAt = (i32)i;
  CHECK(blockAt > 0);
  if (blockAt > 0) {
    StrView before = {on.SystemPrompt.Data, (u32)blockAt};
    CHECK(off.SystemPrompt.Length > before.Length &&
          memcmp(off.SystemPrompt.Data, before.Data, before.Length) == 0);
  }
  CHECK_ALL(StrView_Contains(on.SystemPrompt, "</memory>\n\nCurrent working directory: ") ||
                StrView_Contains(on.SystemPrompt, "</memory>\nCurrent working directory: "),
            on.MemoryPages.Length > 0);
  PromptContext_Release(&on);

  options.Tools = &ask;
  options.ToolCount = 1;
  PromptContext withoutShell = {};
  CHECK(PromptContext_Build(&options, &withoutShell, &error));
  CHECK(!StrView_Contains(withoutShell.SystemPrompt, "<memory path="));
  PromptContext_Release(&withoutShell);
  PromptContext_Release(&off);
}

void TestMemoryExtension(Arena* a, StrView root) {
  StrView store = Fs_Join(a, root, SVL("ext-store"));
  StrView work = Fs_Join(a, root, SVL("ext-work"));
  CHECK(Fs_MkdirP(a, work));
  MemoryExtension memory = {};
  MemoryExtension_Init(&memory, nullptr, store, true);
  AppExtension extension = MemoryExtension_Make(&memory);
  AppSessionContext session = {};
  session.SessionId = SVL("session-one");
  session.ProjectKey = SVL("ext-work-key");
  session.WorkingDirectory = work;
  session.TranscriptPath = SVL("C:/sessions/session-one.jsonl");
  extension.SessionChanged(&memory, &session);
  CHECK_ALL(Fs_IsDir(memory.Location.Pages), memory.Pages.Length > 0);

  Message prompt = {};
  CHECK(SessionResult_IsOk(extension.Hooks.BeforeRun(&memory, a, &prompt)));
  CHECK(SessionResult_IsOk(extension.Hooks.BeforeRun(&memory, a, &prompt)));
  CHECK(CountJournal(a, memory.Location.Journal, WikiJournalKind::Session) == 1);

  Array<WikiJournalEntry> entries = Array_Make<WikiJournalEntry>(a, 4);
  u64 end = 0;
  WikiJournal_Read(a, memory.Location.Journal, 0, &entries, &end);
  CHECK(entries.Count == 1);
  if (entries.Count == 1)
    CHECK_ALL(StrView_EqCStr(entries.Data[0].SessionId, "session-one"),
              StrView_Eq(entries.Data[0].WorkingDirectory, work),
              StrView_EqCStr(entries.Data[0].TranscriptPath, "C:/sessions/session-one.jsonl"));

  MemoryExtension_SetEnabled(&memory, false);
  memory.JournaledMs = 0;
  CHECK(SessionResult_IsOk(extension.Hooks.BeforeRun(&memory, a, &prompt)));
  CHECK_ALL(!memory.Enabled, CountJournal(a, memory.Location.Journal, WikiJournalKind::Session) == 1);
  extension.Shutdown(&memory);
}

void TestDreamState(Arena* a, StrView root) {
  WikiLocation location = {SVL("R"), SVL("X"), SVL("P"), SVL("J"), SVL("D")};
  CHECK(StrView_EqCStr(
      Dream_ExpandPrompt(a, SVL("pages={{pages}} repo={{repo}}"), &location),
      "pages=P repo=R"));

  StrView path = Fs_Join(a, root, SVL("state/state.json"));
  DreamState missing = {};
  CHECK_ALL(DreamState_Load(a, path, &missing), missing.JournalOffset == 0,
            missing.Sessions.Count == 0);
  DreamState state = {};
  state.JournalOffset = 321;
  state.Sessions = Array_Make<DreamSessionState>(a, 2);
  DreamSessionState session = {SVL("id-1"), SVL("key"), SVL("C:/w"), SVL("C:/s/id-1.jsonl"), 42,
                               1000};
  Array_Push(&state.Sessions, session);
  CHECK(Fs_MkdirP(a, Fs_Parent(path)));
  CHECK(DreamState_Save(a, path, &state));
  DreamState loaded = {};
  CHECK(DreamState_Load(a, path, &loaded));
  CHECK(loaded.Sessions.Count == 1);
  if (loaded.Sessions.Count == 1)
    CHECK_ALL(loaded.JournalOffset == 321, loaded.Sessions.Data[0].Seq == 42,
              loaded.Sessions.Data[0].SeenMs == 1000,
              StrView_EqCStr(loaded.Sessions.Data[0].ProjectKey, "key"),
              StrView_EqCStr(loaded.Sessions.Data[0].TranscriptPath, "C:/s/id-1.jsonl"));
  CHECK(Write(a, path, SVL("not json")));
  CHECK(!DreamState_Load(a, path, &loaded));
}

void TestDreamExecute(Arena* a, StrView root) {
  StrView work = Fs_Join(a, root, SVL("dream-work"));
  CHECK(Fs_MkdirP(a, work));
  WikiLocation location = {};
  CHECK(Wiki_Locate(a, Fs_Join(a, root, SVL("dream-store")), work, &location));

  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository sessions = MemoryRepository_AsRepository(&memory);
  SessionCreateOptions create = {};
  create.ProjectKey = SVL("dream-work-key");
  create.WorkingDirectory = work;
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(sessions.Create(sessions.Ctx, a, &create, &log, &info)));
  ScriptStep sourceSteps[1] = {};
  sourceSteps[0].Text = SVL("Noted: build.bat");
  sourceSteps[0].Stop = StopReason::Stop;
  ScriptProvider sourceScript = {sourceSteps, 1, 0};
  AgentHarnessConfig sourceConfig = {};
  sourceConfig.SystemPrompt = SVL("system");
  sourceConfig.ModelInfo.Id = SVL("script");
  sourceConfig.ModelInfo.Provider = SVL("script");
  sourceConfig.ProviderImpl = ScriptProvider_Make(&sourceScript);
  AgentHarness source = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&source, log, &sourceConfig)));
  CHECK(SessionResult_IsOk(AgentHarness_Run(&source, SVL("Always use build.bat"))));
  CHECK(SessionResult_IsOk(AgentHarness_Close(&source)));
  WikiJournalEntry journaled = {};
  journaled.Kind = WikiJournalKind::Session;
  journaled.TimeMs = NowMillis() - DREAM_RECHECK_MS - 24ull * 60 * 60 * 1000;
  journaled.SessionId = StrView_Dup(a, DurableId_View(&info.SessionId));
  journaled.ProjectKey = create.ProjectKey;
  journaled.WorkingDirectory = work;
  journaled.TranscriptPath = SVL("C:/sessions/dream-src.jsonl");
  CHECK(WikiJournal_Append(a, location.Journal, &journaled));

  ScriptToolCall firstCalls[] = {
      {SVL("shell"), SVL("d1"),
       StrView_Contains(Exec_ShellLabel(), "PowerShell")
           ? SVL("{\"command\":\"Set-Content -NoNewline -Path pages/INDEX.md -Value "
                 "\\\"# Memory`n- Always use build.bat.`n\\\"\"}")
           : SVL("{\"command\":\"printf '%s\\n' '# Memory' '- Always use build.bat.' > pages/INDEX.md\"}")}};
  ScriptStep steps[2] = {};
  steps[0].Tools = firstCalls;
  steps[0].ToolCount = 1;
  steps[1].Text = SVL("Updated INDEX.md.");
  steps[1].Stop = StopReason::Stop;
  ScriptProvider script = {steps, 2, 0};

  DreamRun run = {};
  run.Location = location;
  run.Sources = &sessions;
  run.Sessions = &sessions;
  run.ProviderImpl = ScriptProvider_Make(&script);
  run.ModelInfo.Id = SVL("script");
  run.ModelInfo.Provider = SVL("script");
  run.SystemPrompt = SVL("dream");
  run.NowMs = NowMillis();
  StrView cwd = Sys_CurrentDir(a);
  u64 journalBefore = Read(a, location.Journal).Length;

  DreamResult result = {};
  Dream_Execute(a, &run, &result);
  CHECK_ALL(result.Outcome == DreamOutcome::Dreamed, result.Digests == 1,
            result.PagesChanged == 1, script.Index == 2,
            StrView_EqCStr(result.Message, "Updated INDEX.md."),
            StrView_Eq(Sys_CurrentDir(a), cwd));
  StrView journal = Read(a, location.Journal);
  CHECK_ALL(StrView_Contains(Read(a, Fs_Join(a, location.Pages, SVL("INDEX.md"))),
                             "Always use build.bat."),
            journal.Length > journalBefore,
            CountJournal(a, location.Journal, WikiJournalKind::Dream) == 1,
            CountJournal(a, location.Journal, WikiJournalKind::Session) == 1,
            Fs_Exists(Fs_Join(a, location.DreamDir, SVL("state.json"))));

  bool running = true;
  DreamProgress progress = {};
  CHECK(Dream_ReadProgress(a, &location, &running, &progress));
  CHECK_ALL(!running, progress.Phase == DreamPhase::Finished,
            progress.Outcome == DreamOutcome::Dreamed, progress.StartedMs == run.NowMs,
            progress.Digests == 1, progress.PagesChanged == 1,
            StrView_Eq(progress.SessionId, DurableId_View(&result.SessionId)));
  Array<Message> messages = {};
  CHECK(SessionResult_IsOk(Dream_ReadMessages(a, &sessions, &progress, &messages)));
  CHECK(messages.Count > 2);
  if (messages.Count > 2) {
    const Message& first = messages.Data[0];
    const Message& last = messages.Data[messages.Count - 1];
    CHECK_ALL(first.Kind == Role::User, first.Content.Count > 0,
              last.Kind == Role::Assistant, last.Content.Count > 0);
    if (first.Content.Count && last.Content.Count)
      CHECK_ALL(StrView_Contains(first.Content.Data[0].Text, "C:/sessions/dream-src.jsonl"),
                StrView_EqCStr(last.Content.Data[0].Text, "Updated INDEX.md."));
  }

  DreamResult idle = {};
  Dream_Execute(a, &run, &idle);
  CHECK_ALL(idle.Outcome == DreamOutcome::NothingToDo, script.Index == 2);
  CHECK(Dream_ReadProgress(a, &location, &running, &progress));
  CHECK_ALL(progress.Phase == DreamPhase::Finished,
            progress.Outcome == DreamOutcome::NothingToDo, !progress.SessionId.Length,
            StrView_EqCStr(progress.Message, "Nothing new to dream about."));

  DreamStatus status = {};
  Dream_ReadStatus(a, &location, &status);
  CHECK_ALL(!status.Running, status.HasLastDream, status.Snapshots == 1,
            status.PendingSessions == 0, StrView_EqCStr(status.LastDream.Status, "ok"));

  u32 restored = 99;
  StrView snapshot = {};
#if defined(_WIN32)
  StrView lockPath = Fs_Join(a, location.DreamDir, SVL("lock"));
  ProcessFileLock lock = {};
  CHECK(ProcessFileLock_TryAcquire(a, lockPath, &lock) == ProcessFileLockStatus::Acquired);
  DreamResult busy = {};
  Dream_Execute(a, &run, &busy);
  CHECK_ALL(busy.Outcome == DreamOutcome::Busy,
            Dream_RestoreLatestSnapshot(a, &location, &restored, &snapshot) ==
                DreamRestoreResult::Busy);
  ProcessFileLock_Release(&lock, lockPath);
#endif

  CHECK(Dream_RestoreLatestSnapshot(a, &location, &restored, &snapshot) ==
        DreamRestoreResult::Restored);
  CHECK_ALL(restored == 0, snapshot.Length > 0,
            !Fs_Exists(Fs_Join(a, location.Pages, SVL("INDEX.md"))));

  SessionOpenOptions reopen = {};
  reopen.SessionId = info.SessionId;
  reopen.ProjectKey = create.ProjectKey;
  reopen.Writable = true;
  SessionLog log2 = {};
  SessionInfo info2 = {};
  CHECK(SessionResult_IsOk(sessions.Open(sessions.Ctx, a, &reopen, &log2, &info2)));
  ScriptStep sourceSteps2[1] = {};
  sourceSteps2[0].Text = SVL("Another note.");
  sourceSteps2[0].Stop = StopReason::Stop;
  ScriptProvider sourceScript2 = {sourceSteps2, 1, 0};
  sourceConfig.ProviderImpl = ScriptProvider_Make(&sourceScript2);
  AgentHarness source2 = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&source2, log2, &sourceConfig)));
  CHECK(SessionResult_IsOk(AgentHarness_Run(&source2, SVL("More context"))));
  CHECK(SessionResult_IsOk(AgentHarness_Close(&source2)));

  StrView keep = Fs_Join(a, location.Pages, SVL("keep.md"));
  StrView locked = Fs_Join(a, location.Pages, SVL("locked.md"));
  CHECK(Write(a, keep, SVL("# Keep\n")));
  CHECK(Write(a, locked, SVL("# Locked\n")));
  int handle = -1;
  if (DenyReads(a, locked, &handle)) {
    DreamResult failed = {};
    run.NowMs += 1000;
    Dream_Execute(a, &run, &failed);
    RestoreReads(a, locked, handle);
    Dream_ReadStatus(a, &location, &status);
    CHECK_ALL(failed.Outcome == DreamOutcome::Failed, status.Snapshots == 1);
    CHECK(Dream_RestoreLatestSnapshot(a, &location, &restored, &snapshot) ==
          DreamRestoreResult::Restored);
    CHECK_ALL(restored == 0, !Fs_Exists(keep), !Fs_Exists(locked));
  }
  MemoryRepository_Destroy(&memory);
}

void TestDreamMessagesFromLiveLog(Arena* a, StrView root) {
  StrView data = Fs_Join(a, root, SVL("live-sessions"));
  JsonlRepository writerStore = {};
  JsonlRepository_Init(&writerStore, data);
  SessionRepository writer = JsonlRepository_AsRepository(&writerStore);
  SessionCreateOptions create = {};
  create.ProjectKey = SessionProjectKey(a, root);
  create.WorkingDirectory = root;
  create.Label = SVL("dream");
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(writer.Create(writer.Ctx, a, &create, &log, &info)));
  ScriptStep steps[1] = {};
  steps[0].Text = SVL("Reading the inbox.");
  steps[0].Stop = StopReason::Stop;
  ScriptProvider script = {steps, 1, 0};
  AgentHarnessConfig config = {};
  config.SystemPrompt = SVL("dream");
  config.ModelInfo.Id = SVL("script");
  config.ModelInfo.Provider = SVL("script");
  config.ProviderImpl = ScriptProvider_Make(&script);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  JsonlRepository readerStore = {};
  JsonlRepository_Init(&readerStore, data);
  SessionRepository reader = JsonlRepository_AsRepository(&readerStore);
  DreamProgress progress = {};
  progress.Phase = DreamPhase::Dreaming;
  progress.SessionId = StrView_Dup(a, DurableId_View(&info.SessionId));
  progress.ProjectKey = create.ProjectKey;
  Array<Message> messages = {};
  CHECK(!SessionResult_IsOk(Dream_ReadMessages(a, &reader, &progress, &messages)));
  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("Dream over the inbox."))));
  CHECK(SessionResult_IsOk(Dream_ReadMessages(a, &reader, &progress, &messages)));
  CHECK(messages.Count == 2);
  if (messages.Count == 2)
    CHECK_ALL(messages.Data[0].Kind == Role::User,
              messages.Data[1].Kind == Role::Assistant);
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  JsonlRepository_Destroy(&readerStore);
  JsonlRepository_Destroy(&writerStore);
}

void TestDreamWatchState() {
  const u64 since = 1000;
  DreamProgress earlier = {};
  earlier.StartedMs = since - 1;
  earlier.Phase = DreamPhase::Finished;
  DreamProgress preparing = {};
  preparing.StartedMs = since;
  preparing.Phase = DreamPhase::Preparing;
  DreamProgress dreaming = preparing;
  dreaming.Phase = DreamPhase::Dreaming;
  DreamProgress finished = preparing;
  finished.Phase = DreamPhase::Finished;
  const u64 late = since + DREAM_WATCH_START_TIMEOUT_MS;
  CHECK_ALL(
      Dream_WatchState(true, nullptr, since, since) == DreamWatchState::Starting,
      Dream_WatchState(true, &earlier, since, since) == DreamWatchState::Starting,
      Dream_WatchState(true, &preparing, since, since) == DreamWatchState::Preparing,
      Dream_WatchState(true, &dreaming, since, since) == DreamWatchState::Dreaming,
      Dream_WatchState(true, &finished, since, since) == DreamWatchState::Starting,
      Dream_WatchState(false, &finished, since, since) == DreamWatchState::Finished,
      Dream_WatchState(false, &dreaming, since, since) == DreamWatchState::Stopped,
      Dream_WatchState(false, &earlier, since, late - 1) == DreamWatchState::Starting,
      Dream_WatchState(false, &earlier, since, late) == DreamWatchState::NotStarted,
      Dream_WatchState(false, &earlier, 0, late) == DreamWatchState::Finished);
}

void TestSessionSwitchRefreshesMemoryAfterDream(Arena* a, StrView root) {
  StrView savedCwd = Sys_CurrentDir(a);
  StrView work = Fs_Join(a, root, SVL("thread-repo"));
  StrView store = Fs_Join(a, root, SVL("thread-memory"));
  StrView dataRoot = Fs_Join(a, root, SVL("thread-sessions"));
  StrView agentDir = Fs_Join(a, root, SVL("thread-agent"));
  CHECK(Fs_MkdirP(a, work));
  CHECK(Fs_MkdirP(a, agentDir));
  StrView workReal = Fs_RealPath(a, work);

  JsonlRepository jsonl = {};
  JsonlRepository_Init(&jsonl, dataRoot);
  SessionRepository sessions = JsonlRepository_AsRepository(&jsonl);

  StrView projectKey = SessionProjectKey(a, workReal);
  SessionCreateOptions create = {};
  create.ProjectKey = projectKey;
  create.WorkingDirectory = workReal;
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(sessions.Create(sessions.Ctx, a, &create, &log, &info)));

  Catalog catalog = {};
  Catalog_Init(&catalog, a);
  CHECK(catalog.Providers.Count > 0);
  const ProviderEntry* provider = &catalog.Providers.Data[0];
  Model model = {};
  CHECK(Catalog_ResolveModel(&catalog, a, provider->Id, provider->DefaultModel,
                             &provider, &model));

  ScriptStep firstThreadSteps[1] = {};
  firstThreadSteps[0].Text = SVL("Noted the build command.");
  firstThreadSteps[0].Stop = StopReason::Stop;
  ScriptProvider firstThreadScript = {firstThreadSteps, 1, 0};

  PromptContextOptions promptOptions = {};
  promptOptions.WorkingDirectory = workReal;
  promptOptions.AgentDirectory = agentDir;
  promptOptions.NoContextFiles = true;
  promptOptions.NoSkills = true;
  promptOptions.NoPromptTemplates = true;
  promptOptions.ProjectTrusted = true;
  promptOptions.MemoryStore = store;

  Application app = {};
  app.Mem = a;
  app.ModelCatalog = &catalog;
  app.Sessions = &sessions;
  app.JsonlSessions = &jsonl;
  app.AgentDirectory = agentDir;
  app.SettingsPath = Fs_Join(a, agentDir, SVL("settings.json"));
  app.TrustOverride = ProjectTrustOverride::Trusted;
  Workspace* project = Workspace_Create(projectKey, workReal, store, true, false, app.TrustOverride);
  volatile i32 interrupt = 0;
  Frontend rt = {};
  Frontend_Init(&rt, &app, &interrupt);
  AppSessionOptions options = {};
  options.ProviderInfo = provider;
  options.ModelInfo = model;
  options.Prompt = promptOptions;
  CHECK(SessionResult_IsOk(Frontend_OpenSession(&rt, project, log, info.SessionId, &options)));
  AgentHarness& harness = *rt.Session->Harness;
  harness.Config.ProviderImpl = ScriptProvider_Make(&firstThreadScript);
  harness.Config.ResolveAuth = nullptr;
  StrView firstContextPath = Fs_ToPosix(a, rt.Session->FreehandContext->ContextPath);
  CHECK_ALL(firstContextPath.Length > 0,
            rt.Session->Prompt->MemoryPageCount == 0,
            rt.Session->PromptOptions.ContextPath.Length == 0,
            StrView_Contains(harness.Config.SystemPrompt, "(currently empty)"),
            StrView_Contains(harness.Config.SystemPrompt, StrView_DupCStr(a, firstContextPath)));

  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("Remember to use tools/build.ps1"))));

  ScriptToolCall dreamCalls[] = {
      {SVL("shell"), SVL("d1"),
       StrView_Contains(Exec_ShellLabel(), "PowerShell")
           ? SVL("{\"command\":\"Set-Content -NoNewline -Path pages/INDEX.md -Value "
                 "\\\"# Project Memory`n- build.md: build commands`n\\\"; "
                 "Set-Content -NoNewline -Path pages/build.md -Value "
                 "\\\"Use tools/build.ps1.`n\\\"\"}")
           : SVL("{\"command\":\"printf '%s\\n' '# Project Memory' '- build.md: build commands' > pages/INDEX.md && "
                 "printf '%s\\n' 'Use tools/build.ps1.' > pages/build.md\"}")}};
  ScriptStep dreamSteps[2] = {};
  dreamSteps[0].Tools = dreamCalls;
  dreamSteps[0].ToolCount = 1;
  dreamSteps[1].Text = SVL("Wrote INDEX.md and build.md.");
  dreamSteps[1].Stop = StopReason::Stop;
  ScriptProvider dreamScript = {dreamSteps, 2, 0};

  WikiLocation location = {};
  CHECK(Wiki_Locate(a, store, workReal, &location));
  DreamRun dreamRun = {};
  dreamRun.Location = location;
  dreamRun.Sources = &sessions;
  dreamRun.Sessions = &sessions;
  dreamRun.ProviderImpl = ScriptProvider_Make(&dreamScript);
  dreamRun.ModelInfo = model;
  dreamRun.SystemPrompt = SVL("dream");
  dreamRun.NowMs = NowMillis();

  DreamResult dreamResult = {};
  Dream_Execute(a, &dreamRun, &dreamResult);
  CHECK_ALL(dreamResult.Outcome == DreamOutcome::Dreamed,
            dreamResult.PagesChanged == 2,
            Fs_Exists(Fs_Join(a, location.Pages, SVL("INDEX.md"))),
            Fs_Exists(Fs_Join(a, location.Pages, SVL("build.md"))));

  AppCommandUx ux = {};
  CHECK(Frontend_ResetSession(&rt, &ux));
  StrView secondContextPath = Fs_ToPosix(a, rt.Session->FreehandContext->ContextPath);
  PromptContext& prompt = *rt.Session->Prompt;
  AgentHarness& next = *rt.Session->Harness;
  CHECK_ALL(secondContextPath.Length > 0,
            !StrView_Eq(firstContextPath, secondContextPath),
            rt.Session->PromptOptions.ContextPath.Length == 0,
            prompt.MemoryPageCount == 2,
            !StrView_Contains(next.Config.SystemPrompt, "(currently empty)"),
            StrView_Contains(next.Config.SystemPrompt, "- build.md: build commands"),
            StrView_Contains(next.Config.SystemPrompt, StrView_DupCStr(a, secondContextPath)),
            !StrView_Contains(next.Config.SystemPrompt, StrView_DupCStr(a, firstContextPath)));

  PromptContextOptions restartedOptions = rt.Session->PromptOptions;
  restartedOptions.ContextPath = rt.Session->FreehandContext->ContextPath;
  PromptContext restarted = {};
  StrBuf restartedError = StrBuf_Make(a, 160);
  CHECK(PromptContext_Build(&restartedOptions, &restarted, &restartedError));
  CHECK_ALL(StrView_Eq(prompt.MemoryBlock, restarted.MemoryBlock),
            StrView_Eq(prompt.SystemPrompt, restarted.SystemPrompt));
  PromptContext_Release(&restarted);

  AppCommandHandlers handlers = Frontend_CommandHandlers(&rt);
  Frontend_DispatchCommand(&rt, SVL("/reload"), &handlers, &ux);
  CHECK_ALL(rt.Session->PromptOptions.ContextPath.Length == 0,
            StrView_Contains(next.Config.SystemPrompt, "- build.md: build commands"),
            StrView_Contains(next.Config.SystemPrompt, StrView_DupCStr(a, secondContextPath)));

  Frontend_DispatchCommand(&rt, SVL("/memory off"), &handlers, &ux);
  CHECK_ALL(rt.Session->Shell.WritableRootCount == 1,
            StrView_Eq(rt.Session->Shell.WritableRoots[0], workReal));
  Frontend_DispatchCommand(&rt, SVL("/memory on"), &handlers, &ux);
  CHECK_ALL(rt.Session->Shell.WritableRootCount == 2,
            StrView_Eq(rt.Session->Shell.WritableRoots[1], rt.Session->Memory->Pages));
  Frontend_Release(&rt);
  JsonlRepository_Destroy(&jsonl);
  CHECK(StrView_Eq(savedCwd, Sys_CurrentDir(a)));
}

}

void TestMemory() {
  Arena arena = ArenaCreate((usize)256 << 20);
  StrView root = TempRoot(&arena);
  TestRepositoryIdentity(&arena, root);
  TestMemoryBlock(&arena, root);
  TestPromptBlock(&arena, root);
  TestMemoryExtension(&arena, root);
  TestDreamState(&arena, root);
  TestDreamExecute(&arena, root);
  TestDreamMessagesFromLiveLog(&arena, root);
  TestDreamWatchState();
  TestSessionSwitchRefreshesMemoryAfterDream(&arena, root);
  CHECK(Fs_RemoveTree(&arena, root));
  CHECK(!Fs_Exists(root));
  ArenaRelease(&arena);
}
