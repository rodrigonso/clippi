#include "app/frontend.h"
#include "app/commands.h"

#include <stdio.h>

#include "app/plain_select.h"
#include "app/permission_reviewer.h"
#include "app/settings.h"
#include "app/tui_bridge.h"
#include "base/thread.h"
#include "tools/exec.h"

void Frontend_SyncSessionTitle(Frontend* rt) {
  if (!rt || !rt->TuiView || !rt->Session || !rt->Session->Harness) return;
  Arena scratch = ArenaCreate((usize)1 << 20);
  SessionInfo info = {};
  bool ok =
      SessionResult_IsOk(AgentHarness_DescribeSession(&scratch, rt->Session->Harness, &info));
  Tui_SetSessionTitle(rt->TuiView, ok ? info.DisplayTitle : StrView{});
  ArenaRelease(&scratch);
}

void PlainCommandNotice(void*, StrView message) {
  printf("%.*s\n", (int)message.Length, message.Data);
}

void PlainCommandError(void*, StrView message) {
  fprintf(stderr, "error: %.*s\n", (int)message.Length, message.Data);
}

void TuiCommandNotice(void* user, StrView message) {
  Tui_CommandNotice((Tui*)user, message);
}

void TuiCommandError(void* user, StrView message) {
  Tui_CommandError((Tui*)user, message);
}

void EmitCommandNotice(const AppCommandUx* ux, StrView message) {
  if (message.Length && ux && ux->Notice) ux->Notice(ux->User, message);
}

void EmitCommandError(const AppCommandUx* ux, StrView message) {
  if (message.Length && ux && ux->Error) ux->Error(ux->User, message);
}

FrontendInputResult Frontend_Select(Frontend* rt, StrView title, const StrView* options,
                                    u32 optionCount, u32* selected, u32 initialSelection,
                                    StrView category) {
  if (rt->TuiView) {
    TuiModalResult result = Tui_Select(rt->TuiView, title, options, optionCount, selected,
                                       initialSelection, category);
    if (result == TuiModalResult::Confirmed) return FrontendInputResult::Confirmed;
    if (result == TuiModalResult::Back) return FrontendInputResult::Back;
    return FrontendInputResult::Cancelled;
  }
  return Plain_Select(title, options, optionCount, selected) ? FrontendInputResult::Confirmed
                                                             : FrontendInputResult::Cancelled;
}

FrontendInputResult Frontend_ReadText(Frontend* rt, Arena* arena, StrView title, StrView prompt,
                                      StrView initial, StrView* out, StrView category,
                                      TextInputMode mode) {
  *out = {};
  if (rt->TuiView) {
    TuiModalResult result =
        Tui_ReadText(rt->TuiView, arena, title, prompt, initial, out, category, mode);
    if (result == TuiModalResult::Back) return FrontendInputResult::Back;
    if (result != TuiModalResult::Confirmed) return FrontendInputResult::Cancelled;
    return FrontendInputResult::Confirmed;
  }

  char buffer[8194] = {};
  StrView value = {};
  if (title.Length && !StrView_Eq(title, prompt))
    printf("%.*s\n", (int)title.Length, title.Data);
  bool failed = false;
  bool confirmed = Plain_ReadText(prompt, buffer, (u32)sizeof(buffer), &value, mode, &failed);
  if (confirmed) *out = StrView_Dup(arena, value);
  Memory_Zero(buffer, sizeof(buffer));
  return confirmed ? FrontendInputResult::Confirmed
         : failed  ? FrontendInputResult::Failed
                   : FrontendInputResult::Cancelled;
}

