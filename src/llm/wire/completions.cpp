#include "llm/wire/wire.h"

#include <string.h>

#include "json/json.h"

namespace {

bool Eq(StrView value, const char* expected) {
  return StrView_EqCStr(value, expected);
}

struct CompletionsCompat {
  bool UseMaxCompletionTokens;
  bool UseDeveloperRole;
  bool OpenRouter;
  bool ReplayReasoningContent;
  bool SupportsReasoningEffort;
  bool SupportsStreamUsage;
  u32 MaxToolIdLen;
};

CompletionsCompat DetectCompat(StrView providerId, StrView baseUrl,
                               bool modelReasoning) {
  CompletionsCompat c = {};
  c.SupportsStreamUsage = true;
  c.MaxToolIdLen = 64;

  bool isOpenAI =
      Eq(providerId, "openai") ||
      StrView_ContainsInsensitiveAscii(baseUrl, SVL("api.openai.com"));
  bool isOpenRouter =
      Eq(providerId, "openrouter") ||
      StrView_ContainsInsensitiveAscii(baseUrl, SVL("openrouter.ai"));
  bool isDeepSeek =
      Eq(providerId, "deepseek") ||
      StrView_ContainsInsensitiveAscii(baseUrl, SVL("api.deepseek.com"));
  bool isXai = Eq(providerId, "xai") ||
               StrView_ContainsInsensitiveAscii(baseUrl, SVL("api.x.ai"));
  bool isGroq = Eq(providerId, "groq") ||
                StrView_ContainsInsensitiveAscii(baseUrl, SVL("api.groq.com"));
  bool isMistral =
      Eq(providerId, "mistral") ||
      StrView_ContainsInsensitiveAscii(baseUrl, SVL("api.mistral.ai"));

  c.OpenRouter = isOpenRouter;
  c.ReplayReasoningContent =
      !isOpenAI && !isOpenRouter && !isXai && !isGroq && !isMistral;
  c.UseMaxCompletionTokens = isOpenAI || isXai || isGroq;
  c.UseDeveloperRole = isOpenAI && modelReasoning;
  c.SupportsReasoningEffort = !isDeepSeek && !isMistral;
  if (isOpenAI) c.MaxToolIdLen = 40;
  if (isMistral) {
    c.SupportsStreamUsage = false;
    c.MaxToolIdLen = 9;
  }
  return c;
}

StrView SanitizeCompletionsToolId(Arena* arena, StrView id, u32 maxLen) {
  if (maxLen != 9) return Wire_SanitizeToolId(arena, id, maxLen);
  StrView s = Wire_SanitizeToolId(arena, id, 64);
  StrBuf out = StrBuf_Make(arena, 12);
  for (u32 i = 0; i < s.Length && out.Length < 9; i++) {
    char ch = s.Data[i];
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9'))
      StrBuf_AppendChar(&out, ch);
  }
  while (out.Length < 9) StrBuf_AppendChar(&out, '0');
  return StrBuf_View(&out);
}

void WriteUserMessage(StrBuf* out, Arena* arena, const Message* message) {
  bool hasImage = false;
  for (u32 i = 0; i < message->Content.Count; i++) {
    if (message->Content.Data[i].Kind == ContentKind::Image) {
      hasImage = true;
      break;
    }
  }
  StrBuf_AppendCStr(out, "{\"role\":\"user\",\"content\":");
  if (!hasImage) {
    Json_WriteString(out, Wire_JoinMessageText(arena, message));
    StrBuf_AppendChar(out, '}');
    return;
  }

  StrBuf_AppendChar(out, '[');
  bool first = true;
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* c = &message->Content.Data[i];
    if (c->Kind != ContentKind::Text && c->Kind != ContentKind::Image) continue;
    if (!first) StrBuf_AppendChar(out, ',');
    first = false;
    if (c->Kind == ContentKind::Text) {
      StrBuf_AppendCStr(out, "{\"type\":\"text\",\"text\":");
      Json_WriteString(out, c->Text);
      StrBuf_AppendChar(out, '}');
    } else {
      StrBuf_AppendCStr(out, "{\"type\":\"image_url\",\"image_url\":{\"url\":");
      Json_WriteString(
          out, Wire_FormatDataUrl(arena, c->ImageMimeType, c->ImageData));
      StrBuf_AppendCStr(out, "}}");
    }
  }
  StrBuf_AppendCStr(out, "]}");
}

