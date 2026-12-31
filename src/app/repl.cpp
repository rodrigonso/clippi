#include "app/frontend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/auth_flow.h"
#include "app/commands.h"
#include "app/dream.h"
#include "app/plain_select.h"
#include "app/run.h"
#include "app/tui_bridge.h"
#include "net/http.h"
#include "term/term.h"

#if defined(_WIN32)
#include <windows.h>
void Frontend_EnableTerminal() {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD m = 0;
  if (GetConsoleMode(h, &m)) SetConsoleMode(h, m | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
  SetConsoleOutputCP(CP_UTF8);
}
#else
void Frontend_EnableTerminal() {}
#endif

static void AnnounceStartup(Frontend* rt, const AppCommandUx* ux) {
  const Workspace* project = rt->Session->Project;
  EmitCommandNotice(ux, PromptContextReport(
                            &rt->CommandMem, rt->Session->Prompt, project->HasProjectResources,
                            project->ProjectTrusted, SVL("Prompt context loaded.")));
  EmitPromptDiagnostics(rt->Session->Prompt, ux);
  Frontend_WarnSandbox(rt);
  UpdateCheck_Start(&rt->App->Update, rt->App->Mem);
  if (rt->App->Update.Notice.Length) EmitCommandNotice(ux, rt->App->Update.Notice);
}

static bool AttachEvents(Frontend* rt, HarnessEventSink sink) {
  HarnessEventPump* pump = ArenaPushStruct(&rt->Session->Mem, HarnessEventPump);
  SessionResult watching =
      StartHarnessEventPump(rt->Session->Harness, sink, pump, &rt->Session->Extensions);
  if (!SessionResult_IsOk(watching)) {
    ReportHarnessResult(watching);
    return false;
  }
  rt->EventPump = pump;
  return true;
}

static void DetachEvents(Frontend* rt) {
  StopHarnessEventPump(rt->EventPump);
  rt->EventPump = nullptr;
}

static int RunPlainRepl(Frontend* rt) {
  Frontend_EnableTerminal();
  if (!AttachEvents(rt, {nullptr, ReplSink})) return 1;
  StrView model = rt->Session->Harness->Config.ModelInfo.Id;
  printf("Clippi (%.*s / %.*s). Ctrl+C interrupts a turn, /exit quits.\n",
         (int)rt->Session->ProviderInfo->Name.Length, rt->Session->ProviderInfo->Name.Data,
         (int)model.Length, model.Data);

  char line[8192];
  AppCommandUx commandUx = {nullptr, PlainCommandNotice, PlainCommandError};
  AnnounceStartup(rt, &commandUx);
  Frontend_CheckAuth(rt, &commandUx, false);
  AppCommandHandlers handlers = Frontend_CommandHandlers(rt);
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
        Frontend_DispatchCommand(rt, SV(line), &handlers, &commandUx);
    if (command.Action == AppLoopAction::Exit) break;
    if (command.Action == AppLoopAction::ResetSession) Frontend_ResetSession(rt, &commandUx);
    StrView prompt = command.Handled ? rt->PendingPrompt : SV(line);
    if (!prompt.Length) continue;
    Atomic_StoreI32(rt->Interrupt, 0);
    if (!Frontend_CheckAuth(rt, &commandUx, true) || Atomic_LoadI32(rt->Interrupt)) continue;
    ReportHarnessResult(AgentHarness_Run(rt->Session->Harness, prompt, rt->Interrupt));
  }
  Memory_Zero(line, sizeof(line));
  DetachEvents(rt);
  return 0;
}

static void MaybeCompactTuiSession(Frontend* rt, Tui* tui) {
  if (!Tui_SessionMemoryWantsCompaction(tui)) return;
  Arena snapshotMem = ArenaCreate();
  AgentTranscriptSnapshot snapshot = {};
  const u32 kMaxRebuiltMessages = 400;
  SessionResult taken = AgentHarness_SnapshotTranscript(&snapshotMem, rt->Session->Harness,
                                                        kMaxRebuiltMessages, &snapshot);
  if (SessionResult_IsOk(taken)) {
    Tui_CompactSessionMemory(tui, snapshot.Transcript.Data, snapshot.Transcript.Count);
  }
  ArenaRelease(&snapshotMem);
}