static bool ReadAskAnswer(Frontend* rt, Arena* arena, const AgentAskRequest* request,
                          StrView category, AgentAskResponse* out, bool* back) {
  StrView answer = {};
  FrontendInputResult result = Frontend_ReadText(
      rt, arena, request->Question, SVL("Your answer"), StrView{}, &answer, category);
  *back = result == FrontendInputResult::Back;
  if (result != FrontendInputResult::Confirmed || StrView_Trim(answer).Length == 0) {
    out->Status = AgentAskStatus::Declined;
    return false;
  }
  out->Status = AgentAskStatus::Answered;
  out->ChoiceIndex = request->ChoiceCount;
  out->Answer = answer;
  return true;
}

static bool AskUserImpl(void* user, Arena* arena, const AgentAskRequest* request,
                        AgentAskResponse* out) {
  Frontend* rt = (Frontend*)user;
  if (!rt || !rt->Interactive || request->Question.Length == 0) return false;
  StrView category = request->Category.Length ? request->Category : SVL("Question");
  bool back = false;

  if (request->ChoiceCount) {
    const StrView* options = request->Choices;
    u32 optionCount = request->ChoiceCount;
    if (request->AllowFreeText) {
      StrView* withOther = ArenaPushArray(arena, StrView, optionCount + 1);
      for (u32 i = 0; i < optionCount; i++) withOther[i] = options[i];
      withOther[optionCount++] = SVL("Other (type your own answer)");
      options = withOther;
    }
    u32 initial = 0;
    for (;;) {
      u32 selected = 0;
      FrontendInputResult result = Frontend_Select(rt, request->Question, options, optionCount,
                                                   &selected, initial, category);
      if (result != FrontendInputResult::Confirmed) {
        out->Status = AgentAskStatus::Declined;
        return true;
      }
      if (selected < request->ChoiceCount) {
        out->Status = AgentAskStatus::Answered;
        out->ChoiceIndex = selected;
        out->Answer = StrView_Dup(arena, request->Choices[selected]);
        return true;
      }
      if (ReadAskAnswer(rt, arena, request, category, out, &back) || !back) return true;
      initial = selected;
    }
  }

  ReadAskAnswer(rt, arena, request, category, out, &back);
  return true;
}

AgentAskUser Frontend_AskUser(Frontend* rt) {
  AgentAskUser ask = {};
  ask.User = rt;
  ask.Ask = AskUserImpl;
  return ask;
}

volatile i32* Frontend_BeginOperation(Frontend* rt, const AppCommandUx* ux, StrView label,
                                      bool yieldsToInput) {
  Atomic_StoreI32(rt->Interrupt, 0);
  if (rt->TuiView) {
    Tui_BeginOperation(rt->TuiView, label, yieldsToInput);
    return Tui_OperationAbort(rt->TuiView);
  }
  EmitCommandNotice(ux, label);
  return rt->Interrupt;
}

void Frontend_SetOperationStatus(Frontend* rt, const AppCommandUx* ux, StrView status) {
  if (rt->TuiView) Tui_SetOperationStatus(rt->TuiView, status);
  else EmitCommandNotice(ux, status);
}

bool Frontend_EndOperation(Frontend* rt) {
  if (rt->TuiView) return Tui_EndOperation(rt->TuiView);
  return Atomic_LoadI32(rt->Interrupt) != 0;
}

AppCommandHandlerResult CommandResult(SessionResult result, StrView successMessage) {
  return AppCommandHandlerResult{SessionResult_IsOk(result) ? AppCommandHandlerStatus::Success
                                                            : AppCommandHandlerStatus::Failed,
                                 SessionResult_IsOk(result) ? successMessage : result.Message};
}

AppCommandHandlerResult Frontend_OwnedFailure(Frontend* rt, StrView message) {
  return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                 StrView_Dup(&rt->CommandMem, message)};
}

void Frontend_Init(Frontend* rt, Application* app, volatile i32* interrupt) {
  *rt = {};
  rt->App = app;
  rt->Interrupt = interrupt;
  rt->CommandMem = ArenaCreate((usize)16 << 20);
}

