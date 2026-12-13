#include "app/auth_flow.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/settings.h"
#include "auth/openai_codex_oauth.h"
#include "auth/secrets.h"
#include "auth/store.h"
#include "base/thread.h"
#include "json/json.h"
#include "llm/client.h"
#include "llm/wire/wire.h"

namespace {

struct UnauthorizedRefreshCtx {
  AppAuth* Auth;
  const ProviderEntry* ProviderInfo;
};

bool RefreshOnUnauthorized(void* user, Arena* arena, ProviderAuth* outAuth,
                           StrView* outError) {
  UnauthorizedRefreshCtx* ctx = (UnauthorizedRefreshCtx*)user;
  if (!ctx || !ctx->Auth || !ctx->ProviderInfo) return false;
  AuthResolveResult res = Auth_ResolveProvider(
      arena, ctx->ProviderInfo, ctx->Auth->Path, true, nullptr);
  if (res.Status != AuthResolveStatus::Success) {
    if (outError) *outError = res.Error;
    return false;
  }
  if (res.Auth.Token.Length) {
    AuthTokenCache_Store(ctx->Auth->Mem, &ctx->Auth->Cache,
                         ctx->ProviderInfo->Id, res.Auth.Token,
                         res.Auth.AccountId, res.ExpiresAtMs);
  }
  *outAuth = res.Auth;
  return true;
}

bool AppAuth_CacheToken(AppAuth* auth, StrView provider, StrView token,
                        StrView accountId = {}, u64 expiresAtMs = 0) {
  return auth && AuthTokenCache_Store(auth->Mem, &auth->Cache, provider, token,
                                      accountId, expiresAtMs);
}

bool ReturnAuth(Arena* arena, StrView token, StrView accountId,
                ProviderAuth* out) {
  out->Token = token.Length ? StrView_Dup(arena, token) : StrView{};
  out->AccountId = accountId.Length ? StrView_Dup(arena, accountId) : StrView{};
  return true;
}

Model ModelDup(Arena* arena, const Model& m) {
  Model copy = m;
  copy.Id = StrView_Dup(arena, m.Id);
  copy.Name = StrView_Dup(arena, m.Name);
  copy.Provider = StrView_Dup(arena, m.Provider);
  copy.BaseUrl = StrView_Dup(arena, m.BaseUrl);
  return copy;
}

void WarnUsingDefaults(StrView path, const ProviderEntry* defaults,
                       const char* reason) {
  fprintf(stderr,
          "warning: %s %.*s; using built-in defaults provider '%.*s', model '%.*s'\n",
          reason, (int)path.Length, path.Data, (int)defaults->Id.Length,
          defaults->Id.Data, (int)defaults->DefaultModel.Length,
          defaults->DefaultModel.Data);
}

bool PickProvider(InteractiveRuntime* rt, StrView title,
                  const ProviderEntry** outProvider,
                  AppCommandHandlerResult* outResult) {
  *outProvider = nullptr;
  Arena scratch = ArenaCreate((usize)8 << 20);
  u32 count = rt->ModelCatalog ? rt->ModelCatalog->Providers.Count : 0;
  if (!count) {
    ArenaRelease(&scratch);
    *outResult = {AppCommandHandlerStatus::Failed, SVL("No providers are available.")};
    return false;
  }

  const ProviderEntry** entries =
      ArenaPushArray(&scratch, const ProviderEntry*, count);
  StrView* options = ArenaPushArray(&scratch, StrView, count);
  u32 initial = 0;
  for (u32 i = 0; i < count; i++) {
    const ProviderEntry* entry = &rt->ModelCatalog->Providers.Data[i];
    entries[i] = entry;
    options[i] = Catalog_ProviderLabel(&scratch, entry);
    if (rt->ProviderInfo && StrView_Eq(rt->ProviderInfo->Id, entry->Id))
      initial = i;
  }

  u32 selected = 0;
  RuntimeInputResult result =
      RuntimeSelect(rt, title, options, count, &selected, initial);
  const ProviderEntry* entry =
      result == RuntimeInputResult::Confirmed ? entries[selected] : nullptr;
  ArenaRelease(&scratch);
  if (result == RuntimeInputResult::Confirmed && entry) {
    *outProvider = entry;
    return true;
  }
  *outResult = result == RuntimeInputResult::Back
                   ? ReturnToCommandPalette(rt)
                   : AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled,
                                             StrView{}};
  return false;
}

bool ProviderIsKeyless(Arena* arena, const ProviderEntry* provider) {
  if (!provider || provider->ApiKeyRef.Kind != KeyRefKind::None) return false;
  if (provider->Local || provider->AuthKind == ProviderAuthKind::None)
    return true;
  return Catalog_IsLoopbackUrl(Catalog_ResolveBaseUrl(arena, provider));
}

StrView FindActiveProviderEnvVar(const ProviderEntry* provider) {
  if (!provider) return {};
  for (u32 i = 0; i < provider->EnvVarCount; i++) {
    StrView name = provider->EnvVars[i];
    if (!name.Length || name.Length >= 128) continue;
    char buf[128];
    memcpy(buf, name.Data, name.Length);
    buf[name.Length] = '\0';
    const char* val = getenv(buf);
    if (val && *val) return name;
  }
  return {};
}

