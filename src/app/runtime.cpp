#include "app/runtime.h"

#include <stdio.h>

#include "app/plain_select.h"
#include "app/freehand_context.h"
#include "app/memory.h"
#include "app/permission_reviewer.h"
#include "app/settings.h"
#include "app/tui_bridge.h"
#include "base/sysinfo.h"
#include "base/thread.h"
#include "tools/fs.h"

volatile i32 g_abort = 0;
AgentHarness* g_activeHarness = nullptr;

SessionResult RunHarnessPrompt(AgentHarness* harness, StrView prompt) {
  g_activeHarness = harness;
  SessionResult result = AgentHarness_Run(harness, prompt);
  g_activeHarness = nullptr;
  return result;
}

static void ShellDirectoryChanged(void* user, const AppSessionContext* session) {
  ShellDirectoryExtension* state = (ShellDirectoryExtension*)user;
  ArenaReset(&state->Mem);
  state->Shell->Directory = StrView_Dup(&state->Mem, session->ArtifactDirectory);

  u32 rootCount = 0;
  if (session->WorkingDirectory.Length)
    state->WritableRoots[rootCount++] =
        StrView_Dup(&state->Mem, session->WorkingDirectory);
  if (session->ArtifactDirectory.Length)
    state->WritableRoots[rootCount++] = state->Shell->Directory;
  if (state->Memory && state->Memory->Enabled && state->Memory->Pages.Length)
    state->WritableRoots[rootCount++] =
        StrView_Dup(&state->Mem, state->Memory->Pages);
  state->Shell->WritableRoots = state->WritableRoots;
  state->Shell->WritableRootCount = rootCount;

  u32 deniedCount = 0;
  StrView home = Sys_HomeDir(&state->Mem);
  if (home.Length) {
    state->DeniedReadPaths[deniedCount++] =
        Fs_Join(&state->Mem, home, SVL(".clippi/auth.json"));
    state->DeniedReadPaths[deniedCount++] =
        Fs_Join(&state->Mem, home, SVL(".ssh"));
    state->DeniedReadPaths[deniedCount++] =
        Fs_Join(&state->Mem, home, SVL(".aws"));
  }
  state->Shell->DeniedReadPaths = state->DeniedReadPaths;
  state->Shell->DeniedReadPathCount = deniedCount;
  state->Shell->SandboxEnabled = true;
}

static void ShellDirectoryShutdown(void* user) {
  ShellDirectoryExtension* state = (ShellDirectoryExtension*)user;
  state->Shell->Directory = {};
  state->Shell->WritableRoots = nullptr;
  state->Shell->WritableRootCount = 0;
  state->Shell->DeniedReadPaths = nullptr;
  state->Shell->DeniedReadPathCount = 0;
  state->Shell->SandboxEnabled = false;
  ArenaRelease(&state->Mem);
}

AppExtension ShellDirectoryExtension_Make(ShellDirectoryExtension* state,
                                          ShellToolContext* shell,
                                          MemoryExtension* memory) {
  *state = {};
  state->Shell = shell;
  state->Memory = memory;
  state->Mem = ArenaCreate((usize)1 << 20);
  AppExtension extension = {};
  extension.User = state;
  extension.SessionChanged = ShellDirectoryChanged;
  extension.Shutdown = ShellDirectoryShutdown;
  return extension;
}

void RuntimeAnnounceSession(InteractiveRuntime* rt, StrView projectKey,
                            DurableId sessionId) {
  if (!rt) return;
  rt->SessionGeneration++;
  Arena scratch = ArenaCreate((usize)1 << 20);
  if (rt->Extensions) {
    AppSessionContext session = {};
    session.ProjectKey = projectKey;
    session.WorkingDirectory = rt->WorkingDirectory;
    session.Interactive = rt->Interactive;
    if (rt->JsonlSessions) {
      session.SessionId = DurableId_View(&sessionId);
      session.TranscriptPath = JsonlRepository_SessionPath(
          &scratch, rt->JsonlSessions, projectKey, sessionId);
      session.ArtifactDirectory = JsonlRepository_SessionDir(
          &scratch, rt->JsonlSessions, projectKey, sessionId);
    }
    AppExtensions_SessionChanged(rt->Extensions, &session);
  }
  if (rt->Prompt && rt->Harness) {
    StrBuf promptError = StrBuf_Make(&scratch, 160);
    RuntimeRebuildPrompt(rt, &promptError);
  }
  ArenaRelease(&scratch);
}