void Frontend_Release(Frontend* rt) {
  StopHarnessEventPump(rt->EventPump);
  if (rt->Session) {
    Workspace* project = rt->Session->Project;
    AppSession_Close(rt->Session);
    Workspace_Destroy(project);
  }
  ArenaRelease(&rt->CommandMem);
  *rt = {};
}

static SessionResult ActivateSession(Frontend* rt, AppSession* next) {
  AppSession* previous = rt->Session;
  HarnessEventSink sink = rt->EventPump ? rt->EventPump->Sink : HarnessEventSink{};
  Arena scratch = rt->TuiView || sink.OnSnapshot ? ArenaCreate() : Arena{};
  AgentTranscriptSnapshot snapshot = {};
  HarnessEventPump* pump = nullptr;
  SessionResult result = SessionResult_Ok();
  if (sink.OnSnapshot)
    result = AgentHarness_SnapshotTranscript(&scratch, next->Harness, 0, &snapshot);
  if (SessionResult_IsOk(result) && rt->EventPump) {
    pump = ArenaPushStruct(&next->Mem, HarnessEventPump);
    result = StartHarnessEventPump(next->Harness, sink, pump, &next->Extensions, true);
  }
  if (SessionResult_IsOk(result) && rt->TuiView) {
    TuiAgentHooks hooks = TuiBridge_AgentHooks(next->Harness);
    if (!Tui_ClearSession(rt->TuiView, &hooks))
      result =
          SessionResult_Error(SessionStatus::Busy, SVL("the TUI could not switch sessions"));
  }
  if (!SessionResult_IsOk(result)) {
    StopHarnessEventPump(pump);
    ArenaRelease(&scratch);
    return result;
  }

  StopHarnessEventPump(rt->EventPump);
  rt->EventPump = pump;
  rt->Session = next;
  if (previous) {
    rt->SessionGeneration++;
    Workspace* oldProject = previous->Project;
    AppSession_Close(previous);
    if (oldProject != next->Project) Workspace_Destroy(oldProject);
  }
  AppExtensions_Activate(&next->Extensions);
  if (sink.OnSnapshot) sink.OnSnapshot(sink.User, &snapshot);
  if (rt->TuiView) {
    Tui_SetModelProfile(rt->TuiView, next->Harness->Config.ModelInfo.Id,
                        next->Harness->Config.Stream.Profile);
    Tui_LoadStartupContext(rt->TuiView, next->Project->WorkingDirectory);
    Frontend_SyncSessionTitle(rt);
    u32 count = 0;
    TuiCommandSpec* commands = Frontend_CommandCatalog(rt, &scratch, &count);
    Tui_SetCommands(rt->TuiView, commands, count);
  }
  ArenaRelease(&scratch);
  return result;
}

SessionResult Frontend_OpenSession(Frontend* rt, Workspace* project, SessionLog log,
                                   DurableId id, AppSessionOptions* options) {
  if (rt->Session && Atomic_LoadI32(&rt->Session->Harness->Running)) {
    SessionLog_Close(&log);
    if (rt->Session->Project != project) Workspace_Destroy(project);
    return SessionResult_Error(SessionStatus::Busy, SVL("the current session is running"));
  }
  options->Ask = Frontend_AskUser(rt);
  options->Interactive = rt->Interactive;
  AppSession* next = nullptr;
  SessionResult result =
      AppSession_Open(rt->App, project, log, id, *options, &rt->CommandMem, &next);
  if (SessionResult_IsOk(result)) result = ActivateSession(rt, next);
  if (!SessionResult_IsOk(result)) {
    AppSession_Close(next);
    if (!rt->Session || rt->Session->Project != project) Workspace_Destroy(project);
  }
  return result;
}

