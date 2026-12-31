#include "app/session.h"

#include "app/atif.h"
#include "app/hook_extension.h"
#include "app/memory.h"
#include "app/permission_reviewer.h"
#include "app/working_context.h"
#include "base/sysinfo.h"
#include "tools/fs.h"

static void SyncWritableRoots(AppSession* session) {
  ShellToolContext& shell = session->Shell;
  shell.WritableRoots = session->WritableRoots;
  shell.WritableRootCount = 0;
  if (shell.WorkingDirectory.Length)
    session->WritableRoots[shell.WritableRootCount++] = shell.WorkingDirectory;
  const MemoryExtension* memory = session->Memory;
  if (memory && memory->Enabled && memory->Pages.Length)
    session->WritableRoots[shell.WritableRootCount++] = memory->Pages;
}

void AppSession_SetMemoryEnabled(AppSession* session, bool enabled) {
  MemoryExtension_SetEnabled(session->Memory, enabled);
  SyncWritableRoots(session);
}

static void ConfigureShell(AppSession* session, const Application* app,
                           StrView artifactDirectory) {
  ShellToolContext& shell = session->Shell;
  shell.WorkingDirectory = session->Project->WorkingDirectory;
  shell.Directory = artifactDirectory;
  shell.Permissions = &session->Harness->Permissions;
  shell.SandboxEnabled = true;
  shell.NetworkOnApproval = app->Settings.NetworkOnApproval;
  SyncWritableRoots(session);
  Arena* mem = &session->Mem;
  StrView home = Sys_HomeDir(mem);
  if (!home.Length) return;
  StrView* denied = ArenaPushArray(mem, StrView, 3);
  denied[0] = Fs_Join(mem, home, SVL(".clippi/auth.json"));
  denied[1] = Fs_Join(mem, home, SVL(".ssh"));
  denied[2] = Fs_Join(mem, home, SVL(".aws"));
  shell.DeniedReadPaths = denied;
  shell.DeniedReadPathCount = 3;
}

void AppSession_CommitPrompt(AppSession* session, const PromptContextOptions& options,
                             PromptContext* previous) {
  const PromptContext& prompt = *session->Prompt;
  PromptContextOptions& saved = session->PromptOptions;
  saved = options;
  saved.ContextPath = {};
  saved.SettingsSkillPaths = prompt.SettingsSkillPaths.Data;
  saved.SettingsSkillPathCount = prompt.SettingsSkillPaths.Count;
  saved.SettingsPromptTemplatePaths = prompt.SettingsPromptTemplatePaths.Data;
  saved.SettingsPromptTemplatePathCount = prompt.SettingsPromptTemplatePaths.Count;
  session->Harness->Config.SystemPrompt = prompt.SystemPrompt;
  PromptContext_Release(previous);
}

bool AppSession_RebuildPrompt(AppSession* session, StrBuf* error) {
  if (!session || !session->Prompt || !session->Harness) return false;
  PromptContextOptions options = session->PromptOptions;
  options.MemoryStore =
      session->Memory && session->Memory->Enabled ? session->Memory->Store : StrView{};
  options.NoVision = !Model_SupportsVision(&session->Harness->Config.ModelInfo);
  if (session->WorkingContext) options.ContextPath = session->WorkingContext->ContextPath;
  PromptContext previous = *session->Prompt;
  if (!PromptContext_Build(&options, session->Prompt, error)) {
    *session->Prompt = previous;
    return false;
  }
  AppSession_CommitPrompt(session, options, &previous);
  return true;
}

static bool Register(AppSession* session, AppExtension extension) {
  if (AppExtensions_Add(&session->Extensions, &extension)) return true;
  if (extension.Shutdown) extension.Shutdown(extension.User);
  return false;
}

static bool AttachExtensions(AppSession* session, const Application* app) {
  Arena* mem = &session->Mem;
  AgentHarness* harness = session->Harness;
  if (session->Project->MemoryStore.Length) {
    session->Memory = ArenaPushStruct(mem, MemoryExtension);
    MemoryExtension_Init(session->Memory, harness, session->Project->MemoryStore,
                         app->Settings.Memory);
    if (!Register(session, MemoryExtension_Make(session->Memory))) return false;
  }
  session->WorkingContext = ArenaPushStruct(mem, WorkingContextExtension);
  WorkingContext_Init(session->WorkingContext, &harness->Config, &app->Settings.ModelHandoff);
  if (!Register(session, WorkingContext_Make(session->WorkingContext))) return false;
  if (app->HookPath.Length) {
    HookExtension* hooks = ArenaPushStruct(mem, HookExtension);
    HookExtension_Init(hooks, mem, app->HookPath, app->JsonlSessions != nullptr, harness);
    if (hooks->Config.CommandCount && !Register(session, HookExtension_Make(hooks)))
      return false;
  }
  if (app->TrajectoryPath.Length) {
    AtifExtension* atif = ArenaPushStruct(mem, AtifExtension);
    StrView path = Fs_Join(mem, session->Project->WorkingDirectory, app->TrajectoryPath);
    AtifExtension_Init(atif, path, SVL(CLIPPI_VERSION), harness->Config.ModelInfo.Id);
    if (!Register(session, AtifExtension_Make(atif))) return false;
  }
  harness->Config.Hooks = AppExtensions_Hooks(&session->Extensions);
  return true;
}

