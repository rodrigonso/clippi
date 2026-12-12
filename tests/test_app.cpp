#include <stdio.h>
#include <string.h>

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#define TEST_APP_ASAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define TEST_APP_ASAN_ENABLED 1
#endif
#endif

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "app/config_paths.h"
#include "app/auth_flow.h"
#include "app/cli.h"
#include "app/commands.h"
#include "app/event_pump.h"
#include "app/permission_reviewer.h"
#include "app/plain_select.h"
#include "app/runtime.h"
#include "app/session_switch.h"
#include "app/settings.h"
#include "app/tui_bridge.h"
#include "llm/catalog.h"
#include "auth/store.h"
#include "base/arena.h"
#include "base/config_file.h"
#include "base/sysinfo.h"
#include "check.h"
#include "json/json.h"
#include "script_provider.h"
#include "session/metadata.h"
#include "session/memory_repository.h"
#include "tools/fs.h"

namespace {

void TestSessionProjectKey() {
  Arena arena = ArenaCreate();

  StrView a = SessionProjectKey(&arena, SVL("/home/dev/clippi"));
  StrView b = SessionProjectKey(&arena, SVL("/srv/build/clippi"));
  CHECK_ALL(!StrView_Eq(a, b), StrView_Contains(a, "clippi"),
            StrView_Contains(b, "clippi"));

  CHECK(StrView_Eq(a, SessionProjectKey(&arena, SVL("/home/dev/clippi"))));

  StrView odd = SessionProjectKey(&arena, SVL("/tmp/we ird:name*"));
  for (u32 i = 0; i < odd.Length; i++) {
    char c = odd.Data[i];
    bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    CHECK(ok);
  }

  StrView rooted = SessionProjectKey(&arena, SVL("/"));
  CHECK(rooted.Length > 0);

#if defined(_WIN32)
  CHECK(StrView_Eq(SessionProjectKey(&arena, SVL("C:\\Work\\Clippi")),
                   SessionProjectKey(&arena, SVL("c:/work/clippi"))));
  CHECK(StrView_Eq(SessionProjectKey(&arena, SVL("C:\\A\\proj")),
                   SessionProjectKey(&arena, SVL("c:\\a\\proj"))));
  CHECK(!StrView_Eq(SessionProjectKey(&arena, SVL("C:\\a\\proj")),
                    SessionProjectKey(&arena, SVL("C:\\b\\proj"))));
#endif

  ArenaRelease(&arena);
}

void TestProjectKeyComparison() {
  CHECK(SessionProjectKey_Eq(SVL("clippi-abc"), SVL("clippi-abc")));
  CHECK(!SessionProjectKey_Eq(SVL("clippi-abc"), SVL("clippi-abd")));
  CHECK(!SessionProjectKey_Eq(SVL("clippi-abc"), SVL("clippi-ab")));
#if defined(_WIN32)
  CHECK(SessionProjectKey_Eq(SVL("Clippi-abc"), SVL("clippi-abc")));
  CHECK(SessionProjectKey_Eq(SVL("MyProj-0011"), SVL("myproj-0011")));
#else
  CHECK(!SessionProjectKey_Eq(SVL("Clippi-abc"), SVL("clippi-abc")));
#endif
}

void TestConfigPaths() {  Arena arena = ArenaCreate();

  StrView root = ClippiDataRoot(&arena);
  StrView settings = ClippiDataPath(&arena, "settings.json");
  CHECK_ALL(StrView_Contains(root, ".clippi"),
            StrView_Contains(settings, ".clippi/settings.json"),
            settings.Length > root.Length,
            memcmp(settings.Data, root.Data, root.Length) == 0);

  CHECK(StrView_Eq(ClippiDataRoot(&arena), ClippiDataPath(&arena, nullptr)));

  ArenaRelease(&arena);
}

void TestTrustChoiceMenu() {
  Arena arena = ArenaCreate();
  StrView options[TRUST_CHOICE_CAPACITY] = {};
  TrustChoice choices[TRUST_CHOICE_CAPACITY] = {};

  u32 full = BuildTrustChoices(&arena, SVL("/home/dev"), true, options, choices);
  u32 persistOnly =
      BuildTrustChoices(&arena, SVL("/home/dev"), false, options, choices);
  CHECK_ALL(full <= TRUST_CHOICE_CAPACITY, persistOnly < full);

  for (u32 i = 0; i < persistOnly; i++)
    CHECK(choices[i] != TrustChoice::TrustSession &&
          choices[i] != TrustChoice::UntrustSession);

  u32 noParent = BuildTrustChoices(&arena, StrView{}, true, options, choices);
  CHECK(noParent < full);

  TrustDecision parent =
      ResolveTrustChoice(TrustChoice::TrustParent, SVL("/home/dev/app"), SVL("/home/dev"));
  CHECK_ALL(parent.Trusted, parent.Persist,
            StrView_EqCStr(parent.DecisionPath, "/home/dev"),
            StrView_EqCStr(parent.RemovePath, "/home/dev/app"));

  TrustDecision session =
      ResolveTrustChoice(TrustChoice::TrustSession, SVL("/home/dev/app"), SVL("/home/dev"));
  CHECK_ALL(session.Trusted, !session.Persist);

  TrustDecision untrustSession =
      ResolveTrustChoice(TrustChoice::UntrustSession, SVL("/home/dev/app"), SVL("/home/dev"));
  CHECK_ALL(!untrustSession.Trusted, !untrustSession.Persist);

  TrustDecision untrust =
      ResolveTrustChoice(TrustChoice::UntrustCurrent, SVL("/home/dev/app"), SVL("/home/dev"));
  CHECK_ALL(!untrust.Trusted, untrust.Persist,
            StrView_EqCStr(untrust.DecisionPath, "/home/dev/app"));

  ArenaRelease(&arena);
}

void TestCommandResultMapping() {
  AppCommandHandlerResult ok = CommandResult(SessionResult_Ok(), SVL("done"));
  CHECK_ALL(ok.Status == AppCommandHandlerStatus::Success,
            StrView_EqCStr(ok.Message, "done"));

  AppCommandHandlerResult failed =
      CommandResult(SessionResult_Invalid("bad input"), SVL("done"));
  CHECK_ALL(failed.Status == AppCommandHandlerStatus::Failed,
            StrView_EqCStr(failed.Message, "bad input"));
}

struct RuntimeCommandCapture {
  u32 Notices;
  u32 Errors;
  StrView LastNotice;
  StrView LastError;
};

void CaptureRuntimeNotice(void* user, StrView message) {
  RuntimeCommandCapture* capture = (RuntimeCommandCapture*)user;
  capture->Notices++;
  capture->LastNotice = message;
}

void CaptureRuntimeError(void* user, StrView message) {
  RuntimeCommandCapture* capture = (RuntimeCommandCapture*)user;
  capture->Errors++;
  capture->LastError = message;
}

Model TestChatModel(Arena* arena, const ProviderEntry* provider, StrView modelId) {
  Model model = {};
  model.Id = StrView_Dup(arena, modelId);
  model.Name = StrView_Dup(arena, modelId);
  model.Provider = provider ? StrView_Dup(arena, provider->Id) : StrView{};
  model.Api = provider ? provider->Api : WireApi::OpenAIResponses;
  return model;
}

bool UnexpectedChatStream(void*, Arena*, const Model*, const LlmContext*,
                           const StreamOptions*, StreamSink, Message*) {
  CHECK(false);
  return false;
}

Provider TestChatProvider(Arena*, const ProviderEntry*) {
  Provider provider = {};
  provider.Stream = UnexpectedChatStream;
  return provider;
}

Catalog MakeTestCatalog(Arena* arena) {
  Catalog catalog = {};
  Catalog_Init(&catalog, arena);
  return catalog;
}

const ProviderEntry* DefaultTestProvider(const Catalog* catalog) {
  const ProviderEntry* p = Catalog_FindProvider(catalog, SVL("openrouter"));
  if (p) return p;
  FFI(!catalog || !catalog->Providers.Data || catalog->Providers.Count == 0);
  return &catalog->Providers.Data[0];
}

bool NoRuntimeAuth(void*, Arena*, StrView, volatile i32*, ProviderAuth*) {
  return false;
}

}

void TestRuntimeCommandArena() {
  Arena arena = ArenaCreate();
  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  CHECK_ALL(rt.Mem == &arena, rt.CommandMem.Reserved > 0);

  AppCommandHandlerResult failure = RuntimeOwnedFailure(&rt, SVL("boom"));
  CHECK_ALL(failure.Status == AppCommandHandlerStatus::Failed,
            StrView_EqCStr(failure.Message, "boom"));
  CHECK(rt.CommandMem.Used > 0);

  AppCommandHandlers handlers = {};
  handlers.User = &rt;
  AppCommandUx ux = {};
  usize afterFirst = rt.CommandMem.Used;
  RuntimeDispatchCommand(&rt, SVL("not a command"), &handlers, &ux);
  CHECK_ALL(afterFirst > 0, rt.CommandMem.Used == 0);

  InteractiveRuntime_Release(&rt);
  CHECK(rt.CommandMem.Base == nullptr);
  ArenaRelease(&arena);
}

void TestRuntimeSetPromptOptions() {
  Arena arena = ArenaCreate();
  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);

  StrView settingsSkills[] = {SVL("/skills/a")};
  StrView settingsTemplates[] = {SVL("/prompts/a"), SVL("/prompts/b")};
  PromptContext context = {};
  context.SettingsSkillPaths.Data = settingsSkills;
  context.SettingsSkillPaths.Count = 1;
  context.SettingsPromptTemplatePaths.Data = settingsTemplates;
  context.SettingsPromptTemplatePaths.Count = 2;

  PromptContextOptions options = {};
  options.WorkingDirectory = SVL("/work");
  options.NoSkills = true;

  RuntimeSetPromptOptions(&rt, &options);
  CHECK_ALL(StrView_EqCStr(rt.PromptOptions.WorkingDirectory, "/work"),
            rt.PromptOptions.NoSkills,
            rt.PromptOptions.SettingsSkillPathCount == 0,
            rt.PromptOptions.SettingsPromptTemplatePathCount == 0);

  rt.Prompt = &context;
  RuntimeSetPromptOptions(&rt, &options);
  CHECK_ALL(rt.PromptOptions.SettingsSkillPaths == settingsSkills,
            rt.PromptOptions.SettingsSkillPathCount == 1,
            rt.PromptOptions.SettingsPromptTemplatePaths == settingsTemplates,
            rt.PromptOptions.SettingsPromptTemplatePathCount == 2);

  InteractiveRuntime_Release(&rt);
  ArenaRelease(&arena);
}