bool ResolveProviderAuth(InteractiveRuntime* rt, Arena* arena,
                         const ProviderEntry* provider, const AppCommandUx* ux,
                         ProviderAuth* outAuth, bool* outCancelled) {
  *outAuth = {};
  *outCancelled = false;
  if (provider->AuthKind == ProviderAuthKind::None &&
      provider->ApiKeyRef.Kind == KeyRefKind::None &&
      provider->EnvVarCount == 0)
    return true;
  if (!rt->Auth) return ProviderIsKeyless(arena, provider);

  StrView cached = {};
  if (AuthTokenCache_Get(&rt->Auth->Cache, provider->Id, &cached) &&
      (!rt->Auth->Cache.ExpiresAtMs ||
       !Credential_NeedsRefresh(rt->Auth->Cache.ExpiresAtMs, NowMillis()))) {
    return AppResolveAuth(rt->Auth, arena, provider->Id, nullptr, outAuth);
  }

  Arena opArena = ArenaCreate((usize)64 << 10);
  StrBuf label = StrBuf_Make(&opArena, provider->Name.Length + 32);
  StrBuf_AppendCStr(&label, "Checking ");
  StrBuf_Append(&label, provider->Name);
  StrBuf_AppendCStr(&label, " credentials");
  volatile i32* abort = RuntimeBeginOperation(rt, ux, StrBuf_View(&label));
  bool resolved = AppResolveAuth(rt->Auth, arena, provider->Id, abort, outAuth);
  bool cancelled = RuntimeEndOperation(rt);
  ArenaRelease(&opArena);

  if (cancelled || (abort && Atomic_LoadI32(abort))) {
    *outCancelled = true;
    return false;
  }
  return resolved;
}

constexpr u32 OAUTH_DEVICE_WAIT_MS = 10 * 60 * 1000;

bool SleepAbortableMs(u32 totalMs, volatile i32* abort) {
  for (u32 elapsed = 0; elapsed < totalMs; elapsed += 100) {
    if (abort && Atomic_LoadI32(abort)) return false;
    u32 step = totalMs - elapsed < 100 ? totalMs - elapsed : 100;
    Sleep_Ms(step);
  }
  return !(abort && Atomic_LoadI32(abort));
}

AppCommandHandlerResult RunChatGptDeviceCodeLogin(
    InteractiveRuntime* rt, const ProviderEntry* provider,
    const AppCommandUx* ux) {
  Arena scratch = ArenaCreate((usize)8 << 20);
  volatile i32* abort =
      RuntimeBeginOperation(rt, ux, SVL("Starting ChatGPT device sign-in"));
  OpenAICodexDeviceCode started =
      OpenAICodexOAuth_StartDeviceCode(&scratch, abort);
  bool cancelled = RuntimeEndOperation(rt);
  if (cancelled) {
    ArenaReleaseSecure(&scratch);
    return {AppCommandHandlerStatus::Cancelled, SVL("Authentication cancelled.")};
  }
  if (!started.Ok) {
    StrBuf message = StrBuf_Make(&scratch, started.Error.Length + 48);
    StrBuf_AppendCStr(&message, "ChatGPT device sign-in failed: ");
    StrBuf_Append(&message, started.Error);
    AppCommandHandlerResult fail =
        RuntimeOwnedFailure(rt, StrBuf_View(&message));
    ArenaReleaseSecure(&scratch);
    return fail;
  }

  StrBuf notice = StrBuf_Make(&scratch, started.VerificationUrl.Length +
                                            started.UserCode.Length + 128);
  StrBuf_AppendCStr(&notice, "Visit ");
  StrBuf_Append(&notice, started.VerificationUrl);
  StrBuf_AppendCStr(&notice, " and enter code: ");
  StrBuf_Append(&notice, started.UserCode);
  EmitCommandNotice(ux, StrBuf_View(&notice));

  abort = RuntimeBeginOperation(rt, ux, SVL("Waiting for ChatGPT device approval"));
  u32 intervalSec = started.IntervalSeconds ? started.IntervalSeconds : 5;
  u64 deadline = MonotonicMillis() + OAUTH_DEVICE_WAIT_MS;
  OpenAICodexDevicePoll poll = {};
  for (;;) {
    if (!SleepAbortableMs(intervalSec * 1000, abort)) {
      poll.Status = OpenAICodexDevicePollStatus::Failed;
      break;
    }
    if (MonotonicMillis() >= deadline) {
      poll.Status = OpenAICodexDevicePollStatus::Failed;
      poll.Error = SVL("timed out waiting for device sign-in approval");
      break;
    }
    poll = OpenAICodexOAuth_PollDeviceCode(&scratch, started.DeviceAuthId,
                                           started.UserCode, abort);
    if (poll.Status != OpenAICodexDevicePollStatus::Pending) break;
  }

  OpenAICodexTokens tokens = {};
  if (poll.Status == OpenAICodexDevicePollStatus::Ready) {
    RuntimeSetOperationStatus(rt, ux, SVL("Completing ChatGPT sign-in."));
    tokens = OpenAICodexOAuth_ExchangeDevice(
        &scratch, poll.AuthorizationCode, poll.CodeVerifier, abort);
  }
  cancelled = RuntimeEndOperation(rt);

  AppCommandHandlerResult result = {AppCommandHandlerStatus::Success, StrView{}};
  if (cancelled) {
    result = {AppCommandHandlerStatus::Cancelled, SVL("Authentication cancelled.")};
  } else if (poll.Status != OpenAICodexDevicePollStatus::Ready) {
    StrBuf message = StrBuf_Make(&scratch, poll.Error.Length + 48);
    StrBuf_AppendCStr(&message, "ChatGPT device sign-in failed: ");
    StrBuf_Append(&message, poll.Error.Length ? poll.Error : SVL("polling failed"));
    result = RuntimeOwnedFailure(rt, StrBuf_View(&message));
  } else if (!tokens.Ok) {
    StrBuf message = StrBuf_Make(&scratch, tokens.Error.Length + 48);
    StrBuf_AppendCStr(&message, "ChatGPT sign-in failed: ");
    StrBuf_Append(&message, tokens.Error);
    result = RuntimeOwnedFailure(rt, StrBuf_View(&message));
  } else {
    Credential credential = {};
    credential.Kind = CredentialKind::OAuth;
    credential.AccessToken = tokens.Access;
    credential.RefreshToken = tokens.Refresh;
    credential.AccountId = tokens.AccountId;
    credential.ExpiresAtMs = tokens.ExpiresAtMs;
    if (!AuthStore_WriteProvider(&scratch, rt->AuthPath, provider->Id, &credential)) {
      result = RuntimeOwnedFailure(
          rt, SVL("Failed to save credentials to the credential store."));
    } else {
      SecretRegistry_RegisterValue(tokens.Access);
      AppAuth_CacheToken(rt->Auth, provider->Id, tokens.Access,
                         tokens.AccountId, tokens.ExpiresAtMs);
    }
  }
  ArenaReleaseSecure(&scratch);
  return result;
}

