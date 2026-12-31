#pragma once
#include "base/arena.h"
#include "base/str.h"
#include "llm/types.h"

static constexpr const char* WIRE_CODEX_CLIENT_VERSION = "0.177.3";

struct WireHeader {
  StrView Name;
  StrView Value;
};

struct WireRequest {
  StrView Method;
  StrView Url;
  WireHeader* Headers;
  u32 HeaderCount;
  StrView Body;
  StrView Error;
};

struct WireModelsRequest {
  StrView Url;
  WireHeader* Headers;
  u32 HeaderCount;
  bool Supported;
  StrView Error;
};

struct WireParseResult {
  StopReason Stop;
  Usage Use;
  StrView Error;
  bool SawTerminal;
  bool SawError;
};

struct WireStreamParser {
  void* State;
  void (*FeedEvent)(void* state, StrView eventName, StrView data);
  WireParseResult (*Finish)(void* state);
};

struct WireAdapter {
  WireApi Api;
  WireRequest (*BuildRequest)(Arena* arena, const Model* model,
                              const LlmContext* context,
                              const StreamOptions* options,
                              StrView baseUrl, const ProviderAuth* auth);
  WireStreamParser (*BeginStream)(Arena* arena, const Model* model,
                                  Message* message, StreamSink sink);
  WireModelsRequest (*BuildModelsRequest)(Arena* arena, StrView providerId,
                                          StrView baseUrl,
                                          const ProviderAuth* auth,
                                          StrView clientVersion);
  bool (*ParseModels)(Arena* arena, StrView providerId, StrView baseUrl,
                      StrView responseBody, ProviderModelList* out);
};

const WireAdapter* Wire_GetAdapter(WireApi api);
const WireAdapter* Wire_ResponsesAdapter();
const WireAdapter* Wire_CompletionsAdapter();
const WireAdapter* Wire_AnthropicAdapter();
const WireAdapter* Wire_GeminiAdapter();

struct JsonValue;

struct WireStreamBase {
  Arena* Mem;
  Arena EventMem;
  Message* Msg;
  StreamSink Sink;
  Usage Use;
  StopReason Stop;
  StrView Error;
  bool SawTool;
  bool SawTerminal;
  bool SawError;
  bool Finished;
};

struct WireTextBlock {
  bool Open;
  u32 ContentIndex;
  StrBuf Buf;
  StrView Signature;
};

void WireStream_Init(WireStreamBase* base, Arena* arena, Message* message,
                     StreamSink sink);
void WireStream_Emit(const WireStreamBase* base, StreamEventKind kind,
                     u32 contentIndex, StrView delta = {});
void WireStream_SetError(WireStreamBase* base, StrView message,
                         const JsonValue* event = nullptr);
JsonValue* WireStream_ParseEvent(WireStreamBase* base, StrView data);
void WireStream_ResetEvent(WireStreamBase* base);
WireParseResult WireStream_ToResult(WireStreamBase* base);

void WireTextBlock_Append(WireStreamBase* base, WireTextBlock* block,
                          bool isThinking, StrView text, StrView sig = {});
void WireTextBlock_Close(WireStreamBase* base, WireTextBlock* block,
                         bool isThinking);

StrView Wire_SanitizeToolId(Arena* arena, StrView id, u32 maxLen);
bool Wire_AssistantIsSendable(const Message* message);
bool Wire_SignaturesReplayable(const Message* message, const Model* model);
StrView Wire_NormalizeCacheKey(StrView key);
StrView Wire_TrimTrailingSlash(StrView url);
StrView Wire_VersionedUrl(Arena* arena, StrView baseUrl, const char* path);
StrView Wire_CodexUrl(Arena* arena, StrView baseUrl, const char* path);
u32 Wire_EstimateRequestBytes(const LlmContext* context);
u32 Wire_EffectiveMaxTokens(const Model* model, const StreamOptions* options,
                            u32 fallback);
StrView Wire_JoinMessageText(Arena* arena, const Message* message);
StrView Wire_FormatDataUrl(Arena* arena, StrView mime, StrView data);
void Wire_WriteCanonicalObject(StrBuf* out, StrView json, StrView fallback);
void Wire_WriteCanonicalString(StrBuf* out, Arena* arena, StrView json,
                               StrView fallback);
u32 Wire_JsonU32(JsonValue* obj, const char* name);
bool Wire_JsonArrayHasString(JsonValue* values, const char* expected);
bool Wire_IsContextOverflow(const JsonValue* root);
StrView Wire_ExtractHttpError(Arena* arena, i32 status, StrView body,
                              bool* outContextOverflow = nullptr);
StrView Wire_FormatBearer(Arena* arena, StrView token);
JsonValue* Wire_OpenModelsArray(Arena* arena, StrView responseBody,
                                const char* arrayKey, ProviderModelList* out);
Model Wire_MakeListedModel(Arena* arena, StrView id, StrView name,
                           StrView providerId, StrView baseUrl, WireApi api);
ModelEffort Wire_DefaultEffortForMask(u8 effortMask);
bool Wire_AnthropicSupportsAdaptiveThinking(StrView modelId);
void Wire_InferModelCapabilities(Model* model);
bool Wire_ParseOpenAIModels(Arena* arena, WireApi api, StrView providerId,
                            StrView baseUrl, StrView responseBody,
                            bool openRouterFilter, ProviderModelList* out);
