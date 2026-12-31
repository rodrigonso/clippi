#include "app/settings.h"

#include "app/config_paths.h"
#include "app/permission_reviewer.h"

#include "base/config_file.h"
#include "base/sysinfo.h"
#include "json/json.h"
#include "llm/catalog.h"

namespace {

bool ReadTokenCount(JsonValue* object, const char* key, u32* io) {
  JsonValue* value = Json_Get(object, key);
  if (!value) return true;
  if (value->Kind != JsonKind::Number || value->Number < 1.0 ||
      value->Number > 4294967295.0)
    return false;
  u32 parsed = (u32)value->Number;
  if ((f64)parsed != value->Number) return false;
  *io = parsed;
  return true;
}

bool ReadStringArray(Arena* arena, JsonValue* object, const char* key,
                     Array<StrView>* out) {
  *out = {};
  JsonValue* value = Json_Get(object, key);
  if (!value) return true;
  if (!Json_IsArray(value)) return false;
  if (value->Count) *out = Array_Make<StrView>(arena, value->Count);
  for (u32 i = 0; i < value->Count; i++) {
    JsonValue* entry = value->Items[i];
    if (!Json_IsString(entry) || !entry->Str.Length) return false;
    Array_Push(out, entry->Str);
  }
  return true;
}

void WriteStringArray(StrBuf* content, const char* key,
                      const Array<StrView>* values) {
  if (!values->Count) return;
  StrBuf_AppendCStr(content, ",\"");
  StrBuf_AppendCStr(content, key);
  StrBuf_AppendCStr(content, "\":[");
  for (u32 i = 0; i < values->Count; i++) {
    if (i) StrBuf_AppendChar(content, ',');
    Json_WriteString(content, values->Data[i]);
  }
  StrBuf_AppendChar(content, ']');
}

}

StrView AppSettings_DefaultPath(Arena* a) {
  return ClippiDataPath(a, "settings.json");
}

StrView ProviderModelChoice_Find(const Array<ProviderModelChoice>* choices, StrView provider) {
  for (u32 i = 0; choices && i < choices->Count; i++)
    if (StrView_Eq(choices->Data[i].Provider, provider)) return choices->Data[i].Model;
  return {};
}

Array<ProviderModelChoice> ProviderModelChoice_Set(Arena* arena,
                                                   const Array<ProviderModelChoice>* choices,
                                                   StrView provider, StrView model) {
  u32 count = choices ? choices->Count : 0;
  Array<ProviderModelChoice> next = Array_Make<ProviderModelChoice>(arena, count + 1);
  for (u32 i = 0; i < count; i++)
    if (!StrView_Eq(choices->Data[i].Provider, provider)) Array_Push(&next, choices->Data[i]);
  if (model.Length)
    Array_Push(&next, ProviderModelChoice{StrView_Dup(arena, provider), StrView_Dup(arena, model)});
  return next;
}