void TestRuntimePersistSettings() {
  Arena arena = ArenaCreate();
  const char* dir = "clippi_runtime_settings_test";
  const char* path = "clippi_runtime_settings_test/settings.json";
  remove(path);

  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  CHECK(rt.Theme == TuiThemeMode::Auto);

  Catalog catalog = MakeTestCatalog(&arena);
  rt.ModelCatalog = &catalog;
  rt.ProviderInfo = DefaultTestProvider(&catalog);
  CHECK(rt.ProviderInfo != nullptr);
  AgentHarness harness = {};
  rt.Harness = &harness;
  rt.CurrentModel.Id = rt.ProviderInfo->DefaultModel;
  rt.SettingsPath = SV(path);
  rt.PermissionMode = AgentPermissionMode::Yolo;
  rt.PermissionReviewerModels = ProviderModelChoice_Set(&arena, nullptr, rt.ProviderInfo->Id, SVL("openai/gpt-5-nano"));
  rt.YoloAcknowledged = true;
  rt.Theme = TuiThemeMode::Light;
  CHECK(RuntimePersistSettings(&rt));

  AppSettings loaded = {};
  CHECK(AppSettings_Load(&arena, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(loaded.Theme == TuiThemeMode::Light, loaded.PermissionMode == AgentPermissionMode::Yolo,
            StrView_EqCStr(ProviderModelChoice_Find(&loaded.PermissionReviewerModels, rt.ProviderInfo->Id), "openai/gpt-5-nano"),
            loaded.YoloAcknowledged);

  rt.PermissionMode = AgentPermissionMode::Ask;
  rt.PersistedPermissionMode = AgentPermissionMode::Yolo;
  rt.PermissionModeOverridden = true;
  rt.Theme = TuiThemeMode::Dark;
  CHECK(RuntimePersistSettings(&rt));
  CHECK(AppSettings_Load(&arena, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(loaded.PermissionMode == AgentPermissionMode::Yolo,
            loaded.Theme == TuiThemeMode::Dark);

  rt.PermissionMode = AgentPermissionMode::Yolo;
  rt.PersistedPermissionMode = AgentPermissionMode::Ask;
  rt.PermissionModeOverridden = true;
  rt.Theme = TuiThemeMode::Auto;
  CHECK(RuntimePersistSettings(&rt));
  CHECK(AppSettings_Load(&arena, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(loaded.PermissionMode == AgentPermissionMode::Ask,
            loaded.Theme == TuiThemeMode::Auto);

  InteractiveRuntime_Release(&rt);
  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif
  ArenaRelease(&arena);
}

void TestRuntimePermissionCommandEdges() {
  Arena arena = ArenaCreate();
  const char* dir = "clippi_runtime_permission_test";
  const char* path = "clippi_runtime_permission_test/settings.json";
  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif

  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository sessions = MemoryRepository_AsRepository(&memory);
  SessionCreateOptions create = {};
  create.ProjectKey = SVL("permission-command-test");
  create.WorkingDirectory = SVL("C:\\work");
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(
      sessions.Create(sessions.Ctx, &arena, &create, &log, &info)));

  Catalog modelCatalog = MakeTestCatalog(&arena);
  const ProviderEntry* provider = DefaultTestProvider(&modelCatalog);
  Model model = {};
  CHECK(Catalog_ResolveModel(&modelCatalog, &arena, provider->Id, provider->DefaultModel,
                             nullptr, &model));
  AgentHarnessConfig config = {};
  config.ModelInfo = model;
  config.ProviderImpl = TestChatProvider(&arena, provider);
  config.PermissionMode = AgentPermissionMode::Auto;
  config.PermissionReviewer = PermissionReviewer_ForProvider(
      &arena, &modelCatalog, provider, {}, config.ProviderImpl, nullptr, nullptr,
      &config.PermissionReviewerModel);
  config.WorkingDirectory = create.WorkingDirectory;

  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  rt.SettingsPath = SV(path);
  rt.ModelCatalog = &modelCatalog;
  rt.ProviderInfo = provider;
  rt.CurrentModel = model;
  rt.Harness = &harness;
  rt.Sessions = &sessions;
  rt.PermissionMode = AgentPermissionMode::Auto;
  rt.PersistedPermissionMode = AgentPermissionMode::Auto;

  u32 catalogCount = 0;
  TuiCommandSpec* catalog =
      RuntimeCommandCatalog(&rt, &arena, &catalogCount);
  CHECK(catalogCount == AppCommandSpec_Count() - 1);
  u32 catalogIndex = 0;
  for (u32 i = 0; i < AppCommandSpec_Count(); i++) {
    const AppCommandSpec* command = AppCommandSpec_At(i);
    if (command->Kind == AppCommandKind::Skill) continue;
    CHECK_ALL(StrView_Eq(catalog[catalogIndex].Name, command->Name),
              StrView_Eq(catalog[catalogIndex].Alias, command->Alias),
              StrView_Eq(catalog[catalogIndex].Description,
                         command->Description));
    CHECK(catalog[catalogIndex].PrivateArguments ==
          (command->Kind == AppCommandKind::Auth ||
           command->Kind == AppCommandKind::Permissions));
    if (command->Kind == AppCommandKind::Permissions)
      CHECK(catalogIndex == 11);
    catalogIndex++;
  }

  RuntimeCommandCapture capture = {};
  AppCommandUx ux = {&capture, CaptureRuntimeNotice, CaptureRuntimeError};
  AppCommandHandlers handlers = RuntimeCommandHandlers(&rt);

  AppCommandDispatchResult report =
      RuntimeDispatchCommand(&rt, SVL("/permissions"), &handlers, &ux);
  CHECK_ALL(report.Handled && report.Action == AppLoopAction::Continue,
            capture.Notices == 1,
            StrView_Contains(capture.LastNotice, "Permission mode: auto"),
            StrView_Contains(capture.LastNotice,
                             "Permission reviewer model: openai/gpt-6-luna (provider default)"),
            StrView_Contains(capture.LastNotice, "Session grants: 0"),
            !StrView_Contains(capture.LastNotice, "Jev"));

  {
    i32 revision = Atomic_LoadI32(&harness.Permissions.Revision);
    RuntimeDispatchCommand(&rt, SVL("/permissions model"), &handlers, &ux);
    CHECK_ALL(StrView_Contains(capture.LastNotice,
                               "Permission reviewer model: openai/gpt-6-luna (provider default)"),
              Atomic_LoadI32(&harness.Permissions.Revision) == revision,
              !Fs_Exists(SV(path)));
    AgentPermissionGrant grant = {};
    grant.Key = StrView_Dup(&harness.Permissions.GrantMem, SVL("test-grant"));
    Array_Push(&harness.Permissions.Grants, grant);

    struct ModelCase {
      StrView Command;
      StrView Model;
    };
    const ModelCase valid[] = {
        {SVL("/permissions model openai/gpt-5-nano"), SVL("openai/gpt-5-nano")},
        {SVL("/permissions model   anthropic/claude-haiku-5.5  "),
         SVL("anthropic/claude-haiku-5.5")}};
    AppSettings saved = {};
    for (const ModelCase& test : valid) {
      u32 errors = capture.Errors;
      revision = Atomic_LoadI32(&harness.Permissions.Revision);
      void* reviewer = harness.Config.PermissionReviewer.User;
      char input[96];
      memcpy(input, test.Command.Data, test.Command.Length);
      RuntimeDispatchCommand(&rt, StrView{input, test.Command.Length}, &handlers, &ux);
      memset(input, 'x', sizeof(input));
      CHECK_ALL(capture.Errors == errors,
                StrView_Contains(capture.LastNotice, "model saved and set to"),
                StrView_Contains(capture.LastNotice, "(configured)"),
                StrView_Eq(RuntimeReviewerOverride(&rt), test.Model),
                StrView_Eq(harness.Config.PermissionReviewerModel, test.Model),
                StrView_Eq(harness.Config.ModelInfo.Id, model.Id),
                harness.Config.PermissionReviewer.User != reviewer,
                Atomic_LoadI32(&harness.Permissions.Revision) == revision + 1,
                AgentHarness_PermissionGrantCount(&harness) == 1,
                AgentHarness_GetPermissionMode(&harness) == AgentPermissionMode::Auto);
      CHECK(AppSettings_Load(&arena, SV(path), &saved) == AppSettingsLoadResult::Success);
      CHECK_ALL(StrView_Eq(ProviderModelChoice_Find(&saved.PermissionReviewerModels, provider->Id), test.Model),
                StrView_Eq(saved.Model, model.Id),
                saved.PermissionMode == AgentPermissionMode::Auto);
    }

    revision = Atomic_LoadI32(&harness.Permissions.Revision);
    StrView previousModel = RuntimeReviewerOverride(&rt);
    const ProviderModelChoice* previousModels = rt.PermissionReviewerModels.Data;
    void* reviewer = harness.Config.PermissionReviewer.User;
    const StrView invalidModels[] = {
        SVL("/permissions model jev-latest"),
        SVL("/permissions model jev-1.13.0"),
        SVL("/permissions model two words"),
        SVL("/permissions modelx openai/gpt-5-nano")};
    for (StrView command : invalidModels) {
      u32 errors = capture.Errors;
      RuntimeDispatchCommand(&rt, command, &handlers, &ux);
      CHECK_ALL(capture.Errors == errors + 1,
                StrView_Contains(capture.LastError, "Usage: /permissions"),
                rt.PermissionReviewerModels.Data == previousModels,
                harness.Config.PermissionReviewer.User == reviewer,
                Atomic_LoadI32(&harness.Permissions.Revision) == revision);
    }

    harness.Running = true;
    u32 errors = capture.Errors;
    RuntimeDispatchCommand(&rt, SVL("/permissions model"), &handlers, &ux);
    CHECK_ALL(capture.Errors == errors,
              StrView_Contains(capture.LastNotice,
                               "Permission reviewer model: anthropic/claude-haiku-5.5"));
    RuntimeDispatchCommand(&rt, SVL("/permissions model default"), &handlers, &ux);
    harness.Running = false;
    CHECK_ALL(capture.Errors == errors + 1,
              StrView_Contains(capture.LastError, "idle"),
              rt.PermissionReviewerModels.Data == previousModels,
              harness.Config.PermissionReviewer.User == reviewer,
              Atomic_LoadI32(&harness.Permissions.Revision) == revision);

    rt.SettingsPath = Fs_Join(&arena, SV(path), SVL("not-a-directory.json"));
    errors = capture.Errors;
    RuntimeDispatchCommand(&rt, SVL("/permissions model default"), &handlers, &ux);
    rt.SettingsPath = SV(path);
    CHECK_ALL(capture.Errors == errors + 1,
              StrView_Contains(capture.LastError, "was not changed"),
              rt.PermissionReviewerModels.Data == previousModels,
              StrView_Eq(harness.Config.PermissionReviewerModel, previousModel),
              harness.Config.PermissionReviewer.User == reviewer,
              Atomic_LoadI32(&harness.Permissions.Revision) == revision);

    rt.PermissionModeOverridden = true;
    rt.PersistedPermissionMode = AgentPermissionMode::Ask;
    RuntimeDispatchCommand(&rt, SVL("/permissions model default"), &handlers, &ux);
    CHECK(AppSettings_Load(&arena, SV(path), &saved) == AppSettingsLoadResult::Success);
    CHECK_ALL(!saved.PermissionReviewerModels.Count, !RuntimeReviewerOverride(&rt).Length,
              StrView_EqCStr(harness.Config.PermissionReviewerModel, "openai/gpt-6-luna"),
              saved.PermissionMode == AgentPermissionMode::Ask,
              rt.PermissionModeOverridden,
              AgentHarness_GetPermissionMode(&harness) == AgentPermissionMode::Auto,
              AgentHarness_PermissionGrantCount(&harness) == 1);
    RuntimeDispatchCommand(&rt, SVL("/permissions"), &handlers, &ux);
    CHECK(StrView_Contains(capture.LastNotice, "openai/gpt-6-luna (provider default)"));
    rt.PermissionModeOverridden = false;
    rt.PersistedPermissionMode = AgentPermissionMode::Auto;
  }

  rt.PermissionMode = AgentPermissionMode::Ask;
  rt.PersistedPermissionMode = AgentPermissionMode::Yolo;
  rt.PermissionModeOverridden = true;
  AgentPermissionMode beforeMode =
      AgentHarness_GetPermissionMode(&harness);
  u32 errorsBefore = capture.Errors;
  AppCommandDispatchResult invalid =
      RuntimeDispatchCommand(&rt, SVL("/permissions nope"), &handlers, &ux);
  CHECK_ALL(invalid.Handled && invalid.Action == AppLoopAction::Continue,
            capture.Errors == errorsBefore + 1,
            StrView_Eq(capture.LastError,
                       AppCommand_Usage(AppCommandKind::Permissions)),
            AgentHarness_GetPermissionMode(&harness) == beforeMode,
            rt.PermissionMode == AgentPermissionMode::Ask,
            rt.PersistedPermissionMode == AgentPermissionMode::Yolo,
            rt.PermissionModeOverridden);

  RuntimeDispatchCommand(&rt, SVL("/permissions ask"), &handlers, &ux);
  CHECK_ALL(AgentHarness_GetPermissionMode(&harness) ==
                AgentPermissionMode::Ask,
            rt.PermissionMode == AgentPermissionMode::Ask,
            rt.PersistedPermissionMode == AgentPermissionMode::Ask,
            !rt.PermissionModeOverridden);
  rt.Theme = TuiThemeMode::Light;
  CHECK(RuntimePersistSettings(&rt));
  AppSettings loaded = {};
  CHECK(AppSettings_Load(&arena, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(loaded.PermissionMode == AgentPermissionMode::Ask,
            loaded.Theme == TuiThemeMode::Light);

  RuntimeDispatchCommand(&rt, SVL("/permissions auto"), &handlers, &ux);
  CHECK_ALL(AgentHarness_GetPermissionMode(&harness) ==
                AgentPermissionMode::Auto,
            rt.PermissionMode == AgentPermissionMode::Auto,
            rt.PersistedPermissionMode == AgentPermissionMode::Auto,
            !rt.PermissionModeOverridden);

  CHECK(!rt.YoloAcknowledged);
  RuntimeDispatchCommand(&rt, SVL("/permissions yolo"), &handlers, &ux);
  CHECK_ALL(AgentHarness_GetPermissionMode(&harness) ==
                AgentPermissionMode::Yolo,
            rt.PermissionMode == AgentPermissionMode::Yolo,
            !rt.YoloAcknowledged);

  rt.YoloAcknowledged = true;
  RuntimeDispatchCommand(&rt, SVL("/permissions reset"), &handlers, &ux);
  CHECK_ALL(AgentHarness_GetPermissionMode(&harness) ==
                AgentPermissionMode::Ask,
            rt.PermissionMode == AgentPermissionMode::Ask,
            rt.PersistedPermissionMode == AgentPermissionMode::Ask,
            !rt.PermissionModeOverridden, rt.YoloAcknowledged);

  InteractiveRuntime_Release(&rt);
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  sessions.Close(sessions.Ctx);
  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif
  ArenaRelease(&arena);
}

void TestRuntimeRefreshPermissionReviewer() {
  Arena arena = ArenaCreate();
  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  AgentHarness harness = {};
  rt.Harness = &harness;
  CHECK(!RuntimeRefreshPermissionReviewer(&rt));
  CHECK(harness.Config.PermissionReviewer.Review == nullptr);
  AgentPermissionEngine_Init(&harness.Permissions, AgentPermissionMode::Auto,
                              {}, nullptr, harness.Config.PermissionReviewer);
  i32 revision = Atomic_LoadI32(&harness.Permissions.Revision);

  ProviderEntry provider = {};
  provider.Id = SVL("chat-provider");
  provider.DefaultModel = SVL("cheap-default");
  provider.Api = WireApi::OpenAIResponses;
  rt.ProviderInfo = &provider;
  CHECK(RuntimeRefreshPermissionReviewer(&rt));
  CHECK_ALL(StrView_EqCStr(harness.Config.PermissionReviewerModel, "cheap-default"),
            harness.Config.PermissionReviewer.Review != nullptr,
            harness.Config.PermissionReviewer.User != nullptr,
            Atomic_LoadI32(&harness.Permissions.Revision) == revision + 1);
  void* first = harness.Config.PermissionReviewer.User;

  rt.PermissionReviewerModels = ProviderModelChoice_Set(&arena, nullptr, provider.Id, SVL("custom/reviewer"));
  CHECK(RuntimeRefreshPermissionReviewer(&rt));
  CHECK_ALL(StrView_EqCStr(harness.Config.PermissionReviewerModel, "custom/reviewer"),
            harness.Config.PermissionReviewer.User != first,
            Atomic_LoadI32(&harness.Permissions.Revision) == revision + 2,
            AgentPermissionEngine_GetMode(&harness.Permissions) == AgentPermissionMode::Auto);

  rt.PermissionReviewerModels = ProviderModelChoice_Set(&arena, nullptr, provider.Id, SVL("jev-latest"));
  CHECK(RuntimeRefreshPermissionReviewer(&rt));
  CHECK(StrView_EqCStr(harness.Config.PermissionReviewerModel, "cheap-default"));

  provider.DefaultModel = {};
  rt.PermissionReviewerModels = {};
  CHECK(!RuntimeRefreshPermissionReviewer(&rt));
  CHECK(!harness.Config.PermissionReviewerModel.Length);

  AgentPermissionEngine_Close(&harness.Permissions);
  InteractiveRuntime_Release(&rt);
  ArenaRelease(&arena);
}

void TestRuntimeReviewerFollowsProvider() {
  Arena arena = ArenaCreate();
  const char* dir = "clippi_reviewer_provider_test";
  const char* path = "clippi_reviewer_provider_test/settings.json";
  remove(path);

  Catalog catalog = MakeTestCatalog(&arena);
  ProviderEntry first = {};
  first.Id = SVL("provider-one");
  first.Name = SVL("Provider One");
  first.DefaultModel = SVL("reviewer-one");
  first.Api = WireApi::OpenAIResponses;
  first.BaseUrl = SVL("http://127.0.0.1:1/v1");
  ProviderEntry second = first;
  second.Id = SVL("provider-two");
  second.Name = SVL("Provider Two");
  second.DefaultModel = SVL("reviewer-two");

  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository sessions = MemoryRepository_AsRepository(&memory);
  SessionCreateOptions create = {};
  create.ProjectKey = SVL("reviewer-provider-test");
  create.WorkingDirectory = Sys_CurrentDir(&arena);
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(
      sessions.Create(sessions.Ctx, &arena, &create, &log, &info)));

  Model firstModel = TestChatModel(&arena, &first, SVL("chat-one"));
  AgentHarnessConfig config = {};
  config.ModelInfo = firstModel;
  config.ProviderImpl = TestChatProvider(&arena, &first);
  config.ResolveAuth = NoRuntimeAuth;
  config.PermissionReviewer = PermissionReviewer_ForProvider(
      &arena, &catalog, &first, {}, config.ProviderImpl, nullptr, NoRuntimeAuth,
      &config.PermissionReviewerModel);
  config.WorkingDirectory = create.WorkingDirectory;
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  rt.ModelCatalog = &catalog;
  rt.ProviderInfo = &first;
  rt.CurrentModel = firstModel;
  rt.SettingsPath = SV(path);
  rt.Harness = &harness;
  rt.Sessions = &sessions;
  rt.ProjectKey = create.ProjectKey;
  rt.WorkingDirectory = create.WorkingDirectory;
  AppCommandUx ux = {};
  CHECK(StrView_EqCStr(harness.Config.PermissionReviewerModel, "reviewer-one"));
  void* firstReviewer = harness.Config.PermissionReviewer.User;
  Model secondModel = TestChatModel(&arena, &second, SVL("chat-two"));
  CHECK(ActivateRuntimeSelection(&rt, &second, secondModel, {}, &ux));
  CHECK_ALL(rt.ProviderInfo == &second,
            StrView_EqCStr(harness.Config.ModelInfo.Id, "chat-two"),
            StrView_EqCStr(harness.Config.PermissionReviewerModel, "reviewer-two"),
            harness.Config.PermissionReviewer.User != firstReviewer);

  AppSettings loaded = {};
  CHECK(AppSettings_Load(&arena, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(StrView_Eq(loaded.Provider, second.Id), !loaded.PermissionReviewerModels.Count);

  const ProviderEntry* defaultProvider = DefaultTestProvider(&catalog);
  SessionLog restoredLog = {};
  SessionInfo restoredInfo = {};
  CHECK(SessionResult_IsOk(sessions.Create(sessions.Ctx, &arena, &create,
                                           &restoredLog, &restoredInfo)));
  restoredInfo.CurrentProvider = defaultProvider->Id;
  restoredInfo.CurrentModel = SVL("restored-chat");
  CHECK(SessionResult_IsOk(
      RuntimeSwitchToLog(&rt, restoredLog, &restoredInfo, &ux)));
  CHECK_ALL(rt.ProviderInfo == defaultProvider,
            StrView_EqCStr(harness.Config.ModelInfo.Id, "restored-chat"),
            StrView_Eq(harness.Config.PermissionReviewerModel,
                       PermissionReviewer_ModelId(defaultProvider, {})),
            harness.Config.PermissionReviewer.Review != nullptr);

  rt.PermissionReviewerModels =
      ProviderModelChoice_Set(&arena, nullptr, rt.ProviderInfo->Id, SVL("pinned/reviewer"));
  CHECK(RuntimeResetSession(&rt, &ux));
  CHECK(StrView_EqCStr(harness.Config.PermissionReviewerModel, "pinned/reviewer"));
  CHECK(ActivateRuntimeSelection(&rt, &second, secondModel, {}, &ux));
  CHECK(StrView_EqCStr(harness.Config.PermissionReviewerModel, "reviewer-two"));

  InteractiveRuntime_Release(&rt);
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  sessions.Close(sessions.Ctx);
  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif
  ArenaRelease(&arena);
}

void TestRuntimeReviewerReload() {
  Arena arena = ArenaCreate();
  const char* dir = "clippi_reviewer_reload_test";
  const char* path = "clippi_reviewer_reload_test/settings.json";
  remove(path);
  CHECK(ConfigFile_WriteAtomic(
      &arena, SV(path),
      SVL("{\"provider\":\"openrouter\",\"model\":\"settings-chat\","
          "\"permissionMode\":\"ask\","
          "\"permissionReviewerThreshold\":0.82,"
          "\"permissionReviewerModels\":{\"openrouter\":\"custom/reviewer\"}}")));

  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository sessions = MemoryRepository_AsRepository(&memory);
  SessionCreateOptions create = {};
  create.ProjectKey = SVL("reviewer-reload-test");
  create.WorkingDirectory = Fs_RealPath(&arena, SV(dir));
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(
      sessions.Create(sessions.Ctx, &arena, &create, &log, &info)));
  Catalog catalog = MakeTestCatalog(&arena);
  const ProviderEntry* provider = DefaultTestProvider(&catalog);
  Model chatModel = TestChatModel(&arena, provider, SVL("active-chat"));
  AgentHarnessConfig config = {};
  config.ModelInfo = chatModel;
  config.ProviderImpl = TestChatProvider(&arena, provider);
  config.PermissionReviewer = PermissionReviewer_ForProvider(
      &arena, &catalog, provider, {}, config.ProviderImpl, nullptr, nullptr,
      &config.PermissionReviewerModel);
  config.WorkingDirectory = create.WorkingDirectory;
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  rt.SettingsPath = SV(path);
  rt.ModelCatalog = &catalog;
  rt.ProviderInfo = provider;
  rt.CurrentModel = chatModel;
  rt.Harness = &harness;
  rt.WorkingDirectory = create.WorkingDirectory;
  rt.AgentDirectory = create.WorkingDirectory;
  rt.TrustOverride = ProjectTrustOverride::Untrusted;
  PromptContext prompt = {};
  rt.Prompt = &prompt;
  PromptContextOptions options = {};
  options.WorkingDirectory = rt.WorkingDirectory;
  options.AgentDirectory = rt.AgentDirectory;
  options.NoContextFiles = true;
  options.NoSkills = true;
  options.NoPromptTemplates = true;
  options.HasExplicitSystemPrompt = true;
  options.ExplicitSystemPrompt = SVL("Reviewer reload test.");
  RuntimeSetPromptOptions(&rt, &options);
  RuntimeCommandCapture capture = {};
  AppCommandUx ux = {&capture, CaptureRuntimeNotice, CaptureRuntimeError};
  AppCommandHandlers handlers = RuntimeCommandHandlers(&rt);
  RuntimeDispatchCommand(&rt, SVL("/reload"), &handlers, &ux);
  CHECK_ALL(capture.Errors == 0,
            StrView_EqCStr(RuntimeReviewerOverride(&rt), "custom/reviewer"),
            StrView_EqCStr(harness.Config.PermissionReviewerModel, "custom/reviewer"),
            StrView_EqCStr(harness.Config.ModelInfo.Id, "active-chat"),
            harness.Config.ProviderImpl.Stream == UnexpectedChatStream,
            AgentHarness_GetPermissionMode(&harness) == AgentPermissionMode::Ask);
  RuntimeDispatchCommand(&rt, SVL("/permissions"), &handlers, &ux);
  CHECK(StrView_Contains(capture.LastNotice, "custom/reviewer (configured)"));

  i32 revision = Atomic_LoadI32(&harness.Permissions.Revision);
  CHECK(ConfigFile_WriteAtomic(
      &arena, SV(path),
      SVL("{\"provider\":\"openrouter\",\"model\":\"settings-chat\","
          "\"permissionMode\":\"ask\",\"permissionReviewerModel\":\"jev-latest\"}")));
  RuntimeDispatchCommand(&rt, SVL("/reload"), &handlers, &ux);
  CHECK_ALL(capture.Errors == 0, !RuntimeReviewerOverride(&rt).Length,
            StrView_Eq(harness.Config.PermissionReviewerModel,
                       PermissionReviewer_ModelId(provider, {})),
            Atomic_LoadI32(&harness.Permissions.Revision) > revision);

  AgentPermissionReviewer reviewer = harness.Config.PermissionReviewer;
  StrView previousPrompt = prompt.SystemPrompt;
  u32 notices = capture.Notices;
  revision = Atomic_LoadI32(&harness.Permissions.Revision);
  const char* invalidReviewers[] = {"\"\"", "42"};
  for (u32 i = 0; i < sizeof(invalidReviewers) / sizeof(invalidReviewers[0]); i++) {
    StrBuf content = StrBuf_Make(&arena, 160);
    StrBuf_AppendCStr(
        &content,
        "{\"provider\":\"openrouter\",\"model\":\"settings-chat\","
        "\"permissionMode\":\"yolo\",\"permissionReviewerModels\":");
    StrBuf_AppendCStr(&content, invalidReviewers[i]);
    StrBuf_AppendChar(&content, '}');
    CHECK(ConfigFile_WriteAtomic(&arena, SV(path), StrBuf_View(&content)));
    RuntimeDispatchCommand(&rt, SVL("/reload"), &handlers, &ux);
    CHECK_ALL(capture.Errors == i + 1, capture.Notices == notices,
              StrView_Contains(capture.LastError, "Settings are malformed"),
              prompt.SystemPrompt.Data == previousPrompt.Data,
              harness.Config.PermissionReviewer.User == reviewer.User,
              StrView_Eq(harness.Config.PermissionReviewerModel,
                         PermissionReviewer_ModelId(provider, {})),
              AgentHarness_GetPermissionMode(&harness) == AgentPermissionMode::Ask,
              Atomic_LoadI32(&harness.Permissions.Revision) == revision);
  }

  PromptContext_Release(&prompt);
  InteractiveRuntime_Release(&rt);
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  sessions.Close(sessions.Ctx);
  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif
  ArenaRelease(&arena);
}

void TestRuntimeSelectionPrecedence() {
  Arena arena = ArenaCreate();
  const char* dir = "clippi_runtime_selection_test";
  const char* path = "clippi_runtime_selection_test/settings.json";
  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif

  Catalog catalog = MakeTestCatalog(&arena);
  const ProviderEntry* defaultProvider = DefaultTestProvider(&catalog);
  RuntimeSelection defaults =
      LoadRuntimeSelection(&arena, &catalog, SV(path), nullptr);
  CHECK_ALL(defaults.ProviderInfo == defaultProvider,
            StrView_Eq(defaults.ModelId, defaults.ProviderInfo->DefaultModel),
            defaults.Settings.PermissionMode == AgentPermissionMode::Auto,
            !defaults.Settings.PermissionReviewerModels.Count,
            !defaults.Settings.YoloAcknowledged);

  CHECK(ConfigFile_WriteAtomic(
      &arena, SV(path),
      SVL("{\"provider\":\"openrouter\",\"model\":\"configured\","
          "\"permissionMode\":\"yolo\","
          "\"permissionReviewerModels\":{\"openrouter\":\"custom/reviewer\"},"
          "\"yoloAcknowledged\":true}")));
  RuntimeSelection configured =
      LoadRuntimeSelection(&arena, &catalog, SV(path), "override");
  CHECK_ALL(StrView_EqCStr(configured.ModelId, "override"),
            configured.Settings.PermissionMode == AgentPermissionMode::Yolo,
            StrView_EqCStr(ProviderModelChoice_Find(&configured.Settings.PermissionReviewerModels, SVL("openrouter")), "custom/reviewer"),
            configured.Settings.YoloAcknowledged);

  bool unknownProvider = false;
  RuntimeSelection switched = LoadRuntimeSelection(
      &arena, &catalog, SV(path), nullptr, "openai", &unknownProvider);
  CHECK_ALL(!unknownProvider, switched.ProviderInfo != nullptr,
            StrView_EqCStr(switched.ProviderInfo->Id, "openai"),
            StrView_Eq(switched.ModelId, switched.ProviderInfo->DefaultModel));

  RuntimeSelection switchedModel = LoadRuntimeSelection(
      &arena, &catalog, SV(path), "gpt-custom", "openai", &unknownProvider);
  CHECK_ALL(!unknownProvider, switchedModel.ProviderInfo != nullptr,
            StrView_EqCStr(switchedModel.ProviderInfo->Id, "openai"),
            StrView_EqCStr(switchedModel.ModelId, "gpt-custom"));

  RuntimeSelection splitModel = LoadRuntimeSelection(
      &arena, &catalog, SV(path), "anthropic/claude-sonnet-4-5", nullptr,
      &unknownProvider);
  CHECK_ALL(!unknownProvider, splitModel.ProviderInfo != nullptr,
            StrView_EqCStr(splitModel.ProviderInfo->Id, "anthropic"),
            StrView_EqCStr(splitModel.ModelId, "claude-sonnet-4-5"));

  RuntimeSelection badProvider = LoadRuntimeSelection(
      &arena, &catalog, SV(path), nullptr, "no-such-provider", &unknownProvider);
  CHECK_ALL(unknownProvider, badProvider.ProviderInfo == nullptr);

  CHECK(ConfigFile_WriteAtomic(
      &arena, SV(path),
      SVL("{\"provider\":\"openrouter\",\"model\":\"configured\","
          "\"permissionReviewerModel\":\"jev-1.12.0\"}")));
  RuntimeSelection retired =
      LoadRuntimeSelection(&arena, &catalog, SV(path), nullptr);
  CHECK_ALL(StrView_EqCStr(retired.ModelId, "configured"),
            !retired.Settings.PermissionReviewerModels.Count);

  CHECK(ConfigFile_WriteAtomic(&arena, SV(path), SVL("{bad")));
  RuntimeSelection malformed =
      LoadRuntimeSelection(&arena, &catalog, SV(path), nullptr);
  CHECK_ALL(malformed.ProviderInfo == defaultProvider,
            StrView_Eq(malformed.ModelId, malformed.ProviderInfo->DefaultModel),
            malformed.Settings.PermissionMode == AgentPermissionMode::Auto,
            !malformed.Settings.PermissionReviewerModels.Count);

  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif
  ArenaRelease(&arena);
}

void TestRuntimeAskUserNonInteractive() {
  Arena arena = ArenaCreate();
  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  rt.Interactive = false;

  AgentAskUser ask = RuntimeAskUser(&rt);
  CHECK_ALL(ask.User == &rt, ask.Ask != nullptr);

  StrView choices[] = {SVL("Continue"), SVL("Stop")};
  AgentAskRequest request = {};
  request.Question = SVL("Keep going?");
  request.Choices = choices;
  request.ChoiceCount = 2;
  AgentAskResponse response = AgentAskUser_Invoke(&ask, &arena, &request);
  CHECK(response.Status == AgentAskStatus::Unavailable);

  AgentAskRequest freeText = {};
  freeText.Question = SVL("Which database?");
  response = AgentAskUser_Invoke(&ask, &arena, &freeText);
  CHECK(response.Status == AgentAskStatus::Unavailable);

  rt.Interactive = true;
  AgentAskRequest empty = {};
  response = AgentAskUser_Invoke(&ask, &arena, &empty);
  CHECK(response.Status == AgentAskStatus::Unavailable);

  InteractiveRuntime_Release(&rt);
  ArenaRelease(&arena);
}

void TestEventPumpTranscriptLifecycle() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository sessions = MemoryRepository_AsRepository(&memory);
  SessionCreateOptions create = {};
  create.ProjectKey = SVL("event-pump-test");
  create.WorkingDirectory = SVL("C:\\work");
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(
      sessions.Create(sessions.Ctx, &arena, &create, &log, &info)));
  Array<SessionRecord> root = {};
  CHECK(SessionResult_IsOk(SessionLog_ReadAll(&log, &arena, &root)));
  SessionRecord seed[2] = {};
  seed[0].Kind = SessionRecordKind::Message;
  seed[0].EntryId = DurableId_Generate();
  seed[0].MessageEntry.ParentId = root.Data[0].EntryId;
  seed[0].MessageEntry.Value = Message_User(&arena, SVL("saved prompt"));
  seed[1].Kind = SessionRecordKind::Message;
  seed[1].EntryId = DurableId_Generate();
  seed[1].MessageEntry.ParentId = seed[0].EntryId;
  seed[1].MessageEntry.Value = Message_AssistantEmpty(&arena);
  Array_Push(&seed[1].MessageEntry.Value.Content,
             Content_Text(SVL("saved reply")));
  CHECK(SessionResult_IsOk(SessionLog_AppendBatch(&log, seed, 2)));

  AgentHarnessConfig config = {};
  config.ModelInfo.Id = SVL("test-model");
  config.ModelInfo.Provider = SVL("test");
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  Tui tui = {};
  TuiOpts opts = {};
  opts.Color = false;
  Tui_InitModel(&tui, &arena, opts);
  LineEdit_InsertText(&tui.Edit, SVL("draft"));
  usize baseline = arena.Used;
  HarnessEventPump pump = {};
  HarnessEventSink sink = {&tui, TuiBridge_HarnessEvent};
  CHECK(SessionResult_IsOk(
      StartHarnessEventPump(&harness, sink, &tui, &pump)));
  CHECK_ALL(pump.Started, arena.Used == baseline,
            tui.Model.Entries.Count == 3);
  if (tui.Model.Entries.Count == 3) {
    CHECK(StrView_EqCStr(
        StrBuf_View(&tui.Model.Entries.Data[0].Text.Content), "saved prompt"));
    CHECK(StrView_EqCStr(
        StrBuf_View(&tui.Model.Entries.Data[1].Text.Content), "saved reply"));
    CHECK(tui.Model.Entries.Data[2].Kind == EntryKind::Footer);
  }

  if (pump.Started) {
    Tui_CommandNotice(&tui, SVL("stale display"));
    Mutex_Lock(&pump.WatchGuard);
    Mutex_Lock(&pump.Watch.Lock);
    DurableId previousWatch = pump.Watch.Id;
    pump.Watch.Lagged = true;
    Cond_Signal(&pump.Watch.Changed);
    Mutex_Unlock(&pump.Watch.Lock);
    Mutex_Unlock(&pump.WatchGuard);
    bool recovered = false;
    for (u32 i = 0; i < 1000 && !recovered; i++) {
      Mutex_Lock(&pump.WatchGuard);
      recovered = !DurableId_Eq(previousWatch, pump.Watch.Id);
      Mutex_Unlock(&pump.WatchGuard);
      if (!recovered) Sleep_Ms(5);
    }
    CHECK(recovered);
    StopHarnessEventPump(&pump);
    CHECK_ALL(arena.Used == baseline, tui.Model.Entries.Count == 3,
              pump.CompletionMem.Base == nullptr);
  }

  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  rt.Harness = &harness;
  rt.EventSink = sink;
  rt.EventPump = &pump;
  rt.TuiView = &tui;
  for (u32 i = 0; i < 3; i++) {
    Tui_CommandNotice(&tui, SVL("old session"));
    CHECK(RuntimeRestartWatch(&rt, nullptr));
    CHECK_ALL(arena.Used == baseline, tui.Model.Entries.Count == 3,
              StrView_EqCStr(LineEdit_Text(&tui.Edit), "draft"));
    StopHarnessEventPump(&pump);
  }
  InteractiveRuntime_Release(&rt);

  HarnessEventSink quiet = {};
  CHECK(SessionResult_IsOk(
      StartHarnessEventPump(&harness, quiet, nullptr, &pump)));
  CHECK_ALL(arena.Used == baseline, pump.Watch.Mem.Used == 0);
  StopHarnessEventPump(&pump);
  CHECK(harness.WatcherCount == 0);
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  CHECK(!SessionResult_IsOk(
      StartHarnessEventPump(&harness, quiet, &tui, &pump)));
  CHECK_ALL(!pump.Started, !pump.Watch.Initialized,
            !pump.WatchGuardInitialized, pump.CompletionMem.Base == nullptr,
            arena.Used == baseline);
  Tui_Stop(&tui);
  sessions.Close(sessions.Ctx);
  ArenaRelease(&arena);
}

struct JsonCapture {
  Arena* Mem;
  Array<StrView> Lines;
  StrBuf Text;
  u32 Writes;
  u32 FailAt;
  u32 Deltas;
  u32 Records;
  u32 Results;
  u32 ToolStarts;
  u32 ToolUpdates;
  u32 ToolEnds;
  u32 Invalid;
  u32 PauseAtDelta;
  volatile i32 Paused;
  volatile i32 Resume;
};

bool CaptureJsonLine(void* user, StrView line) {
  JsonCapture* capture = (JsonCapture*)user;
  capture->Writes++;
  if (capture->FailAt && capture->Writes == capture->FailAt) return false;
  Array_Push(&capture->Lines, StrView_Dup(capture->Mem, line));
  if (!line.Length || line.Data[line.Length - 1] != '\n') {
    capture->Invalid++;
    return true;
  }
  JsonValue* value = Json_Parse(capture->Mem, line);
  if (!Json_IsObject(value)) {
    capture->Invalid++;
    return true;
  }
  StrView type = Json_GetStr(value, "type");
  if (StrView_EqCStr(type, "text_delta")) {
    capture->Deltas++;
    StrBuf_Append(&capture->Text, Json_GetStr(value, "text"));
    if (capture->PauseAtDelta == capture->Deltas) {
      Atomic_StoreI32(&capture->Paused, 1);
      while (!Atomic_LoadI32(&capture->Resume)) Sleep_Ms(1);
    }
  } else if (StrView_EqCStr(type, "record")) {
    capture->Records++;
  } else if (StrView_EqCStr(type, "result")) {
    capture->Results++;
  } else if (StrView_EqCStr(type, "tool_start")) {
    capture->ToolStarts++;
  } else if (StrView_EqCStr(type, "tool_update")) {
    capture->ToolUpdates++;
  } else if (StrView_EqCStr(type, "tool_end")) {
    capture->ToolEnds++;
  } else if (StrView_EqCStr(type, "events_dropped") || !type.Length) {
    capture->Invalid++;
  }
  return true;
}

struct JsonBurst {
  AgentHarness* Harness;
  u32 Count;
  volatile i32 Emitted;
  SessionResult Result;
};

bool JsonBurstStream(void* user, Arena* arena, const Model*, const LlmContext*,
                     const StreamOptions* options, StreamSink sink, Message* out) {
  JsonBurst* burst = (JsonBurst*)user;
  *out = Message_AssistantEmpty(arena);
  out->Stop = StopReason::Stop;
  StrBuf text = StrBuf_Make(arena, 32);
  for (u32 i = 0; i < burst->Count; i++) {
    if (options->Abort && Atomic_LoadI32(options->Abort)) {
      out->Stop = StopReason::Aborted;
      out->ErrorMessage = SVL("cancelled");
      return false;
    }
    StreamEvent event = {};
    event.Kind = StreamEventKind::TextDelta;
    event.Delta = SVL("x\n\"");
    StreamSink_Emit(sink, event);
    StrBuf_Append(&text, event.Delta);
    Atomic_StoreI32(&burst->Emitted, (i32)(i + 1));
  }
  Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
  return true;
}

void RunJsonBurst(void* user) {
  JsonBurst* burst = (JsonBurst*)user;
  burst->Result = AgentHarness_Run(burst->Harness, SVL("burst"));
}

struct JsonParallelTools {
  volatile i32 Ready[2];
};

bool JsonProgressTool(void* user, Arena* arena, StrView id, const ToolArgs*,
                      volatile i32* abort, const ToolUpdateSink* updates,
                      ToolResult* out, StrBuf* error) {
  JsonParallelTools* tools = (JsonParallelTools*)user;
  u32 index = StrView_EqCStr(id, "parallel-a") ? 0 : 1;
  Atomic_StoreI32(&tools->Ready[index], 1);
  for (u32 i = 0; i < 1000 && !Atomic_LoadI32(&tools->Ready[1 - index]); i++)
    Sleep_Ms(5);
  if (!Atomic_LoadI32(&tools->Ready[1 - index])) {
    StrBuf_AppendCStr(error, "parallel tool did not start");
    return false;
  }
  out->Content = Array_Make<Content>(arena, 1);
  Array_Push(&out->Content, Content_Text(id));
  for (u32 i = 0; i < 64; i++) {
    if (abort && Atomic_LoadI32(abort)) {
      StrBuf_AppendCStr(error, "cancelled");
      return false;
    }
    ToolUpdateSink_Emit(updates, out);
    if (i % 8 == 0) Sleep_Ms(1);
  }
  return true;
}

void TestJsonOutput() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionCreateOptions options = {};
  options.ProjectKey = SVL("json-output");
  options.WorkingDirectory = SVL("C:\\work\\clippi");
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(
      repository.Create(repository.Ctx, &arena, &options, &log, &info)));
  JsonBurst burst = {};
  burst.Count = 2048;
  AgentHarnessConfig config = {};
  config.ModelInfo.Id = SVL("burst");
  config.ModelInfo.Provider = SVL("test");
  config.ProviderImpl = {&burst, JsonBurstStream};
  JsonParallelTools parallel = {};
  Tool tool = {};
  tool.Name = SVL("progress");
  tool.Description = SVL("parallel progress");
  tool.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
  tool.Ctx = &parallel;
  tool.Execute = JsonProgressTool;
  config.Tools = &tool;
  config.ToolCount = 1;
  config.ToolExec = ToolExecution::Parallel;
  config.MaxParallelTools = 2;
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  burst.Harness = &harness;
  AgentHarnessWatch* watch = ArenaPushStruct(&arena, AgentHarnessWatch);
  *watch = {};
  CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 2, watch)));

  JsonCapture capture = {};
  capture.Mem = &arena;
  capture.Lines = Array_Make<StrView>(&arena, 32);
  capture.Text = StrBuf_Make(&arena, 32);
  capture.PauseAtDelta = 4;
  HarnessJsonOutput output = {};
  CHECK(SessionResult_IsOk(StartHarnessJsonOutput(
      &harness, &output, {&capture, CaptureJsonLine})));
  CHECK(harness.WatcherCount == 1);
  Thread worker = {};
  bool started = Thread_Start(&worker, RunJsonBurst, &burst);
  CHECK(started);
  if (started) {
    for (u32 i = 0; i < 1000 && !Atomic_LoadI32(&capture.Paused); i++)
      Sleep_Ms(5);
    CHECK(Atomic_LoadI32(&capture.Paused) == 1);
    CHECK(Atomic_LoadI32(&burst.Emitted) == 3);
    Sleep_Ms(10);
    CHECK(Atomic_LoadI32(&burst.Emitted) == 3);
    Atomic_StoreI32(&capture.Resume, 1);
    Thread_Join(&worker);
    CHECK(SessionResult_IsOk(burst.Result));
  }
  CHECK_ALL(capture.Deltas == burst.Count, capture.Records == 2,
            capture.Invalid == 0, output.Scratch.Committed <= 64 * 1024,
            watch->Lagged || watch->DroppedTransient > 0);
  AgentTranscriptSnapshot snapshot = {};
  CHECK(SessionResult_IsOk(
      AgentHarness_SnapshotTranscript(&arena, &harness, 1, &snapshot)));
  CHECK(snapshot.Transcript.Count == 1);
  if (snapshot.Transcript.Count)
    CHECK(StrView_Eq(snapshot.Transcript.Data[0].Content.Data[0].Text,
                     StrBuf_View(&capture.Text)));

  SessionResult notice = SessionResult_Ok();
  notice.Message = SVL("stopped at the \"turn limit\"\n");
  CHECK(SessionResult_IsOk(FinishHarnessJsonOutput(&output, notice)));
  CHECK_ALL(capture.Results == 1, capture.Invalid == 0, !output.Started,
            output.Scratch.Base == nullptr, !harness.Config.Events.OnEvent,
            capture.Lines.Count == burst.Count + 7);
  if (capture.Lines.Count >= 2) {
    CHECK(StrView_EqCStr(capture.Lines.Data[capture.Lines.Count - 1],
        "{\"type\":\"result\",\"ok\":true,\"message\":\"stopped at the "
        "\\\"turn limit\\\"\\n\"}\n"));
    CHECK(StrView_Contains(capture.Lines.Data[capture.Lines.Count - 2],
                           "\"type\":\"agent_end\""));
  }
  CHECK(SessionResult_IsOk(AgentHarness_WatchClose(watch)));

  capture.FailAt = capture.Writes + 4;
  Atomic_StoreI32(&burst.Emitted, 0);
  CHECK(SessionResult_IsOk(StartHarnessJsonOutput(
      &harness, &output, {&capture, CaptureJsonLine})));
  SessionResult run = AgentHarness_Run(&harness, SVL("write failure"));
  CHECK(Atomic_LoadI32(&burst.Emitted) < (i32)burst.Count);
  CHECK_ALL(output.Failure.Status == SessionStatus::IoError,
            Atomic_LoadI32(&harness.AbortFlag) != 0);
  CHECK(FinishHarnessJsonOutput(&output, run).Status == SessionStatus::IoError);
  CHECK_ALL(capture.Writes == capture.FailAt, capture.Results == 1,
            output.Scratch.Base == nullptr);

  capture.FailAt = capture.Writes + 1;
  CHECK(SessionResult_IsOk(StartHarnessJsonOutput(
      &harness, &output, {&capture, CaptureJsonLine})));
  CHECK(FinishHarnessJsonOutput(&output, SessionResult_Ok()).Status ==
        SessionStatus::IoError);
  CHECK(capture.Writes == capture.FailAt);

  capture.FailAt = 0;
  CHECK(SessionResult_IsOk(StartHarnessJsonOutput(
      &harness, &output, {&capture, CaptureJsonLine})));
  AgentHarnessEvent invalid = {};
  invalid.Kind = AgentHarnessEventKind::DurableRecord;
  harness.Config.Events.OnEvent(harness.Config.Events.User, &invalid);
  CHECK(!SessionResult_IsOk(output.Failure));
  u32 writes = capture.Writes;
  CHECK(!SessionResult_IsOk(FinishHarnessJsonOutput(&output, SessionResult_Ok())));
  CHECK(capture.Writes == writes);

  CHECK(SessionResult_IsOk(StartHarnessJsonOutput(
      &harness, &output, {&capture, CaptureJsonLine})));
  SessionResult failed = SessionResult_Error(SessionStatus::Cancelled, SVL("cancelled"));
  CHECK(FinishHarnessJsonOutput(&output, failed).Status == SessionStatus::Cancelled);
  CHECK(StrView_EqCStr(capture.Lines.Data[capture.Lines.Count - 1],
                      "{\"type\":\"result\",\"ok\":false,\"error\":\"cancelled\"}\n"));

  ScriptToolCall calls[2] = {
      {SVL("progress"), SVL("parallel-a"), SVL("{}")},
      {SVL("progress"), SVL("parallel-b"), SVL("{}")}};
  ScriptStep steps[2] = {};
  steps[0].Tools = calls;
  steps[0].ToolCount = 2;
  steps[1].Text = SVL("done");
  steps[1].Stop = StopReason::Stop;
  ScriptProvider script = {steps, 2, 0};
  harness.Config.ProviderImpl = ScriptProvider_Make(&script);
  u32 previousRecords = capture.Records;
  CHECK(SessionResult_IsOk(StartHarnessJsonOutput(
      &harness, &output, {&capture, CaptureJsonLine})));
  run = AgentHarness_Run(&harness, SVL("parallel tools"));
  CHECK(SessionResult_IsOk(FinishHarnessJsonOutput(&output, run)));
  CHECK_ALL(capture.ToolStarts == 2, capture.ToolUpdates == 128,
            capture.ToolEnds == 2, capture.Records == previousRecords + 5,
            capture.Invalid == 0);
  CHECK(StrView_EqCStr(capture.Lines.Data[capture.Lines.Count - 1],
                      "{\"type\":\"result\",\"ok\":true}\n"));

#if defined(_WIN32)
  FILE* readOnly = fopen("NUL", "rb");
#else
  FILE* readOnly = fopen("/dev/null", "rb");
#endif
  CHECK(readOnly != nullptr);
  if (readOnly) {
    CHECK(SessionResult_IsOk(StartHarnessJsonOutput(&harness, &output)));
    output.Writer.User = readOnly;
    CHECK(FinishHarnessJsonOutput(&output, SessionResult_Ok()).Status ==
          SessionStatus::IoError);
    fclose(readOnly);
  }
#if !defined(_WIN32)
  int pipeFds[2] = {};
  bool piped = pipe(pipeFds) == 0;
  CHECK(piped);
  if (piped) {
    close(pipeFds[0]);
    FILE* brokenPipe = fdopen(pipeFds[1], "w");
    CHECK(brokenPipe != nullptr);
    if (brokenPipe) {
      CHECK(SessionResult_IsOk(StartHarnessJsonOutput(&harness, &output)));
      output.Writer.User = brokenPipe;
      CHECK(FinishHarnessJsonOutput(&output, SessionResult_Ok()).Status ==
            SessionStatus::IoError);
      fclose(brokenPipe);
    } else {
      close(pipeFds[1]);
    }
  }
#endif
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  repository.Close(repository.Ctx);
  ArenaRelease(&arena);
}

