#include "llm/catalog.h"

#include <stdlib.h>
#include <string.h>

#include "base/config_file.h"
#include "base/file_io.h"
#include "llm/wire/wire.h"
#include "tools/fs.h"

namespace {

constexpr u32 MODELS_DEV_CACHE_MAX_BYTES = 1u << 20;
const char* const MODELS_DEV_FIELDS[] = {"name", "reasoning", "reasoning_options",
                                         "modalities", "limit"};

StrView Dup(Arena* a, StrView s) { return StrView_Dup(a, s); }

Model MakeModel(Arena* a, StrView providerId, StrView id, StrView name,
                WireApi api, StrView baseUrl, u32 ctx, u32 maxOut,
                bool reasoning, u8 effortMask, ModelEffort defaultEffort,
                ModelVision vision = ModelVision::Unknown) {
  Model m = {};
  m.Id = Dup(a, id);
  m.Name = Dup(a, name.Length ? name : id);
  m.Provider = Dup(a, providerId);
  m.BaseUrl = Dup(a, baseUrl);
  m.Api = api;
  m.ContextWindow = ctx;
  m.MaxTokens = maxOut;
  m.Reasoning = reasoning;
  m.AdaptiveThinking =
      api == WireApi::AnthropicMessages &&
      Wire_AnthropicSupportsAdaptiveThinking(id);
  m.Vision = vision;
  m.EffortMask = effortMask;
  m.DefaultEffort = defaultEffort;
  return m;
}

ProviderEntry* EnsureProvider(Catalog* catalog, StrView id) {
  ProviderEntry* existing = Catalog_FindProviderMut(catalog, id);
  if (existing) return existing;
  ProviderEntry entry = {};
  entry.Id = Dup(catalog->Mem, id);
  entry.Name = entry.Id;
  entry.Api = WireApi::OpenAICompletions;
  entry.AuthKind = ProviderAuthKind::ApiKey;
  entry.Headers = Array_Make<ProviderHeader>(catalog->Mem, 4);
  entry.Models = Array_Make<Model>(catalog->Mem, 8);
  return Array_Push(&catalog->Providers, entry);
}

void ApplyWireDefaults(Model* model) {
  if (model->Api == WireApi::AnthropicMessages) {
    if (!model->ContextWindow) model->ContextWindow = 200000;
    if (!model->MaxTokens) model->MaxTokens = 64000;
  }
}

Model MergeModel(Arena* arena, const ProviderEntry* provider,
                 const Model* existing, const Model& incoming,
                 bool preferIncoming) {
  Model base = existing ? *existing : Model{};
  const Model& primary = preferIncoming ? incoming : base;
  const Model& secondary = preferIncoming ? base : incoming;
  auto ownStr = [&](StrView s, const Model& src) {
    return (&src == &base && existing) ? s : Dup(arena, s);
  };

  Model merged = {};
  merged.Id = existing ? existing->Id : Dup(arena, incoming.Id);
  merged.Provider = provider->Id;

  bool primaryPretty =
      primary.Name.Length && !StrView_Eq(primary.Name, merged.Id);
  bool secondaryPretty =
      secondary.Name.Length && !StrView_Eq(secondary.Name, merged.Id);
  if (primaryPretty)
    merged.Name = ownStr(primary.Name, primary);
  else if (secondaryPretty)
    merged.Name = ownStr(secondary.Name, secondary);
  else
    merged.Name = merged.Id;

  merged.Api = primary.Api != WireApi::None
                   ? primary.Api
                   : (secondary.Api != WireApi::None ? secondary.Api
                                                     : provider->Api);
  merged.BaseUrl = primary.BaseUrl.Length
                       ? ownStr(primary.BaseUrl, primary)
                       : (secondary.BaseUrl.Length
                              ? ownStr(secondary.BaseUrl, secondary)
                              : provider->BaseUrl);
  merged.ContextWindow =
      primary.ContextWindow ? primary.ContextWindow : secondary.ContextWindow;
  merged.MaxTokens =
      primary.MaxTokens ? primary.MaxTokens : secondary.MaxTokens;
  ApplyWireDefaults(&merged);
  if (primary.EffortMask) {
    merged.EffortMask = primary.EffortMask;
    merged.DefaultEffort = primary.DefaultEffort;
    merged.Reasoning = true;
  } else if (secondary.EffortMask) {
    merged.EffortMask = secondary.EffortMask;
    merged.DefaultEffort = secondary.DefaultEffort;
    merged.Reasoning = true;
  } else {
    merged.Reasoning = primary.Reasoning || secondary.Reasoning;
  }
  merged.AdaptiveThinking =
      primary.AdaptiveThinking || secondary.AdaptiveThinking;
  merged.Vision = primary.Vision != ModelVision::Unknown ? primary.Vision
                                                         : secondary.Vision;

  const Model* ctxSrc = nullptr;
  if (primary.ContextWindowOptionCount &&
      Model_SupportsContextWindow(&primary, merged.ContextWindow))
    ctxSrc = &primary;
  else if (secondary.ContextWindowOptionCount &&
           Model_SupportsContextWindow(&secondary, merged.ContextWindow))
    ctxSrc = &secondary;
  if (ctxSrc) {
    merged.ContextWindowOptionCount = ctxSrc->ContextWindowOptionCount;
    for (u32 i = 0; i < ctxSrc->ContextWindowOptionCount; i++)
      merged.ContextWindowOptions[i] = ctxSrc->ContextWindowOptions[i];
  }
  return merged;
}

void UpsertModel(Catalog* catalog, ProviderEntry* provider, const Model& incoming,
                 bool overwriteExisting) {
  for (u32 i = 0; i < provider->Models.Count; i++) {
    if (StrView_Eq(provider->Models.Data[i].Id, incoming.Id)) {
      provider->Models.Data[i] = MergeModel(
          catalog->Mem, provider, &provider->Models.Data[i], incoming,
          overwriteExisting);
      return;
    }
  }
  Array_Push(&provider->Models,
             MergeModel(catalog->Mem, provider, nullptr, incoming, true));
}

void AddBuiltinProvider(Catalog* catalog, const char* id, const char* name,
                        WireApi api, const char* baseUrl,
                        const char* baseUrlEnv, const char* defaultModel,
                        ProviderAuthKind authKind, bool local,
                        const char* env0, const char* env1 = nullptr,
                        const char* env2 = nullptr) {
  ProviderEntry* p = EnsureProvider(catalog, SV(id));
  p->Name = Dup(catalog->Mem, SV(name));
  p->Api = api;
  p->BaseUrl = Dup(catalog->Mem, SV(baseUrl));
  if (baseUrlEnv) p->BaseUrlEnvVar = Dup(catalog->Mem, SV(baseUrlEnv));
  if (defaultModel) p->DefaultModel = Dup(catalog->Mem, SV(defaultModel));
  p->AuthKind = authKind;
  p->Local = local;
  p->EnvVarCount = 0;
  if (env0) p->EnvVars[p->EnvVarCount++] = Dup(catalog->Mem, SV(env0));
  if (env1) p->EnvVars[p->EnvVarCount++] = Dup(catalog->Mem, SV(env1));
  if (env2) p->EnvVars[p->EnvVarCount++] = Dup(catalog->Mem, SV(env2));
}

void AddBuiltinModel(Catalog* catalog, const char* providerId, const char* id,
                     const char* name, u32 ctx, u32 maxOut, bool reasoning,
                     u8 effortMask, ModelEffort defaultEffort,
                     ModelVision vision = ModelVision::Unknown) {
  ProviderEntry* p = Catalog_FindProviderMut(catalog, SV(providerId));
  if (!p) return;
  Model m = MakeModel(catalog->Mem, p->Id, SV(id), SV(name), p->Api,
                      p->BaseUrl, ctx, maxOut, reasoning, effortMask,
                      defaultEffort, vision);
  UpsertModel(catalog, p, m, true);
}

bool ParseU32Value(const JsonValue* value, u32* out) {
  if (!value || value->Kind != JsonKind::Number || value->Number < 0.0 ||
      value->Number > 4294967295.0)
    return false;
  u32 converted = (u32)value->Number;
  if ((f64)converted != value->Number) return false;
  *out = converted;
  return true;
}

bool ParseCacheModel(Arena* arena, const ProviderEntry* provider,
                     const JsonValue* entry, Model* out,
                     StrView fallbackId = {},
                     bool* explicitNoReasoning = nullptr) {
  if (explicitNoReasoning) *explicitNoReasoning = false;
  if (!Json_IsObject(entry)) return false;
  StrView id = Json_GetStr(entry, "id");
  if (!id.Length) id = fallbackId;
  if (!id.Length) return false;

  Model m = {};
  m.Id = Dup(arena, id);
  StrView name = Json_GetStr(entry, "name");
  m.Name = Dup(arena, name.Length ? name : id);
  m.Provider = provider->Id;
  m.Api = provider->Api;
  m.BaseUrl = provider->BaseUrl;

  StrView apiName = Json_GetStr(entry, "api");
  if (apiName.Length) {
    WireApi parsed = WireApi::None;
    if (WireApi_Parse(apiName, &parsed)) m.Api = parsed;
  }
  StrView baseUrl = Json_GetStr(entry, "baseUrl");
  if (baseUrl.Length) m.BaseUrl = Dup(arena, Wire_TrimTrailingSlash(baseUrl));

  u32 ctx = 0;
  if (Json_Get(entry, "contextWindow")) {
    if (!ParseU32Value(Json_Get(entry, "contextWindow"), &ctx)) return false;
    m.ContextWindow = ctx;
  }
  u32 maxOut = 0;
  if (Json_Get(entry, "maxTokens")) {
    if (!ParseU32Value(Json_Get(entry, "maxTokens"), &maxOut)) return false;
    m.MaxTokens = maxOut;
  }
  JsonValue* reasoning = Json_Get(entry, "reasoning");
  if (reasoning && reasoning->Kind == JsonKind::Bool) {
    m.Reasoning = reasoning->Bool;
    if (explicitNoReasoning && !reasoning->Bool) *explicitNoReasoning = true;
  }
  m.AdaptiveThinking = Json_GetBool(entry, "adaptiveThinking", false);

  JsonValue* vision = Json_Get(entry, "vision");
  if (vision && vision->Kind == JsonKind::Bool)
    m.Vision = vision->Bool ? ModelVision::Supported : ModelVision::Unsupported;

  JsonValue* efforts = Json_Get(entry, "efforts");
  if (Json_IsArray(efforts)) {
    for (u32 i = 0; i < efforts->Count; i++) {
      ModelEffort effort = ModelEffort::None;
      if (Json_IsString(efforts->Items[i]) &&
          ModelEffort_Parse(efforts->Items[i]->Str, &effort)) {
        m.EffortMask |= ModelEffort_Bit(effort);
      }
    }
    if (m.EffortMask) m.Reasoning = true;
  }

  StrView defEffort = Json_GetStr(entry, "defaultEffort");
  if (defEffort.Length) {
    ModelEffort effort = ModelEffort::None;
    if (!ModelEffort_Parse(defEffort, &effort) ||
        !Model_SupportsEffort(&m, effort))
      return false;
    m.DefaultEffort = effort;
  }

  JsonValue* ctxOpts = Json_Get(entry, "contextWindowOptions");
  if (Json_IsArray(ctxOpts)) {
    for (u32 i = 0;
         i < ctxOpts->Count &&
         m.ContextWindowOptionCount < MODEL_CONTEXT_WINDOW_OPTION_CAPACITY;
         i++) {
      u32 option = 0;
      if (!ParseU32Value(ctxOpts->Items[i], &option) || !option) return false;
      m.ContextWindowOptions[m.ContextWindowOptionCount++] = option;
    }
  }

  if (!Model_MetadataIsValid(&m)) return false;
  *out = m;
  return true;
}

StrView CacheFilePath(Arena* arena, StrView dataRoot, StrView name) {
  StrBuf path = StrBuf_Make(arena, dataRoot.Length + name.Length + 24);
  StrBuf_Append(&path, dataRoot);
  if (path.Length && path.Data[path.Length - 1] != '/' &&
      path.Data[path.Length - 1] != '\\')
    StrBuf_AppendChar(&path, '/');
  StrBuf_AppendCStr(&path, "models/");
  StrBuf_Append(&path, name);
  return StrBuf_View(&path);
}

StrView ProviderCacheFilePath(Arena* arena, StrView dataRoot, StrView providerId) {
  StrBuf name = StrBuf_Make(arena, providerId.Length + 8);
  StrBuf_Append(&name, providerId);
  StrBuf_AppendCStr(&name, ".json");
  return CacheFilePath(arena, dataRoot, StrBuf_View(&name));
}

bool HasSafeProviderId(StrView id) {
  if (!id.Length || id.Length > 64) return false;
  for (u32 i = 0; i < id.Length; i++) {
    char c = id.Data[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    if (!ok) return false;
  }
  return !StrView_EqCStr(id, ".") && !StrView_EqCStr(id, "..");
}

bool IsPrintableAscii(StrView s, u32 maxLength) {
  if (!s.Length || s.Length > maxLength) return false;
  for (u32 i = 0; i < s.Length; i++) {
    if (s.Data[i] < 0x20 || s.Data[i] > 0x7E) return false;
  }
  return true;
}

// Local servers choose their own models and limits, so models.dev cannot
// describe them.
ProviderEntry* FindModelsDevProvider(Catalog* catalog, StrView id) {
  if (StrView_EqCStr(id, "togetherai")) id = SVL("together");
  if (StrView_EqCStr(id, "fireworks-ai")) id = SVL("fireworks");
  ProviderEntry* provider = Catalog_FindProviderMut(catalog, id);
  return provider && !provider->Local ? provider : nullptr;
}

void ApplyModelsDevEfforts(Model* model, const JsonValue* options) {
  if (!model->EffortMask || !Json_IsArray(options)) return;
  u8 mask = 0;
  for (u32 i = 0; i < options->Count; i++) {
    StrView type = Json_GetStr(options->Items[i], "type");
    if (StrView_EqCStr(type, "effort")) {
      JsonValue* values = Json_Get(options->Items[i], "values");
      mask = 0;
      for (u32 v = 0; Json_IsArray(values) && v < values->Count; v++) {
        ModelEffort effort = ModelEffort::None;
        if (Json_IsString(values->Items[v]) &&
            ModelEffort_Parse(values->Items[v]->Str, &effort))
          mask |= ModelEffort_Bit(effort);
      }
      break;
    }
    if (StrView_EqCStr(type, "budget_tokens")) mask = model->EffortMask;
  }
  model->EffortMask = mask;
  model->DefaultEffort = Wire_DefaultEffortForMask(mask);
}

bool ParseModelsDevModel(const ProviderEntry* provider, const JsonMember& member,
                         Model* out) {
  JsonValue* entry = member.Value;
  if (!Json_IsObject(entry) || !IsPrintableAscii(member.Key, 128)) return false;
  if (!Json_GetBool(entry, "tool_call", true)) return false;
  StrView type = Json_GetStr(entry, "type");
  if (type.Length && !StrView_EqCStr(type, "chat")) return false;
  // Served from another endpoint than the provider's.
  if (Json_GetStr(Json_Get(entry, "provider"), "api").Length) return false;
  JsonValue* modalities = Json_Get(entry, "modalities");
  JsonValue* output = Json_Get(modalities, "output");
  if (Json_IsArray(output) && !Wire_JsonArrayHasString(output, "text"))
    return false;

  Model model = {};
  model.Id = member.Key;
  StrView name = Json_GetStr(entry, "name");
  model.Name = IsPrintableAscii(name, 128) ? name : model.Id;
  model.Provider = provider->Id;
  JsonValue* limit = Json_Get(entry, "limit");
  ParseU32Value(Json_Get(limit, "context"), &model.ContextWindow);
  ParseU32Value(Json_Get(limit, "output"), &model.MaxTokens);
  // Every request asks for MaxTokens, and most servers reject a prompt that does
  // not leave that much room. Fireworks lowers it instead.
  if (model.ContextWindow && model.MaxTokens > model.ContextWindow / 2 &&
      !StrView_EqCStr(provider->Id, "fireworks"))
    model.MaxTokens = 0;
  if (Json_GetBool(entry, "reasoning", false)) {
    model.Reasoning = true;
    Wire_InferModelCapabilities(&model);
    ApplyModelsDevEfforts(&model, Json_Get(entry, "reasoning_options"));
  }
  JsonValue* input = Json_Get(modalities, "input");
  if (Json_IsArray(input)) {
    model.Vision = Wire_JsonArrayHasString(input, "image")
                       ? ModelVision::Supported
                       : ModelVision::Unsupported;
  }
  *out = model;
  return true;
}

bool ParseKeyRef(Arena* arena, const JsonValue* value, KeyRef* out,
                 StrBuf* errorOut) {
  if (!value) return true;
  if (Json_IsString(value)) {
    if (errorOut) {
      StrBuf_AppendCStr(
          errorOut,
          "plaintext apiKey strings are not allowed in settings.json; use "
          "{\"env\":\"VAR\"} or {\"keychain\":\"name\"}");
    }
    return false;
  }
  if (!Json_IsObject(value)) {
    if (errorOut) StrBuf_AppendCStr(errorOut, "apiKey must be an object");
    return false;
  }
  StrView envName = Json_GetStr(value, "env");
  StrView keychainName = Json_GetStr(value, "keychain");
  if ((envName.Length != 0) == (keychainName.Length != 0)) {
    if (errorOut) {
      StrBuf_AppendCStr(
          errorOut, "apiKey must specify exactly one of \"env\" or \"keychain\"");
    }
    return false;
  }
  if (envName.Length) {
    out->Kind = KeyRefKind::Env;
    out->Name = Dup(arena, envName);
  } else {
    out->Kind = KeyRefKind::Keychain;
    out->Name = Dup(arena, keychainName);
  }
  return true;
}

}

void Catalog_Init(Catalog* catalog, Arena* arena) {
  *catalog = {};
  catalog->Mem = arena;
  catalog->Providers = Array_Make<ProviderEntry>(arena, 24);

  AddBuiltinProvider(catalog, "openrouter", "OpenRouter",
                     WireApi::OpenAIResponses, "https://openrouter.ai/api/v1",
                     "OPENROUTER_BASE_URL", "openrouter/auto",
                     ProviderAuthKind::ApiKey, false,
                     "OPENROUTER_API_KEY");
  AddBuiltinModel(catalog, "openrouter", "openrouter/auto", "OpenRouter Auto",
                  0, 0, false, 0, ModelEffort::None);

  AddBuiltinProvider(catalog, "openai", "OpenAI", WireApi::OpenAIResponses,
                     "https://api.openai.com/v1", "OPENAI_BASE_URL", "gpt-5.4",
                     ProviderAuthKind::ApiKey, false, "OPENAI_API_KEY");
  AddBuiltinModel(catalog, "openai", "gpt-5.4", "GPT-5.4", 1050000, 128000,
                  true, MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::XHigh),
                  ModelEffort::Medium, ModelVision::Supported);
  AddBuiltinModel(catalog, "openai", "gpt-5.4-mini", "GPT-5.4 Mini", 400000,
                  128000, true, MODEL_EFFORT_STANDARD_MASK, ModelEffort::Medium,
                  ModelVision::Supported);
  AddBuiltinModel(catalog, "openai", "gpt-5.3-codex", "GPT-5.3 Codex", 400000,
                  128000, true,
                  MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::XHigh),
                  ModelEffort::Medium, ModelVision::Supported);
  AddBuiltinModel(catalog, "openai", "gpt-5", "GPT-5", 400000, 128000, true,
                  MODEL_EFFORT_STANDARD_MASK, ModelEffort::Medium,
                  ModelVision::Supported);
  AddBuiltinModel(catalog, "openai", "gpt-4.1", "GPT-4.1", 1047576, 32768,
                  false, 0, ModelEffort::None, ModelVision::Supported);
  AddBuiltinModel(catalog, "openai", "o4-mini", "o4-mini", 200000, 100000, true,
                  MODEL_EFFORT_STANDARD_MASK, ModelEffort::Medium,
                  ModelVision::Supported);

  AddBuiltinProvider(catalog, "anthropic", "Anthropic",
                     WireApi::AnthropicMessages, "https://api.anthropic.com",
                     "ANTHROPIC_BASE_URL", "claude-sonnet-4-6",
                     ProviderAuthKind::ApiKey, false, "ANTHROPIC_API_KEY");
  AddBuiltinModel(catalog, "anthropic", "claude-opus-4-6", "Claude Opus 4.6",
                  200000, 64000, true,
                  MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::Max),
                  ModelEffort::Medium, ModelVision::Supported);
  AddBuiltinModel(catalog, "anthropic", "claude-sonnet-4-6",
                  "Claude Sonnet 4.6", 200000, 64000, true,
                  MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::Max),
                  ModelEffort::Medium, ModelVision::Supported);
  AddBuiltinModel(catalog, "anthropic", "claude-sonnet-4-5",
                  "Claude Sonnet 4.5", 200000, 64000, true,
                  MODEL_EFFORT_STANDARD_MASK, ModelEffort::Medium,
                  ModelVision::Supported);
  AddBuiltinModel(catalog, "anthropic", "claude-haiku-4-5", "Claude Haiku 4.5",
                  200000, 64000, true, MODEL_EFFORT_STANDARD_MASK,
                  ModelEffort::Low, ModelVision::Supported);

  AddBuiltinProvider(catalog, "google", "Google", WireApi::GoogleGemini,
                     "https://generativelanguage.googleapis.com/v1beta",
                     "GEMINI_BASE_URL", "gemini-2.5-pro",
                     ProviderAuthKind::ApiKey, false, "GEMINI_API_KEY",
                     "GOOGLE_GENERATIVE_AI_API_KEY", "GOOGLE_API_KEY");
  AddBuiltinModel(catalog, "google", "gemini-2.5-pro", "Gemini 2.5 Pro",
                  1048576, 65536, true, MODEL_EFFORT_STANDARD_MASK,
                  ModelEffort::Medium, ModelVision::Supported);
  AddBuiltinModel(catalog, "google", "gemini-2.5-flash", "Gemini 2.5 Flash",
                  1048576, 65536, true, MODEL_EFFORT_STANDARD_MASK,
                  ModelEffort::Medium, ModelVision::Supported);

  AddBuiltinProvider(catalog, "openai-codex", "ChatGPT",
                     WireApi::OpenAIResponses,
                     "https://chatgpt.com/backend-api", nullptr, "gpt-5.4",
                     ProviderAuthKind::OAuthChatGpt, false, nullptr);
  AddBuiltinModel(catalog, "openai-codex", "gpt-5.4", "GPT-5.4", 400000, 0,
                  true,
                  MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::XHigh),
                  ModelEffort::Medium, ModelVision::Supported);
  AddBuiltinModel(catalog, "openai-codex", "gpt-5.3-codex", "GPT-5.3 Codex",
                  400000, 0, true,
                  MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::XHigh),
                  ModelEffort::Medium, ModelVision::Supported);

  AddBuiltinProvider(catalog, "deepseek", "DeepSeek",
                     WireApi::OpenAICompletions, "https://api.deepseek.com/v1",
                     "DEEPSEEK_BASE_URL", "deepseek-chat",
                     ProviderAuthKind::ApiKey, false, "DEEPSEEK_API_KEY");
  AddBuiltinModel(catalog, "deepseek", "deepseek-chat", "DeepSeek Chat", 128000,
                  8192, false, 0, ModelEffort::None, ModelVision::Unsupported);
  AddBuiltinModel(catalog, "deepseek", "deepseek-reasoner", "DeepSeek Reasoner",
                  128000, 64000, true, 0, ModelEffort::None,
                  ModelVision::Unsupported);

  AddBuiltinProvider(catalog, "xai", "xAI", WireApi::OpenAICompletions,
                     "https://api.x.ai/v1", "XAI_BASE_URL", "grok-4",
                     ProviderAuthKind::ApiKey, false, "XAI_API_KEY");
  AddBuiltinModel(catalog, "xai", "grok-4", "Grok 4", 256000, 64000, true,
                  MODEL_EFFORT_STANDARD_MASK, ModelEffort::Medium,
                  ModelVision::Supported);
  AddBuiltinModel(catalog, "xai", "grok-code-fast-1", "Grok Code Fast 1",
                  256000, 32768, true, MODEL_EFFORT_STANDARD_MASK,
                  ModelEffort::Low, ModelVision::Unsupported);

  AddBuiltinProvider(catalog, "groq", "Groq", WireApi::OpenAICompletions,
                     "https://api.groq.com/openai/v1", "GROQ_BASE_URL",
                     "llama-3.3-70b-versatile", ProviderAuthKind::ApiKey, false,
                     "GROQ_API_KEY");
  AddBuiltinModel(catalog, "groq", "llama-3.3-70b-versatile",
                  "Llama 3.3 70B Versatile", 131072, 32768, false, 0,
                  ModelEffort::None, ModelVision::Unsupported);

  AddBuiltinProvider(catalog, "mistral", "Mistral", WireApi::OpenAICompletions,
                     "https://api.mistral.ai/v1", "MISTRAL_BASE_URL",
                     "mistral-large-latest", ProviderAuthKind::ApiKey, false,
                     "MISTRAL_API_KEY");
  AddBuiltinModel(catalog, "mistral", "mistral-large-latest", "Mistral Large",
                  128000, 16384, false, 0, ModelEffort::None);

  constexpr u8 glm53Efforts = ModelEffort_Bit(ModelEffort::Low) |
                              ModelEffort_Bit(ModelEffort::High) |
                              ModelEffort_Bit(ModelEffort::Max);

  AddBuiltinProvider(catalog, "together", "Together AI",
                     WireApi::OpenAICompletions, "https://api.together.ai/v1",
                     "TOGETHER_BASE_URL", "zai-org/GLM-5.3",
                     ProviderAuthKind::ApiKey, false, "TOGETHER_API_KEY");
  AddBuiltinModel(catalog, "together", "zai-org/GLM-5.3", "GLM-5.3", 1048575, 0,
                  true, glm53Efforts, ModelEffort::High,
                  ModelVision::Unsupported);
  AddBuiltinModel(catalog, "together", "zai-org/GLM-5.3-Flash", "GLM-5.3 Flash",
                  1048575, 0, true, glm53Efforts, ModelEffort::High);

  // Fireworks may stop at 2048 tokens when max_tokens is omitted, and lowers a
  // value that does not fit the context.
  AddBuiltinProvider(catalog, "fireworks", "Fireworks AI",
                     WireApi::OpenAICompletions,
                     "https://api.fireworks.ai/inference/v1",
                     "FIREWORKS_BASE_URL", "accounts/fireworks/models/glm-5p3",
                     ProviderAuthKind::ApiKey, false, "FIREWORKS_API_KEY");
  AddBuiltinModel(catalog, "fireworks", "accounts/fireworks/models/glm-5p3",
                  "GLM-5.3", 1040000, 131072, true, glm53Efforts,
                  ModelEffort::High, ModelVision::Unsupported);
  AddBuiltinModel(catalog, "fireworks",
                  "accounts/fireworks/models/glm-5p3-flash", "GLM-5.3 Flash",
                  1040000, 131072, true, glm53Efforts, ModelEffort::High);

  AddBuiltinProvider(catalog, "deepinfra", "DeepInfra",
                     WireApi::OpenAICompletions,
                     "https://api.deepinfra.com/v1/openai",
                     "DEEPINFRA_BASE_URL", "zai-org/GLM-5.3",
                     ProviderAuthKind::ApiKey, false, "DEEPINFRA_API_KEY");
  AddBuiltinModel(catalog, "deepinfra", "zai-org/GLM-5.3", "GLM-5.3", 1048576,
                  0, true, glm53Efforts, ModelEffort::High,
                  ModelVision::Unsupported);
  AddBuiltinModel(catalog, "deepinfra", "zai-org/GLM-5.3-Flash",
                  "GLM-5.3 Flash", 1048576, 0, true, glm53Efforts,
                  ModelEffort::High, ModelVision::Supported);

  // Context windows are the free-tier limits; paid accounts get 131072.
  AddBuiltinProvider(catalog, "cerebras", "Cerebras",
                     WireApi::OpenAICompletions, "https://api.cerebras.ai/v1",
                     "CEREBRAS_BASE_URL", "qwen-3.8-27b",
                     ProviderAuthKind::ApiKey, false, "CEREBRAS_API_KEY");
  AddBuiltinModel(catalog, "cerebras", "qwen-3.8-27b", "Qwen 3.8 27B", 65536, 0,
                  true, MODEL_EFFORT_STANDARD_MASK, ModelEffort::High,
                  ModelVision::Supported);
  AddBuiltinModel(catalog, "cerebras", "gpt-oss-120b", "GPT-OSS 120B", 65536, 0,
                  true, MODEL_EFFORT_STANDARD_MASK, ModelEffort::Medium,
                  ModelVision::Unsupported);

  // Perplexity rejects efforts a model does not support and does not list which
  // apply, so these models use their default.
  AddBuiltinProvider(catalog, "perplexity", "Perplexity",
                     WireApi::OpenAICompletions,
                     "https://api.perplexity.ai/orchestrator/v1",
                     "PERPLEXITY_BASE_URL", "perplexity/glm-5.3",
                     ProviderAuthKind::ApiKey, false, "PERPLEXITY_API_KEY");
  AddBuiltinModel(catalog, "perplexity", "perplexity/glm-5.3", "GLM-5.3",
                  1000000, 131072, true, 0, ModelEffort::None,
                  ModelVision::Unsupported);
  AddBuiltinModel(catalog, "perplexity", "perplexity/glm-5.3-flash",
                  "GLM-5.3 Flash", 1000000, 131072, true, 0,
                  ModelEffort::None);
  AddBuiltinModel(catalog, "perplexity", "perplexity/deepseek-v4.1-flash",
                  "DeepSeek V4.1 Flash", 262144, 65536, true, 0,
                  ModelEffort::None, ModelVision::Supported);

  AddBuiltinProvider(catalog, "ollama", "Ollama", WireApi::OpenAICompletions,
                     "http://127.0.0.1:11434/v1", "OLLAMA_HOST", "qwen3:32b",
                     ProviderAuthKind::None, true, nullptr);

  AddBuiltinProvider(catalog, "lmstudio", "LM Studio",
                     WireApi::OpenAICompletions, "http://127.0.0.1:1234/v1",
                     "LMSTUDIO_BASE_URL", "local-model", ProviderAuthKind::None,
                     true, nullptr);
}

