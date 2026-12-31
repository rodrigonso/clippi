#pragma once
#include "base/arena.h"
#include "base/array.h"
#include "base/str.h"
#include "json/json.h"
#include "llm/types.h"

enum class ProviderAuthKind : u8 {
  ApiKey,
  OAuthChatGpt,
  None,
};

enum class KeyRefKind : u8 {
  None,
  Env,
  Keychain,
};

struct KeyRef {
  KeyRefKind Kind;
  StrView Name;
};

struct ProviderHeader {
  StrView Name;
  StrView Value;
};

constexpr u32 PROVIDER_MAX_ENV_VARS = 4;

struct ProviderEntry {
  StrView Id;
  StrView Name;
  WireApi Api;
  StrView BaseUrl;
  StrView BaseUrlEnvVar;
  StrView DefaultModel;
  StrView EnvVars[PROVIDER_MAX_ENV_VARS];
  u32 EnvVarCount;
  ProviderAuthKind AuthKind;
  KeyRef ApiKeyRef;
  Array<ProviderHeader> Headers;
  Array<Model> Models;
  bool Configured;
  bool Local;
};

struct Catalog {
  Arena* Mem;
  Array<ProviderEntry> Providers;
};

struct ModelsDevSaveResult {
  StrView Path;
  StrView Error;
  u32 ProviderCount;
  u32 ModelCount;
};

void Catalog_Init(Catalog* catalog, Arena* arena);
// Only adds models the built-in providers don't already list.
bool Catalog_LoadModelsDevJson(Catalog* catalog, StrView json);
bool Catalog_SaveModelsDev(Arena* arena, StrView dataRoot, StrView json,
                           ModelsDevSaveResult* out);
bool Catalog_LoadProviderCacheJson(Catalog* catalog, StrView providerId, StrView json);
void Catalog_LoadCachedOverlays(Catalog* catalog, StrView dataRoot);
bool Catalog_LoadSettingsProviders(Catalog* catalog, const JsonValue* providersObj,
                                   StrBuf* errorOut);

const ProviderEntry* Catalog_FindProvider(const Catalog* catalog, StrView id);
ProviderEntry* Catalog_FindProviderMut(Catalog* catalog, StrView id);
const Model* Catalog_FindModelInProvider(const ProviderEntry* provider, StrView modelId);
void Catalog_ApplyLiveModels(Catalog* catalog, StrView providerId,
                             Model* models, u32 count);

StrView Catalog_ResolveBaseUrl(Arena* arena, const ProviderEntry* provider,
                               const Model* model = nullptr);
WireApi Catalog_ResolveWireApi(const ProviderEntry* provider,
                               const Model* model = nullptr);

bool Catalog_SplitModelRef(const Catalog* catalog, StrView ref,
                           StrView* outProvider, StrView* outModelId);
bool Catalog_ResolveModel(const Catalog* catalog, Arena* arena,
                          StrView explicitProvider, StrView modelRef,
                          const ProviderEntry** outProvider, Model* outModel);

StrView Catalog_ProviderLabel(Arena* arena, const ProviderEntry* provider);
bool Catalog_IsLoopbackUrl(StrView url);
bool Catalog_SaveProviderCache(StrView dataRoot, StrView providerId,
                               const Model* models, u32 count);
