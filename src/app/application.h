#pragma once

#include "app/settings.h"
#include "app/update.h"
#include "auth/resolve.h"
#include "llm/catalog.h"
#include "session/jsonl_repository.h"
#include "tools/tool_select.h"

struct AppAuth {
  Arena Mem;
  Mutex Lock;
  StrView Path;
  const Catalog* ModelCatalog;
  AuthTokenCache Cache = {};

  AppAuth(StrView path, const Catalog* catalog);
  ~AppAuth();
  AppAuth(const AppAuth&) = delete;
  AppAuth& operator=(const AppAuth&) = delete;
};

struct Application {
  Arena* Mem;
  AppSettings Settings;
  StrView SettingsPath;
  StrView AgentDirectory;
  StrView TrustPath;
  StrView AuthPath;
  StrView HookPath;
  Catalog* ModelCatalog;
  AppAuth* Auth;
  SessionRepository* Sessions;
  JsonlRepository* JsonlSessions;
  ProjectTrustOverride TrustOverride;
  ToolSelection Tools;
  StrView TrajectoryPath;
  UpdateCheck Update;
};

struct AgentHarness;
struct LlmClient;

struct AppSelection {
  const ProviderEntry* ProviderInfo;
  StrView ModelId;
  AppSettings Settings;
};

void AppAuth_Invalidate(AppAuth* auth, StrView provider = {});
void AppAuth_CacheToken(AppAuth* auth, StrView provider, StrView token, StrView accountId = {},
                        u64 expiresAtMs = 0);
bool AppAuth_GetCached(AppAuth* auth, Arena* arena, StrView provider, ProviderAuth* out);

LlmClient* App_CreateClient(Arena* arena, const ProviderEntry* provider, const Model* model,
                            AppAuth* auth, ProviderAuth initial);

Provider App_CreateProvider(Arena* arena, const ProviderEntry* provider, const Model* model,
                            AppAuth* auth);

bool AppAuth_Resolve(void* user, Arena* arena, StrView provider, volatile i32* abort,
                     ProviderAuth* out);

bool ResolvePromptAuth(AgentHarness* harness, volatile i32* abort);

void AppCatalog_Init(Catalog* catalog, Arena* arena, StrView dataRoot);

AppSelection Application_LoadSelection(Arena* arena, Catalog* catalog, StrView settingsPath,
                                       const char* modelOverride,
                                       const char* providerOverride = nullptr,
                                       bool* unknownProvider = nullptr);