bool Catalog_LoadModelsDevJson(Catalog* catalog, StrView json) {
  if (!catalog || !json.Length || json.Length > MODELS_DEV_CACHE_MAX_BYTES)
    return false;
  Arena scratch = ArenaCreate((usize)256 << 20);
  JsonValue* root = Json_ParseCopy(&scratch, json);
  if (!Json_IsObject(root)) {
    ArenaRelease(&scratch);
    return false;
  }

  for (u32 i = 0; i < root->MemberCount; i++) {
    ProviderEntry* provider = FindModelsDevProvider(catalog, root->Members[i].Key);
    JsonValue* models = Json_Get(root->Members[i].Value, "models");
    if (!provider || !Json_IsObject(models)) continue;
    for (u32 m = 0; m < models->MemberCount; m++) {
      Model model = {};
      if (Catalog_FindModelInProvider(provider, models->Members[m].Key) ||
          !ParseModelsDevModel(provider, models->Members[m], &model))
        continue;
      Model added = MergeModel(catalog->Mem, provider, nullptr, model, true);
      added.Synced = true;
      Array_Push(&provider->Models, added);
    }
  }

  ArenaRelease(&scratch);
  return true;
}

bool Catalog_SaveModelsDev(Arena* arena, StrView dataRoot, StrView json,
                           ModelsDevSaveResult* out) {
  *out = {};
  Arena scratch = ArenaCreate((usize)4 << 30);
  Catalog builtins = {};
  Catalog_Init(&builtins, &scratch);
  JsonValue* root = Json_ParseCopy(&scratch, json);
  StrBuf text = StrBuf_Make(&scratch, 256 << 10);
  JsonWriter file;
  JsonWrite_Begin(&file, &text);
  bool hasOpenAI = false, hasAnthropic = false, hasGoogle = false;
  for (u32 i = 0; Json_IsObject(root) && i < root->MemberCount; i++) {
    StrView providerId = root->Members[i].Key;
    ProviderEntry* provider = FindModelsDevProvider(&builtins, providerId);
    JsonValue* models = Json_Get(root->Members[i].Value, "models");
    if (!provider || !Json_IsObject(models)) continue;
    u32 before = out->ModelCount;
    for (u32 m = 0; m < models->MemberCount; m++) {
      const JsonMember& member = models->Members[m];
      Model model = {};
      if (!ParseModelsDevModel(provider, member, &model)) continue;
      if (out->ModelCount == before) {
        if (!file.First) StrBuf_AppendChar(&text, ',');
        file.First = false;
        Json_WriteString(&text, providerId);
        StrBuf_AppendCStr(&text, ":{\"models\":{");
      } else {
        StrBuf_AppendChar(&text, ',');
      }
      out->ModelCount++;
      Json_WriteString(&text, member.Key);
      StrBuf_AppendChar(&text, ':');
      JsonWriter entry;
      JsonWrite_Begin(&entry, &text);
      for (const char* key : MODELS_DEV_FIELDS) {
        JsonValue* value = Json_Get(member.Value, key);
        if (!value) continue;
        JsonWrite_Key(&entry, key);
        Json_WriteValue(&text, value);
      }
      JsonWrite_End(&entry);
    }
    if (out->ModelCount == before) continue;
    StrBuf_AppendCStr(&text, "}}");
    out->ProviderCount++;
    hasOpenAI |= StrView_EqCStr(provider->Id, "openai");
    hasAnthropic |= StrView_EqCStr(provider->Id, "anthropic");
    hasGoogle |= StrView_EqCStr(provider->Id, "google");
  }
  JsonWrite_End(&file);
  StrBuf_AppendChar(&text, '\n');

  out->Path = CacheFilePath(arena, dataRoot, SVL("catalog.json"));
  if (!hasOpenAI || !hasAnthropic || !hasGoogle) {
    out->Error = SVL("the download is not a models.dev catalog");
  } else if (text.Length > MODELS_DEV_CACHE_MAX_BYTES) {
    out->Error = SVL("the catalog is larger than Clippi can load");
  } else {
    Fs_MkdirP(&scratch, Fs_Parent(out->Path));
    if (!ConfigFile_WriteAtomic(&scratch, out->Path, StrBuf_View(&text))) {
      StrBuf error = StrBuf_Make(arena, out->Path.Length + 24);
      StrBuf_AppendCStr(&error, "could not write ");
      StrBuf_Append(&error, out->Path);
      out->Error = StrBuf_View(&error);
    }
  }
  ArenaRelease(&scratch);
  return !out->Error.Length;
}

