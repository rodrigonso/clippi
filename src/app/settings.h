#pragma once
#include "agent/primitives.h"
#include "base/arena.h"
#include "base/array.h"
#include "base/basics.h"
#include "base/str.h"
#include "agent/permissions.h"
#include "app/project_trust.h"
#include "llm/types.h"
#include "tui/theme.h"

constexpr u32 APP_SETTINGS_MAX_CACHE_IDLE_MINUTES = 24 * 60;

struct ProviderModelChoice {
  StrView Provider;
  StrView Model;
};

StrView ProviderModelChoice_Find(const Array<ProviderModelChoice>* choices, StrView provider);
Array<ProviderModelChoice> ProviderModelChoice_Set(Arena* arena,
                                                   const Array<ProviderModelChoice>* choices,
                                                   StrView provider, StrView model);

struct AppSettings {
  StrView Provider;
  StrView Model;
  DefaultProjectTrust DefaultTrust;
  ModelRequestProfile Profile;
  AgentRetryPolicy Retry = AgentRetryPolicy_Default();
  AgentTurnLimitPolicy TurnLimit = AgentTurnLimitPolicy_Default();
  AgentPermissionMode PermissionMode = AgentPermissionMode::Auto;
  Array<ProviderModelChoice> PermissionReviewerModels;
  bool YoloAcknowledged = false;
  TuiThemeMode Theme = TuiThemeMode::Auto;
  bool ModelHandoff = true;
  bool Memory = true;
  bool NetworkOnApproval = true;
  StrView DreamModel;
  bool HasCacheIdleMinutes = false;
  u32 CacheIdleMinutes = 0;
  Array<StrView> Skills;
  Array<StrView> PromptTemplates;
  StrView ProvidersJson;
};

enum class AppSettingsLoadResult : u8 {
  Success,
  Missing,
  Malformed,
  ReadFailure,
};

StrView AppSettings_DefaultPath(Arena* arena);

AppSettingsLoadResult AppSettings_Load(Arena* arena, StrView path, AppSettings* out);
bool AppSettings_Save(Arena* arena, StrView path, const AppSettings* settings);