bool Frontend_PersistSettings(Frontend* rt) {
  if (!rt || !rt->Session || !rt->Session->Harness || !rt->Session->ProviderInfo) return false;
  const AgentHarnessConfig& config = rt->Session->Harness->Config;
  if (!config.ModelInfo.Id.Length) return false;

  Arena scratch = ArenaCreate((usize)8 << 20);
  AppSettings settings = rt->App->Settings;
  settings.Provider = rt->Session->ProviderInfo->Id;
  settings.Model = config.ModelInfo.Id;
  settings.Profile = rt->Session->PreferredProfile;
  settings.Retry = config.Retry;
  settings.TurnLimit = config.TurnLimit;
  if (rt->Session->Prompt) {
    settings.Skills = rt->Session->Prompt->SettingsSkillPaths;
    settings.PromptTemplates = rt->Session->Prompt->SettingsPromptTemplatePaths;
  }
  bool saved = AppSettings_Save(&scratch, rt->App->SettingsPath, &settings);
  ArenaRelease(&scratch);
  return saved;
}

void Frontend_WarnSandbox(Frontend* rt) {
  AppSession* session = rt->Session;
  if (session->SandboxWarned ||
      AgentHarness_GetPermissionMode(session->Harness) == AgentPermissionMode::Yolo)
    return;
  const AgentHarnessConfig& config = session->Harness->Config;
  bool hasShell = false;
  for (u32 i = 0; i < config.ToolCount && !hasShell; i++)
    hasShell = StrView_EqCStr(config.Tools[i].Name, "shell") ||
               StrView_EqCStr(config.Tools[i].Name, "persistent_shell");
  if (!hasShell) return;
  session->SandboxWarned = true;
  Arena scratch = ArenaCreate();
  ExecSandbox sandbox;
  ShellSandbox_Resolve(&scratch, &session->Shell, false, &sandbox);
  StrView warning = Exec_SandboxWarning(&scratch, &sandbox);
  if (warning.Length && !rt->TuiView) {
    fprintf(stderr, "warning: %.*s\n", (int)warning.Length, warning.Data);
  } else if (warning.Length) {
    StrBuf message = StrBuf_Make(&scratch, warning.Length + 9);
    StrBuf_AppendCStr(&message, "warning: ");
    StrBuf_Append(&message, warning);
    Tui_CommandNotice(rt->TuiView, StrBuf_View(&message));
  }
  ArenaRelease(&scratch);
}

bool Frontend_CommitPermissionMode(Frontend* rt, AgentPermissionMode mode) {
  if (!rt || !rt->Session) return false;
  rt->App->Settings.PermissionMode = mode;
  if (rt->TuiView)
    Tui_SetPermissionMode(rt->TuiView, TuiBridge_ToTuiPermissionMode(mode),
                          rt->App->Settings.YoloAcknowledged);
  Frontend_WarnSandbox(rt);
  return Frontend_PersistSettings(rt);
}

bool Frontend_RefreshPermissionReviewer(Frontend* rt) {
  if (!rt || !rt->Session || !rt->Session->Harness || !rt->Session->ProviderInfo) return false;
  StrView modelId = {};
  rt->Session->Harness->Config.PermissionReviewer = PermissionReviewer_ForProvider(
      &rt->Session->Mem, rt->App->ModelCatalog, rt->Session->ProviderInfo,
      Frontend_ReviewerOverride(rt), rt->Session->Harness->Config.ProviderImpl,
      rt->Session->Harness->Config.AuthUser, rt->Session->Harness->Config.ResolveAuth,
      &modelId);
  rt->Session->Harness->Config.PermissionReviewerModel = modelId;
  AgentPermissionEngine_InvalidateReviews(&rt->Session->Harness->Permissions);
  return modelId.Length != 0;
}

AppCommandDispatchResult Frontend_DispatchCommand(Frontend* rt, StrView input,
                                                  const AppCommandHandlers* handlers,
                                                  const AppCommandUx* ux) {
  ArenaReset(&rt->CommandMem);
  ArenaTrim(&rt->CommandMem, (usize)256 << 10);
  rt->PendingPrompt = StrView{};
  return AppCommand_Dispatch(input, handlers, ux);
}