bool Catalog_LoadProviderCacheJson(Catalog* catalog, StrView providerId,
                                   StrView json) {
  if (!catalog || !providerId.Length || !json.Length) return false;
  ProviderEntry* provider = Catalog_FindProviderMut(catalog, providerId);
  if (!provider) return false;

  Arena scratch = ArenaCreate((usize)4 << 20);
  JsonValue* root = Json_ParseCopy(&scratch, json);
  JsonValue* models = Json_Get(root, "models");
  if (!Json_IsArray(models)) {
    ArenaRelease(&scratch);
    return false;
  }

  for (u32 i = 0; i < models->Count; i++) {
    Model parsed = {};
    if (ParseCacheModel(catalog->Mem, provider, models->Items[i], &parsed)) {
      UpsertModel(catalog, provider, parsed, !provider->Configured);
    }
  }

  ArenaRelease(&scratch);
  return true;
}

void Catalog_LoadCachedOverlays(Catalog* catalog, StrView dataRoot) {
  if (!catalog || !dataRoot.Length) return;
  Arena scratch = ArenaCreate((usize)16 << 20);
  StrView catalogPath = CacheFilePath(&scratch, dataRoot, SVL("catalog.json"));
  StrView catalogJson = {};
  if (File_ReadAll(&scratch, catalogPath, &catalogJson,
                   MODELS_DEV_CACHE_MAX_BYTES) == FileIoResult::Success)
    Catalog_LoadModelsDevJson(catalog, catalogJson);

  for (u32 i = 0; i < catalog->Providers.Count; i++) {
    StrView providerId = catalog->Providers.Data[i].Id;
    if (!HasSafeProviderId(providerId)) continue;
    usize mark = scratch.Used;
    StrView path = ProviderCacheFilePath(&scratch, dataRoot, providerId);
    StrView text = {};
    if (ConfigFile_ReadAll(&scratch, path, &text) ==
        ConfigFileReadResult::Success) {
      Catalog_LoadProviderCacheJson(catalog, providerId, text);
    }
    ArenaRestore(&scratch, mark);
  }
  ArenaRelease(&scratch);
}