AppSettingsLoadResult AppSettings_Load(Arena* a, StrView path, AppSettings* out) {
  *out = AppSettings{};
  StrView content = {};
  ConfigFileReadResult read = ConfigFile_ReadAll(a, path, &content);
  if (read == ConfigFileReadResult::Missing) return AppSettingsLoadResult::Missing;
  if (read == ConfigFileReadResult::Failure) return AppSettingsLoadResult::ReadFailure;

  JsonValue* root = Json_Parse(a, content);
  if (!Json_IsObject(root)) return AppSettingsLoadResult::Malformed;
  JsonValue* provider = Json_Get(root, "provider");
  JsonValue* model = Json_Get(root, "model");
  if (!Json_IsString(model) || model->Str.Length == 0)
    return AppSettingsLoadResult::Malformed;
  StrView providerStr = {};
  if (provider) {
    if (!Json_IsString(provider) || provider->Str.Length == 0)
      return AppSettingsLoadResult::Malformed;
    providerStr = provider->Str;
  } else {
    bool hasSlash = false;
    for (u32 i = 0; i < model->Str.Length; i++) {
      if (model->Str.Data[i] == '/') {
        hasSlash = true;
        break;
      }
    }
    if (!hasSlash) return AppSettingsLoadResult::Malformed;
  }

  StrView providersJson = {};
  JsonValue* providersValue = Json_Get(root, "providers");
  if (providersValue) {
    if (!Json_IsObject(providersValue)) return AppSettingsLoadResult::Malformed;
    Arena checkArena = ArenaCreate((usize)1 << 20);
    Catalog checkCatalog = {};
    Catalog_Init(&checkCatalog, &checkArena);
    StrBuf err = StrBuf_Make(&checkArena, 128);
    bool providersOk =
        Catalog_LoadSettingsProviders(&checkCatalog, providersValue, &err);
    ArenaRelease(&checkArena);
    if (!providersOk) return AppSettingsLoadResult::Malformed;
    StrBuf serialized = StrBuf_Make(a, 256);
    Json_WriteValue(&serialized, providersValue);
    providersJson = StrBuf_View(&serialized);
  }
  DefaultProjectTrust defaultTrust = DefaultProjectTrust::Ask;
  JsonValue* trust = Json_Get(root, "defaultProjectTrust");
  if (trust &&
      (!Json_IsString(trust) ||
       !DefaultProjectTrust_Parse(trust->Str, &defaultTrust)))
    return AppSettingsLoadResult::Malformed;
  ModelRequestProfile profile = {};
  JsonValue* effortValue = Json_Get(root, "effort");
  if (effortValue) {
    if (!Json_IsString(effortValue) || !effortValue->Str.Length ||
        !ModelEffort_Parse(effortValue->Str, &profile.Effort))
      return AppSettingsLoadResult::Malformed;
  }
  JsonValue* contextValue = Json_Get(root, "contextWindow");
  if (contextValue) {
    if (contextValue->Kind != JsonKind::Number ||
        contextValue->Number < 1.0 ||
        contextValue->Number > 4294967295.0)
      return AppSettingsLoadResult::Malformed;
    profile.ContextWindow = (u32)contextValue->Number;
    if ((f64)profile.ContextWindow != contextValue->Number)
      return AppSettingsLoadResult::Malformed;
  }

  AgentRetryPolicy retry = AgentRetryPolicy_Default();
  JsonValue* retryValue = Json_Get(root, "retry");
  if (retryValue) {
    if (!Json_IsObject(retryValue)) return AppSettingsLoadResult::Malformed;
    JsonValue* enabled = Json_Get(retryValue, "enabled");
    if (enabled) {
      if (enabled->Kind != JsonKind::Bool) return AppSettingsLoadResult::Malformed;
      retry.Enabled = enabled->Bool;
    }
    JsonValue* maxRetries = Json_Get(retryValue, "maxRetries");
    if (maxRetries) {
      if (maxRetries->Kind != JsonKind::Number || maxRetries->Number < 0.0 ||
          maxRetries->Number > 1000.0)
        return AppSettingsLoadResult::Malformed;
      retry.MaxRetries = (u32)maxRetries->Number;
      if ((f64)retry.MaxRetries != maxRetries->Number)
        return AppSettingsLoadResult::Malformed;
    }
    if (!ReadTokenCount(retryValue, "baseDelayMs", &retry.BaseDelayMs) ||
        !ReadTokenCount(retryValue, "maxDelayMs", &retry.MaxDelayMs))
      return AppSettingsLoadResult::Malformed;
  }

  AgentTurnLimitPolicy turnLimit = AgentTurnLimitPolicy_Default();
  JsonValue* turnLimitValue = Json_Get(root, "turnLimit");
  if (turnLimitValue) {
    if (!Json_IsObject(turnLimitValue)) return AppSettingsLoadResult::Malformed;
    JsonValue* enabled = Json_Get(turnLimitValue, "enabled");
    if (enabled) {
      if (enabled->Kind != JsonKind::Bool) return AppSettingsLoadResult::Malformed;
      turnLimit.Enabled = enabled->Bool;
    }
    JsonValue* maxTurns = Json_Get(turnLimitValue, "maxTurns");
    if (maxTurns) {
      if (maxTurns->Kind != JsonKind::Number || maxTurns->Number < 0.0 ||
          maxTurns->Number > 100000.0)
        return AppSettingsLoadResult::Malformed;
      turnLimit.MaxTurns = (u32)maxTurns->Number;
      if ((f64)turnLimit.MaxTurns != maxTurns->Number)
        return AppSettingsLoadResult::Malformed;
    }
  }

  TuiThemeMode theme = TuiThemeMode::Auto;
  JsonValue* themeValue = Json_Get(root, "theme");
  if (themeValue) {
    if (!Json_IsString(themeValue) ||
        !TuiThemeMode_Parse(themeValue->Str, &theme))
      return AppSettingsLoadResult::Malformed;
  }

  JsonValue* modelHandoff = Json_Get(root, "modelHandoff");
  if (modelHandoff && modelHandoff->Kind != JsonKind::Bool)
    return AppSettingsLoadResult::Malformed;

  bool memory = true;
  JsonValue* memoryValue = Json_Get(root, "memory");
  if (memoryValue) {
    if (memoryValue->Kind != JsonKind::Bool) return AppSettingsLoadResult::Malformed;
    memory = memoryValue->Bool;
  }

  bool networkOnApproval = true;
  JsonValue* networkOnApprovalValue = Json_Get(root, "networkOnApproval");
  if (networkOnApprovalValue) {
    if (networkOnApprovalValue->Kind != JsonKind::Bool)
      return AppSettingsLoadResult::Malformed;
    networkOnApproval = networkOnApprovalValue->Bool;
  }

  StrView dreamModel = {};
  JsonValue* dreamModelValue = Json_Get(root, "dreamModel");
  if (dreamModelValue) {
    if (!Json_IsString(dreamModelValue) || !dreamModelValue->Str.Length)
      return AppSettingsLoadResult::Malformed;
    dreamModel = dreamModelValue->Str;
  }

  bool hasCacheIdleMinutes = false;
  u32 cacheIdleMinutes = 0;
  JsonValue* cacheIdleValue = Json_Get(root, "cacheIdleMinutes");
  if (cacheIdleValue) {
    if (cacheIdleValue->Kind != JsonKind::Number || cacheIdleValue->Number < 0.0 ||
        cacheIdleValue->Number > (f64)APP_SETTINGS_MAX_CACHE_IDLE_MINUTES)
      return AppSettingsLoadResult::Malformed;
    cacheIdleMinutes = (u32)cacheIdleValue->Number;
    if ((f64)cacheIdleMinutes != cacheIdleValue->Number)
      return AppSettingsLoadResult::Malformed;
    hasCacheIdleMinutes = true;
  }

  Array<StrView> skills = {};
  Array<StrView> promptTemplates = {};
  if (!ReadStringArray(a, root, "skills", &skills) ||
      !ReadStringArray(a, root, "promptTemplates", &promptTemplates))
    return AppSettingsLoadResult::Malformed;

  AgentPermissionMode permissionMode = AgentPermissionMode::Auto;
  JsonValue* permissionModeValue = Json_Get(root, "permissionMode");
  if (permissionModeValue) {
    if (!Json_IsString(permissionModeValue) ||
        !AgentPermissionMode_Parse(permissionModeValue->Str, &permissionMode))
      return AppSettingsLoadResult::Malformed;
  }

  Array<ProviderModelChoice> permissionReviewerModels = {};
  JsonValue* permissionReviewerValue = Json_Get(root, "permissionReviewerModels");
  if (permissionReviewerValue) {
    if (!Json_IsObject(permissionReviewerValue)) return AppSettingsLoadResult::Malformed;
    for (u32 i = 0; i < permissionReviewerValue->MemberCount; i++) {
      const JsonMember& member = permissionReviewerValue->Members[i];
      if (!member.Key.Length || !Json_IsString(member.Value) || !member.Value->Str.Length)
        return AppSettingsLoadResult::Malformed;
      if (PermissionReviewer_IsRetiredModel(member.Value->Str)) continue;
      permissionReviewerModels = ProviderModelChoice_Set(
          a, &permissionReviewerModels, member.Key, member.Value->Str);
    }
  }

  bool yoloAcknowledged = false;
  JsonValue* yoloAcknowledgedValue = Json_Get(root, "yoloAcknowledged");
  if (yoloAcknowledgedValue) {
    if (yoloAcknowledgedValue->Kind != JsonKind::Bool)
      return AppSettingsLoadResult::Malformed;
    yoloAcknowledged = yoloAcknowledgedValue->Bool;
  }

  out->Provider = providerStr;
  out->Model = model->Str;
  out->DefaultTrust = defaultTrust;
  out->Profile = profile;
  out->Retry = retry;
  out->TurnLimit = turnLimit;
  out->PermissionMode = permissionMode;
  out->PermissionReviewerModels = permissionReviewerModels;
  out->YoloAcknowledged = yoloAcknowledged;
  out->Theme = theme;
  if (modelHandoff) out->ModelHandoff = modelHandoff->Bool;
  out->Memory = memory;
  out->NetworkOnApproval = networkOnApproval;
  out->DreamModel = dreamModel;
  out->HasCacheIdleMinutes = hasCacheIdleMinutes;
  out->CacheIdleMinutes = cacheIdleMinutes;
  out->Skills = skills;
  out->PromptTemplates = promptTemplates;
  out->ProvidersJson = providersJson;
  return AppSettingsLoadResult::Success;
}