AppCommandHandlerResult ReturnToCommandPalette(Frontend* rt) {
  if (rt->TuiView) Tui_OpenCommandPalette(rt->TuiView);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrView{}};
}

StrView PromptContextReport(Arena* arena, const PromptContext* context,
                            bool hasProjectResources, bool projectTrusted, StrView heading) {
  StrBuf message = StrBuf_Make(arena, 256);
  StrBuf_Append(&message, heading);
  StrBuf_AppendCStr(&message, "\nSystem prompt: ");
  StrBuf_Append(&message, context->SystemPromptSource.Length ? context->SystemPromptSource
                                                             : SVL("built-in"));
  StrBuf_AppendCStr(&message, "\nAppend system prompt: ");
  StrBuf_Append(&message,
                context->AppendPromptSource.Length ? context->AppendPromptSource : SVL("none"));
  StrBuf_AppendCStr(&message, "\nProject prompt resources: ");
  StrBuf_AppendCStr(&message, !hasProjectResources ? "not present"
                              : projectTrusted     ? "enabled"
                                                   : "disabled (project untrusted)");
  if (context->ContextFiles.Count) {
    StrBuf_AppendCStr(&message, "\nProject instructions:");
    for (u32 i = 0; i < context->ContextFiles.Count; i++) {
      StrBuf_AppendCStr(&message, "\n- ");
      StrBuf_Append(&message, context->ContextFiles.Data[i].Path);
    }
  } else {
    StrBuf_AppendCStr(&message, "\nProject instructions: none");
  }
  StrBuf_AppendCStr(&message, "\nMemory wiki: ");
  if (context->MemoryPages.Length) {
    StrBuf_Append(&message, context->MemoryPages);
    StrBuf_AppendCStr(&message, " (");
    StrBuf_AppendU64(&message, context->MemoryPageCount);
    StrBuf_AppendCStr(&message, context->MemoryPageCount == 1 ? " page)" : " pages)");
  } else {
    StrBuf_AppendCStr(&message, "off");
  }
  return StrBuf_View(&message);
}

void EmitPromptDiagnostics(const PromptContext* context, const AppCommandUx* ux) {
  if (!context || !ux) return;
  Arena scratch = ArenaCreate((usize)4 << 20);
  for (u32 i = 0; i < context->Diagnostics.Count; i++) {
    const PromptDiagnostic& diagnostic = context->Diagnostics.Data[i];
    StrBuf message =
        StrBuf_Make(&scratch, diagnostic.Path.Length + diagnostic.Message.Length + 24);
    if (diagnostic.Severity == PromptDiagnosticSeverity::Warning)
      StrBuf_AppendCStr(&message, "warning: ");
    if (diagnostic.Path.Length) {
      StrBuf_Append(&message, diagnostic.Path);
      StrBuf_AppendCStr(&message, ": ");
    }
    StrBuf_Append(&message, diagnostic.Message);
    if (diagnostic.Severity == PromptDiagnosticSeverity::Error)
      EmitCommandError(ux, StrBuf_View(&message));
    else EmitCommandNotice(ux, StrBuf_View(&message));
    ArenaReset(&scratch);
  }
  ArenaRelease(&scratch);
}

void PrintPromptDiagnostics(const PromptContext* context) {
  if (!context) return;
  for (u32 i = 0; i < context->Diagnostics.Count; i++) {
    const PromptDiagnostic& diagnostic = context->Diagnostics.Data[i];
    fprintf(stderr, "%s%.*s%s%.*s\n",
            diagnostic.Severity == PromptDiagnosticSeverity::Warning ? "warning: " : "error: ",
            (int)diagnostic.Path.Length, diagnostic.Path.Data,
            diagnostic.Path.Length ? ": " : "", (int)diagnostic.Message.Length,
            diagnostic.Message.Data);
  }
}