bool Catalog_LoadSettingsProviders(Catalog* catalog, const JsonValue* providersObj,
                                   StrBuf* errorOut) {
  if (!providersObj) return true;
  if (!Json_IsObject(providersObj)) {
    if (errorOut) StrBuf_AppendCStr(errorOut, "\"providers\" must be an object");
    return false;
  }

  for (u32 i = 0; i < providersObj->MemberCount; i++) {
    const JsonMember& member = providersObj->Members[i];
    if (!HasSafeProviderId(member.Key) || !Json_IsObject(member.Value)) {
      if (errorOut) StrBuf_AppendCStr(errorOut, "invalid provider entry");
      return false;
    }
    JsonValue* obj = member.Value;
    ProviderEntry* provider = EnsureProvider(catalog, member.Key);
    provider->Configured = true;
    WireApi previousApi = provider->Api;
    StrView previousBaseUrl = provider->BaseUrl;

    StrView name = Json_GetStr(obj, "name");
    if (name.Length) provider->Name = Dup(catalog->Mem, name);

    StrView apiStr = Json_GetStr(obj, "api");
    if (apiStr.Length) {
      WireApi api = WireApi::None;
      if (!WireApi_Parse(apiStr, &api)) {
        if (errorOut) StrBuf_AppendCStr(errorOut, "unknown provider api");
        return false;
      }
      provider->Api = api;
    }

    StrView baseUrl = Json_GetStr(obj, "baseUrl");
    if (baseUrl.Length) {
      provider->BaseUrl = Dup(catalog->Mem, Wire_TrimTrailingSlash(baseUrl));
      if (Catalog_IsLoopbackUrl(provider->BaseUrl)) provider->Local = true;
    }

    // Models hold a copy of these, and a stale one would win over the provider's.
    for (u32 m = 0; m < provider->Models.Count; m++) {
      Model* model = &provider->Models.Data[m];
      if (model->Api == previousApi) model->Api = provider->Api;
      if (StrView_Eq(model->BaseUrl, previousBaseUrl))
        model->BaseUrl = provider->BaseUrl;
    }

    StrView defaultModel = Json_GetStr(obj, "defaultModel");
    if (defaultModel.Length)
      provider->DefaultModel = Dup(catalog->Mem, defaultModel);

    StrView authStr = Json_GetStr(obj, "auth");
    if (authStr.Length) {
      if (StrView_EqCStr(authStr, "none")) {
        provider->AuthKind = ProviderAuthKind::None;
      } else if (StrView_EqCStr(authStr, "api-key")) {
        provider->AuthKind = ProviderAuthKind::ApiKey;
      } else {
        if (errorOut) StrBuf_AppendCStr(errorOut, "unknown provider auth mode");
        return false;
      }
    }

    JsonValue* apiKey = Json_Get(obj, "apiKey");
    if (apiKey &&
        !ParseKeyRef(catalog->Mem, apiKey, &provider->ApiKeyRef, errorOut)) {
      return false;
    }

    JsonValue* envVal = Json_Get(obj, "env");
    if (envVal) {
      provider->EnvVarCount = 0;
      if (Json_IsString(envVal) && envVal->Str.Length) {
        provider->EnvVars[provider->EnvVarCount++] =
            Dup(catalog->Mem, envVal->Str);
      } else if (Json_IsArray(envVal)) {
        for (u32 e = 0;
             e < envVal->Count && provider->EnvVarCount < PROVIDER_MAX_ENV_VARS;
             e++) {
          if (!Json_IsString(envVal->Items[e]) ||
              !envVal->Items[e]->Str.Length) {
            if (errorOut) StrBuf_AppendCStr(errorOut, "invalid provider env");
            return false;
          }
          provider->EnvVars[provider->EnvVarCount++] =
              Dup(catalog->Mem, envVal->Items[e]->Str);
        }
      } else {
        if (errorOut) StrBuf_AppendCStr(errorOut, "invalid provider env");
        return false;
      }
    }

    JsonValue* headersVal = Json_Get(obj, "headers");
    if (headersVal) {
      if (!Json_IsObject(headersVal)) {
        if (errorOut) StrBuf_AppendCStr(errorOut, "provider headers must be an object");
        return false;
      }
      provider->Headers.Count = 0;
      for (u32 h = 0; h < headersVal->MemberCount; h++) {
        const JsonMember& hm = headersVal->Members[h];
        if (!hm.Key.Length || !Json_IsString(hm.Value)) {
          if (errorOut) StrBuf_AppendCStr(errorOut, "provider header value must be a string");
          return false;
        }
        ProviderHeader header = {Dup(catalog->Mem, hm.Key),
                                 Dup(catalog->Mem, hm.Value->Str)};
        Array_Push(&provider->Headers, header);
      }
    }

    JsonValue* modelsVal = Json_Get(obj, "models");
    if (modelsVal) {
      auto commitModel = [&](Model& parsed, bool explicitNoReasoning) {
        if (!explicitNoReasoning) Wire_InferModelCapabilities(&parsed);
        UpsertModel(catalog, provider, parsed, true);
        if (!provider->DefaultModel.Length)
          provider->DefaultModel = parsed.Id;
      };
      if (Json_IsArray(modelsVal)) {
        for (u32 m = 0; m < modelsVal->Count; m++) {
          Model parsed = {};
          bool explicitNoReasoning = false;
          if (Json_IsString(modelsVal->Items[m]) &&
              modelsVal->Items[m]->Str.Length) {
            parsed = MakeModel(catalog->Mem, provider->Id,
                               modelsVal->Items[m]->Str, {}, provider->Api,
                               provider->BaseUrl, 0, 0, false, 0,
                               ModelEffort::None);
          } else if (!ParseCacheModel(catalog->Mem, provider,
                                      modelsVal->Items[m], &parsed, {},
                                      &explicitNoReasoning)) {
            if (errorOut) StrBuf_AppendCStr(errorOut, "invalid model entry in provider");
            return false;
          }
          commitModel(parsed, explicitNoReasoning);
        }
      } else if (Json_IsObject(modelsVal)) {
        for (u32 m = 0; m < modelsVal->MemberCount; m++) {
          JsonValue* entry = modelsVal->Members[m].Value;
          if (!Json_IsObject(entry)) {
            if (errorOut) StrBuf_AppendCStr(errorOut, "invalid model object in provider");
            return false;
          }
          Model parsed = {};
          bool explicitNoReasoning = false;
          if (!ParseCacheModel(catalog->Mem, provider, entry, &parsed,
                               modelsVal->Members[m].Key,
                               &explicitNoReasoning)) {
            if (errorOut) StrBuf_AppendCStr(errorOut, "invalid model entry in provider");
            return false;
          }
          commitModel(parsed, explicitNoReasoning);
        }
      } else {
        if (errorOut) StrBuf_AppendCStr(errorOut, "provider models must be an array or object");
        return false;
      }
    }
  }
  return true;
}

