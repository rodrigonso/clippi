#include "app/application.h"

#include <stdio.h>

#include "agent/harness.h"
#include "auth/store.h"
#include "json/json.h"
#include "llm/client.h"

namespace {

struct UnauthorizedRefreshCtx {
  AppAuth* Auth;
  const ProviderEntry* ProviderInfo;
};

bool RefreshOnUnauthorized(void* user, Arena* arena, ProviderAuth* outAuth, StrView* outError) {
  UnauthorizedRefreshCtx* ctx = (UnauthorizedRefreshCtx*)user;
  if (!ctx || !ctx->Auth || !ctx->ProviderInfo) return false;
  AuthResolveResult res =
      Auth_ResolveProvider(arena, ctx->ProviderInfo, ctx->Auth->Path, true, nullptr);
  if (res.Status != AuthResolveStatus::Success) {
    if (outError) *outError = res.Error;
    return false;
  }
  if (res.Auth.Token.Length) {
    AppAuth_CacheToken(ctx->Auth, ctx->ProviderInfo->Id, res.Auth.Token, res.Auth.AccountId,
                       res.ExpiresAtMs);
  }
  *outAuth = res.Auth;
  return true;
}

void WarnUsingDefaults(StrView path, const ProviderEntry* defaults, const char* reason) {
  fprintf(stderr, "warning: %s %.*s; using built-in defaults provider '%.*s', model '%.*s'\n",
          reason, (int)path.Length, path.Data, (int)defaults->Id.Length, defaults->Id.Data,
          (int)defaults->DefaultModel.Length, defaults->DefaultModel.Data);
}

void ApplySettingsProvidersJson(Catalog* catalog, StrView providersJson) {
  if (!catalog || !providersJson.Length) return;
  Arena scratch = ArenaCreate((usize)1 << 20);
  JsonValue* parsed = Json_Parse(&scratch, providersJson);
  if (Json_IsObject(parsed)) {
    StrBuf err = StrBuf_Make(&scratch, 128);
    Catalog_LoadSettingsProviders(catalog, parsed, &err);
  }
  ArenaRelease(&scratch);
}

}

AppAuth::AppAuth(StrView path, const Catalog* catalog)
    : Mem(ArenaCreate((usize)4 << 20)), Path(path), ModelCatalog(catalog) {
  Mutex_Init(&Lock);
}

AppAuth::~AppAuth() {
  Mutex_Destroy(&Lock);
  ArenaReleaseSecure(&Mem);
}

void AppAuth_Invalidate(AppAuth* auth, StrView provider) {
  if (!auth) return;
  ScopedLock lock(&auth->Lock);
  if (!provider.Length || StrView_Eq(auth->Cache.Provider, provider))
    AuthTokenCache_Invalidate(&auth->Cache);
}

void AppAuth_CacheToken(AppAuth* auth, StrView provider, StrView token, StrView accountId,
                        u64 expiresAtMs) {
  if (!auth) return;
  ScopedLock lock(&auth->Lock);
  auth->Cache = {};
  ArenaResetSecure(&auth->Mem);
  FFI(!AuthTokenCache_Store(&auth->Mem, &auth->Cache, provider, token, accountId, expiresAtMs));
}

bool AppAuth_GetCached(AppAuth* auth, Arena* arena, StrView provider, ProviderAuth* out) {
  ScopedLock lock(&auth->Lock);
  StrView token = {};
  if (!AuthTokenCache_Get(&auth->Cache, provider, &token) ||
      (auth->Cache.ExpiresAtMs &&
       Credential_NeedsRefresh(auth->Cache.ExpiresAtMs, NowMillis())))
    return false;
  out->Token = StrView_Dup(arena, token);
  out->AccountId = StrView_Dup(arena, auth->Cache.AccountId);
  return true;
}

LlmClient* App_CreateClient(Arena* arena, const ProviderEntry* provider, const Model* model,
                            AppAuth* auth, ProviderAuth initial) {
  LlmClient* client = ArenaPushStruct(arena, LlmClient);
  StrView baseUrl = Catalog_ResolveBaseUrl(arena, provider, model);
  LlmClient_Init(client, provider, baseUrl, initial);
  if (auth && provider) {
    UnauthorizedRefreshCtx* refreshCtx = ArenaPushStruct(arena, UnauthorizedRefreshCtx);
    refreshCtx->Auth = auth;
    refreshCtx->ProviderInfo = provider;
    client->OnUnauthorized.User = refreshCtx;
    client->OnUnauthorized.Refresh = RefreshOnUnauthorized;
  }
  return client;
}

Provider App_CreateProvider(Arena* arena, const ProviderEntry* provider, const Model* model,
                            AppAuth* auth) {
  return LlmClient_MakeProvider(App_CreateClient(arena, provider, model, auth, {}));
}

