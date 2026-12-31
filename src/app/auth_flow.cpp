#include "app/auth_flow.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/settings.h"
#include "auth/openai_codex_oauth.h"
#include "auth/secrets.h"
#include "auth/store.h"
#include "base/thread.h"
#include "llm/client.h"
#include "llm/wire/wire.h"

namespace {

bool PickProvider(Frontend* rt, StrView title, const ProviderEntry** outProvider,
                  AppCommandHandlerResult* outResult) {
  *outProvider = nullptr;
  Arena scratch = ArenaCreate((usize)8 << 20);
  u32 count = rt->App->ModelCatalog ? rt->App->ModelCatalog->Providers.Count : 0;
  if (!count) {
    ArenaRelease(&scratch);
    *outResult = {AppCommandHandlerStatus::Failed, SVL("No providers are available.")};
    return false;
  }

  const ProviderEntry** entries = ArenaPushArray(&scratch, const ProviderEntry*, count);
  StrView* options = ArenaPushArray(&scratch, StrView, count);
  u32 initial = 0;
  for (u32 i = 0; i < count; i++) {
    const ProviderEntry* entry = &rt->App->ModelCatalog->Providers.Data[i];
    entries[i] = entry;
    options[i] = Catalog_ProviderLabel(&scratch, entry);
    if (rt->Session->ProviderInfo && StrView_Eq(rt->Session->ProviderInfo->Id, entry->Id))
      initial = i;
  }

  u32 selected = 0;
  FrontendInputResult result = Frontend_Select(rt, title, options, count, &selected, initial);
  const ProviderEntry* entry =
      result == FrontendInputResult::Confirmed ? entries[selected] : nullptr;
  ArenaRelease(&scratch);
  if (result == FrontendInputResult::Confirmed && entry) {
    *outProvider = entry;
    return true;
  }
  *outResult = result == FrontendInputResult::Back
                   ? ReturnToCommandPalette(rt)
                   : AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled, StrView{}};
  return false;
}