void WriteAssistantMessage(StrBuf* out, Arena* arena, const Model* model,
                           const Message* message,
                           const CompletionsCompat* compat) {
  bool replayable = Wire_SignaturesReplayable(message, model);
  StrBuf text = StrBuf_Make(arena, 256);
  StrBuf thinking = StrBuf_Make(arena, 128);
  StrView thinkingKey = SVL("reasoning_content");
  bool hasToolCalls = false;

  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* c = &message->Content.Data[i];
    if (c->Kind == ContentKind::Text) {
      if (text.Length) StrBuf_AppendChar(&text, '\n');
      StrBuf_Append(&text, c->Text);
    } else if (c->Kind == ContentKind::Thinking && replayable &&
               compat->ReplayReasoningContent && c->Text.Length) {
      if (thinking.Length) StrBuf_AppendChar(&thinking, '\n');
      StrBuf_Append(&thinking, c->Text);
      if (Eq(c->Signature, "reasoning")) thinkingKey = c->Signature;
    } else if (c->Kind == ContentKind::ToolCall) {
      hasToolCalls = true;
    }
  }

  StrBuf_AppendCStr(out, "{\"role\":\"assistant\",\"content\":");
  if (text.Length)
    Json_WriteString(out, StrBuf_View(&text));
  else
    StrBuf_AppendCStr(out, hasToolCalls ? "null" : "\"\"");

  if (thinking.Length) {
    StrBuf_AppendChar(out, ',');
    Json_WriteString(out, thinkingKey);
    StrBuf_AppendChar(out, ':');
    Json_WriteString(out, StrBuf_View(&thinking));
  }

  if (hasToolCalls) {
    StrBuf_AppendCStr(out, ",\"tool_calls\":[");
    bool first = true;
    for (u32 i = 0; i < message->Content.Count; i++) {
      const Content* c = &message->Content.Data[i];
      if (c->Kind != ContentKind::ToolCall) continue;
      if (!first) StrBuf_AppendChar(out, ',');
      first = false;
      StrBuf_AppendCStr(out, "{\"id\":");
      Json_WriteString(out, SanitizeCompletionsToolId(arena, c->ToolId,
                                                      compat->MaxToolIdLen));
      StrBuf_AppendCStr(out, ",\"type\":\"function\",\"function\":{\"name\":");
      Json_WriteString(out, c->ToolName);
      StrBuf_AppendCStr(out, ",\"arguments\":");
      Wire_WriteCanonicalString(out, arena, c->ToolArgsJson, SVL("{}"));
      StrBuf_AppendCStr(out, "}}");
    }
    StrBuf_AppendChar(out, ']');
  }
  StrBuf_AppendChar(out, '}');
}

struct CompletionsToolSlot {
  i64 Index;
  u32 ContentIndex;
  StrView Id;
  StrView Name;
  StrBuf Args;
  bool Finished;
};

struct CompletionsParser {
  WireStreamBase Base;
  WireTextBlock Text;
  WireTextBlock Thinking;
  Array<CompletionsToolSlot> Tools;
};

CompletionsToolSlot* FindOrCreateTool(CompletionsParser* state, i64 index,
                                      StrView id, StrView name) {
  for (u32 i = 0; i < state->Tools.Count; i++) {
    if (state->Tools.Data[i].Index == index) return &state->Tools.Data[i];
  }
  WireStreamBase* b = &state->Base;
  WireTextBlock_Close(b, &state->Thinking, true);
  WireTextBlock_Close(b, &state->Text, false);
  CompletionsToolSlot slot = {};
  slot.Index = index;
  slot.ContentIndex = b->Msg->Content.Count;
  slot.Id = id.Length ? StrView_Dup(b->Mem, id) : SVL("call_0");
  slot.Name = StrView_Dup(b->Mem, name);
  slot.Args = StrBuf_Make(b->Mem, 128);
  Array_Push(&b->Msg->Content, Content_ToolCall(slot.Id, slot.Name, {}));
  WireStream_Emit(b, StreamEventKind::ToolCallStart, slot.ContentIndex);
  return Array_Push(&state->Tools, slot);
}