static void RunColdCacheWork(Frontend* rt, const AppCommandUx* ux) {
  if (!rt->Session->Memory || !rt->App->Settings.Memory) return;
  Arena scratch = ArenaCreate((usize)1 << 20);
  if (Dream_SpawnBackground(&scratch, rt->Session->Project->WorkingDirectory))
    EmitCommandNotice(ux, SVL("Dreaming in the background; /dream watch follows it."));
  else EmitCommandError(ux, SVL("Idle dreaming could not be started."));
  ArenaRelease(&scratch);
}

struct TuiReplLoop {
  Frontend* Rt;
  Tui* TuiView;
  AppCommandHandlers Handlers;
  AppCommandUx Ux;
  AppRun Turn;
  u64 PumpEndGeneration;
  Arena PendingMem;
  Array<StrView> Pending;
  u32 PendingHead;
  u64 ColdDeadline;
  u64 ColdGeneration;
  bool ShouldExit;
};

static void NotifyTurnFinished(void* user) {
  Tui_NotifyTurnFinished((Tui*)user);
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
  if (AgentHarness_RunGeneration(loop->Rt->Session->Harness) > loop->Turn.StartGeneration) {
    HarnessEventPump_WaitTurnEnd(loop->Rt->EventPump, loop->PumpEndGeneration + 1);
  } else {
    Tui_TurnEnded(loop->TuiView, TuiTurnOutcome::Failed, run.Message);
  }
  u32 idleMinutes = Frontend_CacheIdleMinutes(loop->Rt);
  loop->ColdDeadline = idleMinutes ? MonotonicMillis() + (u64)idleMinutes * 60000 : 0;
  loop->ColdGeneration = loop->Rt->SessionGeneration;
}

static void FinishTuiTurn(TuiReplLoop* loop) {
  if (!loop->Turn.Worker.Started) return;
  FinalizeTuiTurn(loop, AppRun_Join(&loop->Turn));
}

static bool StartTuiTurn(TuiReplLoop* loop, StrView prompt) {
  Tui_BeginOperation(loop->TuiView, SVL("Resolving credentials"));
  bool authenticated = Frontend_CheckAuth(loop->Rt, &loop->Ux, true);
  bool cancelled = Tui_EndOperation(loop->TuiView);
  if (!authenticated || cancelled) return false;
  Arena summaryMem = ArenaCreate(1024);
  AgentHarnessSummary summary = {};
  SessionResult summarized =
      AgentHarness_Summarize(&summaryMem, loop->Rt->Session->Harness, &summary);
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

  loop->PumpEndGeneration = HarnessEventPump_CompletedTurns(loop->Rt->EventPump);
  if (!AppRun_Start(&loop->Turn, loop->Rt->Session->Harness, prompt, loop->Rt->Interrupt,
                    loop->TuiView, NotifyTurnFinished)) {
    FinalizeTuiTurn(
        loop, SessionResult_Error(SessionStatus::IoError, SVL("failed to start agent worker")));
    return false;
  }
  return true;
}

static void ExecuteIdleTuiCommand(TuiReplLoop* loop, StrView line) {
  AppCommandDispatchResult command =
      Frontend_DispatchCommand(loop->Rt, line, &loop->Handlers, &loop->Ux);
  if (command.Action == AppLoopAction::Exit) {
    loop->ShouldExit = true;
    return;
  }
  if (command.Action == AppLoopAction::ResetSession) Frontend_ResetSession(loop->Rt, &loop->Ux);
  if (loop->Rt->PendingPrompt.Length) StartTuiTurn(loop, loop->Rt->PendingPrompt);
}

static void DrainPendingTuiCommands(TuiReplLoop* loop) {
  while (!loop->Turn.Worker.Started && !loop->ShouldExit &&
         loop->PendingHead < loop->Pending.Count) {
    StrView line = loop->Pending.Data[loop->PendingHead++];
    ExecuteIdleTuiCommand(loop, line);
  }
  if (loop->PendingHead >= loop->Pending.Count) ResetPendingCommands(loop);
}