const ProviderEntry* Catalog_FindProvider(const Catalog* catalog, StrView id) {
  if (!catalog || !id.Length) return nullptr;
  for (u32 i = 0; i < catalog->Providers.Count; i++) {
    if (StrView_Eq(catalog->Providers.Data[i].Id, id))
      return &catalog->Providers.Data[i];
  }
  return nullptr;
}

ProviderEntry* Catalog_FindProviderMut(Catalog* catalog, StrView id) {
  if (!catalog || !id.Length) return nullptr;
  for (u32 i = 0; i < catalog->Providers.Count; i++) {
    if (StrView_Eq(catalog->Providers.Data[i].Id, id))
      return &catalog->Providers.Data[i];
  }
  return nullptr;
}

const Model* Catalog_FindModelInProvider(const ProviderEntry* provider,
                                         StrView modelId) {
  if (!provider || !modelId.Length) return nullptr;
  for (u32 i = 0; i < provider->Models.Count; i++) {
    if (StrView_Eq(provider->Models.Data[i].Id, modelId))
      return &provider->Models.Data[i];
  }
  return nullptr;
}

void Catalog_ApplyLiveModels(Catalog* catalog, StrView providerId,
                             Model* models, u32 count) {
  if (!catalog || !models || !count) return;
  ProviderEntry* provider = Catalog_FindProviderMut(catalog, providerId);
  if (!provider) return;

  bool preferIncoming = !provider->Configured;
  if (!provider->Configured) {
    Array<Model> replaced = Array_Make<Model>(catalog->Mem, count);
    for (u32 i = 0; i < count; i++) {
      const Model* existing =
          Catalog_FindModelInProvider(provider, models[i].Id);
      Model merged =
          MergeModel(catalog->Mem, provider, existing, models[i], true);
      models[i] = merged;
      Array_Push(&replaced, merged);
    }
    provider->Models = replaced;
    return;
  }

  for (u32 i = 0; i < count; i++) {
    const Model* existing = Catalog_FindModelInProvider(provider, models[i].Id);
    Model merged = MergeModel(catalog->Mem, provider, existing, models[i],
                              preferIncoming);
    models[i] = merged;
    UpsertModel(catalog, provider, merged, preferIncoming);
  }
}