void ReadUsage(WireStreamBase* b, JsonValue* usage) {
  if (!Json_IsObject(usage)) return;
  u32 prompt = Wire_JsonU32(usage, "prompt_tokens");
  u32 completion = Wire_JsonU32(usage, "completion_tokens");
  u32 cached =
      Wire_JsonU32(Json_Get(usage, "prompt_tokens_details"), "cached_tokens");
  if (!cached) cached = Wire_JsonU32(usage, "prompt_cache_hit_tokens");
  if (!cached) cached = Wire_JsonU32(usage, "cached_tokens");
  b->Use.CacheRead = cached;
  b->Use.Input = prompt >= cached ? prompt - cached : prompt;
  b->Use.Output = completion;
  b->Use.Reasoning = Wire_JsonU32(Json_Get(usage, "completion_tokens_details"),
                                  "reasoning_tokens");
  b->Use.TotalTokens = Wire_JsonU32(usage, "total_tokens");
  if (!b->Use.TotalTokens) b->Use.TotalTokens = prompt + completion;
}

void Completions_FeedEvent(void* rawState, StrView, StrView data) {
  CompletionsParser* state = (CompletionsParser*)rawState;
  WireStreamBase* b = &state->Base;
  if (Eq(data, "[DONE]")) {
    b->SawTerminal = true;
    return;
  }
  JsonValue* root = WireStream_ParseEvent(b, data);
  if (!root) return;

  JsonValue* err = Json_Get(root, "error");
  if (err && err->Kind != JsonKind::Null) {
    StrView msg = Json_IsObject(err)
                      ? Json_GetStr(err, "message")
                      : (Json_IsString(err) ? err->Str : StrView{});
    WireStream_SetError(b, msg, root);
    WireStream_ResetEvent(b);
    return;
  }

  ReadUsage(b, Json_Get(root, "usage"));

  JsonValue* choices = Json_Get(root, "choices");
  if (Json_IsArray(choices) && choices->Count) {
    JsonValue* choice = choices->Items[0];
    JsonValue* delta = Json_Get(choice, "delta");
    if (Json_IsObject(delta)) {
      StrView reasoning = Json_GetStr(delta, "reasoning_content");
      StrView replayKey = {};
      if (!reasoning.Length) {
        reasoning = Json_GetStr(delta, "reasoning");
        // Replay must use the field the provider sent; the signature records it.
        if (!state->Thinking.Open) replayKey = SVL("reasoning");
      }
      if (reasoning.Length)
        WireTextBlock_Append(b, &state->Thinking, true, reasoning, replayKey);

      StrView text = Json_GetStr(delta, "content");
      if (text.Length) {
        WireTextBlock_Close(b, &state->Thinking, true);
        WireTextBlock_Append(b, &state->Text, false, text);
      }

      JsonValue* toolCalls = Json_Get(delta, "tool_calls");
      if (Json_IsArray(toolCalls)) {
        for (u32 i = 0; i < toolCalls->Count; i++) {
          JsonValue* tc = toolCalls->Items[i];
          if (!Json_IsObject(tc)) continue;
          StrView id = Json_GetStr(tc, "id");
          JsonValue* fn = Json_Get(tc, "function");
          StrView name = Json_GetStr(fn, "name");
          StrView args = Json_GetStr(fn, "arguments");
          CompletionsToolSlot* slot = FindOrCreateTool(
              state, Json_GetInt(tc, "index", (i64)i), id, name);
          if (id.Length) slot->Id = StrView_Dup(b->Mem, id);
          if (name.Length) slot->Name = StrView_Dup(b->Mem, name);
          if (args.Length) {
            StrBuf_Append(&slot->Args, args);
            WireStream_Emit(b, StreamEventKind::ToolCallDelta,
                            slot->ContentIndex, args);
          }
        }
      }
    }

    StrView finishReason = Json_GetStr(choice, "finish_reason");
    if (finishReason.Length) {
      b->SawTerminal = true;
      if (Eq(finishReason, "length"))
        b->Stop = StopReason::Length;
      else if (Eq(finishReason, "tool_calls") ||
               Eq(finishReason, "function_call"))
        b->Stop = StopReason::ToolUse;
      else if (Eq(finishReason, "content_filter"))
        WireStream_SetError(b, SVL("response blocked by content filter"));
      else
        b->Stop = state->Tools.Count ? StopReason::ToolUse : StopReason::Stop;
    }
  }
  WireStream_ResetEvent(b);
}

