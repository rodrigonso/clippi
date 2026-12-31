#include "llm/wire/wire.h"

#include <limits.h>
#include <string.h>

#include "json/json.h"

namespace {

u32 Fnv1a32(StrView s) {
  u32 hash = 2166136261u;
  for (u32 i = 0; i < s.Length; i++) {
    hash ^= (u8)s.Data[i];
    hash *= 16777619u;
  }
  return hash;
}

void AppendHex8(StrBuf* out, u32 v) {
  static const char hex[] = "0123456789abcdef";
  for (i32 i = 7; i >= 0; i--) {
    StrBuf_AppendChar(out, hex[(v >> ((u32)i * 4u)) & 0xFu]);
  }
}

bool IsSafeToolIdChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool EndsWithVersionSegment(StrView url) {
  if (StrView_EndsWith(url, SVL("/v1")) || StrView_EndsWith(url, SVL("/v2")) ||
      StrView_EndsWith(url, SVL("/v1beta")) ||
      StrView_EndsWith(url, SVL("/v1alpha")) ||
      StrView_EndsWith(url, SVL("/openai")) ||
      StrView_EndsWith(url, SVL("/v4")))
    return true;
  return false;
}

}

const WireAdapter* Wire_GetAdapter(WireApi api) {
  switch (api) {
    case WireApi::OpenAIResponses: return Wire_ResponsesAdapter();
    case WireApi::OpenAICompletions: return Wire_CompletionsAdapter();
    case WireApi::AnthropicMessages: return Wire_AnthropicAdapter();
    case WireApi::GoogleGemini: return Wire_GeminiAdapter();
    case WireApi::None: return nullptr;
  }
  return nullptr;
}

StrView Wire_SanitizeToolId(Arena* arena, StrView id, u32 maxLen) {
  if (!id.Length) return SVL("call_0");
  bool clean = id.Length <= maxLen || maxLen == 0;
  if (clean) {
    for (u32 i = 0; i < id.Length; i++) {
      if (!IsSafeToolIdChar(id.Data[i])) {
        clean = false;
        break;
      }
    }
  }
  if (clean) return StrView_Dup(arena, id);

  StrBuf buf = StrBuf_Make(arena, id.Length + 16);
  for (u32 i = 0; i < id.Length; i++) {
    char c = id.Data[i];
    StrBuf_AppendChar(&buf, IsSafeToolIdChar(c) ? c : '_');
  }
  if (maxLen && buf.Length > maxLen) {
    if (maxLen > 9) {
      buf.Length = maxLen - 9;
      StrBuf_AppendChar(&buf, '_');
      AppendHex8(&buf, Fnv1a32(id));
    } else {
      buf.Length = maxLen;
    }
  }
  return StrBuf_View(&buf);
}

bool Wire_AssistantIsSendable(const Message* message) {
  if (!message || message->Stop == StopReason::Error ||
      message->Stop == StopReason::Aborted)
    return false;
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* content = &message->Content.Data[i];
    if (content->Kind == ContentKind::Text ||
        content->Kind == ContentKind::ToolCall)
      return true;
    if (content->Kind == ContentKind::Thinking &&
        (content->Signature.Length || content->Text.Length))
      return true;
  }
  return false;
}

bool Wire_SignaturesReplayable(const Message* message, const Model* model) {
  if (!message || !model) return false;
  if (!StrView_Eq(message->Provider, model->Provider) ||
      !StrView_Eq(message->Model, model->Id))
    return false;
  if (message->Wire != WireApi::None && model->Api != WireApi::None &&
      message->Wire != model->Api)
    return false;
  return true;
}

StrView Wire_NormalizeCacheKey(StrView key) {
  StrView trimmed = StrView_Trim(key);
  if (!trimmed.Length) return {};
  for (u32 i = 0; i < trimmed.Length; i++) {
    u8 c = (u8)trimmed.Data[i];
    if (c <= 0x20 || c >= 0x7F) return {};
  }
  if (trimmed.Length > 64) trimmed.Length = 64;
  return trimmed;
}