static void HandleMidTurnCommand(TuiReplLoop* loop, StrView line) {
  AppCommand parsed = AppCommand_Parse(line);
  switch (Frontend_CommandConcurrency(loop->Rt, &parsed)) {
    case AppCommandConcurrency::Immediate:
      Frontend_DispatchCommand(loop->Rt, line, &loop->Handlers, &loop->Ux);
      break;
    case AppCommandConcurrency::QueueAfterTurn:
      Array_Push(&loop->Pending, StrView_Dup(&loop->PendingMem, line));
      EmitQueuedCommandNotice(loop->TuiView, line);
      break;
    case AppCommandConcurrency::CancelThenRun:
      ResetPendingCommands(loop);
      AppRun_Cancel(&loop->Turn);
      Array_Push(&loop->Pending, StrView_Dup(&loop->PendingMem, line));
      break;
    case AppCommandConcurrency::Stop:
      AppRun_Cancel(&loop->Turn);
      loop->ShouldExit = true;
      break;
    case AppCommandConcurrency::IdleOnly:
      Tui_NoticeCommandBusy(loop->TuiView, parsed.Name);
      break;
  }
}

static void HandlePromptSubmission(TuiReplLoop* loop, StrView text) {
  while (loop->Turn.Worker.Started) {
    if (Atomic_LoadI32(&loop->Turn.Finished)) {
      FinishTuiTurn(loop);
      DrainPendingTuiCommands(loop);
      if (loop->ShouldExit) return;
      continue;
    }
    SessionResult steered = AgentHarness_QueueSteeringIfRunning(
        loop->Rt->Session->Harness, text, loop->Turn.StartGeneration);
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

static int RunTuiRepl(Frontend* rt) {
  const AgentHarnessConfig& config = rt->Session->Harness->Config;
  TuiOpts opts;
  opts.Interrupt = rt->Interrupt;
  opts.ModelName = config.ModelInfo.Id;
  opts.Version = SVL(CLIPPI_VERSION);
  opts.Profile = config.Stream.Profile;
  opts.Permission =
      TuiBridge_ToTuiPermissionMode(AgentHarness_GetPermissionMode(rt->Session->Harness));
  opts.YoloAcknowledged = rt->App->Settings.YoloAcknowledged;
  opts.Color = (getenv("NO_COLOR") == nullptr);
  opts.TrueColor = opts.Color && Term_SupportsTrueColor();
  opts.Theme = rt->App->Settings.Theme;
  Arena labelScratch = ArenaCreate();
  opts.Commands = Frontend_CommandCatalog(rt, &labelScratch, &opts.CommandCount);
  Array<ToolLabel> toolLabels = Array_Make<ToolLabel>(&labelScratch, config.ToolCount);
  for (u32 i = 0; i < config.ToolCount; i++)
    Array_Push(&toolLabels, ToolLabel{config.Tools[i].Name, config.Tools[i].Label});
  opts.ToolLabels = toolLabels.Data;
  opts.ToolLabelCount = toolLabels.Count;

  Tui tui;
  bool started = Tui_Start(&tui, rt->App->Mem, opts);
  ArenaRelease(&labelScratch);
  if (!started) {
    Http_GlobalInit();
    return RunPlainRepl(rt);
  }
  rt->TuiView = &tui;
  {
    ScopedLock lock(&tui.Lock);
    tui.Agent = TuiBridge_AgentHooks(rt->Session->Harness);
  }

  if (!AttachEvents(rt, TuiBridge_Sink(&tui))) {
    Tui_Stop(&tui);
    rt->TuiView = nullptr;
    return 1;
  }

  Http_GlobalInit();
  Tui_LoadStartupContext(&tui, rt->Session->Project->WorkingDirectory);
  Frontend_SyncSessionTitle(rt);

  AppCommandUx commandUx = {&tui, TuiCommandNotice, TuiCommandError};
  AnnounceStartup(rt, &commandUx);
  TuiReplLoop loop = {};
  loop.Rt = rt;
  loop.TuiView = &tui;
  loop.Handlers = Frontend_CommandHandlers(rt);
  loop.Ux = commandUx;
  loop.PendingMem = ArenaCreate((usize)16 << 20);
  loop.Pending = Array_Make<StrView>(&loop.PendingMem, 8);
  while (!loop.ShouldExit) {
    if (!loop.Turn.Worker.Started) MaybeCompactTuiSession(rt, &tui);
    TuiSubmission submission = {};
    TuiWaitResult waited = Tui_WaitForSubmitUntil(
        &tui, &submission, loop.Turn.Worker.Started ? 0 : loop.ColdDeadline);
    if (waited == TuiWaitResult::Stopped) break;
    if (waited == TuiWaitResult::Deadline) {
      loop.ColdDeadline = 0;
      if (loop.ColdGeneration == rt->SessionGeneration) RunColdCacheWork(rt, &loop.Ux);
      continue;
    }
    switch (submission.Kind) {
      case TuiSubmissionKind::TurnFinished:
        if (loop.Turn.Worker.Started && Atomic_LoadI32(&loop.Turn.Finished)) {
          FinishTuiTurn(&loop);
          DrainPendingTuiCommands(&loop);
        }
        break;
      case TuiSubmissionKind::CyclePermission: {
        AgentPermissionMode mode = AgentHarness_CyclePermissionMode(rt->Session->Harness);
        if (!Frontend_CommitPermissionMode(rt, mode))
          EmitCommandError(&loop.Ux,
                           SVL("Permission mode changed, but settings could not be saved."));
        break;
      }
      case TuiSubmissionKind::PermissionAcknowledged:
        rt->App->Settings.YoloAcknowledged = true;
        if (!Frontend_PersistSettings(rt))
          EmitCommandError(&loop.Ux, SVL("Yolo acknowledgement could not be saved."));
        break;
      case TuiSubmissionKind::Command:
        if (loop.Turn.Worker.Started) HandleMidTurnCommand(&loop, submission.Text);
        else ExecuteIdleTuiCommand(&loop, submission.Text);
        break;
      case TuiSubmissionKind::Prompt:
        HandlePromptSubmission(&loop, submission.Text);
        break;
    }
  }
  if (loop.Turn.Worker.Started) {
    AppRun_Cancel(&loop.Turn);
    AppRun_Join(&loop.Turn);
  }
  ArenaRelease(&loop.PendingMem);
  DetachEvents(rt);
  Tui_Stop(&tui);
  rt->TuiView = nullptr;
  return 0;
}

int Frontend_Print(Frontend* rt, StrView prompt, bool jsonMode) {
  const Workspace* project = rt->Session->Project;
  if (project->HasProjectResources && !project->ProjectTrusted)
    fprintf(stderr, "warning: project .clippi prompt files are disabled because the project is "
                    "untrusted\n");
  PrintPromptDiagnostics(rt->Session->Prompt);
  Frontend_WarnSandbox(rt);
  AgentHarness* harness = rt->Session->Harness;
  AppExtensions& extensions = rt->Session->Extensions;
  Frontend_EnableTerminal();
  Http_GlobalInit();
  Atomic_StoreI32(rt->Interrupt, 0);
  if (!ResolvePromptAuth(harness, rt->Interrupt)) {
    if (Atomic_LoadI32(rt->Interrupt)) return 130;
    StrView authGuidance = AuthGuidance(rt->App->Mem, rt->Session->ProviderInfo, false);
    fprintf(stderr, "error: %.*s\n", (int)authGuidance.Length, authGuidance.Data);
    return 1;
  }
  HarnessJsonOutput json = {};
  if (jsonMode) {
    SessionResult watching = StartHarnessJsonOutput(harness, &json, {}, &extensions);
    if (!SessionResult_IsOk(watching)) {
      ReportHarnessResult(watching);
      return 1;
    }
  } else if (!AttachEvents(rt, {nullptr, ReplSink})) {
    return 1;
  }
  SessionResult run = AgentHarness_Run(harness, prompt, rt->Interrupt);
  if (jsonMode) run = FinishHarnessJsonOutput(&json, run);
  else DetachEvents(rt);
  if (!jsonMode || !SessionResult_IsOk(run)) ReportHarnessResult(run);
  return SessionResult_IsOk(run) ? 0 : 1;
}

int Frontend_Interact(Frontend* rt) {
  if (rt->Interactive) return RunTuiRepl(rt);
  Http_GlobalInit();
  return RunPlainRepl(rt);
}