WireParseResult Completions_Finish(void* rawState) {
  CompletionsParser* state = (CompletionsParser*)rawState;
  if (state && !state->Base.Finished) {
    WireStreamBase* b = &state->Base;
    b->Finished = true;
    WireTextBlock_Close(b, &state->Thinking, true);
    WireTextBlock_Close(b, &state->Text, false);
    for (u32 i = 0; i < state->Tools.Count; i++) {
      CompletionsToolSlot* slot = &state->Tools.Data[i];
      if (slot->Finished) continue;
      slot->Finished = true;
      StrView args = slot->Args.Length
                         ? StrView_Dup(b->Mem, StrBuf_View(&slot->Args))
                         : SVL("{}");
      b->Msg->Content.Data[slot->ContentIndex] =
          Content_ToolCall(slot->Id, slot->Name, args);
      b->SawTool = true;
      WireStream_Emit(b, StreamEventKind::ToolCallEnd, slot->ContentIndex);
    }
    if (!b->SawError && b->SawTool && b->Stop == StopReason::Stop)
      b->Stop = StopReason::ToolUse;
  }
  return WireStream_ToResult(state ? &state->Base : nullptr);
}

WireRequest Completions_BuildRequest(Arena* arena, const Model* model,
                                     const LlmContext* context,
                                     const StreamOptions* options,
                                     StrView baseUrl,
                                     const ProviderAuth* auth) {
  WireRequest req = {};
  req.Method = SVL("POST");
  req.Url = Wire_VersionedUrl(arena, baseUrl, "chat/completions");

  CompletionsCompat compat =
      DetectCompat(model->Provider, baseUrl, model->Reasoning);
  ModelRequestProfile profile = Model_ResolveRequestProfile(
      model, options ? options->Profile : ModelRequestProfile{});
  LlmRequestControls request =
      options ? options->Request : LlmRequestControls{};
  StrView cacheKey = Wire_NormalizeCacheKey(request.PromptCacheKey);

  WireHeader* headers = ArenaPushArray(arena, WireHeader, 8);
  u32 hc = 0;
  headers[hc++] = {SVL("content-type"), SVL("application/json")};
  headers[hc++] = {SVL("accept"), SVL("text/event-stream")};
  if (auth && auth->Token.Length)
    headers[hc++] = {SVL("authorization"),
                     Wire_FormatBearer(arena, auth->Token)};
  if (compat.OpenRouter) {
    headers[hc++] = {SVL("HTTP-Referer"),
                     SVL("https://github.com/rodrigonso/clippi")};
    headers[hc++] = {SVL("X-Title"), SVL("Clippi")};
    if (cacheKey.Length) headers[hc++] = {SVL("x-session-id"), cacheKey};
  }
  req.Headers = headers;
  req.HeaderCount = hc;

  StrBuf out = StrBuf_Make(arena, Wire_EstimateRequestBytes(context));
  StrBuf_AppendCStr(&out, "{\"model\":");
  Json_WriteString(&out, model->Id);
  StrBuf_AppendCStr(&out, ",\"stream\":true");
  if (compat.SupportsStreamUsage)
    StrBuf_AppendCStr(&out, ",\"stream_options\":{\"include_usage\":true}");

  u32 maxTokens = Wire_EffectiveMaxTokens(model, options, 0);
  if (maxTokens) {
    StrBuf_AppendCStr(
        &out, compat.UseMaxCompletionTokens ? ",\"max_completion_tokens\":"
                                            : ",\"max_tokens\":");
    StrBuf_AppendU64(&out, maxTokens);
  }

  if (profile.Effort != ModelEffort::None) {
    ModelEffort wireEffort = profile.Effort == ModelEffort::Ultra
                                 ? ModelEffort::Max
                                 : profile.Effort;
    if (compat.OpenRouter) {
      StrBuf_AppendCStr(&out, ",\"reasoning\":{\"effort\":");
      Json_WriteString(&out, ModelEffort_Name(wireEffort));
      StrBuf_AppendChar(&out, '}');
    } else if (compat.SupportsReasoningEffort) {
      StrBuf_AppendCStr(&out, ",\"reasoning_effort\":");
      Json_WriteString(&out, ModelEffort_Name(wireEffort));
    }
  }

  if (context->ToolCount) {
    StrBuf_AppendCStr(&out, ",\"tools\":[");
    for (u32 i = 0; i < context->ToolCount; i++) {
      if (i) StrBuf_AppendChar(&out, ',');
      const ToolDef* tool = &context->Tools[i];
      StrBuf_AppendCStr(&out, "{\"type\":\"function\",\"function\":{\"name\":");
      Json_WriteString(&out, tool->Name);
      StrBuf_AppendCStr(&out, ",\"description\":");
      Json_WriteString(&out, tool->Description);
      StrBuf_AppendCStr(&out, ",\"parameters\":");
      Wire_WriteCanonicalObject(&out, tool->ParamsJsonSchema,
                                SVL("{\"type\":\"object\",\"properties\":{}}"));
      if (request.StrictTools) StrBuf_AppendCStr(&out, ",\"strict\":true");
      StrBuf_AppendCStr(&out, "}}");
    }
    StrBuf_AppendChar(&out, ']');
    if (request.ToolChoice == LlmToolChoice::NamedFunction) {
      StrBuf_AppendCStr(
          &out,
          ",\"tool_choice\":{\"type\":\"function\",\"function\":{\"name\":");
      Json_WriteString(&out, request.ToolName);
      StrBuf_AppendCStr(&out, "}}");
    } else {
      StrBuf_AppendCStr(&out, ",\"tool_choice\":\"auto\"");
    }
    if (request.DisableParallelToolCalls)
      StrBuf_AppendCStr(&out, ",\"parallel_tool_calls\":false");
  }

  StrBuf_AppendCStr(&out, ",\"messages\":[");
  bool first = true;
  if (context->SystemPrompt.Length) {
    StrBuf_AppendCStr(&out, compat.UseDeveloperRole
                                ? "{\"role\":\"developer\",\"content\":"
                                : "{\"role\":\"system\",\"content\":");
    Json_WriteString(&out, context->SystemPrompt);
    StrBuf_AppendChar(&out, '}');
    first = false;
  }
  for (u32 i = 0; i < context->MessageCount; i++) {
    const Message* message = &context->Messages[i];
    if (message->Kind == Role::Assistant && !Wire_AssistantIsSendable(message))
      continue;
    if (!first) StrBuf_AppendChar(&out, ',');
    first = false;
    if (message->Kind == Role::User) {
      WriteUserMessage(&out, arena, message);
    } else if (message->Kind == Role::Assistant) {
      WriteAssistantMessage(&out, arena, model, message, &compat);
    } else {
      StrBuf_AppendCStr(&out, "{\"role\":\"tool\",\"tool_call_id\":");
      Json_WriteString(&out, SanitizeCompletionsToolId(arena, message->ToolCallId,
                                                       compat.MaxToolIdLen));
      StrBuf_AppendCStr(&out, ",\"content\":");
      Json_WriteString(&out, Wire_JoinMessageText(arena, message));
      StrBuf_AppendChar(&out, '}');
    }
  }
  StrBuf_AppendCStr(&out, "]}");
  req.Body = StrBuf_View(&out);
  return req;
}