static SessionResult InitializeSession(AppSession* session, const Application* app,
                                       SessionLog log, DurableId id,
                                       const AppSessionOptions& options, Arena* errors) {
  Arena* mem = &session->Mem;
  Workspace* project = session->Project;
  AgentHarness* harness = session->Harness;
  session->ProviderInfo = options.ProviderInfo;
  session->PreferredProfile = options.Preference;
  session->PersistentShell = PersistentShellManager_Create();
  PersistentShellToolContext* persistent = ArenaPushStruct(mem, PersistentShellToolContext);
  *persistent = {session->PersistentShell, &session->Shell};
  AskUserToolContext* ask = ArenaPushStruct(mem, AskUserToolContext);
  *ask = {options.Ask, &harness->Permissions};
  Tool available[] = {ShellTool(&session->Shell), PersistentShellTool(persistent),
                      AskUserTool(ask)};
  constexpr u32 count = sizeof(available) / sizeof(available[0]);
  Tool* tools = ArenaPushArray(mem, Tool, count);
  AgentHarnessConfig config = {};
  config.Tools = tools;
  config.ToolCount = ToolSelect_Apply(available, count, &app->Tools, tools);
  config.ModelInfo = Model_Dup(mem, options.ModelInfo);
  config.ProviderImpl =
      App_CreateProvider(mem, session->ProviderInfo, &config.ModelInfo, app->Auth);
  config.Stream.Profile = options.Profile;
  config.ToolExec = ToolExecution::Parallel;
  config.Retry = options.Retry;
  config.TurnLimit = options.TurnLimit;
  config.PermissionMode = options.PermissionMode;
  config.WorkingDirectory = project->WorkingDirectory;
  config.AskUser = options.Ask;
  config.AuthUser = app->Auth;
  config.ResolveAuth = AppAuth_Resolve;
  config.PermissionReviewer = PermissionReviewer_ForProvider(
      mem, app->ModelCatalog, session->ProviderInfo,
      ProviderModelChoice_Find(&app->Settings.PermissionReviewerModels,
                               session->ProviderInfo->Id),
      config.ProviderImpl, config.AuthUser, config.ResolveAuth,
      &config.PermissionReviewerModel);
  if (!config.PermissionReviewerModel.Length) {
    SessionLog_Close(&log);
    return SessionResult_Error(SessionStatus::InvalidState,
                               SVL("the session has no usable permission reviewer"));
  }
  SessionResult result = AgentHarness_Init(harness, log, &config);
  if (!SessionResult_IsOk(result)) return result;
  if (!AttachExtensions(session, app))
    return SessionResult_Error(SessionStatus::InvalidState,
                               SVL("session extension registry is full"));

  AppSessionContext context = {};
  context.ProjectKey = project->ProjectKey;
  context.WorkingDirectory = project->WorkingDirectory;
  context.Interactive = options.Interactive;
  if (app->JsonlSessions) {
    context.SessionId = DurableId_View(&id);
    context.TranscriptPath =
        JsonlRepository_SessionPath(mem, app->JsonlSessions, context.ProjectKey, id);
    context.ArtifactDirectory =
        JsonlRepository_SessionDir(mem, app->JsonlSessions, context.ProjectKey, id);
  }
  AppExtensions_SessionChanged(&session->Extensions, &context);
  ConfigureShell(session, app, context.ArtifactDirectory);
  session->PromptOptions = options.Prompt;
  session->PromptOptions.WorkingDirectory = project->WorkingDirectory;
  session->PromptOptions.ProjectTrusted = project->ProjectTrusted;
  session->PromptOptions.AgentDirectory = app->AgentDirectory;
  session->PromptOptions.Tools = tools;
  session->PromptOptions.ToolCount = config.ToolCount;
  StrBuf error = StrBuf_Make(errors, 160);
  if (!AppSession_RebuildPrompt(session, &error))
    return SessionResult_Error(SessionStatus::IoError, StrBuf_View(&error));
  if (options.PersistModel)
    return AgentHarness_SetModel(harness, config.ModelInfo, config.ProviderImpl,
                                 options.Profile);
  return result;
}

SessionResult AppSession_Open(const Application* app, Workspace* project, SessionLog log,
                              DurableId id, const AppSessionOptions& options, Arena* errors,
                              AppSession** out) {
  *out = nullptr;
  if (!options.ProviderInfo || !log.ReadAll || !log.Append || !log.Writable ||
      !Model_RequestProfileIsValid(&options.ModelInfo, options.Profile)) {
    SessionLog_Close(&log);
    return SessionResult_Invalid("invalid session configuration");
  }
  Arena mem = ArenaCreate();
  AppSession* session = ArenaPushStruct(&mem, AppSession);
  *session = {};
  session->Mem = mem;
  session->Project = project;
  session->Harness = ArenaPushStruct(&session->Mem, AgentHarness);
  *session->Harness = {};
  session->Prompt = ArenaPushStruct(&session->Mem, PromptContext);
  *session->Prompt = {};
  SessionResult result = InitializeSession(session, app, log, id, options, errors);
  if (SessionResult_IsOk(result)) {
    *out = session;
  } else {
    result.Message = StrView_Dup(errors, result.Message);
    AppSession_Close(session);
  }
  return result;
}

void AppSession_Close(AppSession* session) {
  if (!session) return;
  FFI(Atomic_LoadI32(&session->Harness->Running));
  AppExtensions_Shutdown(&session->Extensions);
  PersistentShellManager_Destroy(session->PersistentShell);
  if (session->Harness->Initialized)
    FFI(!SessionResult_IsOk(AgentHarness_Close(session->Harness)));
  PromptContext_Release(session->Prompt);
  Arena mem = session->Mem;
  ArenaRelease(&mem);
}