AppCommandHandlerResult RunProviderLogin(InteractiveRuntime* rt,
                                         const ProviderEntry* provider,
                                         const AppCommandUx* ux,
                                         bool* outBack) {
  if (outBack) *outBack = false;
  if (provider->ApiKeyRef.Kind != KeyRefKind::None) {
    return {AppCommandHandlerStatus::Failed,
            AuthGuidance(&rt->CommandMem, provider,
                         rt->TuiView || Term_IsInteractive())};
  }
  if (provider->AuthKind == ProviderAuthKind::OAuthChatGpt)
    return RunChatGptDeviceCodeLogin(rt, provider, ux);

  Arena scratch = ArenaCreate((usize)1 << 20);
  StrBuf title = StrBuf_Make(&scratch, provider->Name.Length + 24);
  StrBuf_AppendCStr(&title, "Sign in to ");
  StrBuf_Append(&title, provider->Name);
  AppCommandHandlerResult entered = RuntimeEnterApiKey(
      rt, provider->Id, StrBuf_View(&title), SVL("auth"), ux, outBack);
  ArenaRelease(&scratch);
  if (entered.Status == AppCommandHandlerStatus::Success)
    AppAuth_Invalidate(rt->Auth);
  return entered;
}

struct RuntimeModelChoice {
  RuntimeChoiceStatus Status;
  Model Selected;
  StrView Message;
  ModelRequestProfile Profile = {};
};