StrView Catalog_ResolveBaseUrl(Arena* arena, const ProviderEntry* provider,
                               const Model* model) {
  if (!provider) return {};
  StrView base = provider->BaseUrl;
  if (model && model->BaseUrl.Length &&
      !StrView_Eq(model->BaseUrl, provider->BaseUrl)) {
    base = model->BaseUrl;
  } else if (provider->BaseUrlEnvVar.Length) {
    char envBuf[128];
    if (provider->BaseUrlEnvVar.Length < sizeof(envBuf)) {
      memcpy(envBuf, provider->BaseUrlEnvVar.Data,
             provider->BaseUrlEnvVar.Length);
      envBuf[provider->BaseUrlEnvVar.Length] = '\0';
      const char* override = getenv(envBuf);
      if (override && *override) base = SV(override);
    }
  }
  base = Wire_TrimTrailingSlash(base);
  return arena ? StrView_Dup(arena, base) : base;
}

WireApi Catalog_ResolveWireApi(const ProviderEntry* provider,
                               const Model* model) {
  if (model && model->Api != WireApi::None) return model->Api;
  return provider ? provider->Api : WireApi::None;
}

bool Catalog_SplitModelRef(const Catalog* catalog, StrView ref,
                           StrView* outProvider, StrView* outModelId) {
  if (!catalog || !ref.Length) return false;
  u32 slash = ref.Length;
  for (u32 i = 0; i < ref.Length; i++) {
    if (ref.Data[i] == '/') {
      slash = i;
      break;
    }
  }
  if (slash > 0 && slash + 1 < ref.Length) {
    StrView prefix = {ref.Data, slash};
    StrView rest = {ref.Data + slash + 1, ref.Length - slash - 1};
    const ProviderEntry* named = Catalog_FindProvider(catalog, prefix);
    if (named) {
      // Some model ids repeat the provider id, such as openrouter/auto.
      if (!Catalog_FindModelInProvider(named, rest) &&
          Catalog_FindModelInProvider(named, ref))
        rest = ref;
      if (outProvider) *outProvider = prefix;
      if (outModelId) *outModelId = rest;
      return true;
    }
  }

  for (u32 pass = 0; pass < 2; pass++) {
    for (u32 i = 0; i < catalog->Providers.Count; i++) {
      const ProviderEntry* p = &catalog->Providers.Data[i];
      if ((pass == 0) != p->Configured) continue;
      const Model* known = Catalog_FindModelInProvider(p, ref);
      if (known && !known->Synced) {
        if (outProvider) *outProvider = p->Id;
        if (outModelId) *outModelId = ref;
        return true;
      }
    }
  }
  return false;
}