namespace {

struct SecretCommandRun {
  InteractiveRuntime* Runtime;
  AppCommandUx Ux;
  StrView Command;
  AppCommandHandlerResult EntryResult;
  bool DirectEntry;
};

void RunSecretCommand(void* user) {
  SecretCommandRun* run = (SecretCommandRun*)user;
  if (run->DirectEntry) {
    run->EntryResult = RuntimeEnterApiKey(run->Runtime, SVL("synthetic-provider"),
        SVL("Synthetic provider API key"), SVL("Authentication"), &run->Ux);
  } else {
    AppCommandHandlers handlers = RuntimeCommandHandlers(run->Runtime);
    RuntimeDispatchCommand(run->Runtime, run->Command, &handlers, &run->Ux);
  }
}

bool WaitSettingsModal(Tui* tui, TuiModalKind kind, StrView title,
                       TextInputMode mode = TextInputMode::Plain,
                       StrView initial = {}) {
  for (u32 i = 0; i < 5000; i++) {
    Mutex_Lock(&tui->Lock);
    bool ready = tui->ModalKind == kind &&
                 tui->ModalResult == TuiModalResult::Pending &&
                 StrView_Eq(tui->Sess.ModalTitle, title);
    if (ready && kind == TuiModalKind::Text) {
      CHECK(tui->ModalInputMode == mode);
      CHECK(StrView_Eq(LineEdit_Text(&tui->ModalEdit), initial));
    }
    Mutex_Unlock(&tui->Lock);
    if (ready) return true;
    Sleep_Ms(1);
  }
  CHECK(false);
  return false;
}

void FeedSettings(Tui* tui, const char* text) {
  Tui_FeedInput(tui, text, (u32)strlen(text));
}

bool ChooseSettingsItem(Tui* tui, u32 selected) {
  if (!WaitSettingsModal(tui, TuiModalKind::Select, SVL("Permission settings")))
    return false;
  FeedSettings(tui, "\x1b[H");
  for (u32 i = 0; i < selected; i++) FeedSettings(tui, "\x1b[B");
  FeedSettings(tui, "\r");
  return true;
}

void StopSettingsWorker(Tui* tui, Thread* thread) {
  Mutex_Lock(&tui->Lock);
  tui->Stop = true;
  Cond_Broadcast(&tui->ModalCv);
  Mutex_Unlock(&tui->Lock);
  Thread_Join(thread);
}

bool ArenaContainsSyntheticKey(const Arena* arena) {
  constexpr const char needle[] = "synthetic-private-key";
  constexpr usize needleLen = sizeof(needle) - 1;
  if (!arena->Base || arena->Used < needleLen) return false;
#if defined(TEST_APP_ASAN_ENABLED)
  usize matched = 0;
  for (usize i = 0; i < arena->Used; i++) {
    if (__asan_address_is_poisoned(arena->Base + i)) {
      matched = 0;
      continue;
    }
    byte b = arena->Base[i];
    if (b == (byte)needle[matched]) {
      if (++matched == needleLen) return true;
    } else {
      matched = (b == (byte)needle[0]) ? 1 : 0;
    }
  }
  return false;
#else
  return StrView_Contains(StrView{(const char*)arena->Base, (u32)arena->Used},
                          needle);
#endif
}

struct AskRun {
  AgentAskUser Ask;
  AgentAskRequest Request;
  Arena Mem;
  AgentAskResponse Response;
};

void RunAsk(void* user) {
  AskRun* run = (AskRun*)user;
  run->Response = AgentAskUser_Invoke(&run->Ask, &run->Mem, &run->Request);
}

u32 ModalOptionCount(Tui* tui) {
  Mutex_Lock(&tui->Lock);
  u32 count = tui->Sess.ModalOptionCount;
  Mutex_Unlock(&tui->Lock);
  return count;
}

void TestRuntimeAskUserFreeText() {
  Arena arena = ArenaCreate();
  Arena tuiArena = ArenaCreate();
  Tui tui = {};
  TuiOpts options = {};
  Tui_InitModel(&tui, &tuiArena, options);
  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  rt.Interactive = true;
  rt.TuiView = &tui;

  StrView choices[] = {SVL("Postgres"), SVL("SQLite")};
  AskRun run = {};
  run.Ask = RuntimeAskUser(&rt);
  run.Request.Question = SVL("Which database?");
  run.Request.Choices = choices;
  run.Request.ChoiceCount = 2;
  run.Request.AllowFreeText = true;
  run.Mem = ArenaCreate();
  Thread worker = {};

  CHECK(Thread_Start(&worker, RunAsk, &run));
  if (WaitSettingsModal(&tui, TuiModalKind::Select, run.Request.Question)) {
    CHECK(ModalOptionCount(&tui) == 3);
    FeedSettings(&tui, "\x1b[B\x1b[B\r");
    if (WaitSettingsModal(&tui, TuiModalKind::Text, run.Request.Question))
      FeedSettings(&tui, "  DuckDB please \r");
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(&tui, &worker);
  }
  CHECK_ALL(run.Response.Status == AgentAskStatus::Answered,
            run.Response.ChoiceIndex == 2,
            StrView_EqCStr(run.Response.Answer, "  DuckDB please "));

  CHECK(Thread_Start(&worker, RunAsk, &run));
  if (WaitSettingsModal(&tui, TuiModalKind::Select, run.Request.Question)) {
    FeedSettings(&tui, "\x1b[B\x1b[B\r");
    if (WaitSettingsModal(&tui, TuiModalKind::Text, run.Request.Question))
      FeedSettings(&tui, "\x7f");
    if (WaitSettingsModal(&tui, TuiModalKind::Select, run.Request.Question)) {
      Mutex_Lock(&tui.Lock);
      u32 reselected = tui.ModalSelected;
      Mutex_Unlock(&tui.Lock);
      CHECK(reselected == 2);
      FeedSettings(&tui, "\x1b[H\r");
    }
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(&tui, &worker);
  }
  CHECK_ALL(run.Response.Status == AgentAskStatus::Answered,
            run.Response.ChoiceIndex == 0,
            StrView_EqCStr(run.Response.Answer, "Postgres"));

  run.Request.AllowFreeText = false;
  CHECK(Thread_Start(&worker, RunAsk, &run));
  if (WaitSettingsModal(&tui, TuiModalKind::Select, run.Request.Question)) {
    CHECK(ModalOptionCount(&tui) == 2);
    FeedSettings(&tui, "\x1b");
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(&tui, &worker);
  }
  CHECK(run.Response.Status == AgentAskStatus::Declined);

  ArenaRelease(&run.Mem);
  InteractiveRuntime_Release(&rt);
  Tui_Stop(&tui);
  ArenaRelease(&tuiArena);
  ArenaRelease(&arena);
}

void TestSecretSettingsCommands() {
  Arena arena = ArenaCreate();
  Arena fixture = ArenaCreate();
  Arena tuiArena = ArenaCreate();
  const char* authPath = "clippi_secret_settings_auth_test.json";
  const char* settingsPath = "clippi_secret_settings_config_test.json";
  remove(authPath);
  remove(settingsPath);
  Credential key = {};
  key.ApiKey = SVL("synthetic-private-key-original");
  CHECK(AuthStore_Write(&fixture, SV(authPath), SVL("synthetic-provider"), &key));

  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository sessions = MemoryRepository_AsRepository(&memory);
  SessionCreateOptions create = {};
  create.ProjectKey = SVL("secret-settings-test");
  create.WorkingDirectory = SVL("C:\\synthetic");
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(sessions.Create(sessions.Ctx, &arena, &create, &log, &info)));
  Catalog catalog = MakeTestCatalog(&arena);
  const ProviderEntry* provider = DefaultTestProvider(&catalog);
  Model model = {};
  CHECK(Catalog_ResolveModel(&catalog, &arena, provider->Id, provider->DefaultModel,
                             nullptr, &model));
  AgentHarnessConfig config = {};
  config.ModelInfo = model;
  config.ProviderImpl = TestChatProvider(&arena, provider);
  config.PermissionReviewer = PermissionReviewer_ForProvider(
      &arena, &catalog, provider, {}, config.ProviderImpl, nullptr, nullptr,
      &config.PermissionReviewerModel);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  SessionReduction before = {};
  CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&fixture, &harness, &before)));

  Tui tui = {};
  TuiOpts options = {};
  options.ModelName = model.Id;
  Tui_InitModel(&tui, &tuiArena, options);
  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  rt.AuthPath = SV(authPath);
  rt.SettingsPath = SV(settingsPath);
  rt.ModelCatalog = &catalog;
  rt.ProviderInfo = provider;
  rt.CurrentModel = model;
  rt.Harness = &harness;
  rt.Sessions = &sessions;
  rt.TuiView = &tui;
  RuntimeCommandCapture capture = {};
  AppCommandUx ux = {&capture, CaptureRuntimeNotice, CaptureRuntimeError};
  SecretCommandRun run = {&rt, ux, {}, {}, true};
  Thread worker = {};
  Credential read = {};
  CHECK(Thread_Start(&worker, RunSecretCommand, &run));
  bool ready = WaitSettingsModal(&tui, TuiModalKind::Text, SVL("Synthetic provider API key"),
                                 TextInputMode::Secret);
  if (ready) {
    FeedSettings(&tui, "synthetic-private-key-provider\r");
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(&tui, &worker);
  }
  CHECK(run.EntryResult.Status == AppCommandHandlerStatus::Success);
  CHECK(!StrView_Contains(run.EntryResult.Message, "synthetic-private-key"));
  CHECK(AuthStore_Read(&fixture, SV(authPath), SVL("synthetic-provider"), &read));
  CHECK(StrView_EqCStr(read.ApiKey, "synthetic-private-key-provider"));
  CHECK(!ArenaContainsSyntheticKey(&arena));
  CHECK(!ArenaContainsSyntheticKey(&rt.CommandMem));
  CHECK(!ArenaContainsSyntheticKey(&tui.SessionMem));
  CHECK_ALL(rt.PendingPrompt.Length == 0, tui.Edit.History.Count == 0,
            tui.ModalEdit.History.Count == 0, LineEdit_Empty(&tui.ModalEdit));

  run.DirectEntry = false;
  run.Command = SVL("/permissions");
  capture = {};
  CHECK(Thread_Start(&worker, RunSecretCommand, &run));
  ready = ChooseSettingsItem(&tui, 1) &&
      WaitSettingsModal(&tui, TuiModalKind::Text, SVL("Permission reviewer model"),
                        TextInputMode::Plain, SVL("openai/gpt-6-luna"));
  if (ready) {
    FeedSettings(&tui, "\x01\x0b" "jev-latest\r");
    ready = WaitSettingsModal(&tui, TuiModalKind::Text, SVL("Permission reviewer model"),
                              TextInputMode::Plain, SVL("openai/gpt-6-luna"));
  }
  if (ready) {
    FeedSettings(&tui, "\x01\x0b" "custom/reviewer\r");
    ready = WaitSettingsModal(&tui, TuiModalKind::Select, SVL("Permission settings"));
  }
  if (ready) {
    FeedSettings(&tui, "\x1b");
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(&tui, &worker);
  }
  CHECK_ALL(capture.Errors == 1, StrView_EqCStr(RuntimeReviewerOverride(&rt), "custom/reviewer"),
            StrView_EqCStr(harness.Config.PermissionReviewerModel, "custom/reviewer"));
  AppSettings saved = {};
  CHECK(AppSettings_Load(&fixture, SV(settingsPath), &saved) == AppSettingsLoadResult::Success);
  CHECK(StrView_EqCStr(ProviderModelChoice_Find(&saved.PermissionReviewerModels, provider->Id), "custom/reviewer"));
  StrView settings = {};
  CHECK(ConfigFile_ReadAll(&fixture, SV(settingsPath), &settings) == ConfigFileReadResult::Success);
  CHECK(!StrView_Contains(settings, "synthetic-private-key"));

  AppCommandHandlers handlers = RuntimeCommandHandlers(&rt);
  i32 revision = Atomic_LoadI32(&harness.Permissions.Revision);
  RuntimeDispatchCommand(&rt, SVL("/permissions key synthetic-private-key-inline"), &handlers, &ux);
  CHECK(!StrView_Contains(capture.LastError, "synthetic-private-key"));
  RuntimeDispatchCommand(&rt, SVL("/auth synthetic-private-key-inline"), &handlers, &ux);
  CHECK(!StrView_Contains(capture.LastError, "synthetic-private-key"));
  CHECK_ALL(Atomic_LoadI32(&harness.Permissions.Revision) == revision,
            rt.PendingPrompt.Length == 0);
  SessionReduction after = {};
  CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&fixture, &harness, &after)));
  CHECK_ALL(after.RecordCount == before.RecordCount,
            !ArenaContainsSyntheticKey(&arena),
            !ArenaContainsSyntheticKey(&rt.CommandMem),
            !ArenaContainsSyntheticKey(&tui.SessionMem));

  Tui_Stop(&tui);
  InteractiveRuntime_Release(&rt);
  AgentHarness_Close(&harness);
  MemoryRepository_Destroy(&memory);
  remove(authPath);
  remove(settingsPath);
  ArenaReleaseSecure(&fixture);
  ArenaRelease(&tuiArena);
  ArenaRelease(&arena);
}