bool ProviderIsKeyless(Arena* arena, const ProviderEntry* provider) {
  if (!provider || provider->ApiKeyRef.Kind != KeyRefKind::None) return false;
  if (provider->Local || provider->AuthKind == ProviderAuthKind::None) return true;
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

bool ResolveProviderAuth(Frontend* rt, Arena* arena, const ProviderEntry* provider,
                         const AppCommandUx* ux, ProviderAuth* outAuth, bool* outCancelled) {
  *outAuth = {};
  *outCancelled = false;
  if (provider->AuthKind == ProviderAuthKind::None &&
      provider->ApiKeyRef.Kind == KeyRefKind::None && provider->EnvVarCount == 0)
    return true;
  if (!rt->App->Auth) return ProviderIsKeyless(arena, provider);

  if (AppAuth_GetCached(rt->App->Auth, arena, provider->Id, outAuth)) return true;

  Arena opArena = ArenaCreate((usize)64 << 10);
  StrBuf label = StrBuf_Make(&opArena, provider->Name.Length + 32);
  StrBuf_AppendCStr(&label, "Checking ");
  StrBuf_Append(&label, provider->Name);
  StrBuf_AppendCStr(&label, " credentials");
  volatile i32* abort = Frontend_BeginOperation(rt, ux, StrBuf_View(&label));
  bool resolved = AppAuth_Resolve(rt->App->Auth, arena, provider->Id, abort, outAuth);
  bool cancelled = Frontend_EndOperation(rt);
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

AppCommandHandlerResult RunChatGptDeviceCodeLogin(Frontend* rt, const ProviderEntry* provider,
                                                  const AppCommandUx* ux) {
  Arena scratch = ArenaCreate((usize)8 << 20);
  volatile i32* abort = Frontend_BeginOperation(rt, ux, SVL("Starting ChatGPT device sign-in"));
  OpenAICodexDeviceCode started = OpenAICodexOAuth_StartDeviceCode(&scratch, abort);
  bool cancelled = Frontend_EndOperation(rt);
  if (cancelled) {
    ArenaReleaseSecure(&scratch);
    return {AppCommandHandlerStatus::Cancelled, SVL("Authentication cancelled.")};
  }
  if (!started.Ok) {
    StrBuf message = StrBuf_Make(&scratch, started.Error.Length + 48);
    StrBuf_AppendCStr(&message, "ChatGPT device sign-in failed: ");
    StrBuf_Append(&message, started.Error);
    AppCommandHandlerResult fail = Frontend_OwnedFailure(rt, StrBuf_View(&message));
    ArenaReleaseSecure(&scratch);
    return fail;
  }

  StrBuf notice =
      StrBuf_Make(&scratch, started.VerificationUrl.Length + started.UserCode.Length + 128);
  StrBuf_AppendCStr(&notice, "Visit ");
  StrBuf_Append(&notice, started.VerificationUrl);
  StrBuf_AppendCStr(&notice, " and enter code: ");
  StrBuf_Append(&notice, started.UserCode);
  EmitCommandNotice(ux, StrBuf_View(&notice));

  abort = Frontend_BeginOperation(rt, ux, SVL("Waiting for ChatGPT device approval"));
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
    poll = OpenAICodexOAuth_PollDeviceCode(&scratch, started.DeviceAuthId, started.UserCode,
                                           abort);
    if (poll.Status != OpenAICodexDevicePollStatus::Pending) break;
  }

  OpenAICodexTokens tokens = {};
  if (poll.Status == OpenAICodexDevicePollStatus::Ready) {
    Frontend_SetOperationStatus(rt, ux, SVL("Completing ChatGPT sign-in."));
    tokens = OpenAICodexOAuth_ExchangeDevice(&scratch, poll.AuthorizationCode,
                                             poll.CodeVerifier, abort);
  }
  cancelled = Frontend_EndOperation(rt);

  AppCommandHandlerResult result = {AppCommandHandlerStatus::Success, StrView{}};
  if (cancelled) {
    result = {AppCommandHandlerStatus::Cancelled, SVL("Authentication cancelled.")};
  } else if (poll.Status != OpenAICodexDevicePollStatus::Ready) {
    StrBuf message = StrBuf_Make(&scratch, poll.Error.Length + 48);
    StrBuf_AppendCStr(&message, "ChatGPT device sign-in failed: ");
    StrBuf_Append(&message, poll.Error.Length ? poll.Error : SVL("polling failed"));
    result = Frontend_OwnedFailure(rt, StrBuf_View(&message));
  } else if (!tokens.Ok) {
    StrBuf message = StrBuf_Make(&scratch, tokens.Error.Length + 48);
    StrBuf_AppendCStr(&message, "ChatGPT sign-in failed: ");
    StrBuf_Append(&message, tokens.Error);
    result = Frontend_OwnedFailure(rt, StrBuf_View(&message));
  } else {
    Credential credential = {};
    credential.Kind = CredentialKind::OAuth;
    credential.AccessToken = tokens.Access;
    credential.RefreshToken = tokens.Refresh;
    credential.AccountId = tokens.AccountId;
    credential.ExpiresAtMs = tokens.ExpiresAtMs;
    if (!AuthStore_WriteProvider(&scratch, rt->App->AuthPath, provider->Id, &credential)) {
      result =
          Frontend_OwnedFailure(rt, SVL("Failed to save credentials to the credential store."));
    } else {
      SecretRegistry_RegisterValue(tokens.Access);
      SecretRegistry_RegisterValue(tokens.Refresh);
      AppAuth_CacheToken(rt->App->Auth, provider->Id, tokens.Access, tokens.AccountId,
                         tokens.ExpiresAtMs);
    }
  }
  ArenaReleaseSecure(&scratch);
  return result;
}

AppCommandHandlerResult RunProviderLogin(Frontend* rt, const ProviderEntry* provider,
                                         const AppCommandUx* ux, bool* outBack) {
  if (outBack) *outBack = false;
  if (provider->ApiKeyRef.Kind != KeyRefKind::None) {
    return {AppCommandHandlerStatus::Failed,
            AuthGuidance(&rt->CommandMem, provider, rt->TuiView || Term_IsInteractive())};
  }
  if (provider->AuthKind == ProviderAuthKind::OAuthChatGpt)
    return RunChatGptDeviceCodeLogin(rt, provider, ux);

  Arena scratch = ArenaCreate((usize)1 << 20);
  StrBuf title = StrBuf_Make(&scratch, provider->Name.Length + 24);
  StrBuf_AppendCStr(&title, "Sign in to ");
  StrBuf_Append(&title, provider->Name);
  AppCommandHandlerResult entered =
      Frontend_EnterApiKey(rt, provider->Id, StrBuf_View(&title), SVL("auth"), ux, outBack);
  ArenaRelease(&scratch);
  if (entered.Status == AppCommandHandlerStatus::Success) AppAuth_Invalidate(rt->App->Auth);
  return entered;
}

struct ModelChoice {
  FrontendChoiceStatus Status;
  Model Selected;
  StrView Message;
  ModelRequestProfile Profile = {};
};

ModelChoice ChooseModelForProvider(Frontend* rt, const ProviderEntry* provider,
                                   const ProviderAuth& auth, const AppCommandUx* ux) {
  if (!provider) {
    return ModelChoice{FrontendChoiceStatus::Failed, Model{}, SVL("No provider is selected.")};
  }

  Arena scratch = ArenaCreate((usize)64 << 20);
  StrBuf label = StrBuf_Make(&scratch, provider->Name.Length + 32);
  StrBuf_AppendCStr(&label, "Discovering ");
  StrBuf_Append(&label, provider->Name);
  StrBuf_AppendCStr(&label, " models");
  volatile i32* abort = Frontend_BeginOperation(rt, ux, StrBuf_View(&label));

  ProviderModelList live = {};
  live.Status = ProviderModelListStatus::Unavailable;
  if (!(abort && Atomic_LoadI32(abort))) {
    Frontend_SetOperationStatus(rt, ux, SVL("Fetching the provider model catalog."));
    LlmClient* client = App_CreateClient(&scratch, provider, nullptr, rt->App->Auth, auth);
    bool codex =
        provider->Api == WireApi::OpenAIResponses &&
        (provider->AuthKind == ProviderAuthKind::OAuthChatGpt ||
         StrView_EqCStr(provider->Id, "openai-codex") ||
         StrView_ContainsInsensitiveAscii(client->BaseUrl, SVL("chatgpt.com/backend-api")));
    if (codex) {
      client->CodexClientVersion = LlmClient_ResolveCodexClientVersion(
          &scratch, rt->App->AgentDirectory, nullptr, nullptr, abort);
    }
    live = LlmClient_ListModels(&scratch, client, abort);
    if (live.Status == ProviderModelListStatus::Success && live.Count) {
      Catalog_ApplyLiveModels(rt->App->ModelCatalog, provider->Id, live.Models, live.Count);
      if (rt->App->AgentDirectory.Length)
        Catalog_SaveProviderCache(rt->App->AgentDirectory, provider->Id, live.Models,
                                  live.Count);
    }
  }
  bool cancelled = Frontend_EndOperation(rt);

  if (cancelled || (abort && Atomic_LoadI32(abort))) {
    ArenaReleaseSecure(&scratch);
    return ModelChoice{FrontendChoiceStatus::Cancelled, Model{}, StrView{}};
  }

  const Model* listModels = nullptr;
  u32 listCount = 0;
  if (live.Status == ProviderModelListStatus::Success && live.Count) {
    listModels = live.Models;
    listCount = live.Count;
  } else {
    if (live.Status == ProviderModelListStatus::Failed && live.Error.Length) {
      StrBuf message = StrBuf_Make(&scratch, provider->Name.Length + live.Error.Length + 128);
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

  bool sameProvider =
      rt->Session->ProviderInfo && StrView_Eq(rt->Session->ProviderInfo->Id, provider->Id);
  const AgentHarnessConfig& config = rt->Session->Harness->Config;
  StrView initialId = sameProvider ? config.ModelInfo.Id : provider->DefaultModel;
  u32 optionCount = listCount + 1;
  StrView* options = ArenaPushArray(&scratch, StrView, optionCount);
  u32 initial = optionCount - 1;
  for (u32 i = 0; i < listCount; i++) {
    const Model* model = &listModels[i];
    StrBuf option = StrBuf_Make(&scratch, model->Name.Length + model->Id.Length + 8);
    if (model->Name.Length && !StrView_Eq(model->Name, model->Id)) {
      StrBuf_Append(&option, model->Name);
      StrBuf_AppendCStr(&option, " (");
      StrBuf_Append(&option, model->Id);
      StrBuf_AppendChar(&option, ')');
    } else {
      StrBuf_Append(&option, model->Id);
    }
    options[i] = StrBuf_View(&option);
    if (StrView_Eq(initialId, model->Id)) initial = i;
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
    FrontendInputResult selection =
        Frontend_Select(rt, StrBuf_View(&title), options, optionCount, &selected, initial);
    if (selection == FrontendInputResult::Back) {
      ArenaReleaseSecure(&scratch);
      return ModelChoice{FrontendChoiceStatus::Back, Model{}, StrView{}};
    }
    if (selection != FrontendInputResult::Confirmed) {
      ArenaReleaseSecure(&scratch);
      return ModelChoice{FrontendChoiceStatus::Cancelled, Model{}, StrView{}};
    }
    initial = selected;

    if (selected != listCount) {
      chosen = listModels[selected];
    } else {
      bool returnToModels = false;
      for (;;) {
        StrView entered = {};
        FrontendInputResult entry = Frontend_ReadText(rt, &scratch, StrBuf_View(&title),
                                                      SVL("Model ID"), initialId, &entered);
        if (entry == FrontendInputResult::Back) {
          returnToModels = true;
          break;
        }
        if (entry != FrontendInputResult::Confirmed) {
          ArenaReleaseSecure(&scratch);
          return ModelChoice{FrontendChoiceStatus::Cancelled, Model{}, StrView{}};
        }
        entered = StrView_Trim(entered);
        if (entered.Length) {
          if (!Catalog_ResolveModel(rt->App->ModelCatalog, &scratch, provider->Id, entered,
                                    nullptr, &chosen)) {
            chosen = {};
            chosen.Id = entered;
          }
          break;
        }
        EmitCommandError(ux, SVL("A model ID is required."));
      }
      if (returnToModels) continue;
    }

    chosen.Provider = provider->Id;
    if (!chosen.Name.Length) chosen.Name = chosen.Id;
    if (chosen.Api == WireApi::None) chosen.Api = provider->Api;
    if (!chosen.BaseUrl.Length) chosen.BaseUrl = Catalog_ResolveBaseUrl(&scratch, provider);
    if (!Model_MetadataIsValid(&chosen)) {
      ArenaReleaseSecure(&scratch);
      return ModelChoice{FrontendChoiceStatus::Failed, Model{},
                         SVL("The selected model has invalid capability metadata.")};
    }
    bool sameModel = sameProvider && StrView_Eq(initialId, chosen.Id);
    ModelRequestProfile activeProfile =
        sameModel ? config.Stream.Profile : Model_DefaultRequestProfile(&chosen);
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
      FrontendInputResult effortResult =
          Frontend_Select(rt, SVL("Choose model effort"), effortOptions, effortCount,
                          &effortSelected, effortInitial);
      if (effortResult == FrontendInputResult::Back) continue;
      if (effortResult != FrontendInputResult::Confirmed) {
        ArenaReleaseSecure(&scratch);
        return ModelChoice{FrontendChoiceStatus::Cancelled, Model{}, StrView{}};
      }
      preference.Effort = effortValues[effortSelected];
    }

    if (chosen.ContextWindowOptionCount > 1) {
      char contextStorage[MODEL_CONTEXT_WINDOW_OPTION_CAPACITY]
                         [MODEL_CONTEXT_WINDOW_LABEL_CAPACITY] = {};
      StrView contextOptions[MODEL_CONTEXT_WINDOW_OPTION_CAPACITY] = {};
      u32 contextInitial = 0;
      for (u32 i = 0; i < chosen.ContextWindowOptionCount; i++) {
        u32 length =
            ModelContextWindow_Format(contextStorage[i], MODEL_CONTEXT_WINDOW_LABEL_CAPACITY,
                                      chosen.ContextWindowOptions[i]);
        contextOptions[i] = StrView{contextStorage[i], length};
        if (activeProfile.ContextWindow == chosen.ContextWindowOptions[i]) contextInitial = i;
      }
      u32 contextSelected = 0;
      FrontendInputResult contextResult =
          Frontend_Select(rt, SVL("Choose model context window"), contextOptions,
                          chosen.ContextWindowOptionCount, &contextSelected, contextInitial);
      if (contextResult == FrontendInputResult::Back) continue;
      if (contextResult != FrontendInputResult::Confirmed) {
        ArenaReleaseSecure(&scratch);
        return ModelChoice{FrontendChoiceStatus::Cancelled, Model{}, StrView{}};
      }
      preference.ContextWindow = chosen.ContextWindowOptions[contextSelected];
    }

    chosenProfile = preference;
    break;
  }

  chosen = Model_Dup(&rt->Session->Mem, chosen);
  ArenaReleaseSecure(&scratch);
  ModelChoice result = {FrontendChoiceStatus::Selected, chosen, StrView{}};
  result.Profile = chosenProfile;
  return result;
}

void PersistModelSelection(Frontend* rt, const AppCommandUx* ux) {
  if (Frontend_PersistSettings(rt)) return;
  Arena scratch = ArenaCreate((usize)8 << 20);
  StrBuf message = StrBuf_Make(&scratch, rt->App->SettingsPath.Length + 96);
  StrBuf_AppendCStr(&message,
                    "The model configuration is active, but settings could not be saved to ");
  StrBuf_Append(&message, rt->App->SettingsPath);
  StrBuf_AppendChar(&message, '.');
  EmitCommandError(ux, StrBuf_View(&message));
  ArenaRelease(&scratch);
}

StrView FormatActiveModelMessage(Frontend* rt) {
  const AgentHarnessConfig& config = rt->Session->Harness->Config;
  ModelRequestProfile profile = config.Stream.Profile;
  StrView provider = rt->Session->ProviderInfo->Name;
  StrBuf message =
      StrBuf_Make(&rt->CommandMem, provider.Length + config.ModelInfo.Id.Length + 96);
  StrBuf_AppendCStr(&message, "Using ");
  StrBuf_Append(&message, provider);
  StrBuf_AppendCStr(&message, " model '");
  StrBuf_Append(&message, config.ModelInfo.Id);
  StrBuf_AppendChar(&message, '\'');
  if (profile.Effort != ModelEffort::None) {
    StrBuf_AppendCStr(&message, " at ");
    StrBuf_Append(&message, ModelEffort_Name(profile.Effort));
    StrBuf_AppendCStr(&message, " effort");
  }
  if (profile.ContextWindow) {
    char context[MODEL_CONTEXT_WINDOW_LABEL_CAPACITY];
    u32 length = ModelContextWindow_Format(context, sizeof(context), profile.ContextWindow);
    StrBuf_AppendCStr(&message, " with ");
    StrBuf_Append(&message, StrView{context, length});
    StrBuf_AppendCStr(&message, " context");
  }
  StrBuf_AppendChar(&message, '.');
  return StrBuf_View(&message);
}

}

StrView AuthGuidance(Arena* arena, const ProviderEntry* provider, bool interactive) {
  if (!provider) return SVL("No provider is selected.");
  StrBuf b = StrBuf_Make(arena, 256);
  if (provider->AuthKind == ProviderAuthKind::OAuthChatGpt) {
    StrBuf_AppendCStr(&b, "No usable ");
    StrBuf_Append(&b, provider->Name);
    StrBuf_AppendCStr(&b, " sign-in is available for '");
    StrBuf_Append(&b, provider->Id);
    StrBuf_AppendCStr(&b, interactive ? "'. Run `/auth` to sign in with your ChatGPT "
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

AppCommandHandlerResult Frontend_EnterApiKey(Frontend* rt, StrView credentialId, StrView title,
                                             StrView category, const AppCommandUx* ux,
                                             bool* outBack) {
  if (outBack) *outBack = false;
  Arena scratch = ArenaCreate((usize)8 << 20);
  StrView entered = {};
  for (;;) {
    FrontendInputResult entry =
        Frontend_ReadText(rt, &scratch, title, SVL("API key"), StrView{}, &entered, category,
                          TextInputMode::Secret);
    if (entry != FrontendInputResult::Confirmed) {
      if (outBack && entry == FrontendInputResult::Back) *outBack = true;
      ArenaReleaseSecure(&scratch);
      return entry == FrontendInputResult::Failed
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
  bool saved = AuthStore_WriteProvider(&scratch, rt->App->AuthPath, credentialId, &credential);
  if (saved) SecretRegistry_RegisterValue(entered);
  ArenaReleaseSecure(&scratch);
  return saved
             ? AppCommandHandlerResult{AppCommandHandlerStatus::Success, SVL("API key saved.")}
             : AppCommandHandlerResult{
                   AppCommandHandlerStatus::Failed,
                   SVL("The API key was not changed; the authentication store could not be saved. Check its format and file permissions.")};
}

bool Frontend_CheckAuth(Frontend* rt, const AppCommandUx* ux, bool asError) {
  volatile i32* abort = rt->TuiView ? Tui_OperationAbort(rt->TuiView) : rt->Interrupt;
  if (abort && Atomic_LoadI32(abort)) return false;
  if (rt->Session->Harness && ResolvePromptAuth(rt->Session->Harness, abort)) return true;
  if (abort && Atomic_LoadI32(abort)) return false;

  Arena scratch = ArenaCreate((usize)4 << 20);
  bool interactive = rt->TuiView || Term_IsInteractive();
  StrView guidance = AuthGuidance(&scratch, rt->Session->ProviderInfo, interactive);
  if (asError) EmitCommandError(ux, guidance);
  else EmitCommandNotice(ux, guidance);
  ArenaRelease(&scratch);
  return false;
}

bool Frontend_SelectModel(Frontend* rt, const ProviderEntry* providerInfo, const Model& model,
                          ModelRequestProfile preference, const AppCommandUx* ux) {
  AgentHarness* harness = rt->Session->Harness;
  if (!harness || !providerInfo || !model.Id.Length || !Model_MetadataIsValid(&model))
    return false;

  bool visionChanged =
      Model_SupportsVision(&harness->Config.ModelInfo) != Model_SupportsVision(&model);
  preference = Model_NormalizeRequestPreference(&model, preference);
  ModelRequestProfile activeProfile = Model_ResolveRequestProfile(&model, preference);
  Provider provider =
      App_CreateProvider(&rt->Session->Mem, providerInfo, &model, rt->App->Auth);
  SessionResult changed = AgentHarness_SetModel(harness, model, provider, activeProfile);
  if (!SessionResult_IsOk(changed)) {
    EmitCommandError(ux, changed.Message);
    return false;
  }
  bool providerChanged = !rt->Session->ProviderInfo ||
                         !StrView_Eq(rt->Session->ProviderInfo->Id, providerInfo->Id);
  rt->Session->ProviderInfo = providerInfo;
  rt->Session->PreferredProfile = preference;
  if (visionChanged) {
    StrBuf promptError = StrBuf_Make(&rt->CommandMem, 160);
    if (!AppSession_RebuildPrompt(rt->Session, &promptError))
      EmitCommandError(ux, StrBuf_View(&promptError));
  }
  if (providerChanged && !Frontend_RefreshPermissionReviewer(rt))
    EmitCommandError(
        ux, SVL("The model changed, but the permission reviewer could not be configured."));
  if (rt->TuiView) Tui_SetModelProfile(rt->TuiView, model.Id, activeProfile);
  PersistModelSelection(rt, ux);
  Frontend_CheckAuth(rt, ux, false);
  return true;
}

AppCommandHandlerResult HandleModelCommand(void* user, const AppCommandUx* ux) {
  Frontend* rt = (Frontend*)user;
  for (;;) {
    const ProviderEntry* p = nullptr;
    AppCommandHandlerResult pickResult = {};
    if (!PickProvider(rt, SVL("Choose a model provider"), &p, &pickResult)) return pickResult;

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
                 ? AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled, StrView{}}
                 : AppCommandHandlerResult{
                       AppCommandHandlerStatus::Failed,
                       AuthGuidance(&rt->CommandMem, p, rt->TuiView || Term_IsInteractive())};
    }

    ModelChoice model = ChooseModelForProvider(rt, p, auth, ux);
    ArenaReleaseSecure(&authArena);
    if (model.Status == FrontendChoiceStatus::Back) continue;
    if (model.Status == FrontendChoiceStatus::Cancelled)
      return {AppCommandHandlerStatus::Cancelled, StrView{}};
    if (model.Status == FrontendChoiceStatus::Failed)
      return {AppCommandHandlerStatus::Failed, model.Message};
    if (!Frontend_SelectModel(rt, p, model.Selected, model.Profile, ux))
      return {AppCommandHandlerStatus::Failed,
              SVL("The selected model could not be activated.")};

    return {AppCommandHandlerStatus::Success, FormatActiveModelMessage(rt)};
  }
}

AppCommandHandlerResult HandleAuthCommand(void* user, const AppCommandUx* ux) {
  Frontend* rt = (Frontend*)user;
  for (;;) {
    const ProviderEntry* p = nullptr;
    AppCommandHandlerResult pickResult = {};
    if (!PickProvider(rt, SVL("Choose a provider to manage credentials"), &p, &pickResult))
      return pickResult;

    Arena scratch = ArenaCreate((usize)1 << 20);
    if (p->ApiKeyRef.Kind != KeyRefKind::None) {
      ProviderAuth resolved = {};
      bool hasRef = AppAuth_Resolve(rt->App->Auth, &scratch, p->Id, nullptr, &resolved);
      ArenaReleaseSecure(&scratch);
      if (!hasRef) {
        return {AppCommandHandlerStatus::Failed,
                AuthGuidance(&rt->CommandMem, p, rt->TuiView || Term_IsInteractive())};
      }
      StrBuf msg = StrBuf_Make(&rt->CommandMem, p->Name.Length + p->ApiKeyRef.Name.Length + 64);
      StrBuf_Append(&msg, p->Name);
      StrBuf_AppendCStr(&msg, p->ApiKeyRef.Kind == KeyRefKind::Env
                                  ? " uses environment variable "
                                  : " uses keychain entry '");
      StrBuf_Append(&msg, p->ApiKeyRef.Name);
      StrBuf_AppendCStr(&msg, p->ApiKeyRef.Kind == KeyRefKind::Env ? " (configured)."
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
    bool hasStored = AuthStore_ReadProvider(&scratch, rt->App->AuthPath, p->Id, &existing);
    StrView activeEnv = FindActiveProviderEnvVar(p);

    if (hasStored) {
      StrView actions[2] = {
          p->AuthKind == ProviderAuthKind::OAuthChatGpt ? SVL("Re-authenticate with ChatGPT")
                                                        : SVL("Update API key"),
          SVL("Sign out (remove stored credentials)"),
      };
      StrBuf title = StrBuf_Make(&scratch, p->Name.Length + 16);
      StrBuf_Append(&title, p->Name);
      StrBuf_AppendCStr(&title, " credentials");
      u32 action = 0;
      FrontendInputResult choice =
          Frontend_Select(rt, StrBuf_View(&title), actions, 2, &action, 0, SVL("auth"));
      if (choice != FrontendInputResult::Confirmed) {
        ArenaReleaseSecure(&scratch);
        if (choice == FrontendInputResult::Back) continue;
        return {AppCommandHandlerStatus::Cancelled, StrView{}};
      }
      if (action == 1) {
        bool removed = AuthStore_DeleteProvider(&scratch, rt->App->AuthPath, p->Id);
        bool isActive =
            rt->Session->ProviderInfo && StrView_Eq(rt->Session->ProviderInfo->Id, p->Id);
        AppAuth_Invalidate(rt->App->Auth, p->Id);
        if (isActive && rt->Session->Harness) rt->Session->Harness->Config.Stream.Auth = {};
        ArenaReleaseSecure(&scratch);
        if (!removed) {
          StrBuf err = StrBuf_Make(&rt->CommandMem, p->Name.Length + 48);
          StrBuf_AppendCStr(&err, "Failed to remove credentials for ");
          StrBuf_Append(&err, p->Name);
          StrBuf_AppendChar(&err, '.');
          return {AppCommandHandlerStatus::Failed, StrBuf_View(&err)};
        }
        StrBuf msg = StrBuf_Make(&rt->CommandMem, p->Name.Length + activeEnv.Length + 64);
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
          &note, " is set in the environment and takes precedence over stored credentials.");
      EmitCommandNotice(ux, StrBuf_View(&note));
    }
    ArenaReleaseSecure(&scratch);

    bool back = false;
    AppCommandHandlerResult login = RunProviderLogin(rt, p, ux, &back);
    if (back) continue;
    if (login.Status != AppCommandHandlerStatus::Success) return login;

    bool isActive =
        rt->Session->ProviderInfo && StrView_Eq(rt->Session->ProviderInfo->Id, p->Id);
    StrBuf msg = StrBuf_Make(&rt->CommandMem, p->Name.Length + 48);
    StrBuf_AppendCStr(&msg, "Signed in to ");
    StrBuf_Append(&msg, p->Name);
    StrBuf_AppendCStr(&msg, isActive ? "." : ". Run /model to switch to it.");
    return {AppCommandHandlerStatus::Success, StrBuf_View(&msg)};
  }
}

int RunCommandLineLogout(Arena* arena, StrView authPath, const char* providerId) {
  AppCommandUx ux = {nullptr, PlainCommandNotice, PlainCommandError};
  Arena scratch = ArenaCreate((usize)8 << 20);
  bool removed = AuthStore_DeleteProvider(&scratch, authPath, SV(providerId));
  ArenaReleaseSecure(&scratch);
  if (!removed) {
    StrBuf message = StrBuf_Make(arena, (u32)strlen(providerId) + authPath.Length + 64);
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