bool Catalog_ResolveModel(const Catalog* catalog, Arena* arena,
                          StrView explicitProvider, StrView modelRef,
                          const ProviderEntry** outProvider, Model* outModel) {
  if (!catalog || !arena || !outModel) return false;
  StrView providerId = explicitProvider;
  StrView modelId = modelRef;

  if (!providerId.Length && modelRef.Length) {
    Catalog_SplitModelRef(catalog, modelRef, &providerId, &modelId);
  }
  const ProviderEntry* provider = Catalog_FindProvider(catalog, providerId);
  if (!provider) return false;
  if (!modelId.Length) modelId = provider->DefaultModel;
  if (!modelId.Length && provider->Models.Count)
    modelId = provider->Models.Data[0].Id;
  if (!modelId.Length) return false;

  const Model* known = Catalog_FindModelInProvider(provider, modelId);
  Model result = {};
  if (known) {
    result = *known;
    result.Id = Dup(arena, known->Id);
    result.Name = Dup(arena, known->Name.Length ? known->Name : known->Id);
    result.Provider = Dup(arena, provider->Id);
    result.Api = Catalog_ResolveWireApi(provider, known);
    result.BaseUrl = Catalog_ResolveBaseUrl(arena, provider, known);
  } else {
    result.Id = Dup(arena, modelId);
    result.Name = result.Id;
    result.Provider = Dup(arena, provider->Id);
    result.Api = provider->Api;
    result.BaseUrl = Catalog_ResolveBaseUrl(arena, provider, nullptr);
    ApplyWireDefaults(&result);
    Wire_InferModelCapabilities(&result);
  }

  if (outProvider) *outProvider = provider;
  *outModel = result;
  return true;
}