void TestPlainTextInputPrivacy() {
  const char* path = "clippi_plain_input_test.txt";
  FILE* input = fopen(path, "w+b");
  CHECK(input != nullptr);
  if (!input) return;
  fputs("unconsumed-input\nabcdefghijk\nnext\n", input);
  fputs("/auth ", input);
  for (u32 i = 0; i < 9000; i++) fputc('x', input);
  fputs("synthetic-private-key-tail\n/permissions model\n/permissions key ", input);
  for (u32 i = 0; i < 9000; i++) fputc('y', input);
  fputs("synthetic-private-key-tail\n/exit\n\n  ordinary prompt text  \n", input);
  fflush(input);
  rewind(input);
#if defined(_WIN32)
  int saved = _dup(_fileno(stdin));
  int redirected = saved < 0 ? -1 : _dup2(_fileno(input), _fileno(stdin));
#else
  int saved = dup(fileno(stdin));
  int redirected = saved < 0 ? -1 : dup2(fileno(input), fileno(stdin));
#endif
  CHECK(redirected >= 0);
  if (redirected >= 0) {
    clearerr(stdin);
    char buffer[64] = "synthetic-private-key";
    StrView text = {};
    bool failed = false;
    CHECK(!Plain_ReadText(SVL("Secret"), buffer, sizeof(buffer), &text,
                          TextInputMode::Secret, &failed));
    CHECK_ALL(failed, text.Length == 0);
    for (u32 i = 0; i < sizeof(buffer); i++) CHECK(buffer[i] == 0);
    CHECK(Plain_ReadText(SVL("Plain"), buffer, sizeof(buffer), &text));
    CHECK(StrView_EqCStr(text, "unconsumed-input"));
    CHECK(!Plain_ReadText(SVL("Bounded"), buffer, 8, &text,
                          TextInputMode::Plain, &failed));
    CHECK_ALL(failed, text.Length == 0);
    CHECK(Plain_ReadText(SVL("Next"), buffer, sizeof(buffer), &text));
    CHECK(StrView_EqCStr(text, "next"));
    char command[8192] = {};
    CHECK(Plain_ReadLine(command, sizeof(command)) == PlainLineResult::TooLong);
    bool wiped = true;
    for (u32 i = 0; i < sizeof(command); i++) wiped = wiped && command[i] == 0;
    CHECK(wiped);
    CHECK(Plain_ReadLine(command, sizeof(command)) == PlainLineResult::Read);
    AppCommand parsed = AppCommand_Parse(SV(command));
    CHECK_ALL(parsed.Kind == AppCommandKind::Permissions,
              StrView_EqCStr(parsed.Arguments, "model"));
    CHECK(Plain_ReadLine(command, sizeof(command)) == PlainLineResult::TooLong);
    CHECK(command[0] == 0);
    CHECK(Plain_ReadLine(command, sizeof(command)) == PlainLineResult::Read);
    CHECK(AppCommand_Parse(SV(command)).Kind == AppCommandKind::Exit);
    CHECK(Plain_ReadLine(command, sizeof(command)) == PlainLineResult::Read);
    CHECK(StrView_Trim(SV(command)).Length == 0);
    CHECK(Plain_ReadLine(command, sizeof(command)) == PlainLineResult::Read);
    CHECK(StrView_EqCStr(SV(command), "  ordinary prompt text  \n"));
    CHECK(Plain_ReadLine(command, sizeof(command)) == PlainLineResult::End);
    CHECK(command[0] == 0);
    Memory_Zero(command, sizeof(command));
    Memory_Zero(buffer, sizeof(buffer));
  }
  if (saved >= 0) {
#if defined(_WIN32)
    _dup2(saved, _fileno(stdin));
    _close(saved);
#else
    dup2(saved, fileno(stdin));
    close(saved);
#endif
    clearerr(stdin);
  }
  fclose(input);
  remove(path);
}