bool AppSettings_Save(Arena* a, StrView path, const AppSettings* settings) {
  StrView trust = DefaultProjectTrust_Name(settings->DefaultTrust);
  StrView effort = ModelEffort_Name(settings->Profile.Effort);
  StrView permissionMode = AgentPermissionMode_Name(settings->PermissionMode);
  if (!trust.Length ||
      !permissionMode.Length ||
      (settings->Profile.Effort != ModelEffort::None && !effort.Length))
    return false;
  StrBuf content = StrBuf_Make(
      a, settings->Provider.Length + settings->Model.Length + trust.Length +
             effort.Length + 192);
  StrBuf_AppendChar(&content, '{');
  if (settings->Provider.Length) {
    StrBuf_AppendCStr(&content, "\"provider\":");
    Json_WriteString(&content, settings->Provider);
    StrBuf_AppendChar(&content, ',');
  }
  StrBuf_AppendCStr(&content, "\"model\":");
  Json_WriteString(&content, settings->Model);
  StrBuf_AppendCStr(&content, ",\"defaultProjectTrust\":");
  Json_WriteString(&content, trust);
  if (settings->Profile.Effort != ModelEffort::None) {
    StrBuf_AppendCStr(&content, ",\"effort\":");
    Json_WriteString(&content, effort);
  }
  if (settings->Profile.ContextWindow) {
    StrBuf_AppendCStr(&content, ",\"contextWindow\":");
    StrBuf_AppendU64(&content, settings->Profile.ContextWindow);
  }
  u32 baseDelayMs = settings->Retry.BaseDelayMs
                        ? settings->Retry.BaseDelayMs
                        : AGENT_RETRY_DEFAULT_BASE_DELAY_MS;
  u32 maxDelayMs = settings->Retry.MaxDelayMs
                       ? settings->Retry.MaxDelayMs
                       : AGENT_RETRY_DEFAULT_MAX_DELAY_MS;
  StrBuf_AppendCStr(&content, ",\"retry\":{\"enabled\":");
  StrBuf_AppendCStr(&content, settings->Retry.Enabled ? "true" : "false");
  StrBuf_AppendCStr(&content, ",\"maxRetries\":");
  StrBuf_AppendU64(&content, settings->Retry.MaxRetries);
  StrBuf_AppendCStr(&content, ",\"baseDelayMs\":");
  StrBuf_AppendU64(&content, baseDelayMs);
  StrBuf_AppendCStr(&content, ",\"maxDelayMs\":");
  StrBuf_AppendU64(&content, maxDelayMs);
  StrBuf_AppendChar(&content, '}');
  StrBuf_AppendCStr(&content, ",\"turnLimit\":{\"enabled\":");
  StrBuf_AppendCStr(&content, settings->TurnLimit.Enabled ? "true" : "false");
  StrBuf_AppendCStr(&content, ",\"maxTurns\":");
  StrBuf_AppendU64(&content, settings->TurnLimit.MaxTurns);
  StrBuf_AppendChar(&content, '}');
  StrBuf_AppendCStr(&content, ",\"permissionMode\":");
  Json_WriteString(&content, permissionMode);
  if (settings->PermissionReviewerModels.Count) {
    StrBuf_AppendCStr(&content, ",\"permissionReviewerModels\":{");
    for (u32 i = 0; i < settings->PermissionReviewerModels.Count; i++) {
      if (i) StrBuf_AppendChar(&content, ',');
      Json_WriteString(&content, settings->PermissionReviewerModels.Data[i].Provider);
      StrBuf_AppendChar(&content, ':');
      Json_WriteString(&content, settings->PermissionReviewerModels.Data[i].Model);
    }
    StrBuf_AppendChar(&content, '}');
  }
  StrBuf_AppendCStr(&content, ",\"yoloAcknowledged\":");
  StrBuf_AppendCStr(&content, settings->YoloAcknowledged ? "true" : "false");
  StrBuf_AppendCStr(&content, ",\"theme\":");
  Json_WriteString(&content, TuiThemeMode_Name(settings->Theme));
  StrBuf_AppendCStr(&content, ",\"modelHandoff\":");
  StrBuf_AppendCStr(&content, settings->ModelHandoff ? "true" : "false");
  StrBuf_AppendCStr(&content, ",\"memory\":");
  StrBuf_AppendCStr(&content, settings->Memory ? "true" : "false");
  StrBuf_AppendCStr(&content, ",\"networkOnApproval\":");
  StrBuf_AppendCStr(&content, settings->NetworkOnApproval ? "true" : "false");
  if (settings->DreamModel.Length) {
    StrBuf_AppendCStr(&content, ",\"dreamModel\":");
    Json_WriteString(&content, settings->DreamModel);
  }
  if (settings->HasCacheIdleMinutes) {
    StrBuf_AppendCStr(&content, ",\"cacheIdleMinutes\":");
    StrBuf_AppendU64(&content, settings->CacheIdleMinutes);
  }
  WriteStringArray(&content, "skills", &settings->Skills);
  WriteStringArray(&content, "promptTemplates", &settings->PromptTemplates);
  if (settings->ProvidersJson.Length) {
    StrBuf_AppendCStr(&content, ",\"providers\":");
    StrBuf_Append(&content, settings->ProvidersJson);
  }
  StrBuf_AppendChar(&content, '}');
  return ConfigFile_WriteAtomic(a, path, StrBuf_View(&content));
}
