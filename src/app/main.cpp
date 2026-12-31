#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/application.h"
#include "app/auth_flow.h"
#include "app/cli.h"
#include "app/config_paths.h"
#include "app/dream.h"
#include "app/frontend.h"
#include "app/hook_config.h"
#include "app/models_sync.h"
#include "app/project_trust.h"
#include "app/prompt_context.h"
#include "app/session_switch.h"
#include "app/settings.h"
#include "app/update.h"
#include "auth/store.h"
#include "base/arena.h"
#include "base/str.h"
#include "base/sysinfo.h"
#include "base/thread.h"
#include "net/http.h"
#include "term/term.h"
#include "tools/tools.h"
#include "tools/tool_select.h"
#include "tools/fs.h"
#include "session/jsonl_repository.h"
#include "session/memory_repository.h"

static volatile i32 cliInterrupt;

static void OnSigint(int) {
  Atomic_StoreI32(&cliInterrupt, 1);
}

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
struct FrontendGuard {
  Frontend* View;
  ~FrontendGuard() {
    UpdateCheck_Stop(&View->App->Update);
    Frontend_Release(View);
  }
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
  if (!Catalog_ResolveModel(catalog, arena, provider ? provider->Id : StrView{},
                            modelId, nullptr, &model)) {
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

static void PrintHelp() {
  printf(
      "Clippi - a tiny memory-efficient coding agent\n\n"
      "Usage: clippi [options]\n"
      "       clippi upgrade [--version X.Y.Z]\n"
      "                    Install the newest (or given) release over this copy\n"
      "       clippi models sync\n"
      "                    Download model limits and capabilities from models.dev\n\n"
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
      "/theme, /auth, /model, /handoff, /permissions, /skill:<name>, /clear,\n"
      "/exit.\n");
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
  if (parsed == CliParseStatus::ModelsSync) {
    signal(SIGINT, OnSigint);
    Http_GlobalInit();
    StrBuf message = StrBuf_Make(&arena, 256);
    bool synced = ModelsSync_Run(&arena, Fs_Parent(AppSettings_DefaultPath(&arena)),
                                 nullptr, nullptr, &cliInterrupt, &message);
    fprintf(synced ? stdout : stderr, "%.*s\n", (int)message.Length, message.Data);
    return synced ? 0 : 1;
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
    Frontend_EnableTerminal();
    DreamCommandLine dreamOptions = {};
    dreamOptions.Interrupt = &cliInterrupt;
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
  AppCatalog_Init(&modelCatalog, &arena, Fs_Parent(settingsPath));

  AppAuth appAuth(authPath, &modelCatalog);
  bool unknownProvider = false;
  AppSelection selected = Application_LoadSelection(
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

  Application app = {};
  app.Mem = &arena;
  app.Settings = selected.Settings;
  app.SettingsPath = settingsPath;
  app.AgentDirectory = Fs_Parent(settingsPath);
  app.TrustPath = ProjectTrust_DefaultPath(&arena);
  app.AuthPath = authPath;
  app.HookPath = HookConfig_DefaultPath(&arena);
  app.Auth = &appAuth;
  app.ModelCatalog = &modelCatalog;
  app.Sessions = &sessions;
  app.JsonlSessions = cli.NoSession ? nullptr : &jsonlRepository;
  app.TrustOverride = cli.TrustOverride;
  if (cli.TrajectoryPath) app.TrajectoryPath = SV(cli.TrajectoryPath);

  Frontend frontend = {};
  Frontend_Init(&frontend, &app, &cliInterrupt);
  FrontendGuard guard = {&frontend};
  frontend.Interactive = !cli.OnePrompt && Term_IsInteractive();
  AppSessionOptions options = {};
  options.PermissionMode = cli.HasPermissionModeOverride
                               ? cli.PermissionModeOverride : app.Settings.PermissionMode;
  if (!frontend.Interactive && options.PermissionMode == AgentPermissionMode::Yolo &&
      !app.Settings.YoloAcknowledged)
    fprintf(stderr, "YOLO enabled: Clippi permission checks disabled\n");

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
    workingDirectory = resolvedResume.WorkingDirectory;
    projectKey = resolvedResume.ProjectKey;
  }
  bool projectTrusted = false;
  bool hasProjectResources = false;
  SessionResult trust = ResolveWorkspaceTrust(&frontend, &arena, workingDirectory,
                                              &projectTrusted, &hasProjectResources);
  if (!SessionResult_IsOk(trust)) {
    fprintf(stderr, "error: %.*s\n", (int)trust.Message.Length, trust.Message.Data);
    return 1;
  }

  Tool allTools[] = {ShellTool(), PersistentShellTool(), AskUserTool()};
  u32 allToolCount = sizeof(allTools) / sizeof(allTools[0]);
  ToolSelection& toolSelection = app.Tools;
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
  PromptContextOptions& promptOptions = options.Prompt;
  promptOptions.NoContextFiles = cli.NoContextFiles;
  promptOptions.NoSkills = cli.NoSkills;
  promptOptions.NoPromptTemplates = cli.NoPromptTemplates;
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
  SessionLog sessionLog = {};
  SessionInfo sessionInfo = {};
  SessionResult sessionResult = {};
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
    if (SessionResult_IsOk(sessionResult)) resolvedResumeId = items.Data[0].SessionId;
  }
  if (DurableId_IsSet(resolvedResumeId)) {
    SessionOpenOptions open = {};
    open.SessionId = resolvedResumeId;
    open.ProjectKey = projectKey;
    open.Writable = true;
    sessionResult =
        sessions.Open(sessions.Ctx, &arena, &open, &sessionLog, &sessionInfo);
  }
  if (!SessionResult_IsOk(sessionResult)) {
    fprintf(stderr, "error: session startup failed: %.*s\n",
            (int)sessionResult.Message.Length, sessionResult.Message.Data);
    return 1;
  }

  bool restored = sessionInfo.CurrentProvider.Length && sessionInfo.CurrentModel.Length;
  options.ProviderInfo = selected.ProviderInfo;
  StrView modelId = selected.ModelId;
  if (restored) {
    if (!cli.ProviderOverride)
      options.ProviderInfo = Catalog_FindProvider(&modelCatalog, sessionInfo.CurrentProvider);
    if (!options.ProviderInfo) {
      fprintf(stderr, "error: session uses unavailable provider '%.*s'\n",
              (int)sessionInfo.CurrentProvider.Length, sessionInfo.CurrentProvider.Data);
      SessionLog_Close(&sessionLog);
      return 1;
    }
    if (cli.ModelOverride)
      modelId = SV(cli.ModelOverride);
    else
      modelId = StrView_Eq(options.ProviderInfo->Id, sessionInfo.CurrentProvider)
                    ? sessionInfo.CurrentModel : options.ProviderInfo->DefaultModel;
  }
  if (!ResolveModelAndProfile(&arena, &modelCatalog, options.ProviderInfo, modelId,
                              app.Settings.Profile, cli.HasEffortOverride, cli.EffortOverride,
                              !restored, &options.ModelInfo, &options.Preference, &options.Profile)) {
    SessionLog_Close(&sessionLog);
    return 1;
  }
  if (!cli.ContinueSession && !cli.ResumeSession) {
    SessionCreateOptions create = {};
    create.ProjectKey = projectKey;
    create.WorkingDirectory = workingDirectory;
    sessionResult = sessions.Create(sessions.Ctx, &arena, &create, &sessionLog, &sessionInfo);
    if (!SessionResult_IsOk(sessionResult)) {
      fprintf(stderr, "error: session startup failed: %.*s\n",
              (int)sessionResult.Message.Length, sessionResult.Message.Data);
      return 1;
    }
  }
  Workspace* project = Workspace_Create(projectKey, workingDirectory,
      memoryAvailable ? memoryStore : StrView{}, projectTrusted, hasProjectResources, cli.TrustOverride);
  options.Retry = app.Settings.Retry;
  options.TurnLimit = app.Settings.TurnLimit;
  if (cli.HasMaxTurnsOverride) {
    options.TurnLimit.Enabled = cli.MaxTurnsOverride != 0;
    options.TurnLimit.MaxTurns = cli.MaxTurnsOverride;
  }
  options.PersistModel = !restored || cli.ModelOverride || cli.ProviderOverride || cli.HasEffortOverride;
  SessionResult opened = Frontend_OpenSession(&frontend, project, sessionLog,
                                              sessionInfo.SessionId, &options);
  if (!SessionResult_IsOk(opened)) {
    fprintf(stderr, "error: session startup failed: %.*s\n", (int)opened.Message.Length,
            opened.Message.Data);
    return 1;
  }
  int status = cli.OnePrompt ? Frontend_Print(&frontend, resolvedPrompt, cli.JsonMode)
                             : Frontend_Interact(&frontend);
  MaybeReportMem();
  return status;
}