RuntimeModelChoice ChooseModelForProvider(InteractiveRuntime* rt,
                                          const ProviderEntry* provider,
                                          const ProviderAuth& auth,
                                          const AppCommandUx* ux) {
  if (!provider) {
    return RuntimeModelChoice{RuntimeChoiceStatus::Failed, Model{},
                              SVL("No provider is selected.")};
  }

  Arena scratch = ArenaCreate((usize)64 << 20);
  StrBuf label = StrBuf_Make(&scratch, provider->Name.Length + 32);
  StrBuf_AppendCStr(&label, "Discovering ");
  StrBuf_Append(&label, provider->Name);
  StrBuf_AppendCStr(&label, " models");
  volatile i32* abort = RuntimeBeginOperation(rt, ux, StrBuf_View(&label));

  ProviderModelList live = {};
  live.Status = ProviderModelListStatus::Unavailable;
  if (!(abort && Atomic_LoadI32(abort))) {
    RuntimeSetOperationStatus(rt, ux, SVL("Fetching the provider model catalog."));
    LlmClient client = {};
    StrView baseUrl = Catalog_ResolveBaseUrl(&scratch, provider);
    LlmClient_Init(&client, provider, baseUrl, auth);
    UnauthorizedRefreshCtx refreshCtx = {rt->Auth, provider};
    if (rt->Auth) {
      client.OnUnauthorized.User = &refreshCtx;
      client.OnUnauthorized.Refresh = RefreshOnUnauthorized;
    }
    bool codex = provider->Api == WireApi::OpenAIResponses &&
                 (provider->AuthKind == ProviderAuthKind::OAuthChatGpt ||
                  StrView_EqCStr(provider->Id, "openai-codex") ||
                  StrView_ContainsInsensitiveAscii(
                      baseUrl, SVL("chatgpt.com/backend-api")));
    if (codex) {
      client.CodexClientVersion = LlmClient_ResolveCodexClientVersion(
          &scratch, rt->AgentDirectory, nullptr, nullptr, abort);
    }
    live = LlmClient_ListModels(&scratch, &client, abort);
    if (live.Status == ProviderModelListStatus::Success && live.Count) {
      Catalog_ApplyLiveModels(rt->ModelCatalog, provider->Id, live.Models,
                              live.Count);
      if (rt->AgentDirectory.Length)
        Catalog_SaveProviderCache(rt->AgentDirectory, provider->Id, live.Models,
                                  live.Count);
    }
  }
  bool cancelled = RuntimeEndOperation(rt);

  if (cancelled || (abort && Atomic_LoadI32(abort))) {
    ArenaReleaseSecure(&scratch);
    return RuntimeModelChoice{RuntimeChoiceStatus::Cancelled, Model{}, StrView{}};
  }

  const Model* listModels = nullptr;
  u32 listCount = 0;
  if (live.Status == ProviderModelListStatus::Success && live.Count) {
    listModels = live.Models;
    listCount = live.Count;
  } else {
    if (live.Status == ProviderModelListStatus::Failed && live.Error.Length) {
      StrBuf message =
          StrBuf_Make(&scratch, provider->Name.Length + live.Error.Length + 128);
      StrBuf_AppendCStr(&message, "Live model discovery failed for ");
      StrBuf_Append(&message, provider->Name);
      StrBuf_AppendCStr(&message, ": ");
      StrBuf_Append(&message, live.Error);
      StrBuf_AppendCStr(&message, ". Showing catalog models.");
      EmitCommandNotice(ux, StrBuf_View(&message));
    }
    listModels = provider->Models.Data;
    listCount = provider->Models.Count;
  }

  u32 optionCount = listCount + 1;
  StrView* options = ArenaPushArray(&scratch, StrView, optionCount);
  u32 initial = optionCount - 1;
  for (u32 i = 0; i < listCount; i++) {
    const Model* model = &listModels[i];
    StrBuf option =
        StrBuf_Make(&scratch, model->Name.Length + model->Id.Length + 8);
    if (model->Name.Length && !StrView_Eq(model->Name, model->Id)) {
      StrBuf_Append(&option, model->Name);
      StrBuf_AppendCStr(&option, " (");
      StrBuf_Append(&option, model->Id);
      StrBuf_AppendChar(&option, ')');
    } else {
      StrBuf_Append(&option, model->Id);
    }
    options[i] = StrBuf_View(&option);
    if (rt->ProviderInfo && StrView_Eq(rt->ProviderInfo->Id, provider->Id) &&
        StrView_Eq(rt->CurrentModel.Id, model->Id)) {
      initial = i;
    } else if ((!rt->ProviderInfo ||
                !StrView_Eq(rt->ProviderInfo->Id, provider->Id)) &&
               StrView_Eq(provider->DefaultModel, model->Id)) {
      initial = i;
    }
  }
  options[listCount] = SVL("Enter a model ID manually...");

  StrBuf title = StrBuf_Make(&scratch, provider->Name.Length + 24);
  StrBuf_AppendCStr(&title, "Choose ");
  StrBuf_Append(&title, provider->Name);
  StrBuf_AppendCStr(&title, " model");

  Model chosen = {};
  ModelRequestProfile chosenProfile = {};
  for (;;) {
    u32 selected = 0;
    RuntimeInputResult selection =
        RuntimeSelect(rt, StrBuf_View(&title), options, optionCount, &selected,
                      initial);
    if (selection == RuntimeInputResult::Back) {
      ArenaReleaseSecure(&scratch);
      return RuntimeModelChoice{RuntimeChoiceStatus::Back, Model{}, StrView{}};
    }
    if (selection != RuntimeInputResult::Confirmed) {
      ArenaReleaseSecure(&scratch);
      return RuntimeModelChoice{RuntimeChoiceStatus::Cancelled, Model{},
                                StrView{}};
    }
    initial = selected;

    if (selected != listCount) {
      chosen = ModelDup(rt->Mem, listModels[selected]);
    } else {
      StrView initialId =
          rt->ProviderInfo && StrView_Eq(rt->ProviderInfo->Id, provider->Id)
              ? rt->CurrentModel.Id
              : provider->DefaultModel;
      bool returnToModels = false;
      for (;;) {
        StrView entered = {};
        RuntimeInputResult entry =
            RuntimeReadText(rt, &scratch, StrBuf_View(&title), SVL("Model ID"),
                            initialId, &entered);
        if (entry == RuntimeInputResult::Back) {
          returnToModels = true;
          break;
        }
        if (entry != RuntimeInputResult::Confirmed) {
          ArenaReleaseSecure(&scratch);
          return RuntimeModelChoice{RuntimeChoiceStatus::Cancelled, Model{},
                                    StrView{}};
        }
        entered = StrView_Trim(entered);
        if (entered.Length) {
          const ProviderEntry* resolvedProv = nullptr;
          if (!Catalog_ResolveModel(rt->ModelCatalog, rt->Mem, provider->Id,
                                    entered, &resolvedProv, &chosen)) {
            chosen = {};
            chosen.Id = StrView_Dup(rt->Mem, entered);
            chosen.Name = chosen.Id;
            chosen.Provider = StrView_Dup(rt->Mem, provider->Id);
            chosen.BaseUrl = Catalog_ResolveBaseUrl(rt->Mem, provider);
            chosen.Api = provider->Api;
          }
          break;
        }
        EmitCommandError(ux, SVL("A model ID is required."));
      }
      if (returnToModels) continue;
    }

    chosen.Provider = StrView_Dup(rt->Mem, provider->Id);
    if (!chosen.Name.Length) chosen.Name = chosen.Id;
    if (chosen.Api == WireApi::None) chosen.Api = provider->Api;
    if (!chosen.BaseUrl.Length)
      chosen.BaseUrl = Catalog_ResolveBaseUrl(rt->Mem, provider);
    if (!Model_MetadataIsValid(&chosen)) {
      ArenaReleaseSecure(&scratch);
      return RuntimeModelChoice{
          RuntimeChoiceStatus::Failed, Model{},
          SVL("The selected model has invalid capability metadata.")};
    }
    bool sameModel = rt->ProviderInfo &&
                     StrView_Eq(rt->ProviderInfo->Id, provider->Id) &&
                     StrView_Eq(rt->CurrentModel.Id, chosen.Id);
    ModelRequestProfile activeProfile =
        sameModel ? rt->Harness->Config.Stream.Profile
                  : Model_DefaultRequestProfile(&chosen);
    ModelRequestProfile preference = {};

    if (Model_EffortOptionCount(&chosen) > 1) {
      StrView effortOptions[MODEL_EFFORT_OPTION_CAPACITY] = {};
      ModelEffort effortValues[MODEL_EFFORT_OPTION_CAPACITY] = {};
      u32 effortCount = 0;
      u32 effortInitial = 0;
      for (u8 i = (u8)ModelEffort::Low; i <= (u8)ModelEffort::Ultra; i++) {
        ModelEffort effort = (ModelEffort)i;
        if (!Model_SupportsEffort(&chosen, effort)) continue;
        effortOptions[effortCount] = ModelEffort_Name(effort);
        effortValues[effortCount] = effort;
        if (activeProfile.Effort == effort) effortInitial = effortCount;
        effortCount++;
      }
      u32 effortSelected = 0;
      RuntimeInputResult effortResult =
          RuntimeSelect(rt, SVL("Choose model effort"), effortOptions,
                        effortCount, &effortSelected, effortInitial);
      if (effortResult == RuntimeInputResult::Back) continue;
      if (effortResult != RuntimeInputResult::Confirmed) {
        ArenaReleaseSecure(&scratch);
        return RuntimeModelChoice{RuntimeChoiceStatus::Cancelled, Model{},
                                  StrView{}};
      }
      preference.Effort = effortValues[effortSelected];
    }

    if (chosen.ContextWindowOptionCount > 1) {
      char contextStorage[MODEL_CONTEXT_WINDOW_OPTION_CAPACITY]
                         [MODEL_CONTEXT_WINDOW_LABEL_CAPACITY] = {};
      StrView contextOptions[MODEL_CONTEXT_WINDOW_OPTION_CAPACITY] = {};
      u32 contextInitial = 0;
      for (u32 i = 0; i < chosen.ContextWindowOptionCount; i++) {
        u32 length = ModelContextWindow_Format(
            contextStorage[i], MODEL_CONTEXT_WINDOW_LABEL_CAPACITY,
            chosen.ContextWindowOptions[i]);
        contextOptions[i] = StrView{contextStorage[i], length};
        if (activeProfile.ContextWindow == chosen.ContextWindowOptions[i])
          contextInitial = i;
      }
      u32 contextSelected = 0;
      RuntimeInputResult contextResult = RuntimeSelect(
          rt, SVL("Choose model context window"), contextOptions,
          chosen.ContextWindowOptionCount, &contextSelected, contextInitial);
      if (contextResult == RuntimeInputResult::Back) continue;
      if (contextResult != RuntimeInputResult::Confirmed) {
        ArenaReleaseSecure(&scratch);
        return RuntimeModelChoice{RuntimeChoiceStatus::Cancelled, Model{},
                                  StrView{}};
      }
      preference.ContextWindow = chosen.ContextWindowOptions[contextSelected];
    }

    chosenProfile = preference;
    break;
  }

  ArenaReleaseSecure(&scratch);
  RuntimeModelChoice result = {RuntimeChoiceStatus::Selected, chosen, StrView{}};
  result.Profile = chosenProfile;
  return result;
}