StrView Wire_TrimTrailingSlash(StrView url) {
  while (url.Length && url.Data[url.Length - 1] == '/') url.Length--;
  return url;
}

StrView Wire_VersionedUrl(Arena* arena, StrView baseUrl, const char* path) {
  StrView base = Wire_TrimTrailingSlash(baseUrl);
  StrView suffix = SV(path);
  StrBuf url = StrBuf_Make(arena, base.Length + suffix.Length + 8);
  StrBuf_Append(&url, base);
  StrBuf_AppendCStr(&url, EndsWithVersionSegment(base) ? "/" : "/v1/");
  StrBuf_Append(&url, suffix);
  return StrBuf_View(&url);
}

StrView Wire_CodexUrl(Arena* arena, StrView baseUrl, const char* path) {
  StrView base = Wire_TrimTrailingSlash(baseUrl);
  StrView suffix = SV(path);
  StrBuf url = StrBuf_Make(arena, base.Length + suffix.Length + 8);
  StrBuf_Append(&url, base);
  StrBuf_AppendCStr(&url, StrView_EndsWith(base, SVL("/codex")) ? "/" : "/codex/");
  StrBuf_Append(&url, suffix);
  return StrBuf_View(&url);
}

u32 Wire_EstimateRequestBytes(const LlmContext* context) {
  u64 bytes = 4096 + context->SystemPrompt.Length;
  for (u32 i = 0; i < context->ToolCount; i++) {
    const ToolDef* tool = &context->Tools[i];
    bytes += 128 + tool->Name.Length + tool->Description.Length +
             tool->ParamsJsonSchema.Length;
  }
  for (u32 i = 0; i < context->MessageCount; i++) {
    const Message* message = &context->Messages[i];
    bytes += 160 + message->ToolCallId.Length + message->ToolName.Length;
    for (u32 c = 0; c < message->Content.Count; c++) {
      const Content* content = &message->Content.Data[c];
      bytes += 160 + content->Text.Length + content->Signature.Length +
               content->ToolId.Length + content->ToolName.Length +
               content->ToolArgsJson.Length + content->ImageData.Length +
               content->ImageMimeType.Length;
    }
  }
  bytes += bytes / 8;
  return bytes < 0xFFFFFFF0u ? (u32)bytes : 0xFFFFFFF0u;
}

void WireStream_Init(WireStreamBase* base, Arena* arena, Message* message,
                     StreamSink sink) {
  *base = {};
  base->Mem = arena;
  base->EventMem = ArenaCreate((usize)64 << 20);
  base->Msg = message;
  base->Sink = sink;
  base->Stop = StopReason::Stop;
}

void WireStream_Emit(const WireStreamBase* base, StreamEventKind kind,
                     u32 contentIndex, StrView delta) {
  StreamEvent ev = {};
  ev.Kind = kind;
  ev.ContentIndex = contentIndex;
  ev.Delta = delta;
  StreamSink_Emit(base->Sink, ev);
}

void WireStream_SetError(WireStreamBase* base, StrView message,
                         const JsonValue* event) {
  base->SawError = true;
  base->Msg->ContextOverflow = Wire_IsContextOverflow(event);
  base->Stop = StopReason::Error;
  base->Error = StrView_Dup(
      base->Mem,
      message.Length ? message : SVL("the provider reported an error"));
}

JsonValue* WireStream_ParseEvent(WireStreamBase* base, StrView data) {
  if (!data.Length) return nullptr;
  Arena* evMem = base->EventMem.Base ? &base->EventMem : base->Mem;
  JsonValue* root = Json_ParseCopy(evMem, data);
  if (!Json_IsObject(root)) {
    if (base->EventMem.Base) ArenaReset(&base->EventMem);
    return nullptr;
  }
  return root;
}

void WireStream_ResetEvent(WireStreamBase* base) {
  if (base->EventMem.Base) ArenaReset(&base->EventMem);
}

