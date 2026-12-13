#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent/harness.h"
#include "app/atif.h"
#include "app/auth_flow.h"
#include "app/cli.h"
#include "app/command.h"
#include "app/commands.h"
#include "app/config_paths.h"
#include "app/dream.h"
#include "app/event_pump.h"
#include "app/freehand_context.h"
#include "app/hook_extension.h"
#include "app/memory.h"
#include "app/permission_reviewer.h"
#include "app/plain_select.h"
#include "app/project_trust.h"
#include "app/prompt_context.h"
#include "app/runtime.h"
#include "app/session_switch.h"
#include "app/settings.h"
#include "app/tui_bridge.h"
#include "app/update.h"
#include "auth/resolve.h"
#include "auth/store.h"
#include "base/arena.h"
#include "base/str.h"
#include "base/sysinfo.h"
#include "base/thread.h"

#include "net/http.h"
#include "term/term.h"
#include "tui/tui.h"
#include "term/sanitize.h"
#include "tools/tools.h"
#include "tools/tool_select.h"
#include "tools/fs.h"
#include "session/jsonl_repository.h"
#include "session/memory_repository.h"

#if defined(_WIN32)
#include <windows.h>
static void EnableTerminal() {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD m = 0;
  if (GetConsoleMode(h, &m)) SetConsoleMode(h, m | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
  SetConsoleOutputCP(CP_UTF8);
}
#else
static void EnableTerminal() {}
#endif

static void OnSigint(int) {
  Atomic_StoreI32(&g_abort, 1);
  if (g_activeHarness) Atomic_StoreI32(&g_activeHarness->AbortFlag, 1);
}

struct HarnessEventPump;
struct ArenaGuard {
  Arena* Mem;
  ~ArenaGuard() { ArenaRelease(Mem); }
};
struct HttpGuard {
  ~HttpGuard() { Http_GlobalShutdown(); }
};
struct SessionRepositoryGuard {
  SessionRepository* Repo;
  ~SessionRepositoryGuard() {
    if (Repo && Repo->Close) Repo->Close(Repo->Ctx);
  }
};
struct PromptContextLifetime {
  PromptContext* Context;
  ~PromptContextLifetime() { PromptContext_Release(Context); }
};
struct AgentHarnessGuard {
  AgentHarness* Harness;
  ~AgentHarnessGuard() { AgentHarness_Close(Harness); }
};
struct AppExtensionsGuard {
  AppExtensions* Extensions;
  ~AppExtensionsGuard() { AppExtensions_Shutdown(Extensions); }
};
struct PersistentShellManagerGuard {
  PersistentShellManager* Manager;
  ~PersistentShellManagerGuard() { PersistentShellManager_Destroy(Manager); }
};
struct UpdateCheckGuard {
  UpdateCheck* Check;
  ~UpdateCheckGuard() { UpdateCheck_Stop(Check); }
};

static bool ResolveModelAndProfile(Arena* arena, const Catalog* catalog,
                                   const ProviderEntry* provider,
                                   StrView modelId,
                                   ModelRequestProfile basePreference,
                                   bool hasEffortOverride,
                                   ModelEffort effortOverride,
                                   bool warnUnsupported, Model* outModel,
                                   ModelRequestProfile* outPreference,
                                   ModelRequestProfile* outProfile) {
  Model model = {};
  const ProviderEntry* resolvedProv = provider;
  if (!Catalog_ResolveModel(catalog, arena,
                            provider ? provider->Id : StrView{}, modelId,
                            &resolvedProv, &model)) {
    fprintf(stderr, "error: could not resolve model '%.*s'\n",
            (int)modelId.Length, modelId.Data);
    return false;
  }
  if (hasEffortOverride) basePreference.Effort = ModelEffort::None;
  bool unsupported = false;
  ModelRequestProfile preference = Model_NormalizeRequestPreference(
      &model, basePreference, warnUnsupported ? &unsupported : nullptr);
  ModelRequestProfile profile = Model_ResolveRequestProfile(&model, preference);
  if (unsupported) {
    fprintf(stderr,
            "warning: saved effort/context preferences are unsupported by model "
            "'%.*s'; using model defaults where needed\n",
            (int)model.Id.Length, model.Id.Data);
  }
  if (hasEffortOverride) {
    StrBuf effortError = StrBuf_Make(arena, 128);
    if (!ApplyEffortOverride(&model, &preference, &profile, effortOverride,
                             &effortError)) {
      fprintf(stderr, "error: %.*s\n", (int)effortError.Length,
              effortError.Data);
      return false;
    }
  }
  *outModel = model;
  *outPreference = preference;
  *outProfile = profile;
  return true;
}

static void MaybeReportMem() {
  if (getenv("CLIPPI_PRINT_MEM")) {
    u64 b = PeakRssBytes();
    fprintf(stderr, "[peak RSS: %llu KB]\n", (unsigned long long)(b / 1024));
  }
}

static UpdateCheck g_updateCheck;

static void StartUpdateCheck(InteractiveRuntime* rt, const AppCommandUx* ux) {
  UpdateCheck_Start(&g_updateCheck, rt->Mem);
  if (g_updateCheck.Notice.Length) EmitCommandNotice(ux, g_updateCheck.Notice);
}

static void PrintHelp() {
  printf(
      "Clippi - a tiny memory-efficient coding agent\n\n"
      "Usage: clippi [options]\n"
      "       clippi upgrade [--version X.Y.Z]\n"
      "                    Install the newest (or given) release over this copy\n\n"
      "  --provider <id>   Override the configured provider for this run only\n"
      "  -m <model>        Override the configured model for this run only\n"
      "  --effort <none|low|medium|high|xhigh|max|ultra>\n"
      "                    Override reasoning effort for this run only\n"
      "  --permission-mode <ask|auto|yolo>\n"
      "                    Override tool permissions for this run only\n"
      "  -p <prompt>       Run a single prompt and exit (print mode; '-' reads\n"
      "                    stdin, '@path' reads a file)\n"
      "  --mode <text|json>\n"
      "                    Print-mode output: human text (default) or an\n"
      "                    NDJSON event stream on stdout. Requires -p\n"
      "  -c, --continue    Continue the most recent session for this project\n"
      "  -r, --resume ID   Resume an exact session ID from any project\n"
      "  --no-session      Keep the session in memory; write no session files\n"
      "  --system-prompt VALUE\n"
      "                    Replace the built-in prompt with text or file content\n"
      "  --append-system-prompt VALUE\n"
      "                    Append text or file content (repeatable)\n"
      "  -nc, --no-context-files\n"
      "                    Do not load AGENTS.md or CLAUDE.md files\n"
      "  --skill PATH      Load a skill file or directory (repeatable)\n"
      "  --no-skills       Do not load skills from the standard directories\n"
      "  --prompt-template PATH\n"
      "                    Load a prompt template file or directory (repeatable)\n"
      "  --no-prompt-templates\n"
      "                    Do not load prompt templates from the standard directories\n"
      "  -t, --tools LIST  Comma-separated allowlist of tools to enable\n"
      "  -xt, --exclude-tools LIST\n"
      "                    Comma-separated list of tools to disable\n"
      "  -nt, --no-tools   Disable every tool (read-only conversation)\n"
      "  --max-turns N     Model turns to run before asking to continue (0: unlimited)\n"
      "  -a, --approve     Trust project prompt resources for this run\n"
      "  -na, --no-approve Do not trust project prompt resources for this run\n"
      "  --no-memory       Turn the memory wiki off for this run (also\n"
      "                    CLIPPI_NO_MEMORY=1)\n"
      "  --trajectory PATH Write an ATIF v1.6 trajectory JSON file as the run progresses\n"
      "  --dream           Consolidate this repository's memory wiki and exit\n"
      "  --logout PROV     Remove stored credentials for a provider\n"
      "  --version         Print the version and exit\n"
      "  --help            Show this help\n\n"
      "Auth: run `/auth` inside the TUI to sign in, or set an API key env var\n"
      "(e.g. OPENROUTER_API_KEY, OPENAI_API_KEY, ANTHROPIC_API_KEY, GEMINI_API_KEY).\n"
      "Interactive commands: /session, /name, /sessions, /resume, /tree,\n"
      "/checkout, /fork, /trust, /reload, /memory, /dream, /debug,\n"
      "/auth, /model, /permissions, /skill:<name>, /clear, /exit.\n");
}

static void RunPlainRepl(InteractiveRuntime* rt) {
  EnableTerminal();
  rt->TuiView = nullptr;
  HarnessEventPump pump = {};
  HarnessEventSink sink = {nullptr, ReplSink};
  SessionResult watching =
      StartHarnessEventPump(rt->Harness, sink, nullptr, &pump, rt->Extensions);
  if (!SessionResult_IsOk(watching)) {
    ReportHarnessResult(watching);
    return;
  }
  rt->EventPump = &pump;
  rt->EventSink = sink;
  printf("Clippi (%.*s / %.*s). Ctrl+C interrupts a turn, /exit quits.\n",
           (int)rt->ProviderInfo->Name.Length, rt->ProviderInfo->Name.Data,
           (int)rt->CurrentModel.Id.Length, rt->CurrentModel.Id.Data);

  char line[8192];
  AppCommandUx commandUx = {nullptr, PlainCommandNotice, PlainCommandError};
  EmitCommandNotice(
      &commandUx,
      PromptContextReport(rt->Mem, rt->Prompt, rt->HasProjectResources,
                          rt->ProjectTrusted, SVL("Prompt context loaded.")));
  EmitPromptDiagnostics(rt->Prompt, &commandUx);
  StartUpdateCheck(rt, &commandUx);
  RuntimeCheckAuth(rt, &commandUx, false);
  AppCommandHandlers handlers = RuntimeCommandHandlers(rt);
  for (;;) {
    Memory_Zero(line, sizeof(line));
    fputs("\n\x1b[1m\xe2\x80\xba \x1b[0m", stdout);
    fflush(stdout);
    PlainLineResult read = Plain_ReadLine(line, (u32)sizeof(line));
    if (read == PlainLineResult::End) break;
    if (read == PlainLineResult::TooLong) {
      EmitCommandError(&commandUx, SVL("Input is too long; nothing was submitted."));
      continue;
    }
    if (read == PlainLineResult::Failed) {
      EmitCommandError(&commandUx, SVL("Input could not be read; nothing was submitted."));
      break;
    }
    size_t L = strlen(line);
    while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
    if (L == 0) continue;
    AppCommandDispatchResult command =
        RuntimeDispatchCommand(rt, SV(line), &handlers, &commandUx);
    if (command.Handled) {
      if (command.Action == AppLoopAction::Exit) break;
      if (command.Action == AppLoopAction::ResetSession) RuntimeResetSession(rt, &commandUx);
      if (!rt->PendingPrompt.Length) continue;
      StrView expanded = rt->PendingPrompt;
      Atomic_StoreI32(&g_abort, 0);
      if (!RuntimeCheckAuth(rt, &commandUx, true)) continue;
      if (Atomic_LoadI32(&g_abort)) continue;
      ReportHarnessResult(RunHarnessPrompt(rt->Harness, expanded));
      continue;
    }
    Atomic_StoreI32(&g_abort, 0);
    if (!RuntimeCheckAuth(rt, &commandUx, true)) continue;
    if (Atomic_LoadI32(&g_abort)) continue;
   SessionResult run = RunHarnessPrompt(rt->Harness, SV(line));
    ReportHarnessResult(run);
  }
  Memory_Zero(line, sizeof(line));
  StopHarnessEventPump(&pump);
  rt->EventPump = nullptr;
}

static void MaybeCompactTuiSession(InteractiveRuntime* rt, Tui* tui) {
  if (!Tui_SessionMemoryWantsCompaction(tui)) return;
  Arena snapshotMem = ArenaCreate();
  AgentTranscriptSnapshot snapshot = {};
  const u32 kMaxRebuiltMessages = 400;
  SessionResult taken = AgentHarness_SnapshotTranscript(
      &snapshotMem, rt->Harness, kMaxRebuiltMessages, &snapshot);
  if (SessionResult_IsOk(taken)) {
    Tui_CompactSessionMemory(tui, snapshot.Transcript.Data,
                            snapshot.Transcript.Count);
  }
  ArenaRelease(&snapshotMem);
}

static void RunColdCacheWork(InteractiveRuntime* rt, const AppCommandUx* ux) {
  if (!rt->Memory || !rt->MemoryEnabled) return;
  Arena scratch = ArenaCreate((usize)1 << 20);
  if (Dream_SpawnBackground(&scratch, rt->WorkingDirectory))
    EmitCommandNotice(ux, SVL("Dreaming in the background; /dream watch follows it."));
  else
    EmitCommandError(ux, SVL("Idle dreaming could not be started."));
  ArenaRelease(&scratch);
}

struct TuiTurnWorker {
  Thread Worker;
  AgentHarness* Harness;
  Tui* TuiView;
  Arena PromptMem;
  StrView Prompt;
  SessionResult Result;
  u64 StartGeneration;
  u64 PumpEndGeneration;
  bool Active;
  volatile i32 Finished;
};

struct TuiReplLoop {
  InteractiveRuntime* Rt;
  Tui* TuiView;
  AppCommandHandlers Handlers;
  AppCommandUx Ux;
  TuiTurnWorker Turn;
  Arena PendingMem;
  Array<StrView> Pending;
  u32 PendingHead;
  u64 ColdDeadline;
  u64 ColdGeneration;
  bool ShouldExit;
};

static void RunTuiTurnWorker(void* user) {
  TuiTurnWorker* turn = (TuiTurnWorker*)user;
  turn->Result = RunHarnessPrompt(turn->Harness, turn->Prompt);
  Atomic_StoreI32(&turn->Finished, 1);
  Tui_NotifyTurnFinished(turn->TuiView);
}

static void EmitQueuedCommandNotice(Tui* tui, StrView line) {
  StrView prefix = SVL("Queued for after this turn: ");
  char stack[256];
  usize total = (usize)prefix.Length + line.Length;
  if (total <= sizeof(stack)) {
    memcpy(stack, prefix.Data, prefix.Length);
    if (line.Length) memcpy(stack + prefix.Length, line.Data, line.Length);
    Tui_CommandNotice(tui, StrView{stack, (u32)total});
    return;
  }
  Arena scratch = ArenaCreate(total + 64);
  StrBuf notice = StrBuf_Make(&scratch, (u32)total + 1);
  StrBuf_Append(&notice, prefix);
  StrBuf_Append(&notice, line);
  Tui_CommandNotice(tui, StrBuf_View(&notice));
  ArenaRelease(&scratch);
}

static void ResetPendingCommands(TuiReplLoop* loop) {
  loop->PendingHead = 0;
  ArenaReset(&loop->PendingMem);
  ArenaTrim(&loop->PendingMem, 0);
  loop->Pending = Array_Make<StrView>(&loop->PendingMem, 8);
}

static void FinalizeTuiTurn(TuiReplLoop* loop, SessionResult run) {
  if (AgentHarness_RunGeneration(loop->Rt->Harness) > loop->Turn.StartGeneration) {
    HarnessEventPump_WaitTurnEnd(loop->Rt->EventPump,
                                 loop->Turn.PumpEndGeneration + 1);
  } else {
    Tui_TurnEnded(loop->TuiView, TuiTurnOutcome::Failed, run.Message);
  }
  u32 idleMinutes = RuntimeCacheIdleMinutes(loop->Rt);
  loop->ColdDeadline =
      idleMinutes ? MonotonicMillis() + (u64)idleMinutes * 60000 : 0;
  loop->ColdGeneration = loop->Rt->SessionGeneration;
}

static void FinishTuiTurn(TuiReplLoop* loop) {
  if (!loop->Turn.Active) return;
  Thread_Join(&loop->Turn.Worker);
  loop->Turn.Active = false;
  Atomic_StoreI32(&loop->Turn.Finished, 0);
  FinalizeTuiTurn(loop, loop->Turn.Result);
}

static bool StartTuiTurn(TuiReplLoop* loop, StrView prompt) {
  Tui_BeginOperation(loop->TuiView, SVL("Resolving credentials"));
  bool authenticated = RuntimeCheckAuth(loop->Rt, &loop->Ux, true);
  bool cancelled = Tui_EndOperation(loop->TuiView);
  if (!authenticated || cancelled) return false;
  Arena summaryMem = ArenaCreate(1024);
  AgentHarnessSummary summary = {};
  SessionResult summarized =
      AgentHarness_Summarize(&summaryMem, loop->Rt->Harness, &summary);
  ArenaRelease(&summaryMem);
  if (!SessionResult_IsOk(summarized)) {
    Tui_CommandError(loop->TuiView, summarized.Message);
    return false;
  }
  if (summary.Faulted) {
    Tui_CommandError(loop->TuiView, SVL("agent harness is faulted"));
    return false;
  }
  Atomic_StoreI32(Tui_Abort(loop->TuiView), 0);
  if (!Tui_AcceptPrompt(loop->TuiView, prompt)) return false;

  ArenaReset(&loop->Turn.PromptMem);
  ArenaTrim(&loop->Turn.PromptMem, 0);
  loop->Turn.Harness = loop->Rt->Harness;
  loop->Turn.TuiView = loop->TuiView;
  loop->Turn.Prompt = StrView_Dup(&loop->Turn.PromptMem, prompt);
  loop->Turn.Result = {};
  loop->Turn.StartGeneration = AgentHarness_RunGeneration(loop->Rt->Harness);
  loop->Turn.PumpEndGeneration =
      HarnessEventPump_CompletedTurns(loop->Rt->EventPump);
  Atomic_StoreI32(&loop->Turn.Finished, 0);
  if (!Thread_Start(&loop->Turn.Worker, RunTuiTurnWorker, &loop->Turn)) {
    SessionResult run = RunHarnessPrompt(loop->Rt->Harness, loop->Turn.Prompt);
    FinalizeTuiTurn(loop, run);
    return false;
  }
  loop->Turn.Active = true;
  return true;
}

static void ExecuteIdleTuiCommand(TuiReplLoop* loop, StrView line) {
  AppCommandDispatchResult command =
      RuntimeDispatchCommand(loop->Rt, line, &loop->Handlers, &loop->Ux);
  if (command.Action == AppLoopAction::Exit) {
    loop->ShouldExit = true;
    return;
  }
  if (command.Action == AppLoopAction::ResetSession)
    RuntimeResetSession(loop->Rt, &loop->Ux);
  if (loop->Rt->PendingPrompt.Length)
    StartTuiTurn(loop, loop->Rt->PendingPrompt);
}

static void DrainPendingTuiCommands(TuiReplLoop* loop) {
  while (!loop->Turn.Active && !loop->ShouldExit &&
         loop->PendingHead < loop->Pending.Count) {
    StrView line = loop->Pending.Data[loop->PendingHead++];
    ExecuteIdleTuiCommand(loop, line);
  }
  if (loop->PendingHead >= loop->Pending.Count) ResetPendingCommands(loop);
}

static void HandleMidTurnCommand(TuiReplLoop* loop, StrView line) {
  AppCommand parsed = AppCommand_Parse(line);
  switch (RuntimeCommandConcurrency(loop->Rt, &parsed)) {
    case AppCommandConcurrency::Immediate:
      RuntimeDispatchCommand(loop->Rt, line, &loop->Handlers, &loop->Ux);
      break;
    case AppCommandConcurrency::QueueAfterTurn:
      Array_Push(&loop->Pending, StrView_Dup(&loop->PendingMem, line));
      EmitQueuedCommandNotice(loop->TuiView, line);
      break;
    case AppCommandConcurrency::CancelThenRun:
      ResetPendingCommands(loop);
      AgentHarness_RequestCancel(loop->Rt->Harness);
      Array_Push(&loop->Pending, StrView_Dup(&loop->PendingMem, line));
      break;
    case AppCommandConcurrency::Stop:
      AgentHarness_RequestCancel(loop->Rt->Harness);
      loop->ShouldExit = true;
      break;
    case AppCommandConcurrency::IdleOnly:
      Tui_NoticeCommandBusy(loop->TuiView, parsed.Name);
      break;
  }
}

static void HandlePromptSubmission(TuiReplLoop* loop, StrView text) {
  while (loop->Turn.Active) {
    if (Atomic_LoadI32(&loop->Turn.Finished)) {
      FinishTuiTurn(loop);
      DrainPendingTuiCommands(loop);
      if (loop->ShouldExit) return;
      continue;
    }
    SessionResult steered = AgentHarness_QueueSteeringIfRunning(
        loop->Rt->Harness, text, loop->Turn.StartGeneration);
    if (SessionResult_IsOk(steered)) {
      Tui_AcceptSteer(loop->TuiView, text);
      return;
    }
    if (steered.Status == SessionStatus::InvalidState) {
      FinishTuiTurn(loop);
      DrainPendingTuiCommands(loop);
      if (loop->ShouldExit) return;
      continue;
    }
    Tui_CommandError(loop->TuiView, steered.Message);
    return;
  }
  StartTuiTurn(loop, text);
}

static void RunTuiRepl(InteractiveRuntime* rt) {
  TuiOpts opts;
  opts.ModelName = rt->CurrentModel.Id;
  opts.Version = SVL(CLIPPI_VERSION);
  opts.Profile = rt->Harness->Config.Stream.Profile;
  opts.Permission = TuiBridge_ToTuiPermissionMode(rt->PermissionMode);
  opts.YoloAcknowledged = rt->YoloAcknowledged;
  opts.Color = (getenv("NO_COLOR") == nullptr);
  opts.TrueColor = opts.Color && Term_SupportsTrueColor();
  opts.Theme = rt->Theme;
  u32 catalogCount = 0;
  opts.Commands = RuntimeCommandCatalog(rt, rt->Mem, &catalogCount);
  opts.CommandCount = catalogCount;
  const AgentHarnessConfig& harnessTools = rt->Harness->Config;
  Arena labelScratch = ArenaCreate();
  Array<ToolLabel> toolLabels = Array_Make<ToolLabel>(&labelScratch, harnessTools.ToolCount + 1);
  for (u32 i = 0; i < harnessTools.ToolCount; i++)
    Array_Push(&toolLabels,
               ToolLabel{harnessTools.Tools[i].Name, harnessTools.Tools[i].Label});
  opts.ToolLabels = toolLabels.Data;
  opts.ToolLabelCount = toolLabels.Count;

  Tui tui;
  bool started = Tui_Start(&tui, rt->Mem, opts);
  ArenaRelease(&labelScratch);
  if (!started) {
    Http_GlobalInit();
    RunPlainRepl(rt);
    return;
  }
  rt->TuiView = &tui;
  tui.Agent = TuiBridge_AgentHooks(rt->Harness);

  HarnessEventPump pump = {};
  HarnessEventSink sink = {&tui, TuiBridge_HarnessEvent};
  SessionResult watching =
      StartHarnessEventPump(rt->Harness, sink, &tui, &pump, rt->Extensions);
  if (!SessionResult_IsOk(watching)) {
    ReportHarnessResult(watching);
    Tui_Stop(&tui);
    rt->TuiView = nullptr;
    return;
  }
  rt->EventPump = &pump;
  rt->EventSink = sink;

  Http_GlobalInit();
  Tui_LoadStartupContext(&tui);
  RuntimeSyncSessionTitle(rt);

  AppCommandUx commandUx = {&tui, TuiCommandNotice, TuiCommandError};
  EmitCommandNotice(
      &commandUx,
      PromptContextReport(rt->Mem, rt->Prompt, rt->HasProjectResources,
                          rt->ProjectTrusted, SVL("Prompt context loaded.")));
  EmitPromptDiagnostics(rt->Prompt, &commandUx);
  StartUpdateCheck(rt, &commandUx);
  TuiReplLoop loop = {};
  loop.Rt = rt;
  loop.TuiView = &tui;
  loop.Handlers = RuntimeCommandHandlers(rt);
  loop.Ux = commandUx;
  loop.Turn.PromptMem = ArenaCreate((usize)16 << 20);
  loop.PendingMem = ArenaCreate((usize)16 << 20);
  loop.Pending = Array_Make<StrView>(&loop.PendingMem, 8);
  while (!loop.ShouldExit) {
    if (!loop.Turn.Active) MaybeCompactTuiSession(rt, &tui);
    TuiSubmission submission = {};
    TuiWaitResult waited = Tui_WaitForSubmitUntil(
        &tui, &submission, loop.Turn.Active ? 0 : loop.ColdDeadline);
    if (waited == TuiWaitResult::Stopped) break;
    if (waited == TuiWaitResult::Deadline) {
      loop.ColdDeadline = 0;
      if (loop.ColdGeneration == rt->SessionGeneration)
        RunColdCacheWork(rt, &loop.Ux);
      continue;
    }
    switch (submission.Kind) {
      case TuiSubmissionKind::TurnFinished:
        if (loop.Turn.Active && Atomic_LoadI32(&loop.Turn.Finished)) {
          FinishTuiTurn(&loop);
          DrainPendingTuiCommands(&loop);
        }
        break;
      case TuiSubmissionKind::CyclePermission: {
        AgentPermissionMode mode = AgentHarness_CyclePermissionMode(rt->Harness);
        if (!RuntimeCommitPermissionMode(rt, mode))
          EmitCommandError(
              &loop.Ux,
              SVL("Permission mode changed, but settings could not be saved."));
        break;
      }
      case TuiSubmissionKind::PermissionAcknowledged:
        rt->YoloAcknowledged = true;
        if (!RuntimePersistSettings(rt))
          EmitCommandError(&loop.Ux,
                           SVL("Yolo acknowledgement could not be saved."));
        break;
      case TuiSubmissionKind::Command:
        if (loop.Turn.Active)
          HandleMidTurnCommand(&loop, submission.Text);
        else
          ExecuteIdleTuiCommand(&loop, submission.Text);
        break;
      case TuiSubmissionKind::Prompt:
        HandlePromptSubmission(&loop, submission.Text);
        break;
    }
  }
  if (loop.Turn.Active) {
    AgentHarness_RequestCancel(rt->Harness);
    Thread_Join(&loop.Turn.Worker);
    loop.Turn.Active = false;
  }
  ArenaRelease(&loop.PendingMem);
  ArenaRelease(&loop.Turn.PromptMem);
  StopHarnessEventPump(&pump);
  rt->EventPump = nullptr;
  Tui_Stop(&tui);
  rt->TuiView = nullptr;
}

int main(int argc, char** argv) {
  Arena arena = ArenaCreate((usize)2 << 30);
  ArenaGuard arenaGuard = {&arena};
  HttpGuard httpGuard;

  CliOptions cli = {};
  StrBuf cliError = StrBuf_Make(&arena, 256);
  CliParseStatus parsed = Cli_ParseArgs(&arena, argc, argv, &cli, &cliError);
  if (parsed == CliParseStatus::Help) {
    PrintHelp();
    return 0;
  }
  if (parsed == CliParseStatus::Version) {
    printf("clippi %s\n", CLIPPI_VERSION);
    return 0;
  }
  if (parsed == CliParseStatus::Upgrade) {
    return RunUpgrade(&arena, cli.UpgradeVersion);
  }
  if (parsed != CliParseStatus::Ok) {
    fprintf(stderr, "%.*s\n", (int)cliError.Length, cliError.Data);
    return 1;
  }

  StrView resolvedPrompt = {};
  if (cli.OnePrompt) {
    StrBuf promptInputError = StrBuf_Make(&arena, 160);
    if (!ResolvePromptInput(&arena, SV(cli.OnePrompt), stdin, &resolvedPrompt,
                            &promptInputError)) {
      fprintf(stderr, "error: %.*s\n", (int)promptInputError.Length,
              promptInputError.Data);
      return 1;
    }
  }

  StrView authPath = AuthStore_DefaultPath(&arena);
  StrView settingsPath = AppSettings_DefaultPath(&arena);
  signal(SIGINT, OnSigint);

  if (cli.LogoutProvider)
    return RunCommandLineLogout(&arena, authPath, cli.LogoutProvider);

  const char* noMemoryEnv = getenv("CLIPPI_NO_MEMORY");
  bool memoryAvailable =
      !cli.NoMemory &&
      !(noMemoryEnv && *noMemoryEnv && strcmp(noMemoryEnv, "0") != 0);
  StrView memoryStore = Wiki_DefaultStore(&arena);
  if (cli.Dream) {
    if (!memoryAvailable || cli.OnePrompt || cli.NoSession ||
        cli.ContinueSession || cli.ResumeSession) {
      fprintf(stderr,
              "error: --dream runs on its own and needs memory; drop --no-memory, "
              "CLIPPI_NO_MEMORY, -p, --no-session, --continue, and --resume\n");
      return 1;
    }
    EnableTerminal();
    DreamCommandLine dreamOptions = {};
    dreamOptions.WorkingDirectory = Sys_CurrentDir(&arena);
    dreamOptions.Store = memoryStore;
    dreamOptions.DataRoot = ClippiDataRoot(&arena);
    dreamOptions.AgentDirectory = Fs_Parent(settingsPath);
    dreamOptions.SettingsPath = settingsPath;
    dreamOptions.AuthPath = authPath;
    dreamOptions.TrustPath = ProjectTrust_DefaultPath(&arena);
    dreamOptions.ModelOverride = cli.ModelOverride;
    return Dream_RunCommandLine(&arena, &dreamOptions);
  }

  Catalog modelCatalog = {};
  AppCatalog_Init(&modelCatalog, &arena, Fs_Parent(settingsPath), {});

  AppAuth appAuth = {};
  appAuth.Mem = &arena;
  appAuth.Path = authPath;
  appAuth.ModelCatalog = &modelCatalog;
  bool unknownProvider = false;
  RuntimeSelection selected = LoadRuntimeSelection(
      &arena, &modelCatalog, settingsPath, cli.ModelOverride,
      cli.ProviderOverride, &unknownProvider);
  if (unknownProvider) {
    fprintf(stderr, "error: unknown provider '%s' (available:",
            cli.ProviderOverride);
    for (u32 i = 0; i < modelCatalog.Providers.Count; i++) {
      const ProviderEntry* p = &modelCatalog.Providers.Data[i];
      fprintf(stderr, "%s%.*s", i ? ", " : " ", (int)p->Id.Length, p->Id.Data);
    }
    fprintf(stderr, ")\n");
    return 1;
  }
  if (!selected.ProviderInfo) {
    fprintf(stderr, "error: no usable built-in provider is registered\n");
    return 1;
  }
  AgentPermissionMode persistedPermissionMode = selected.Settings.PermissionMode;
  if (cli.HasPermissionModeOverride)
    selected.Settings.PermissionMode = cli.PermissionModeOverride;
  if ((cli.OnePrompt || !Term_IsInteractive()) &&
      selected.Settings.PermissionMode == AgentPermissionMode::Yolo &&
      !selected.Settings.YoloAcknowledged) {
    fprintf(stderr, "YOLO enabled: Clippi permission checks disabled\n");
  }

  StrView workingDirectory = Sys_CurrentDir(&arena);
  if (!workingDirectory.Length) {
    fprintf(stderr, "error: could not determine the current working directory\n");
    return 1;
  }
  StrView projectKey = SessionProjectKey(&arena, workingDirectory);
  MemoryRepository memoryRepository = {};
  JsonlRepository jsonlRepository = {};
  SessionRepository sessions = {};
  if (cli.NoSession) {
    MemoryRepository_Init(&memoryRepository);
    sessions = MemoryRepository_AsRepository(&memoryRepository);
  } else {
    StrView dataRoot = ClippiDataRoot(&arena);
    JsonlRepository_Init(&jsonlRepository, dataRoot);
    sessions = JsonlRepository_AsRepository(&jsonlRepository);
  }
  SessionRepositoryGuard sessionsGuard = {&sessions};

  SessionInfo resolvedResume = {};
  DurableId resolvedResumeId = {};
  if (cli.ResumeSession) {
    if (!DurableId_Parse(SV(cli.ResumeSession), &resolvedResumeId)) {
      fprintf(stderr, "error: invalid session ID\n");
      return 1;
    }
    SessionResult resolved = sessions.Resolve(
        sessions.Ctx, &arena, resolvedResumeId, &resolvedResume);
    if (!SessionResult_IsOk(resolved)) {
      fprintf(stderr, "error: session startup failed: %.*s\n",
              (int)resolved.Message.Length, resolved.Message.Data);
      return 1;
    }
    if (!Fs_IsDir(resolvedResume.WorkingDirectory)) {
      fprintf(stderr,
              "error: session working directory no longer exists: %.*s\n",
              (int)resolvedResume.WorkingDirectory.Length,
              resolvedResume.WorkingDirectory.Data);
      return 1;
    }
    if (!Sys_SetCurrentDir(resolvedResume.WorkingDirectory)) {
      fprintf(stderr, "error: could not enter session working directory: %.*s\n",
              (int)resolvedResume.WorkingDirectory.Length,
              resolvedResume.WorkingDirectory.Data);
      return 1;
    }
    workingDirectory =
        StrView_Dup(&arena, resolvedResume.WorkingDirectory);
    projectKey = StrView_Dup(&arena, resolvedResume.ProjectKey);
  }
  StrView agentDirectory = Fs_Parent(settingsPath);
  StrView trustPath = ProjectTrust_DefaultPath(&arena);
  bool projectTrusted = false;
  bool hasProjectResources = false;
  bool trustInteractive = !cli.OnePrompt && Term_IsInteractive();
  if (!ResolveStartupProjectTrust(
          &arena, trustPath, workingDirectory, selected.Settings.DefaultTrust,
          cli.TrustOverride, trustInteractive, &projectTrusted,
          &hasProjectResources)) {
    return 1;
  }

  Model model = {};
  ModelRequestProfile preference = {};
  ModelRequestProfile profile = {};
  if (!ResolveModelAndProfile(&arena, &modelCatalog, selected.ProviderInfo,
                              selected.ModelId, selected.Settings.Profile,
                              cli.HasEffortOverride, cli.EffortOverride, true,
                              &model, &preference, &profile)) {
    return 1;
  }

  ShellToolContext shellContext = {};
  PersistentShellManager* persistentShell = PersistentShellManager_Create();
  PersistentShellManagerGuard persistentShellGuard = {persistentShell};
  PersistentShellToolContext persistentShellContext = {persistentShell,
                                                       &shellContext};
  AskUserToolContext askContext = {};
  MemoryExtension memory = {};
  Tool allTools[] = {ShellTool(&shellContext),
                     PersistentShellTool(&persistentShellContext),
                     AskUserTool(&askContext)};
  u32 allToolCount = sizeof(allTools) / sizeof(allTools[0]);

  ToolSelection toolSelection = {};
  toolSelection.Allow = cli.ToolAllow.Data;
  toolSelection.AllowCount = cli.ToolAllow.Count;
  toolSelection.Exclude = cli.ToolExclude.Data;
  toolSelection.ExcludeCount = cli.ToolExclude.Count;
  toolSelection.NoTools = cli.NoTools;
  Array<StrView> unknownTools = {};
  ToolSelect_UnknownNames(&arena, allTools, allToolCount, &toolSelection,
                          &unknownTools);
  if (unknownTools.Count) {
    for (u32 i = 0; i < unknownTools.Count; i++)
      fprintf(stderr, "error: unknown tool '%.*s'\n",
              (int)unknownTools.Data[i].Length, unknownTools.Data[i].Data);
    fprintf(stderr, "available tools:");
    for (u32 i = 0; i < allToolCount; i++)
      fprintf(stderr, " %.*s", (int)allTools[i].Name.Length,
              allTools[i].Name.Data);
    fprintf(stderr, "\n");
    return 1;
  }
  if (cli.OnePrompt) {
    if (!cli.ToolExclude.Capacity) cli.ToolExclude = Array_Make<StrView>(&arena, 4);
    Array_Push(&cli.ToolExclude, SVL("ask_user"));
    toolSelection.Exclude = cli.ToolExclude.Data;
    toolSelection.ExcludeCount = cli.ToolExclude.Count;
  }
  Tool tools[sizeof(allTools) / sizeof(allTools[0])];
  u32 toolCount =
      ToolSelect_Apply(allTools, allToolCount, &toolSelection, tools);

  PromptContextOptions promptOptions = {};
  promptOptions.WorkingDirectory = workingDirectory;
  promptOptions.AgentDirectory = agentDirectory;
  promptOptions.Tools = tools;
  promptOptions.ToolCount = toolCount;
  promptOptions.NoContextFiles = cli.NoContextFiles;
  promptOptions.NoSkills = cli.NoSkills;
  promptOptions.NoPromptTemplates = cli.NoPromptTemplates;
  promptOptions.ProjectTrusted = projectTrusted;
  promptOptions.HasExplicitSystemPrompt = cli.HasExplicitSystemPrompt;
  promptOptions.ExplicitSystemPrompt = cli.ExplicitSystemPrompt;
  promptOptions.ExplicitAppendPrompts = cli.ExplicitAppendPrompts.Data;
  promptOptions.ExplicitAppendPromptCount = cli.ExplicitAppendPrompts.Count;
  promptOptions.SkillPaths = cli.ExplicitSkills.Data;
  promptOptions.SkillPathCount = cli.ExplicitSkills.Count;
  promptOptions.SettingsSkillPaths = selected.Settings.Skills.Data;
  promptOptions.SettingsSkillPathCount = selected.Settings.Skills.Count;
  promptOptions.PromptTemplatePaths = cli.ExplicitPromptTemplates.Data;
  promptOptions.PromptTemplatePathCount = cli.ExplicitPromptTemplates.Count;
  promptOptions.SettingsPromptTemplatePaths = selected.Settings.PromptTemplates.Data;
  promptOptions.SettingsPromptTemplatePathCount = selected.Settings.PromptTemplates.Count;
  promptOptions.MemoryStore =
      memoryAvailable && selected.Settings.Memory ? memoryStore : StrView{};
  promptOptions.NoVision = !Model_SupportsVision(&model);
  PromptContext promptContext = {};
  StrBuf promptError = StrBuf_Make(&arena, 160);
  if (!PromptContext_Build(&promptOptions, &promptContext, &promptError)) {
    fprintf(stderr, "error: %.*s\n", (int)promptError.Length,
            promptError.Data);
    return 1;
  }
  PromptContextLifetime promptLifetime = {&promptContext};
  if (cli.OnePrompt) {
    if (hasProjectResources && !projectTrusted)
      fprintf(stderr,
              "warning: project .clippi prompt files are disabled because the project is untrusted\n");
    PrintPromptDiagnostics(&promptContext);
  }

  AgentHarnessConfig harnessConfig = {};
  harnessConfig.SystemPrompt = promptContext.SystemPrompt;
  harnessConfig.ModelInfo = model;
  harnessConfig.Tools = tools;
  harnessConfig.ToolCount = toolCount;
  harnessConfig.ProviderImpl =
      App_CreateProvider(&arena, selected.ProviderInfo, &model, &appAuth);
  harnessConfig.Stream.Profile = profile;
  harnessConfig.ToolExec = ToolExecution::Parallel;
  harnessConfig.Retry = selected.Settings.Retry;
  harnessConfig.TurnLimit = selected.Settings.TurnLimit;
  harnessConfig.PermissionMode = selected.Settings.PermissionMode;
  harnessConfig.WorkingDirectory = workingDirectory;
  if (cli.HasMaxTurnsOverride) {
    harnessConfig.TurnLimit.Enabled = cli.MaxTurnsOverride != 0;
    harnessConfig.TurnLimit.MaxTurns = cli.MaxTurnsOverride;
  }
  harnessConfig.AuthUser = &appAuth;
  harnessConfig.ResolveAuth = AppResolveAuth;
  harnessConfig.PermissionReviewer = PermissionReviewer_ForProvider(
      &arena, &modelCatalog, selected.ProviderInfo,
      ProviderModelChoice_Find(&selected.Settings.PermissionReviewerModels,
                               selected.ProviderInfo->Id),
      harnessConfig.ProviderImpl, harnessConfig.AuthUser,
      harnessConfig.ResolveAuth, &harnessConfig.PermissionReviewerModel);

  SessionLog sessionLog = {};
  SessionInfo sessionInfo = {};
  SessionResult sessionResult = {};
  bool openedExisting = cli.ContinueSession || cli.ResumeSession;
  if (cli.ContinueSession) {
    Array<SessionInfo> items = {};
    SessionListOptions list = {};
    list.Scope = SessionListScope::CurrentProject;
    list.ProjectKey = projectKey;
    u32 skippedCount = 0;
    list.SkippedCount = &skippedCount;
    sessionResult =
        sessions.List(sessions.Ctx, &arena, &list, &items);
    if (SessionResult_IsOk(sessionResult) && skippedCount)
      fprintf(stderr, "warning: skipped %u unreadable session file%s\n",
              skippedCount, skippedCount == 1 ? "" : "s");
    if (SessionResult_IsOk(sessionResult) && items.Count == 0)
      sessionResult = SessionResult_Error(
          SessionStatus::NotFound,
          SVL("no previous session exists for this project"));
    if (SessionResult_IsOk(sessionResult)) {
      SessionOpenOptions open = {};
      open.SessionId = items.Data[0].SessionId;
      open.ProjectKey = projectKey;
      open.Writable = true;
      sessionResult =
          sessions.Open(sessions.Ctx, &arena, &open, &sessionLog, &sessionInfo);
    }
  } else if (cli.ResumeSession) {
    SessionOpenOptions open = {};
    open.SessionId = resolvedResumeId;
    open.ProjectKey = resolvedResume.ProjectKey;
    open.Writable = true;
    sessionResult =
        sessions.Open(sessions.Ctx, &arena, &open, &sessionLog, &sessionInfo);
  } else {
    SessionCreateOptions create = {};
    create.ProjectKey = projectKey;
    create.WorkingDirectory = workingDirectory;
    sessionResult =
        sessions.Create(sessions.Ctx, &arena, &create, &sessionLog, &sessionInfo);
  }
  if (!SessionResult_IsOk(sessionResult)) {
    fprintf(stderr, "error: session startup failed: %.*s\n",
            (int)sessionResult.Message.Length, sessionResult.Message.Data);
    return 1;
  }

  AgentHarness harness = {};
  SessionResult initialized =
      AgentHarness_Init(&harness, sessionLog, &harnessConfig);
  if (!SessionResult_IsOk(initialized)) {
    fprintf(stderr, "error: session restore failed: %.*s\n",
            (int)initialized.Message.Length, initialized.Message.Data);
    return 1;
  }
  AgentHarnessGuard harnessGuard = {&harness};

  if (openedExisting) {
    Arena scratch = ArenaCreate();
    ArenaGuard scratchGuard = {&scratch};
    AgentHarnessSummary state = {};
    SessionResult snapshot =
        AgentHarness_Summarize(&scratch, &harness, &state);
    if (SessionResult_IsOk(snapshot) && state.Provider.Length &&
        state.Model.Length) {
      const ProviderEntry* restored =
          cli.ProviderOverride ? selected.ProviderInfo
                               : Catalog_FindProvider(&modelCatalog, state.Provider);
      if (!restored) {
        fprintf(stderr, "error: session uses unavailable provider '%.*s'\n",
                (int)state.Provider.Length, state.Provider.Data);
        return 1;
      }
      bool providerChanged =
          cli.ProviderOverride && !StrView_Eq(restored->Id, state.Provider);
      StrView restoredModelId =
          cli.ModelOverride ? SV(cli.ModelOverride)
                            : (providerChanged ? restored->DefaultModel
                                               : state.Model);
      selected.ProviderInfo = restored;
      if (!ResolveModelAndProfile(&arena, &modelCatalog, restored,
                                  restoredModelId, preference,
                                  cli.HasEffortOverride, cli.EffortOverride,
                                  false, &model, &preference, &profile)) {
        return 1;
      }
      harness.Config.ModelInfo = model;
      harness.Config.ProviderImpl =
          App_CreateProvider(&arena, restored, &model, &appAuth);
      harness.Config.Stream.Profile = profile;
      harness.Config.PermissionReviewer = PermissionReviewer_ForProvider(
          &arena, &modelCatalog, restored,
          ProviderModelChoice_Find(&selected.Settings.PermissionReviewerModels,
                                   restored->Id),
          harness.Config.ProviderImpl, harness.Config.AuthUser,
          harness.Config.ResolveAuth, &harness.Config.PermissionReviewerModel);
      if (cli.ModelOverride || cli.ProviderOverride || cli.HasEffortOverride) {
        SessionResult overridden = AgentHarness_SetModel(
            &harness, model, harness.Config.ProviderImpl, profile);
        if (!SessionResult_IsOk(overridden)) {
          fprintf(stderr, "error: failed to apply model override: %.*s\n",
                  (int)overridden.Message.Length, overridden.Message.Data);
          return 1;
        }
      }
    } else if (SessionResult_IsOk(snapshot)) {
      SessionResult selectedModel = AgentHarness_SetModel(
          &harness, model, harness.Config.ProviderImpl, profile);
      if (!SessionResult_IsOk(selectedModel)) {
        fprintf(stderr, "error: failed to initialize session model: %.*s\n",
                (int)selectedModel.Message.Length,
                selectedModel.Message.Data);
        return 1;
      }
    }
  } else {
    SessionResult selectedModel = AgentHarness_SetModel(
        &harness, model, harnessConfig.ProviderImpl, profile);
    if (!SessionResult_IsOk(selectedModel)) {
      fprintf(stderr, "error: failed to persist initial model: %.*s\n",
              (int)selectedModel.Message.Length, selectedModel.Message.Data);
      return 1;
    }
  }

  InteractiveRuntime runtime = {};
  InteractiveRuntime_Init(&runtime, &arena);
  runtime.AuthPath = authPath;
  runtime.SettingsPath = settingsPath;
  runtime.ModelCatalog = &modelCatalog;
  runtime.ProviderInfo = selected.ProviderInfo;
  runtime.CurrentModel = model;
  runtime.PreferredProfile = preference;
  runtime.ProvidersJson = selected.Settings.ProvidersJson;
  runtime.PermissionMode = selected.Settings.PermissionMode;
  runtime.PersistedPermissionMode = persistedPermissionMode;
  runtime.PermissionReviewerModels = selected.Settings.PermissionReviewerModels;
  runtime.YoloAcknowledged = selected.Settings.YoloAcknowledged;
  runtime.PermissionModeOverridden = cli.HasPermissionModeOverride;
  runtime.Harness = &harness;
  runtime.Sessions = &sessions;
  runtime.JsonlSessions = cli.NoSession ? nullptr : &jsonlRepository;
  runtime.ProjectKey = projectKey;
  runtime.WorkingDirectory = workingDirectory;
  runtime.AgentDirectory = agentDirectory;
  runtime.TrustPath = trustPath;
  runtime.NoSession = cli.NoSession;
  runtime.ProjectTrusted = projectTrusted;
  runtime.HasProjectResources = hasProjectResources;
  runtime.TrustCoversProjectResources =
      hasProjectResources ||
      cli.TrustOverride != ProjectTrustOverride::Unspecified;
  runtime.TrustOverride = cli.TrustOverride;
  runtime.DefaultTrust = selected.Settings.DefaultTrust;
  runtime.Theme = selected.Settings.Theme;
  runtime.Prompt = &promptContext;
  RuntimeSetPromptOptions(&runtime, &promptOptions);
  runtime.Auth = &appAuth;
  runtime.Interactive = trustInteractive;
  askContext.Ask = RuntimeAskUser(&runtime);
  askContext.Permissions = &harness.Permissions;
  shellContext.Permissions = &harness.Permissions;
  harness.Config.AskUser = askContext.Ask;

  AppExtensions extensions = {};
  AppExtensionsGuard extensionsGuard = {&extensions};
  ShellDirectoryExtension shellDirectory = {};
  FreehandContextExtension freehandContext = {};
  FreehandContext_Init(&freehandContext);
  HookExtension hookExtension = {};
  HookExtension_Init(&hookExtension, &arena, HookConfig_DefaultPath(&arena),
                     !cli.NoSession, trustInteractive, &harness.AbortFlag);
  if (memoryAvailable) {
    MemoryExtension_Init(&memory, &harness, memoryStore, selected.Settings.Memory);
    AppExtension memExt = MemoryExtension_Make(&memory);
    AppExtensions_Add(&extensions, &memExt);
    runtime.Memory = &memory;
  }
  AppExtension extension = ShellDirectoryExtension_Make(
      &shellDirectory, &shellContext, memoryAvailable ? &memory : nullptr);
  AppExtensions_Add(&extensions, &extension);
  extension = PersistentShellExtension_Make(persistentShell);
  AppExtensions_Add(&extensions, &extension);
  extension = FreehandContext_Make(&freehandContext);
  AppExtensions_Add(&extensions, &extension);
  runtime.FreehandContext = &freehandContext;
  extension = HookExtension_Make(&hookExtension);
  AppExtensions_Add(&extensions, &extension);
  AtifExtension atif = {};
  if (cli.TrajectoryPath) {
    AtifExtension_Init(&atif, SV(cli.TrajectoryPath), SVL(CLIPPI_VERSION),
                       model.Id);
    extension = AtifExtension_Make(&atif);
    AppExtensions_Add(&extensions, &extension);
  }
  runtime.MemoryEnabled = selected.Settings.Memory;
  runtime.DreamModel = selected.Settings.DreamModel;
  runtime.HasCacheIdleMinutes = selected.Settings.HasCacheIdleMinutes;
  runtime.CacheIdleMinutes = selected.Settings.CacheIdleMinutes;
  harness.Config.Hooks = AppExtensions_Hooks(&extensions);
  runtime.Extensions = &extensions;
  RuntimeAnnounceSession(&runtime, sessionInfo.ProjectKey, sessionInfo.SessionId);

  if (cli.OnePrompt) {
    EnableTerminal();
    Http_GlobalInit();
    Atomic_StoreI32(&g_abort, 0);
    if (!ResolvePromptAuth(&harness, &g_abort)) {
      if (Atomic_LoadI32(&g_abort)) return 130;
      StrView authGuidance = AuthGuidance(&arena, runtime.ProviderInfo, false);
      fprintf(stderr, "error: %.*s\n", (int)authGuidance.Length, authGuidance.Data);
      return 1;
    }
    HarnessEventPump pump = {};
    HarnessJsonOutput json = {};
    HarnessEventSink sink = {nullptr, ReplSink};
    SessionResult watching = cli.JsonMode
        ? StartHarnessJsonOutput(&harness, &json, {}, &extensions)
        : StartHarnessEventPump(&harness, sink, nullptr, &pump, &extensions);
    if (!SessionResult_IsOk(watching)) {
      ReportHarnessResult(watching);
      return 1;
    }
    Atomic_StoreI32(&g_abort, 0);
    SessionResult run = RunHarnessPrompt(&harness, resolvedPrompt);
    if (cli.JsonMode)
      run = FinishHarnessJsonOutput(&json, run);
    else
      StopHarnessEventPump(&pump);
    if (!cli.JsonMode || !SessionResult_IsOk(run)) ReportHarnessResult(run);
    MaybeReportMem();
    return SessionResult_IsOk(run) ? 0 : 1;
  }

  UpdateCheckGuard updateGuard = {&g_updateCheck};
  if (Term_IsInteractive())
    RunTuiRepl(&runtime);
  else {
    Http_GlobalInit();
    RunPlainRepl(&runtime);
  }

  MaybeReportMem();
  return 0;
}