void RuntimeSyncSessionTitle(InteractiveRuntime* rt) {
  if (!rt || !rt->TuiView || !rt->Harness) return;
  Arena scratch = ArenaCreate((usize)1 << 20);
  SessionInfo info = {};
  bool ok = SessionResult_IsOk(
      AgentHarness_DescribeSession(&scratch, rt->Harness, &info));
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

RuntimeInputResult RuntimeSelect(InteractiveRuntime* rt, StrView title,
                                 const StrView* options, u32 optionCount,
                                 u32* selected, u32 initialSelection,
                                 StrView category) {
  if (rt->TuiView) {
    TuiModalResult result =
        Tui_Select(rt->TuiView, title, options, optionCount, selected,
                   initialSelection, category);
    if (result == TuiModalResult::Confirmed)
      return RuntimeInputResult::Confirmed;
    if (result == TuiModalResult::Back) return RuntimeInputResult::Back;
    return RuntimeInputResult::Cancelled;
  }
  return Plain_Select(title, options, optionCount, selected)
             ? RuntimeInputResult::Confirmed
             : RuntimeInputResult::Cancelled;
}

RuntimeInputResult RuntimeReadText(InteractiveRuntime* rt, Arena* arena,
                                   StrView title, StrView prompt,
                                   StrView initial, StrView* out,
                                   StrView category, TextInputMode mode) {
  *out = {};
  if (rt->TuiView) {
    TuiModalResult result =
        Tui_ReadText(rt->TuiView, arena, title, prompt, initial, out, category, mode);
    if (result == TuiModalResult::Back) return RuntimeInputResult::Back;
    if (result != TuiModalResult::Confirmed)
      return RuntimeInputResult::Cancelled;
    return RuntimeInputResult::Confirmed;
  }

  char buffer[8194] = {};
  StrView value = {};
  if (title.Length && !StrView_Eq(title, prompt))
    printf("%.*s\n", (int)title.Length, title.Data);
  bool failed = false;
  bool confirmed =
      Plain_ReadText(prompt, buffer, (u32)sizeof(buffer), &value, mode, &failed);
  if (confirmed) *out = StrView_Dup(arena, value);
  Memory_Zero(buffer, sizeof(buffer));
  return confirmed ? RuntimeInputResult::Confirmed
                   : failed ? RuntimeInputResult::Failed : RuntimeInputResult::Cancelled;
}

static bool ReadAskAnswer(InteractiveRuntime* rt, Arena* arena,
                          const AgentAskRequest* request, StrView category,
                          AgentAskResponse* out, bool* back) {
  StrView answer = {};
  RuntimeInputResult result =
      RuntimeReadText(rt, arena, request->Question, SVL("Your answer"), StrView{},
                      &answer, category);
  *back = result == RuntimeInputResult::Back;
  if (result != RuntimeInputResult::Confirmed || StrView_Trim(answer).Length == 0) {
    out->Status = AgentAskStatus::Declined;
    return false;
  }
  out->Status = AgentAskStatus::Answered;
  out->ChoiceIndex = request->ChoiceCount;
  out->Answer = answer;
  return true;
}

static bool RuntimeAskUserImpl(void* user, Arena* arena,
                               const AgentAskRequest* request,
                               AgentAskResponse* out) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  if (!rt || !rt->Interactive || request->Question.Length == 0) return false;
  StrView category =
      request->Category.Length ? request->Category : SVL("Question");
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
      RuntimeInputResult result = RuntimeSelect(rt, request->Question, options,
                                                optionCount, &selected, initial, category);
      if (result != RuntimeInputResult::Confirmed) {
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

AgentAskUser RuntimeAskUser(InteractiveRuntime* rt) {
  AgentAskUser ask = {};
  ask.User = rt;
  ask.Ask = RuntimeAskUserImpl;
  return ask;
}

volatile i32* RuntimeBeginOperation(InteractiveRuntime* rt, const AppCommandUx* ux,
                                    StrView label, bool yieldsToInput) {
  Atomic_StoreI32(&g_abort, 0);
  if (rt->TuiView) {
    Tui_BeginOperation(rt->TuiView, label, yieldsToInput);
    return Tui_OperationAbort(rt->TuiView);
  }
  EmitCommandNotice(ux, label);
  return &g_abort;
}

void RuntimeSetOperationStatus(InteractiveRuntime* rt, const AppCommandUx* ux,
                               StrView status) {
  if (rt->TuiView)
    Tui_SetOperationStatus(rt->TuiView, status);
  else
    EmitCommandNotice(ux, status);
}

bool RuntimeEndOperation(InteractiveRuntime* rt) {
  if (rt->TuiView) return Tui_EndOperation(rt->TuiView);
  return Atomic_LoadI32(&g_abort) != 0;
}

AppCommandHandlerResult CommandResult(SessionResult result, StrView successMessage) {
  return AppCommandHandlerResult{
      SessionResult_IsOk(result) ? AppCommandHandlerStatus::Success
                                 : AppCommandHandlerStatus::Failed,
      SessionResult_IsOk(result) ? successMessage : result.Message};
}

AppCommandHandlerResult RuntimeOwnedFailure(InteractiveRuntime* rt, StrView message) {
  return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                 StrView_Dup(&rt->CommandMem, message)};
}

void InteractiveRuntime_Init(InteractiveRuntime* rt, Arena* mem) {
  *rt = InteractiveRuntime{};
  rt->Mem = mem;
  rt->CommandMem = ArenaCreate((usize)16 << 20);
}

void InteractiveRuntime_Release(InteractiveRuntime* rt) {
  ArenaRelease(&rt->CommandMem);
}

void RuntimeSetPromptOptions(InteractiveRuntime* rt,
                             const PromptContextOptions* options) {
  FFI(!rt || !options);
  rt->PromptOptions = *options;
  rt->PromptOptions.ContextPath = {};
  if (!rt->Prompt) return;
  rt->PromptOptions.SettingsSkillPaths =
      rt->Prompt->SettingsSkillPaths.Data;
  rt->PromptOptions.SettingsSkillPathCount =
      rt->Prompt->SettingsSkillPaths.Count;
  rt->PromptOptions.SettingsPromptTemplatePaths =
      rt->Prompt->SettingsPromptTemplatePaths.Data;
  rt->PromptOptions.SettingsPromptTemplatePathCount =
      rt->Prompt->SettingsPromptTemplatePaths.Count;
}

StrView RuntimeMemoryStore(const InteractiveRuntime* rt, bool enabled) {
  return enabled && rt && rt->Memory ? rt->Memory->Store : StrView{};
}

bool RuntimeRebuildPrompt(InteractiveRuntime* rt, StrBuf* error) {
  if (!rt || !rt->Prompt || !rt->Harness) return false;
  PromptContextOptions options = rt->PromptOptions;
  options.MemoryStore = RuntimeMemoryStore(rt, rt->MemoryEnabled);
  options.NoVision = !Model_SupportsVision(&rt->CurrentModel);
  if (rt->FreehandContext) options.ContextPath = rt->FreehandContext->ContextPath;
  PromptContext next = {};
  if (!PromptContext_Build(&options, &next, error)) return false;
  PromptContext previous = *rt->Prompt;
  *rt->Prompt = next;
  RuntimeSetPromptOptions(rt, &options);
  rt->Harness->Config.SystemPrompt = rt->Prompt->SystemPrompt;
  PromptContext_Release(&previous);
  return true;
}

bool RuntimePersistSettings(InteractiveRuntime* rt) {
  if (!rt || !rt->Harness || !rt->ProviderInfo || !rt->CurrentModel.Id.Length)
    return false;

  Arena scratch = ArenaCreate((usize)8 << 20);
  AppSettings settings = {};
  settings.Provider = rt->ProviderInfo->Id;
  settings.Model = rt->CurrentModel.Id;
  settings.DefaultTrust = rt->DefaultTrust;
  settings.Profile = rt->PreferredProfile;
  settings.Retry = rt->Harness->Config.Retry;
  settings.TurnLimit = rt->Harness->Config.TurnLimit;
  settings.PermissionMode = rt->PermissionModeOverridden
                                ? rt->PersistedPermissionMode
                                : rt->PermissionMode;
  settings.PermissionReviewerModels = rt->PermissionReviewerModels;
  settings.YoloAcknowledged = rt->YoloAcknowledged;
  settings.Theme = rt->Theme;
  settings.Memory = rt->MemoryEnabled;
  settings.DreamModel = rt->DreamModel;
  settings.HasCacheIdleMinutes = rt->HasCacheIdleMinutes;
  settings.CacheIdleMinutes = rt->CacheIdleMinutes;
  settings.ProvidersJson = rt->ProvidersJson;
  if (rt->Prompt) {
    settings.Skills = rt->Prompt->SettingsSkillPaths;
    settings.PromptTemplates = rt->Prompt->SettingsPromptTemplatePaths;
  }
  bool saved = AppSettings_Save(&scratch, rt->SettingsPath, &settings);
  ArenaRelease(&scratch);
  return saved;
}

bool RuntimeCommitPermissionMode(InteractiveRuntime* rt,
                                 AgentPermissionMode mode) {
  if (!rt) return false;
  rt->PermissionMode = mode;
  rt->PersistedPermissionMode = mode;
  rt->PermissionModeOverridden = false;
  if (rt->TuiView)
    Tui_SetPermissionMode(rt->TuiView, TuiBridge_ToTuiPermissionMode(mode),
                          rt->YoloAcknowledged);
  return RuntimePersistSettings(rt);
}

bool RuntimeRefreshPermissionReviewer(InteractiveRuntime* rt) {
  if (!rt || !rt->Mem || !rt->Harness || !rt->ProviderInfo) return false;
  StrView modelId = {};
  rt->Harness->Config.PermissionReviewer = PermissionReviewer_ForProvider(
      rt->Mem, rt->ModelCatalog, rt->ProviderInfo, RuntimeReviewerOverride(rt),
      rt->Harness->Config.ProviderImpl, rt->Harness->Config.AuthUser,
      rt->Harness->Config.ResolveAuth, &modelId);
  rt->Harness->Config.PermissionReviewerModel = modelId;
  AgentPermissionEngine_InvalidateReviews(&rt->Harness->Permissions);
  return modelId.Length != 0;
}

AppCommandDispatchResult RuntimeDispatchCommand(InteractiveRuntime* rt, StrView input,
                                                const AppCommandHandlers* handlers,
                                                const AppCommandUx* ux) {
  ArenaReset(&rt->CommandMem);
  ArenaTrim(&rt->CommandMem, (usize)256 << 10);
  rt->PendingPrompt = StrView{};
  return AppCommand_Dispatch(input, handlers, ux);
}

AppCommandHandlerResult ReturnToCommandPalette(InteractiveRuntime* rt) {
  if (rt->TuiView) Tui_OpenCommandPalette(rt->TuiView);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrView{}};
}