WireParseResult WireStream_ToResult(WireStreamBase* base) {
  WireParseResult result = {};
  if (!base) return result;
  if (base->EventMem.Base) ArenaRelease(&base->EventMem);
  result.Stop = base->Stop;
  result.Use = base->Use;
  result.Error = base->Error;
  result.SawTerminal = base->SawTerminal;
  result.SawError = base->SawError;
  return result;
}

void WireTextBlock_Append(WireStreamBase* base, WireTextBlock* block,
                          bool isThinking, StrView text, StrView sig) {
  if (!block->Open) {
    block->Open = true;
    block->ContentIndex = base->Msg->Content.Count;
    block->Buf = StrBuf_Make(base->Mem, 256);
    block->Signature = {};
    Array_Push(&base->Msg->Content,
               isThinking ? Content_Thinking({}) : Content_Text({}));
    WireStream_Emit(
        base,
        isThinking ? StreamEventKind::ThinkingStart : StreamEventKind::TextStart,
        block->ContentIndex);
  }
  if (sig.Length) block->Signature = StrView_Dup(base->Mem, sig);
  if (text.Length) {
    StrBuf_Append(&block->Buf, text);
    WireStream_Emit(
        base,
        isThinking ? StreamEventKind::ThinkingDelta : StreamEventKind::TextDelta,
        block->ContentIndex, text);
  }
}

void WireTextBlock_Close(WireStreamBase* base, WireTextBlock* block,
                         bool isThinking) {
  if (!block->Open) return;
  block->Open = false;
  StrView dup = StrView_Dup(base->Mem, StrBuf_View(&block->Buf));
  Content c = isThinking ? Content_Thinking(dup) : Content_Text(dup);
  c.Signature = block->Signature;
  base->Msg->Content.Data[block->ContentIndex] = c;
  WireStream_Emit(
      base,
      isThinking ? StreamEventKind::ThinkingEnd : StreamEventKind::TextEnd,
      block->ContentIndex);
}

u32 Wire_EffectiveMaxTokens(const Model* model, const StreamOptions* options,
                            u32 fallback) {
  if (options && options->MaxTokens > 0) return (u32)options->MaxTokens;
  return model && model->MaxTokens ? model->MaxTokens : fallback;
}

StrView Wire_JoinMessageText(Arena* arena, const Message* message) {
  StrBuf text = StrBuf_Make(arena, 256);
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* c = &message->Content.Data[i];
    if (c->Kind != ContentKind::Text) continue;
    if (text.Length) StrBuf_AppendChar(&text, '\n');
    StrBuf_Append(&text, c->Text);
  }
  return StrBuf_View(&text);
}

StrView Wire_FormatDataUrl(Arena* arena, StrView mime, StrView data) {
  StrBuf url = StrBuf_Make(arena, mime.Length + data.Length + 16);
  StrBuf_AppendCStr(&url, "data:");
  StrBuf_Append(&url, mime);
  StrBuf_AppendCStr(&url, ";base64,");
  StrBuf_Append(&url, data);
  return StrBuf_View(&url);
}

void Wire_WriteCanonicalObject(StrBuf* out, StrView json, StrView fallback) {
  if (!json.Length) {
    StrBuf_Append(out, fallback);
    return;
  }
  u32 reserve =
      json.Length <= (UINT_MAX - 64) / 2 ? json.Length * 2 + 64 : json.Length;
  StrBuf_Ensure(out, reserve);
  usize mark = out->Backing->Used;
  JsonValue* value = Json_Parse(out->Backing, json);
  if (Json_IsObject(value))
    Json_WriteValue(out, value);
  else
    StrBuf_Append(out, fallback);
  ArenaRestore(out->Backing, mark);
}

void Wire_WriteCanonicalString(StrBuf* out, Arena* arena, StrView json,
                               StrView fallback) {
  StrBuf canonical = StrBuf_Make(arena, json.Length + 16);
  Wire_WriteCanonicalObject(&canonical, json, fallback);
  Json_WriteString(out, StrBuf_View(&canonical));
}