void TestCliOverridesAndPromptInput() {
  Arena arena = ArenaCreate();

  ModelEffort parsed = ModelEffort::Low;
  CHECK(ParseEffortOverride(SVL("none"), &parsed));
  CHECK(parsed == ModelEffort::None);
  CHECK(ParseEffortOverride(SVL("xhigh"), &parsed));
  CHECK(parsed == ModelEffort::XHigh);
  CHECK(!ParseEffortOverride(SVL("bogus"), &parsed));

  Model cold = {};
  cold.Id = SVL("gpt-cold");
  ModelRequestProfile pref = {};
  ModelRequestProfile prof = {};
  StrBuf err = StrBuf_Make(&arena, 128);
  CHECK(ApplyEffortOverride(&cold, &pref, &prof, ModelEffort::High, &err));
  CHECK_ALL(cold.Reasoning, Model_SupportsEffort(&cold, ModelEffort::High),
            pref.Effort == ModelEffort::High, prof.Effort == ModelEffort::High,
            Model_RequestProfileIsValid(&cold, prof));

  Model cached = {};
  cached.Id = SVL("gpt-cached");
  cached.Reasoning = true;
  cached.EffortMask =
      ModelEffort_Bit(ModelEffort::Low) | ModelEffort_Bit(ModelEffort::High);
  cached.DefaultEffort = ModelEffort::High;
  pref = {};
  prof = Model_DefaultRequestProfile(&cached);
  StrBuf_Clear(&err);
  CHECK(!ApplyEffortOverride(&cached, &pref, &prof, ModelEffort::Ultra, &err));
  CHECK(err.Length > 0);
  CHECK(ApplyEffortOverride(&cached, &pref, &prof, ModelEffort::None, &err));
  CHECK_ALL(cached.DefaultEffort == ModelEffort::None,
            pref.Effort == ModelEffort::None,
            prof.Effort == ModelEffort::None);

  StrView out = {};
  StrBuf_Clear(&err);
  CHECK(ResolvePromptInput(&arena, SVL("hello world"), nullptr, &out, &err));
  CHECK(StrView_EqCStr(out, "hello world"));

  CHECK(!ResolvePromptInput(&arena, SVL(""), nullptr, &out, &err));
  CHECK(!ResolvePromptInput(&arena, SVL("@"), nullptr, &out, &err));
  CHECK(!ResolvePromptInput(&arena, SVL("@clippi_missing_prompt_file.txt"),
                            nullptr, &out, &err));

  const char* promptFile = "clippi_prompt_input_test.txt";
  CHECK(ConfigFile_WriteAtomic(&arena, SV(promptFile),
                               SVL("line 1\nline \"2\"\n")));
  StrBuf atArg = StrBuf_Make(&arena, 64);
  StrBuf_AppendChar(&atArg, '@');
  StrBuf_AppendCStr(&atArg, promptFile);
  CHECK(ResolvePromptInput(&arena, StrBuf_View(&atArg), nullptr, &out, &err));
  CHECK(StrView_EqCStr(out, "line 1\nline \"2\"\n"));

  FILE* fakeStdin = fopen(promptFile, "rb");
  CHECK(fakeStdin != nullptr);
  if (fakeStdin) {
    CHECK(ResolvePromptInput(&arena, SVL("-"), fakeStdin, &out, &err));
    CHECK(StrView_EqCStr(out, "line 1\nline \"2\"\n"));
    fclose(fakeStdin);
  }
  remove(promptFile);

  Catalog catalog = MakeTestCatalog(&arena);
  const ProviderEntry* openai = Catalog_FindProvider(&catalog, SVL("openai"));
  CHECK(openai != nullptr);
  if (openai) {
    StrView interactive = AuthGuidance(&arena, openai, true);
    StrView headless = AuthGuidance(&arena, openai, false);
    CHECK_ALL(StrView_Contains(interactive, "OPENAI_API_KEY"),
              StrView_Contains(interactive, "enter an API key"),
              StrView_Contains(headless, "OPENAI_API_KEY"));
  }

  CliOptions cli = {};
  StrBuf parseErr = StrBuf_Make(&arena, 256);
  const char* fullArgs[] = {"clippi", "--provider", "openai", "-m", "gpt-6.1-sol",
                            "--effort", "high", "--permission-mode", "yolo",
                            "--no-session", "--no-memory", "-p", "-", "--mode", "json"};
  CHECK(Cli_ParseArgs(&arena, (int)(sizeof(fullArgs) / sizeof(fullArgs[0])),
                      (char**)fullArgs, &cli, &parseErr) == CliParseStatus::Ok);
  CHECK_ALL(cli.ProviderOverride && strcmp(cli.ProviderOverride, "openai") == 0,
            cli.ModelOverride && strcmp(cli.ModelOverride, "gpt-6.1-sol") == 0,
            cli.HasEffortOverride, cli.EffortOverride == ModelEffort::High,
            cli.HasPermissionModeOverride,
            cli.PermissionModeOverride == AgentPermissionMode::Yolo,
            cli.NoSession, cli.NoMemory,
            cli.OnePrompt && strcmp(cli.OnePrompt, "-") == 0, cli.JsonMode);

  const char* jsonNoPrompt[] = {"clippi", "--mode", "json"};
  StrBuf_Clear(&parseErr);
  CHECK(Cli_ParseArgs(&arena, 3, (char**)jsonNoPrompt, &cli, &parseErr) ==
        CliParseStatus::Error);
  CHECK(StrView_Contains(StrBuf_View(&parseErr), "requires -p"));

  const char* conflictSession[] = {"clippi", "--no-session", "--continue"};
  StrBuf_Clear(&parseErr);
  CHECK(Cli_ParseArgs(&arena, 3, (char**)conflictSession, &cli, &parseErr) ==
        CliParseStatus::Error);

  const char* badEffort[] = {"clippi", "--effort", "turbo"};
  StrBuf_Clear(&parseErr);
  CHECK(Cli_ParseArgs(&arena, 3, (char**)badEffort, &cli, &parseErr) ==
        CliParseStatus::Error);

  const char* upgradeArgs[] = {"clippi", "upgrade", "--version", "1.2.3"};
  StrBuf_Clear(&parseErr);
  CHECK(Cli_ParseArgs(&arena, 4, (char**)upgradeArgs, &cli, &parseErr) ==
        CliParseStatus::Upgrade);
  CHECK(cli.UpgradeVersion && strcmp(cli.UpgradeVersion, "1.2.3") == 0);

  ArenaRelease(&arena);
}