void PersistRuntimeSelection(InteractiveRuntime* rt, const AppCommandUx* ux) {
  if (RuntimePersistSettings(rt)) return;
  Arena scratch = ArenaCreate((usize)8 << 20);
  StrBuf message = StrBuf_Make(&scratch, rt->SettingsPath.Length + 96);
  StrBuf_AppendCStr(
      &message,
      "The model configuration is active, but settings could not be saved to ");
  StrBuf_Append(&message, rt->SettingsPath);
  StrBuf_AppendChar(&message, '.');
  EmitCommandError(ux, StrBuf_View(&message));
  ArenaRelease(&scratch);
}

StrView FormatActiveModelMessage(InteractiveRuntime* rt) {
  ModelRequestProfile profile = rt->Harness->Config.Stream.Profile;
  StrBuf message = StrBuf_Make(&rt->CommandMem, rt->ProviderInfo->Name.Length +
                                                    rt->CurrentModel.Id.Length +
                                                    96);
  StrBuf_AppendCStr(&message, "Using ");
  StrBuf_Append(&message, rt->ProviderInfo->Name);
  StrBuf_AppendCStr(&message, " model '");
  StrBuf_Append(&message, rt->CurrentModel.Id);
  StrBuf_AppendChar(&message, '\'');
  if (profile.Effort != ModelEffort::None) {
    StrBuf_AppendCStr(&message, " at ");
    StrBuf_Append(&message, ModelEffort_Name(profile.Effort));
    StrBuf_AppendCStr(&message, " effort");
  }
  if (profile.ContextWindow) {
    char context[MODEL_CONTEXT_WINDOW_LABEL_CAPACITY];
    u32 length =
        ModelContextWindow_Format(context, sizeof(context), profile.ContextWindow);
    StrBuf_AppendCStr(&message, " with ");
    StrBuf_Append(&message, StrView{context, length});
    StrBuf_AppendCStr(&message, " context");
  }
  StrBuf_AppendChar(&message, '.');
  return StrBuf_View(&message);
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

void AppAuth_Invalidate(AppAuth* auth) {
  if (auth) AuthTokenCache_Invalidate(&auth->Cache);
}

Provider App_CreateProvider(Arena* arena, const ProviderEntry* provider,
                            const Model* model, AppAuth* auth) {
  LlmClient* client = ArenaPushStruct(arena, LlmClient);
  StrView baseUrl = Catalog_ResolveBaseUrl(arena, provider, model);
  LlmClient_Init(client, provider, baseUrl, {});
  if (auth && provider) {
    UnauthorizedRefreshCtx* refreshCtx =
        ArenaPushStruct(arena, UnauthorizedRefreshCtx);
    refreshCtx->Auth = auth;
    refreshCtx->ProviderInfo = provider;
    client->OnUnauthorized.User = refreshCtx;
    client->OnUnauthorized.Refresh = RefreshOnUnauthorized;
  }
  return LlmClient_MakeProvider(client);
}

bool AppResolveAuth(void* user, Arena* arena, StrView providerId,
                    volatile i32* abort, ProviderAuth* out) {
  if (out) *out = {};
  if (!out || !user) return false;
  AppAuth* aa = (AppAuth*)user;
  if (abort && Atomic_LoadI32(abort)) return false;

  StrView cached = {};
  if (AuthTokenCache_Get(&aa->Cache, providerId, &cached) &&
      (!aa->Cache.ExpiresAtMs ||
       !Credential_NeedsRefresh(aa->Cache.ExpiresAtMs, NowMillis()))) {
    return ReturnAuth(arena, cached, aa->Cache.AccountId, out);
  }

  const ProviderEntry* provider =
      aa->ModelCatalog ? Catalog_FindProvider(aa->ModelCatalog, providerId)
                       : nullptr;
  if (provider) {
    AuthResolveResult resolved =
        Auth_ResolveProvider(arena, provider, aa->Path, false, abort);
    if (resolved.Status != AuthResolveStatus::Success) return false;
    if (resolved.Auth.Token.Length) {
      AppAuth_CacheToken(aa, providerId, resolved.Auth.Token,
                         resolved.Auth.AccountId, resolved.ExpiresAtMs);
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
  if (!harness->Config.ResolveAuth)
    return harness->Config.Stream.Auth.Token.Length > 0;
  harness->Config.Stream.Auth = {};
  ProviderAuth auth = {};
  if (!harness->Config.ResolveAuth(harness->Config.AuthUser, &harness->Work,
                                   harness->Config.ModelInfo.Provider, abort,
                                   &auth))
    return false;
  if (abort && Atomic_LoadI32(abort)) return false;
  harness->Config.Stream.Auth = auth;
  return true;
}

StrView AuthGuidance(Arena* arena, const ProviderEntry* provider,
                     bool interactive) {
  if (!provider) return SVL("No provider is selected.");
  StrBuf b = StrBuf_Make(arena, 256);
  if (provider->AuthKind == ProviderAuthKind::OAuthChatGpt) {
    StrBuf_AppendCStr(&b, "No usable ");
    StrBuf_Append(&b, provider->Name);
    StrBuf_AppendCStr(&b, " sign-in is available for '");
    StrBuf_Append(&b, provider->Id);
    StrBuf_AppendCStr(&b, interactive
                              ? "'. Run `/auth` to sign in with your ChatGPT "
                                "account before sending a prompt."
                              : "'. Sign in with `/auth` in an interactive "
                                "session before sending a prompt.");
    return StrBuf_View(&b);
  }
  StrBuf_AppendCStr(&b, "No credentials are configured for ");
  StrBuf_Append(&b, provider->Name);
  StrBuf_AppendCStr(&b, " ('");
  StrBuf_Append(&b, provider->Id);
  StrBuf_AppendCStr(&b, "'). ");
  if (provider->ApiKeyRef.Kind == KeyRefKind::Env) {
    StrBuf_AppendCStr(&b, "Set ");
    StrBuf_Append(&b, provider->ApiKeyRef.Name);
    StrBuf_AppendCStr(&b, " before sending a prompt.");
    return StrBuf_View(&b);
  }
  if (provider->ApiKeyRef.Kind == KeyRefKind::Keychain) {
    StrBuf_AppendCStr(&b, "Add keychain entry '");
    StrBuf_Append(&b, provider->ApiKeyRef.Name);
    StrBuf_AppendCStr(&b, "' before sending a prompt.");
    return StrBuf_View(&b);
  }
  if (interactive) {
    if (provider->AuthKind == ProviderAuthKind::ApiKey) {
      StrBuf_AppendCStr(&b, "Run `/auth` to enter an API key");
    } else {
      StrBuf_AppendCStr(&b, "Run `/auth` to sign in to ");
      StrBuf_Append(&b, provider->Name);
    }
    if (provider->EnvVarCount) StrBuf_AppendCStr(&b, " or ");
  }
  if (provider->EnvVarCount) {
    StrBuf_AppendCStr(&b, interactive ? "set " : "Set ");
    StrBuf_Append(&b, provider->EnvVars[0]);
  } else if (!interactive) {
    StrBuf_AppendCStr(&b, "Configure credentials for this provider");
  }
  StrBuf_AppendCStr(&b, " before sending a prompt.");
  return StrBuf_View(&b);
}

void AppCatalog_Init(Catalog* catalog, Arena* arena, StrView dataRoot,
                     StrView providersJson) {
  Catalog_Init(catalog, arena);
  if (dataRoot.Length) Catalog_LoadCachedOverlays(catalog, dataRoot);
  ApplySettingsProvidersJson(catalog, providersJson);
}

RuntimeSelection LoadRuntimeSelection(Arena* arena, Catalog* catalog,
                                      StrView settingsPath,
                                      const char* modelOverride,
                                      const char* providerOverride,
                                      bool* unknownProvider) {
  if (unknownProvider) *unknownProvider = false;
  RuntimeSelection selected = {};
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
        cfgProvider.Length ? Catalog_FindProvider(catalog, cfgProvider)
                           : nullptr;
    if (configured) {
      selected.ProviderInfo = configured;
      selected.ModelId = cfgModel.Length ? cfgModel : configured->DefaultModel;
    } else {
      settings->Profile = {};
      fprintf(stderr,
              "warning: settings %.*s names unknown provider '%.*s'; using built-in defaults "
              "provider '%.*s', model '%.*s'\n",
              (int)settingsPath.Length, settingsPath.Data,
              (int)cfgProvider.Length, cfgProvider.Data,
              (int)defaults->Id.Length, defaults->Id.Data,
              (int)defaults->DefaultModel.Length, defaults->DefaultModel.Data);
    }
  } else if (load == AppSettingsLoadResult::Malformed) {
    WarnUsingDefaults(settingsPath, defaults, "settings file is malformed:");
  } else if (load == AppSettingsLoadResult::ReadFailure) {
    WarnUsingDefaults(settingsPath, defaults, "could not read settings file:");
  }

  if (providerOverride) {
    const ProviderEntry* overridden =
        Catalog_FindProvider(catalog, SV(providerOverride));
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
      if (Catalog_SplitModelRef(catalog, raw, &splitProv, &splitModel) &&
          splitProv.Length) {
        const ProviderEntry* fromRef = Catalog_FindProvider(catalog, splitProv);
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

AppCommandHandlerResult RuntimeEnterApiKey(InteractiveRuntime* rt,
                                           StrView credentialId, StrView title,
                                           StrView category,
                                           const AppCommandUx* ux,
                                           bool* outBack) {
  if (outBack) *outBack = false;
  Arena scratch = ArenaCreate((usize)8 << 20);
  StrView entered = {};
  for (;;) {
    RuntimeInputResult entry =
        RuntimeReadText(rt, &scratch, title, SVL("API key"), StrView{},
                        &entered, category, TextInputMode::Secret);
    if (entry != RuntimeInputResult::Confirmed) {
      if (outBack && entry == RuntimeInputResult::Back) *outBack = true;
      ArenaReleaseSecure(&scratch);
      return entry == RuntimeInputResult::Failed
                 ? AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                           SVL("Secure API key input is unavailable; credentials were not changed.")}
                 : AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled,
                                           SVL("API key unchanged.")};
    }
    entered = StrView_Trim(entered);
    bool valid = entered.Length > 0 && entered.Length <= 8192;
    for (u32 i = 0; valid && i < entered.Length; i++)
      valid = (u8)entered.Data[i] > 0x20 && (u8)entered.Data[i] < 0x7f;
    if (valid) break;
    ArenaResetSecure(&scratch);
    entered = {};
    EmitCommandError(
        ux,
        SVL("Enter a non-empty API key of at most 8192 characters, without spaces or control characters."));
  }

  Credential credential = {};
  credential.Kind = CredentialKind::ApiKey;
  credential.ApiKey = entered;
  bool saved =
      AuthStore_WriteProvider(&scratch, rt->AuthPath, credentialId, &credential);
  if (saved) SecretRegistry_RegisterValue(entered);
  ArenaReleaseSecure(&scratch);
  return saved
             ? AppCommandHandlerResult{AppCommandHandlerStatus::Success,
                                       SVL("API key saved.")}
             : AppCommandHandlerResult{
                   AppCommandHandlerStatus::Failed,
                   SVL("The API key was not changed; the authentication store could not be saved. Check its format and file permissions.")};
}

bool RuntimeCheckAuth(InteractiveRuntime* rt, const AppCommandUx* ux,
                      bool asError) {
  volatile i32* abort =
      rt->TuiView ? Tui_OperationAbort(rt->TuiView) : &g_abort;
  if (abort && Atomic_LoadI32(abort)) return false;
  if (rt->Harness && ResolvePromptAuth(rt->Harness, abort)) return true;
  if (abort && Atomic_LoadI32(abort)) return false;

  Arena scratch = ArenaCreate((usize)4 << 20);
  bool interactive = rt->TuiView || Term_IsInteractive();
  StrView guidance = AuthGuidance(&scratch, rt->ProviderInfo, interactive);
  if (asError)
    EmitCommandError(ux, guidance);
  else
    EmitCommandNotice(ux, guidance);
  ArenaRelease(&scratch);
  return false;
}

bool ActivateRuntimeSelection(InteractiveRuntime* rt,
                              const ProviderEntry* providerInfo,
                              const Model& model,
                              ModelRequestProfile preference,
                              const AppCommandUx* ux) {
  if (!rt->Harness || !providerInfo || !model.Id.Length ||
      !Model_MetadataIsValid(&model))
    return false;

  preference = Model_NormalizeRequestPreference(&model, preference);
  ModelRequestProfile activeProfile =
      Model_ResolveRequestProfile(&model, preference);
  Provider provider =
      App_CreateProvider(rt->Mem, providerInfo, &model, rt->Auth);
  SessionResult changed =
      AgentHarness_SetModel(rt->Harness, model, provider, activeProfile);
  if (!SessionResult_IsOk(changed)) {
    EmitCommandError(ux, changed.Message);
    return false;
  }
  bool providerChanged =
      !rt->ProviderInfo || !StrView_Eq(rt->ProviderInfo->Id, providerInfo->Id);
  bool visionChanged =
      Model_SupportsVision(&rt->CurrentModel) != Model_SupportsVision(&model);
  rt->ProviderInfo = providerInfo;
  rt->CurrentModel = model;
  rt->PreferredProfile = preference;
  if (visionChanged) {
    StrBuf promptError = StrBuf_Make(&rt->CommandMem, 160);
    RuntimeRebuildPrompt(rt, &promptError);
  }
  if (providerChanged &&
      (!rt->Auth || !StrView_Eq(rt->Auth->Cache.Provider, providerInfo->Id)))
    AppAuth_Invalidate(rt->Auth);
  if (providerChanged) RuntimeRefreshPermissionReviewer(rt);
  if (rt->TuiView) Tui_SetModelProfile(rt->TuiView, model.Id, activeProfile);
  PersistRuntimeSelection(rt, ux);
  RuntimeCheckAuth(rt, ux, false);
  return true;
}

AppCommandHandlerResult HandleModelCommand(void* user, const AppCommandUx* ux) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  for (;;) {
    const ProviderEntry* p = nullptr;
    AppCommandHandlerResult pickResult = {};
    if (!PickProvider(rt, SVL("Choose a model provider"), &p, &pickResult))
      return pickResult;

    Arena authArena = ArenaCreate((usize)1 << 20);
    ProviderAuth auth = {};
    bool authCancelled = false;
    bool hasAuth = ResolveProviderAuth(rt, &authArena, p, ux, &auth, &authCancelled);
    if (!hasAuth && !authCancelled) {
      bool back = false;
      AppCommandHandlerResult login = RunProviderLogin(rt, p, ux, &back);
      if (back) {
        ArenaReleaseSecure(&authArena);
        continue;
      }
      if (login.Status != AppCommandHandlerStatus::Success) {
        ArenaReleaseSecure(&authArena);
        return login;
      }
      ArenaResetSecure(&authArena);
      hasAuth = ResolveProviderAuth(rt, &authArena, p, ux, &auth, &authCancelled);
    }
    if (authCancelled || !hasAuth) {
      ArenaReleaseSecure(&authArena);
      return authCancelled
                 ? AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled,
                                           StrView{}}
                 : AppCommandHandlerResult{
                       AppCommandHandlerStatus::Failed,
                       AuthGuidance(&rt->CommandMem, p,
                                    rt->TuiView || Term_IsInteractive())};
    }

    RuntimeModelChoice model = ChooseModelForProvider(rt, p, auth, ux);
    ArenaReleaseSecure(&authArena);
    if (model.Status == RuntimeChoiceStatus::Back) continue;
    if (model.Status == RuntimeChoiceStatus::Cancelled)
      return {AppCommandHandlerStatus::Cancelled, StrView{}};
    if (model.Status == RuntimeChoiceStatus::Failed)
      return {AppCommandHandlerStatus::Failed, model.Message};
    if (!ActivateRuntimeSelection(rt, p, model.Selected, model.Profile, ux))
      return {AppCommandHandlerStatus::Failed,
              SVL("The selected model could not be activated.")};

    return {AppCommandHandlerStatus::Success, FormatActiveModelMessage(rt)};
  }
}

AppCommandHandlerResult HandleAuthCommand(void* user, const AppCommandUx* ux) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  for (;;) {
    const ProviderEntry* p = nullptr;
    AppCommandHandlerResult pickResult = {};
    if (!PickProvider(rt, SVL("Choose a provider to manage credentials"), &p,
                      &pickResult))
      return pickResult;

    Arena scratch = ArenaCreate((usize)1 << 20);
    if (p->ApiKeyRef.Kind != KeyRefKind::None) {
      ProviderAuth resolved = {};
      bool hasRef = AppResolveAuth(rt->Auth, &scratch, p->Id, nullptr, &resolved);
      ArenaReleaseSecure(&scratch);
      if (!hasRef) {
        return {AppCommandHandlerStatus::Failed,
                AuthGuidance(&rt->CommandMem, p,
                             rt->TuiView || Term_IsInteractive())};
      }
      StrBuf msg = StrBuf_Make(&rt->CommandMem,
                               p->Name.Length + p->ApiKeyRef.Name.Length + 64);
      StrBuf_Append(&msg, p->Name);
      StrBuf_AppendCStr(&msg, p->ApiKeyRef.Kind == KeyRefKind::Env
                                  ? " uses environment variable "
                                  : " uses keychain entry '");
      StrBuf_Append(&msg, p->ApiKeyRef.Name);
      StrBuf_AppendCStr(&msg, p->ApiKeyRef.Kind == KeyRefKind::Env
                                  ? " (configured)."
                                  : "' (configured).");
      return {AppCommandHandlerStatus::Success, StrBuf_View(&msg)};
    }

    if (ProviderIsKeyless(&scratch, p)) {
      ArenaReleaseSecure(&scratch);
      StrBuf msg = StrBuf_Make(&rt->CommandMem, p->Name.Length + 40);
      StrBuf_Append(&msg, p->Name);
      StrBuf_AppendCStr(&msg, " does not require authentication.");
      return {AppCommandHandlerStatus::Success, StrBuf_View(&msg)};
    }

    Credential existing = {};
    bool hasStored =
        AuthStore_ReadProvider(&scratch, rt->AuthPath, p->Id, &existing);
    StrView activeEnv = FindActiveProviderEnvVar(p);

    if (hasStored) {
      StrView actions[2] = {
          p->AuthKind == ProviderAuthKind::OAuthChatGpt
              ? SVL("Re-authenticate with ChatGPT")
              : SVL("Update API key"),
          SVL("Sign out (remove stored credentials)"),
      };
      StrBuf title = StrBuf_Make(&scratch, p->Name.Length + 16);
      StrBuf_Append(&title, p->Name);
      StrBuf_AppendCStr(&title, " credentials");
      u32 action = 0;
      RuntimeInputResult choice = RuntimeSelect(
          rt, StrBuf_View(&title), actions, 2, &action, 0, SVL("auth"));
      if (choice != RuntimeInputResult::Confirmed) {
        ArenaReleaseSecure(&scratch);
        if (choice == RuntimeInputResult::Back) continue;
        return {AppCommandHandlerStatus::Cancelled, StrView{}};
      }
      if (action == 1) {
        bool removed = AuthStore_DeleteProvider(&scratch, rt->AuthPath, p->Id);
        bool isActive =
            rt->ProviderInfo && StrView_Eq(rt->ProviderInfo->Id, p->Id);
        if (rt->Auth && StrView_Eq(rt->Auth->Cache.Provider, p->Id))
          AppAuth_Invalidate(rt->Auth);
        if (isActive && rt->Harness) rt->Harness->Config.Stream.Auth = {};
        ArenaReleaseSecure(&scratch);
        if (!removed) {
          StrBuf err = StrBuf_Make(&rt->CommandMem, p->Name.Length + 48);
          StrBuf_AppendCStr(&err, "Failed to remove credentials for ");
          StrBuf_Append(&err, p->Name);
          StrBuf_AppendChar(&err, '.');
          return {AppCommandHandlerStatus::Failed, StrBuf_View(&err)};
        }
        StrBuf msg = StrBuf_Make(&rt->CommandMem,
                                 p->Name.Length + activeEnv.Length + 64);
        StrBuf_AppendCStr(&msg, "Signed out of ");
        StrBuf_Append(&msg, p->Name);
        if (activeEnv.Length) {
          StrBuf_AppendCStr(&msg, " (still using ");
          StrBuf_Append(&msg, activeEnv);
          StrBuf_AppendChar(&msg, ')');
        }
        StrBuf_AppendChar(&msg, '.');
        return {AppCommandHandlerStatus::Success, StrBuf_View(&msg)};
      }
    }

    if (activeEnv.Length) {
      StrBuf note = StrBuf_Make(&scratch, activeEnv.Length + 76);
      StrBuf_Append(&note, activeEnv);
      StrBuf_AppendCStr(
          &note,
          " is set in the environment and takes precedence over stored credentials.");
      EmitCommandNotice(ux, StrBuf_View(&note));
    }
    ArenaReleaseSecure(&scratch);

    bool back = false;
    AppCommandHandlerResult login = RunProviderLogin(rt, p, ux, &back);
    if (back) continue;
    if (login.Status != AppCommandHandlerStatus::Success) return login;

    bool isActive = rt->ProviderInfo && StrView_Eq(rt->ProviderInfo->Id, p->Id);
    StrBuf msg = StrBuf_Make(&rt->CommandMem, p->Name.Length + 48);
    StrBuf_AppendCStr(&msg, "Signed in to ");
    StrBuf_Append(&msg, p->Name);
    StrBuf_AppendCStr(&msg, isActive ? "." : ". Run /model to switch to it.");
    return {AppCommandHandlerStatus::Success, StrBuf_View(&msg)};
  }
}

int RunCommandLineLogout(Arena* arena, StrView authPath,
                         const char* providerId) {
  AppCommandUx ux = {nullptr, PlainCommandNotice, PlainCommandError};
  Arena scratch = ArenaCreate((usize)8 << 20);
  bool removed = AuthStore_DeleteProvider(&scratch, authPath, SV(providerId));
  ArenaReleaseSecure(&scratch);
  if (!removed) {
    StrBuf message =
        StrBuf_Make(arena, (u32)strlen(providerId) + authPath.Length + 64);
    StrBuf_AppendCStr(&message, "Failed to remove credentials for '");
    StrBuf_AppendCStr(&message, providerId);
    StrBuf_AppendCStr(&message, "' from ");
    StrBuf_Append(&message, authPath);
    StrBuf_AppendChar(&message, '.');
    EmitCommandError(&ux, StrBuf_View(&message));
    return 1;
  }

  StrBuf message = StrBuf_Make(arena, (u32)strlen(providerId) + 24);
  StrBuf_AppendCStr(&message, "Logged out of ");
  StrBuf_AppendCStr(&message, providerId);
  EmitCommandNotice(&ux, StrBuf_View(&message));
  return 0;
}