u32 Wire_JsonU32(JsonValue* obj, const char* name) {
  i64 v = Json_GetInt(obj, name, 0);
  return v > 0 && v <= 0xFFFFFFFFll ? (u32)v : 0;
}

bool Wire_JsonArrayHasString(JsonValue* values, const char* expected) {
  if (!Json_IsArray(values)) return false;
  for (u32 i = 0; i < values->Count; i++) {
    JsonValue* value = values->Items[i];
    if (Json_IsString(value) && StrView_EqCStr(value->Str, expected))
      return true;
  }
  return false;
}

StrView Wire_FormatBearer(Arena* arena, StrView token) {
  StrBuf buf = StrBuf_Make(arena, token.Length + 8);
  StrBuf_AppendCStr(&buf, "Bearer ");
  StrBuf_Append(&buf, token);
  return StrBuf_View(&buf);
}

JsonValue* Wire_OpenModelsArray(Arena* arena, StrView responseBody,
                                const char* arrayKey, ProviderModelList* out) {
  *out = {};
  out->Status = ProviderModelListStatus::Failed;
  JsonValue* root = Json_ParseCopy(arena, responseBody);
  if (!Json_IsObject(root) && !Json_IsArray(root)) {
    out->Error = SVL("the models response is not a JSON object or array");
    return nullptr;
  }
  JsonValue* values = Json_IsArray(root) ? root : Json_Get(root, arrayKey);
  if (!Json_IsArray(values)) {
    out->Error = SVL("the models response is missing its models array");
    return nullptr;
  }
  out->Models =
      values->Count ? ArenaPushArray(arena, Model, values->Count) : nullptr;
  return values;
}

Model Wire_MakeListedModel(Arena* arena, StrView id, StrView name,
                           StrView providerId, StrView baseUrl, WireApi api) {
  Model m = {};
  m.Id = StrView_Dup(arena, id);
  m.Name = StrView_Dup(arena, name.Length ? name : id);
  m.Provider = StrView_Dup(arena, providerId);
  m.BaseUrl = StrView_Dup(arena, Wire_TrimTrailingSlash(baseUrl));
  m.Api = api;
  return m;
}

namespace {

bool StartsWithInsensitiveAscii(StrView value, StrView prefix) {
  return value.Length >= prefix.Length &&
         StrView_EqInsensitiveAscii(StrView{value.Data, prefix.Length}, prefix);
}

StrView StripModelVendorPrefix(StrView id) {
  for (u32 i = id.Length; i > 0; i--) {
    if (id.Data[i - 1] == '/') return StrView{id.Data + i, id.Length - i};
  }
  return id;
}

bool ParseUintAt(StrView s, u32 pos, u32* outVal, u32* outEnd = nullptr) {
  if (pos >= s.Length || s.Data[pos] < '0' || s.Data[pos] > '9') return false;
  u32 val = 0;
  u32 i = pos;
  while (i < s.Length && s.Data[i] >= '0' && s.Data[i] <= '9') {
    if (val < 1000000u) val = val * 10u + (u32)(s.Data[i] - '0');
    i++;
  }
  *outVal = val;
  if (outEnd) *outEnd = i;
  return true;
}

bool ParseVersionPair(StrView s, u32 pos, u32* major, u32* minor) {
  u32 end = 0;
  if (!ParseUintAt(s, pos, major, &end)) return false;
  *minor = 0;
  if (end + 1 < s.Length && (s.Data[end] == '.' || s.Data[end] == '-')) {
    u32 m = 0;
    if (ParseUintAt(s, end + 1, &m) && m < 100u) *minor = m;
  }
  return true;
}

bool ParseClaudeVersion(StrView base, u32* major, u32* minor) {
  if (!StartsWithInsensitiveAscii(base, SVL("claude-"))) return false;
  for (u32 i = 7; i < base.Length; i++) {
    if (i > 7 && base.Data[i - 1] != '-') continue;
    if (ParseVersionPair(base, i, major, minor)) return true;
  }
  return false;
}

bool IsAdaptiveClaudeVersion(u32 major, u32 minor) {
  return major > 4 || (major == 4 && minor >= 6);
}

bool IsOSeriesModel(StrView base) {
  if (base.Length < 2) return false;
  if ((base.Data[0] != 'o' && base.Data[0] != 'O') ||
      (base.Data[1] != '1' && base.Data[1] != '3' && base.Data[1] != '4'))
    return false;
  if (base.Length == 2) return true;
  char next = base.Data[2];
  return next == '-' || next == '.' || next == ':';
}

bool IsNonTextModelType(StrView type) {
  static const char* const kTypes[] = {"image",  "embedding",  "moderation",
                                       "rerank", "audio",      "transcribe",
                                       "video"};
  for (const char* t : kTypes) {
    if (StrView_EqCStr(type, t)) return true;
  }
  return false;
}

bool ProviderDisablesEffort(StrView providerId) {
  return StrView_EqInsensitiveAscii(providerId, SVL("deepseek")) ||
         StrView_EqInsensitiveAscii(providerId, SVL("mistral"));
}

}