StrView Catalog_ProviderLabel(Arena* arena, const ProviderEntry* provider) {
  if (!provider) return {};
  StrBuf label =
      StrBuf_Make(arena, provider->Name.Length + provider->Id.Length + 4);
  StrBuf_Append(&label, provider->Name);
  StrBuf_AppendCStr(&label, " (");
  StrBuf_Append(&label, provider->Id);
  StrBuf_AppendChar(&label, ')');
  return StrBuf_View(&label);
}

bool Catalog_IsLoopbackUrl(StrView url) {
  StrView rest = url;
  if (StrView_StartsWith(rest, SVL("http://"))) {
    rest.Data += 7;
    rest.Length -= 7;
  } else if (StrView_StartsWith(rest, SVL("https://"))) {
    rest.Data += 8;
    rest.Length -= 8;
  } else {
    return false;
  }
  if (StrView_StartsWith(rest, SVL("localhost"))) {
    return rest.Length == 9 || rest.Data[9] == ':' || rest.Data[9] == '/';
  }
  if (StrView_StartsWith(rest, SVL("127.0.0.1"))) {
    return rest.Length == 9 || rest.Data[9] == ':' || rest.Data[9] == '/';
  }
  if (StrView_StartsWith(rest, SVL("[::1]"))) {
    return rest.Length == 5 || rest.Data[5] == ':' || rest.Data[5] == '/';
  }
  return false;
}

bool Catalog_SaveProviderCache(StrView dataRoot, StrView providerId,
                               const Model* models, u32 count) {
  if (!dataRoot.Length || !HasSafeProviderId(providerId)) return false;
  if (count && !models) return false;

  Arena scratch = ArenaCreate((usize)4 << 20);
  StrView path = ProviderCacheFilePath(&scratch, dataRoot, providerId);
  StrBuf out = StrBuf_Make(&scratch, count * 192 + 64);
  StrBuf_AppendCStr(&out, "{\"models\":[");
  bool first = true;
  for (u32 i = 0; i < count; i++) {
    const Model* m = &models[i];
    if (!m->Id.Length || !Model_MetadataIsValid(m)) continue;
    if (!first) StrBuf_AppendChar(&out, ',');
    first = false;
    StrBuf_AppendCStr(&out, "{\"id\":");
    Json_WriteString(&out, m->Id);
    if (m->Name.Length && !StrView_Eq(m->Name, m->Id)) {
      StrBuf_AppendCStr(&out, ",\"name\":");
      Json_WriteString(&out, m->Name);
    }
    StrView api = WireApi_Name(m->Api);
    if (api.Length) {
      StrBuf_AppendCStr(&out, ",\"api\":");
      Json_WriteString(&out, api);
    }
    if (m->ContextWindow) {
      StrBuf_AppendCStr(&out, ",\"contextWindow\":");
      StrBuf_AppendU64(&out, m->ContextWindow);
    }
    if (m->MaxTokens) {
      StrBuf_AppendCStr(&out, ",\"maxTokens\":");
      StrBuf_AppendU64(&out, m->MaxTokens);
    }
    if (m->Reasoning) StrBuf_AppendCStr(&out, ",\"reasoning\":true");
    if (m->AdaptiveThinking)
      StrBuf_AppendCStr(&out, ",\"adaptiveThinking\":true");
    if (m->Vision == ModelVision::Supported)
      StrBuf_AppendCStr(&out, ",\"vision\":true");
    else if (m->Vision == ModelVision::Unsupported)
      StrBuf_AppendCStr(&out, ",\"vision\":false");
    if (m->EffortMask) {
      StrBuf_AppendCStr(&out, ",\"efforts\":[");
      bool firstEffort = true;
      for (u8 e = (u8)ModelEffort::Low; e <= (u8)ModelEffort::Ultra; e++) {
        if (!Model_SupportsEffort(m, (ModelEffort)e)) continue;
        if (!firstEffort) StrBuf_AppendChar(&out, ',');
        firstEffort = false;
        Json_WriteString(&out, ModelEffort_Name((ModelEffort)e));
      }
      StrBuf_AppendChar(&out, ']');
    }
    if (m->DefaultEffort != ModelEffort::None) {
      StrBuf_AppendCStr(&out, ",\"defaultEffort\":");
      Json_WriteString(&out, ModelEffort_Name(m->DefaultEffort));
    }
    if (m->ContextWindowOptionCount) {
      StrBuf_AppendCStr(&out, ",\"contextWindowOptions\":[");
      for (u32 o = 0; o < m->ContextWindowOptionCount; o++) {
        if (o) StrBuf_AppendChar(&out, ',');
        StrBuf_AppendU64(&out, m->ContextWindowOptions[o]);
      }
      StrBuf_AppendChar(&out, ']');
    }
    StrBuf_AppendChar(&out, '}');
  }
  StrBuf_AppendCStr(&out, "]}\n");
  Fs_MkdirP(&scratch, Fs_Parent(path));
  bool ok = ConfigFile_WriteAtomic(&scratch, path, StrBuf_View(&out));
  ArenaRelease(&scratch);
  return ok;
}