bool AppAuth_Resolve(void* user, Arena* arena, StrView providerId, volatile i32* abort,
                     ProviderAuth* out) {
  if (out) *out = {};
  if (!out || !user) return false;
  AppAuth* aa = (AppAuth*)user;
  if (abort && Atomic_LoadI32(abort)) return false;

  if (AppAuth_GetCached(aa, arena, providerId, out)) return true;

  const ProviderEntry* provider =
      aa->ModelCatalog ? Catalog_FindProvider(aa->ModelCatalog, providerId) : nullptr;
  if (provider) {
    AuthResolveResult resolved = Auth_ResolveProvider(arena, provider, aa->Path, false, abort);
    if (resolved.Status != AuthResolveStatus::Success) return false;
    if (resolved.Auth.Token.Length) {
      AppAuth_CacheToken(aa, providerId, resolved.Auth.Token, resolved.Auth.AccountId,
                         resolved.ExpiresAtMs);
    }
    *out = resolved.Auth;
    return true;
  }

  StrView token = Auth_ResolveToken(arena, aa->Path, providerId, nullptr);
  if (!token.Length) return false;
  AppAuth_CacheToken(aa, providerId, token);
  out->Token = token;
  return true;
}

bool ResolvePromptAuth(AgentHarness* harness, volatile i32* abort) {
  if (!harness || (abort && Atomic_LoadI32(abort))) return false;
  if (!harness->Config.ResolveAuth) return harness->Config.Stream.Auth.Token.Length > 0;
  Arena scratch = ArenaCreate();
  ProviderAuth auth = {};
  bool resolved = harness->Config.ResolveAuth(harness->Config.AuthUser, &scratch,
                                              harness->Config.ModelInfo.Provider, abort, &auth);
  ArenaReleaseSecure(&scratch);
  return resolved && !(abort && Atomic_LoadI32(abort));
}

void AppCatalog_Init(Catalog* catalog, Arena* arena, StrView dataRoot) {
  Catalog_Init(catalog, arena);
  // Before the overlays: models.dev lists general variables such as GITHUB_TOKEN
  // that child tools need.
  Auth_RegisterCatalogEnvNames(catalog);
  if (dataRoot.Length) Catalog_LoadCachedOverlays(catalog, dataRoot);
}

AppSelection Application_LoadSelection(Arena* arena, Catalog* catalog, StrView settingsPath,
                                       const char* modelOverride, const char* providerOverride,
                                       bool* unknownProvider) {
  if (unknownProvider) *unknownProvider = false;
  AppSelection selected = {};
  if (!catalog || !catalog->Providers.Count) return selected;
  const ProviderEntry* defaults = &catalog->Providers.Data[0];
  selected.ProviderInfo = defaults;
  selected.ModelId = defaults->DefaultModel;

  AppSettings* settings = &selected.Settings;
  AppSettingsLoadResult load = AppSettings_Load(arena, settingsPath, settings);
  if (load == AppSettingsLoadResult::Success) {
    ApplySettingsProvidersJson(catalog, settings->ProvidersJson);
    StrView cfgProvider = settings->Provider;
    StrView cfgModel = settings->Model;
    if (!cfgProvider.Length) {
      Catalog_SplitModelRef(catalog, settings->Model, &cfgProvider, &cfgModel);
    }
    const ProviderEntry* configured =
        cfgProvider.Length ? Catalog_FindProvider(catalog, cfgProvider) : nullptr;
    if (configured) {
      selected.ProviderInfo = configured;
      selected.ModelId = cfgModel.Length ? cfgModel : configured->DefaultModel;
    } else {
      settings->Profile = {};
      fprintf(stderr,
              "warning: settings %.*s names unknown provider '%.*s'; using built-in defaults "
              "provider '%.*s', model '%.*s'\n",
              (int)settingsPath.Length, settingsPath.Data, (int)cfgProvider.Length,
              cfgProvider.Data, (int)defaults->Id.Length, defaults->Id.Data,
              (int)defaults->DefaultModel.Length, defaults->DefaultModel.Data);
    }
  } else if (load == AppSettingsLoadResult::Malformed) {
    WarnUsingDefaults(settingsPath, defaults, "settings file is malformed:");
  } else if (load == AppSettingsLoadResult::ReadFailure) {
    WarnUsingDefaults(settingsPath, defaults, "could not read settings file:");
  }

  if (providerOverride) {
    const ProviderEntry* overridden = Catalog_FindProvider(catalog, SV(providerOverride));
    if (!overridden) {
      if (unknownProvider) *unknownProvider = true;
      selected.ProviderInfo = nullptr;
      selected.ModelId = {};
      return selected;
    }
    if (overridden != selected.ProviderInfo) {
      selected.ProviderInfo = overridden;
      selected.ModelId = overridden->DefaultModel;
      selected.Settings.Profile = {};
    }
  }

  if (modelOverride) {
    StrView raw = SV(modelOverride);
    if (!providerOverride) {
      StrView splitProv = {};
      StrView splitModel = {};
      if (Catalog_SplitModelRef(catalog, raw, &splitProv, &splitModel) && splitProv.Length) {
        const ProviderEntry* fromRef = Catalog_FindProvider(catalog, splitProv);
        // Several providers list the same model id; stay on the selected one.
        bool namesProvider =
            raw.Length > splitProv.Length && raw.Data[splitProv.Length] == '/' &&
            StrView_EqInsensitiveAscii(StrView{raw.Data, splitProv.Length}, splitProv);
        if (!namesProvider && Catalog_FindModelInProvider(selected.ProviderInfo, raw))
          fromRef = nullptr;
        if (fromRef) {
          if (fromRef != selected.ProviderInfo) selected.Settings.Profile = {};
          selected.ProviderInfo = fromRef;
          selected.ModelId = splitModel;
          return selected;
        }
      }
    }
    selected.ModelId = raw;
  }
  return selected;
}