bool ChooseModalOption(Tui* tui, StrView title, u32 index) {
  if (!WaitSettingsModal(tui, TuiModalKind::Select, title)) return false;
  FeedSettings(tui, "\x1b[H");
  for (u32 i = 0; i < index; i++) FeedSettings(tui, "\x1b[B");
  FeedSettings(tui, "\r");
  return true;
}

void TestAuthAndModelCommands() {
  Arena arena = ArenaCreate();
  Arena tuiArena = ArenaCreate();
  Arena fixture = ArenaCreate();

  const char* dir = "clippi_auth_model_flow_test";
  char authPath[128];
  char settingsPath[128];
  snprintf(authPath, sizeof(authPath), "%s/auth.json", dir);
  snprintf(settingsPath, sizeof(settingsPath), "%s/settings.json", dir);
  remove(authPath);
  remove(settingsPath);
#if defined(_WIN32)
  _mkdir(dir);
#else
  mkdir(dir, 0700);
#endif

  Catalog catalog = {};
  catalog.Mem = &arena;
  catalog.Providers = Array_Make<ProviderEntry>(&arena, 4);

  auto addProvider = [&](StrView id, StrView name, ProviderAuthKind authKind,
                         bool local, StrView m0, StrView m1 = {}) {
    ProviderEntry p = {};
    p.Id = id;
    p.Name = name;
    p.Api = WireApi::None;
    p.AuthKind = authKind;
    p.Local = local;
    p.DefaultModel = m0;
    p.Models = Array_Make<Model>(&arena, 2);
    Model first = {};
    first.Id = m0;
    first.Name = m0;
    first.Provider = id;
    first.Api = WireApi::None;
    Array_Push(&p.Models, first);
    if (m1.Length) {
      Model second = {};
      second.Id = m1;
      second.Name = m1;
      second.Provider = id;
      second.Api = WireApi::None;
      Array_Push(&p.Models, second);
    }
    Array_Push(&catalog.Providers, p);
  };

  addProvider(SVL("prov-a"), SVL("Provider A"), ProviderAuthKind::ApiKey, false,
              SVL("model-a1"));
  addProvider(SVL("prov-b"), SVL("Provider B"), ProviderAuthKind::ApiKey, false,
              SVL("model-b1"), SVL("model-b2"));
  addProvider(SVL("prov-local"), SVL("Local"), ProviderAuthKind::None, true,
              SVL("local-1"));

  Credential credA = {};
  credA.Kind = CredentialKind::ApiKey;
  credA.ApiKey = SVL("sk-prov-a-initial");
  CHECK(AuthStore_WriteProvider(&fixture, SV(authPath), SVL("prov-a"), &credA));

  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository sessions = MemoryRepository_AsRepository(&memory);
  SessionCreateOptions create = {};
  create.ProjectKey = SVL("auth-model-flow-test");
  create.WorkingDirectory = SVL("C:\\synthetic");
  SessionLog log = {};
  SessionInfo info = {};
  CHECK(SessionResult_IsOk(
      sessions.Create(sessions.Ctx, &arena, &create, &log, &info)));

  const ProviderEntry* provA = &catalog.Providers.Data[0];
  const ProviderEntry* provB = &catalog.Providers.Data[1];
  const ProviderEntry* provLocal = &catalog.Providers.Data[2];

  AppAuth appAuth = {};
  appAuth.Mem = &arena;
  appAuth.Path = SV(authPath);
  appAuth.ModelCatalog = &catalog;

  AgentHarnessConfig config = {};
  config.ModelInfo = provA->Models.Data[0];
  config.ProviderImpl = TestChatProvider(&arena, provA);
  config.AuthUser = &appAuth;
  config.ResolveAuth = AppResolveAuth;
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  Tui* tui = ArenaPushStruct(&tuiArena, Tui);
  TuiOpts options = {};
  options.ModelName = provA->Models.Data[0].Id;
  Tui_InitModel(tui, &tuiArena, options);

  InteractiveRuntime rt = {};
  InteractiveRuntime_Init(&rt, &arena);
  rt.AuthPath = SV(authPath);
  rt.SettingsPath = SV(settingsPath);
  rt.ModelCatalog = &catalog;
  rt.ProviderInfo = provA;
  rt.CurrentModel = provA->Models.Data[0];
  rt.Harness = &harness;
  rt.Sessions = &sessions;
  rt.TuiView = tui;
  rt.Auth = &appAuth;

  RuntimeCommandCapture capture = {};
  AppCommandUx ux = {&capture, CaptureRuntimeNotice, CaptureRuntimeError};
  SecretCommandRun run = {&rt, ux, {}, {}, false};
  Thread worker = {};

  run.Command = SVL("/model");
  CHECK(Thread_Start(&worker, RunSecretCommand, &run));
  bool ok = ChooseModalOption(tui, SVL("Choose a model provider"), 1) &&
            WaitSettingsModal(tui, TuiModalKind::Text, SVL("Sign in to Provider B"),
                              TextInputMode::Secret);
  if (ok) {
    FeedSettings(tui, "\x7f");
    ok = WaitSettingsModal(tui, TuiModalKind::Select, SVL("Choose a model provider"));
  }
  if (ok) {
    FeedSettings(tui, "\x1b");
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(tui, &worker);
  }
  Credential checkCred = {};
  CHECK_ALL(rt.ProviderInfo == provA,
            StrView_EqCStr(rt.CurrentModel.Id, "model-a1"),
            !AuthStore_ReadProvider(&fixture, SV(authPath), SVL("prov-b"), &checkCred));

  capture = {};
  run.Command = SVL("/model");
  CHECK(Thread_Start(&worker, RunSecretCommand, &run));
  ok = ChooseModalOption(tui, SVL("Choose a model provider"), 1) &&
       WaitSettingsModal(tui, TuiModalKind::Text, SVL("Sign in to Provider B"),
                         TextInputMode::Secret);
  if (ok) {
    FeedSettings(tui, "sk-prov-b-secret\r");
    ok = ChooseModalOption(tui, SVL("Choose Provider B model"), 1);
  }
  if (ok) {
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(tui, &worker);
  }
  CHECK(AuthStore_ReadProvider(&fixture, SV(authPath), SVL("prov-b"), &checkCred));
  CHECK_ALL(capture.Errors == 0,
            rt.ProviderInfo == provB,
            StrView_EqCStr(rt.CurrentModel.Id, "model-b2"),
            StrView_Contains(capture.LastNotice, "Using Provider B model 'model-b2'."),
            StrView_EqCStr(checkCred.ApiKey, "sk-prov-b-secret"));
  AppSettings saved = {};
  CHECK(AppSettings_Load(&fixture, SV(settingsPath), &saved) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(StrView_EqCStr(saved.Provider, "prov-b"),
            StrView_EqCStr(saved.Model, "model-b2"));

  capture = {};
  run.Command = SVL("/auth");
  CHECK(Thread_Start(&worker, RunSecretCommand, &run));
  ok = ChooseModalOption(tui, SVL("Choose a provider to manage credentials"), 0) &&
       ChooseModalOption(tui, SVL("Provider A credentials"), 1);
  if (ok) {
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(tui, &worker);
  }
  CHECK_ALL(capture.Errors == 0,
            StrView_EqCStr(capture.LastNotice, "Signed out of Provider A."),
            !AuthStore_ReadProvider(&fixture, SV(authPath), SVL("prov-a"), &checkCred),
            rt.ProviderInfo == provB,
            StrView_EqCStr(rt.CurrentModel.Id, "model-b2"));

  capture = {};
  run.Command = SVL("/auth");
  CHECK(Thread_Start(&worker, RunSecretCommand, &run));
  ok = ChooseModalOption(tui, SVL("Choose a provider to manage credentials"), 0) &&
       WaitSettingsModal(tui, TuiModalKind::Text, SVL("Sign in to Provider A"),
                         TextInputMode::Secret);
  if (ok) {
    FeedSettings(tui, "sk-prov-a-updated\r");
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(tui, &worker);
  }
  CHECK(AuthStore_ReadProvider(&fixture, SV(authPath), SVL("prov-a"), &checkCred));
  CHECK_ALL(capture.Errors == 0,
            StrView_EqCStr(capture.LastNotice,
                           "Signed in to Provider A. Run /model to switch to it."),
            StrView_EqCStr(checkCred.ApiKey, "sk-prov-a-updated"),
            rt.ProviderInfo == provB,
            StrView_EqCStr(rt.CurrentModel.Id, "model-b2"));

  capture = {};
  run.Command = SVL("/model");
  CHECK(Thread_Start(&worker, RunSecretCommand, &run));
  ok = ChooseModalOption(tui, SVL("Choose a model provider"), 2) &&
       ChooseModalOption(tui, SVL("Choose Local model"), 0);
  if (ok) {
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(tui, &worker);
  }
  CHECK_ALL(capture.Errors == 0, rt.ProviderInfo == provLocal,
            StrView_EqCStr(rt.CurrentModel.Id, "local-1"));

  capture = {};
  run.Command = SVL("/auth");
  CHECK(Thread_Start(&worker, RunSecretCommand, &run));
  ok = ChooseModalOption(tui, SVL("Choose a provider to manage credentials"), 2);
  if (ok) {
    Thread_Join(&worker);
  } else {
    StopSettingsWorker(tui, &worker);
  }
  CHECK_ALL(capture.Errors == 0,
            StrView_EqCStr(capture.LastNotice,
                           "Local does not require authentication."));

  InteractiveRuntime_Release(&rt);
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  sessions.Close(sessions.Ctx);
  remove(authPath);
  remove(settingsPath);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif
  ArenaRelease(&fixture);
  ArenaRelease(&tuiArena);
  ArenaRelease(&arena);
}

}

void TestApp() {
  TestSessionProjectKey();
  TestProjectKeyComparison();
  TestRuntimeCommandArena();
  TestRuntimeSetPromptOptions();
  TestRuntimePersistSettings();
  TestRuntimePermissionCommandEdges();
  TestRuntimeRefreshPermissionReviewer();
  TestRuntimeReviewerFollowsProvider();
  TestRuntimeReviewerReload();
  TestRuntimeSelectionPrecedence();
  TestCliOverridesAndPromptInput();
  TestRuntimeAskUserNonInteractive();
  TestEventPumpTranscriptLifecycle();
  TestJsonOutput();
  TestSecretSettingsCommands();
  TestAuthAndModelCommands();
  TestRuntimeAskUserFreeText();
  TestPlainTextInputPrivacy();
  TestConfigPaths();
  TestTrustChoiceMenu();
  TestCommandResultMapping();
}