ModelEffort Wire_DefaultEffortForMask(u8 effortMask) {
  if (!effortMask) return ModelEffort::None;
  if (effortMask & ModelEffort_Bit(ModelEffort::Medium))
    return ModelEffort::Medium;
  if (effortMask & ModelEffort_Bit(ModelEffort::High))
    return ModelEffort::High;
  for (u8 i = (u8)ModelEffort::Low; i <= (u8)ModelEffort::Ultra; i++) {
    if (effortMask & ModelEffort_Bit((ModelEffort)i)) return (ModelEffort)i;
  }
  return ModelEffort::None;
}

bool Wire_AnthropicSupportsAdaptiveThinking(StrView modelId) {
  u32 major = 0, minor = 0;
  return ParseClaudeVersion(StripModelVendorPrefix(modelId), &major, &minor) &&
         IsAdaptiveClaudeVersion(major, minor);
}

void Wire_InferModelCapabilities(Model* model) {
  if (!model || !model->Id.Length) return;
  StrView base = StripModelVendorPrefix(model->Id);
  u32 major = 0, minor = 0;
  bool isClaude = ParseClaudeVersion(base, &major, &minor);
  if (isClaude && IsAdaptiveClaudeVersion(major, minor))
    model->AdaptiveThinking = true;

  if (!model->EffortMask && !ProviderDisablesEffort(model->Provider)) {
    if (isClaude) {
      if (major > 4 || (major == 4 && minor >= 7))
        model->EffortMask = MODEL_EFFORT_THROUGH_MAX_MASK;
      else if (major == 4 && minor == 6)
        model->EffortMask =
            MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::Max);
      else if (major == 4 || (major == 3 && minor >= 7))
        model->EffortMask = MODEL_EFFORT_STANDARD_MASK;
    } else if (StartsWithInsensitiveAscii(base, SVL("gpt-")) &&
               ParseVersionPair(base, 4, &major, &minor) && major >= 5 &&
               !StrView_ContainsInsensitiveAscii(base, SVL("-chat"))) {
      bool hasXHigh =
          (major >= 6 || minor >= 2 ||
           StrView_ContainsInsensitiveAscii(base, SVL("codex"))) &&
          !StrView_ContainsInsensitiveAscii(base, SVL("mini")) &&
          !StrView_ContainsInsensitiveAscii(base, SVL("nano"));
      model->EffortMask =
          hasXHigh ? (MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::XHigh))
                   : MODEL_EFFORT_STANDARD_MASK;
    } else if (IsOSeriesModel(base) ||
               (StartsWithInsensitiveAscii(base, SVL("gemini-")) &&
                ParseVersionPair(base, 7, &major, &minor) &&
                (major > 2 || (major == 2 && minor >= 5))) ||
               (StartsWithInsensitiveAscii(base, SVL("grok-")) &&
                ((ParseVersionPair(base, 5, &major, &minor) && major >= 4) ||
                 StartsWithInsensitiveAscii(base, SVL("grok-3-mini")) ||
                 StartsWithInsensitiveAscii(base, SVL("grok-code-fast")))) ||
               model->Reasoning) {
      model->EffortMask = MODEL_EFFORT_STANDARD_MASK;
    }
  }

  if (model->EffortMask) {
    model->Reasoning = true;
    if (model->DefaultEffort == ModelEffort::None)
      model->DefaultEffort = Wire_DefaultEffortForMask(model->EffortMask);
  }
}