StrView PromptContextReport(Arena* arena, const PromptContext* context,
                                   bool hasProjectResources,
                                   bool projectTrusted, StrView heading) {
  StrBuf message = StrBuf_Make(arena, 256);
  StrBuf_Append(&message, heading);
  StrBuf_AppendCStr(&message, "\nSystem prompt: ");
  StrBuf_Append(&message, context->SystemPromptSource.Length
                             ? context->SystemPromptSource
                             : SVL("built-in"));
  StrBuf_AppendCStr(&message, "\nAppend system prompt: ");
  StrBuf_Append(&message, context->AppendPromptSource.Length
                             ? context->AppendPromptSource
                             : SVL("none"));
  StrBuf_AppendCStr(&message, "\nProject prompt resources: ");
  StrBuf_AppendCStr(&message, !hasProjectResources
                                 ? "not present"
                             : projectTrusted ? "enabled"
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

void EmitPromptDiagnostics(const PromptContext* context,
                                  const AppCommandUx* ux) {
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
    else
      EmitCommandNotice(ux, StrBuf_View(&message));
    ArenaReset(&scratch);
  }
  ArenaRelease(&scratch);
}

void PrintPromptDiagnostics(const PromptContext* context) {
  if (!context) return;
  for (u32 i = 0; i < context->Diagnostics.Count; i++) {
    const PromptDiagnostic& diagnostic = context->Diagnostics.Data[i];
    fprintf(stderr, "%s%.*s%s%.*s\n",
            diagnostic.Severity == PromptDiagnosticSeverity::Warning
                ? "warning: "
                : "error: ",
            (int)diagnostic.Path.Length, diagnostic.Path.Data,
            diagnostic.Path.Length ? ": " : "", (int)diagnostic.Message.Length,
            diagnostic.Message.Data);
  }
}