WireStreamParser Completions_BeginStream(Arena* arena, const Model*,
                                         Message* message, StreamSink sink) {
  CompletionsParser* state = ArenaPushStruct(arena, CompletionsParser);
  *state = {};
  WireStream_Init(&state->Base, arena, message, sink);
  state->Tools = Array_Make<CompletionsToolSlot>(arena, 8);
  return {state, Completions_FeedEvent, Completions_Finish};
}

WireModelsRequest Completions_BuildModelsRequest(Arena* arena, StrView,
                                                 StrView baseUrl,
                                                 const ProviderAuth* auth,
                                                 StrView) {
  WireModelsRequest req = {};
  req.Supported = true;
  req.Url = Wire_VersionedUrl(arena, baseUrl, "models");
  WireHeader* headers = ArenaPushArray(arena, WireHeader, 4);
  u32 hc = 0;
  headers[hc++] = {SVL("accept"), SVL("application/json")};
  if (auth && auth->Token.Length)
    headers[hc++] = {SVL("authorization"),
                     Wire_FormatBearer(arena, auth->Token)};
  req.Headers = headers;
  req.HeaderCount = hc;
  return req;
}

bool Completions_ParseModels(Arena* arena, StrView providerId, StrView baseUrl,
                             StrView responseBody, ProviderModelList* out) {
  return Wire_ParseOpenAIModels(arena, WireApi::OpenAICompletions, providerId,
                                baseUrl, responseBody, false, out);
}

const WireAdapter kCompletionsAdapter = {
    WireApi::OpenAICompletions,
    Completions_BuildRequest,
    Completions_BeginStream,
    Completions_BuildModelsRequest,
    Completions_ParseModels,
};

}

const WireAdapter* Wire_CompletionsAdapter() { return &kCompletionsAdapter; }