bool Wire_ParseOpenAIModels(Arena* arena, WireApi api, StrView providerId,
                            StrView baseUrl, StrView responseBody,
                            bool openRouterFilter, ProviderModelList* out) {
  JsonValue* values = Wire_OpenModelsArray(arena, responseBody, "data", out);
  if (!values) return false;
  for (u32 i = 0; i < values->Count; i++) {
    JsonValue* v = values->Items[i];
    if (!Json_IsObject(v)) continue;
    StrView id = Json_GetStr(v, "id");
    if (!id.Length) continue;
    JsonValue* params = Json_Get(v, "supported_parameters");
    JsonValue* arch = Json_Get(v, "architecture");
    JsonValue* inMod = Json_IsObject(arch) ? Json_Get(arch, "input_modalities")
                                           : nullptr;
    if (openRouterFilter) {
      if (!Wire_JsonArrayHasString(params, "tools")) continue;
      JsonValue* outMod =
          Json_IsObject(arch) ? Json_Get(arch, "output_modalities") : nullptr;
      if ((Json_IsArray(inMod) && !Wire_JsonArrayHasString(inMod, "text")) ||
          (Json_IsArray(outMod) && !Wire_JsonArrayHasString(outMod, "text")))
        continue;
    }
    JsonValue* metadata = Json_Get(v, "metadata");
    JsonValue* tags = Json_Get(metadata, "tags");
    if (IsNonTextModelType(Json_GetStr(v, "type")) ||
        (Json_IsArray(tags) && !Wire_JsonArrayHasString(tags, "chat")))
      continue;
    StrView name = Json_GetStr(v, "name");
    if (!name.Length) name = Json_GetStr(v, "display_name");
    Model m = Wire_MakeListedModel(arena, id, name, providerId, baseUrl, api);
    u32 ctx = Wire_JsonU32(v, "context_length");
    if (!ctx) ctx = Wire_JsonU32(v, "context_window");
    if (!ctx) ctx = Wire_JsonU32(metadata, "context_length");
    if (ctx) m.ContextWindow = ctx;
    if (Json_IsArray(inMod)) {
      m.Vision = Wire_JsonArrayHasString(inMod, "image")
                     ? ModelVision::Supported
                     : ModelVision::Unsupported;
    } else if (Json_IsArray(tags)) {
      m.Vision = Wire_JsonArrayHasString(tags, "vision")
                     ? ModelVision::Supported
                     : ModelVision::Unsupported;
      m.Reasoning = Wire_JsonArrayHasString(tags, "reasoning_effort");
    }
    if (Json_IsArray(params)) {
      if (Wire_JsonArrayHasString(params, "reasoning")) {
        m.Reasoning = true;
        JsonValue* reasoning = Json_Get(v, "reasoning");
        JsonValue* efforts = Json_Get(reasoning, "supported_efforts");
        if (Json_IsArray(efforts)) {
          for (u32 e = 0; e < efforts->Count; e++) {
            ModelEffort eff = ModelEffort::None;
            if (Json_IsString(efforts->Items[e]) &&
                ModelEffort_Parse(efforts->Items[e]->Str, &eff))
              m.EffortMask |= ModelEffort_Bit(eff);
          }
        }
        ModelEffort def = ModelEffort::None;
        if (ModelEffort_Parse(Json_GetStr(reasoning, "default_effort"), &def) &&
            Model_SupportsEffort(&m, def))
          m.DefaultEffort = def;
        Wire_InferModelCapabilities(&m);
      }
    } else {
      Wire_InferModelCapabilities(&m);
      if (Wire_JsonArrayHasString(tags, "reasoning")) m.Reasoning = true;
    }
    out->Models[out->Count++] = m;
  }
  out->Status = ProviderModelListStatus::Success;
  return true;
}

bool Wire_IsContextOverflow(const JsonValue* root) {
  if (!Json_IsObject(root)) return false;
  if (const JsonValue* response = Json_Get(root, "response"); Json_IsObject(response))
    root = response;
  const JsonValue* error = Json_Get(root, "error");
  StrView bare = Json_IsString(error) ? error->Str : StrView{};
  if (!Json_IsObject(error)) error = root;
  if (Json_GetInt(error, "code", 0) == 429) return false;
  const JsonValue* metadata = Json_Get(error, "metadata");

  const StrView codes[] = {
      Json_GetStr(error, "code"), Json_GetStr(error, "type"),
      Json_GetStr(error, "error_type"), Json_GetStr(root, "error_type"),
      Json_GetStr(metadata, "error_type"), Json_GetStr(metadata, "provider_code")};
  for (StrView code : codes)
    if (StrView_EqCStr(code, "context_length_exceeded") ||
        StrView_EqCStr(code, "exceed_context_size_error"))
      return true;

  static const char* const kPhrases[] = {
      "prompt is too long",
      "exceed context limit",
      "exceeds the context window",
      "maximum context length is",
      "maximum prompt length is",
      "exceeds the maximum number of tokens allowed",
      "exceeds the available context size",
      "larger than the max context size",
      "greater than the context length",
      "loaded with context length of only",
      "input length exceeds the context length",
      "exceeds maximum context length",
      "exceeded max context length",
      "too large for model with",
      "longer than the model's context length"};
  const StrView messages[] = {bare, Json_GetStr(error, "message"),
                              Json_GetStr(root, "message"), Json_GetStr(root, "detail"),
                              Json_GetStr(metadata, "raw")};
  for (StrView message : messages) {
    // vLLM quotes the context length when only the requested output is too big.
    if (StrView_Contains(message, "max_tokens") && StrView_Contains(message, "too large"))
      continue;
    for (const char* phrase : kPhrases)
      if (StrView_ContainsInsensitiveAscii(message, SV(phrase))) return true;
  }
  return false;
}

StrView Wire_ExtractHttpError(Arena* arena, i32 status, StrView body,
                              bool* outContextOverflow) {
  StrBuf out = StrBuf_Make(arena, 256);
  StrBuf_AppendCStr(&out, "HTTP ");
  StrBuf_AppendI64(&out, status);

  StrView message = {};
  StrView trimmed = StrView_Trim(body);
  if (trimmed.Length) {
    JsonValue* root = Json_ParseCopy(arena, trimmed);
    if (Json_IsArray(root) && root->Count && Json_IsObject(root->Items[0])) {
      root = root->Items[0];
    }
    if (Json_IsObject(root)) {
      if (outContextOverflow)
        *outContextOverflow = status != 429 && Wire_IsContextOverflow(root);
      JsonValue* err = Json_Get(root, "error");
      if (Json_IsObject(err)) {
        message = Json_GetStr(err, "message");
        if (!message.Length) message = Json_GetStr(err, "type");
      } else if (Json_IsString(err)) {
        message = err->Str;
      }
      if (!message.Length) message = Json_GetStr(root, "message");
      if (!message.Length) message = Json_GetStr(root, "detail");
    }
    if (!message.Length) {
      message = trimmed;
      if (message.Length > 300) message.Length = 300;
    }
  }
  if (message.Length) {
    StrBuf_AppendCStr(&out, ": ");
    StrBuf_Append(&out, message);
  }
  return StrBuf_View(&out);
}
