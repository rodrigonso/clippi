#include "llm/wire/wire.h"

#include <string.h>

#include "json/json.h"

namespace {

bool Eq(StrView value, const char* expected) {
  return StrView_EqCStr(value, expected);
}

bool IsAnthropicEndpoint(StrView baseUrl) {
  return StrView_ContainsInsensitiveAscii(baseUrl, SVL("api.anthropic.com"));
}

bool CapSupported(JsonValue* obj, const char* key) {
  JsonValue* c = Json_Get(obj, key);
  return Json_IsObject(c) && Json_GetBool(c, "supported", false);
}

u32 ThinkingBudgetForEffort(ModelEffort effort) {
  switch (effort) {
    case ModelEffort::Low: return 4096;
    case ModelEffort::Medium: return 10240;
    case ModelEffort::High: return 24576;
    case ModelEffort::XHigh:
    case ModelEffort::Max:
    case ModelEffort::Ultra: return 32768;
    case ModelEffort::None: return 0;
  }
  return 0;
}

StrView AnthropicEffortName(ModelEffort effort) {
  if (effort == ModelEffort::Ultra) return SVL("max");
  return ModelEffort_Name(effort);
}

u32 BuildAnthropicHeaders(Arena* arena, WireHeader* headers, bool streaming,
                          const ProviderAuth* auth, bool blockBinding) {
  u32 hc = 0;
  if (streaming) headers[hc++] = {SVL("content-type"), SVL("application/json")};
  headers[hc++] = {SVL("accept"),
                   streaming ? SVL("text/event-stream") : SVL("application/json")};
  headers[hc++] = {SVL("anthropic-version"), SVL("2023-06-01")};
  bool isOAuth = false;
  if (auth && auth->Token.Length) {
    isOAuth = StrView_StartsWith(auth->Token, SVL("sk-ant-oat"));
    if (isOAuth) {
      headers[hc++] = {SVL("authorization"),
                       Wire_FormatBearer(arena, auth->Token)};
    } else {
      headers[hc++] = {SVL("x-api-key"), auth->Token};
    }
  }
  StrView beta =
      (isOAuth && blockBinding)
          ? SVL("oauth-2025-04-20,thinking-binding-controls-2026-08-01")
      : isOAuth      ? SVL("oauth-2025-04-20")
      : blockBinding ? SVL("thinking-binding-controls-2026-08-01")
                     : StrView{};
  if (beta.Length) headers[hc++] = {SVL("anthropic-beta"), beta};
  return hc;
}

void WriteMediaBlock(StrBuf* out, const Content* c, bool cacheControl) {
  if (c->Kind == ContentKind::Text) {
    StrBuf_AppendCStr(out, "{\"type\":\"text\",\"text\":");
    Json_WriteString(out, c->Text);
  } else {
    StrBuf_AppendCStr(
        out,
        "{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":");
    Json_WriteString(out, c->ImageMimeType);
    StrBuf_AppendCStr(out, ",\"data\":");
    Json_WriteString(out, c->ImageData);
    StrBuf_AppendChar(out, '}');
  }
  if (cacheControl)
    StrBuf_AppendCStr(out, ",\"cache_control\":{\"type\":\"ephemeral\"}");
  StrBuf_AppendChar(out, '}');
}

void WriteUserParts(StrBuf* out, const Message* message, bool addCacheControl,
                    bool* wroteAny) {
  u32 lastRenderable = message->Content.Count;
  for (u32 i = 0; i < message->Content.Count; i++) {
    ContentKind k = message->Content.Data[i].Kind;
    if (k == ContentKind::Text || k == ContentKind::Image) lastRenderable = i;
  }
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* c = &message->Content.Data[i];
    if (c->Kind != ContentKind::Text && c->Kind != ContentKind::Image) continue;
    if (*wroteAny) StrBuf_AppendChar(out, ',');
    *wroteAny = true;
    WriteMediaBlock(out, c, addCacheControl && i == lastRenderable);
  }
}

void WriteToolResultPart(StrBuf* out, Arena* arena, const Message* message,
                         bool addCacheControl, bool* wroteAny) {
  if (*wroteAny) StrBuf_AppendChar(out, ',');
  *wroteAny = true;

  bool hasImage = false;
  for (u32 i = 0; i < message->Content.Count; i++) {
    if (message->Content.Data[i].Kind == ContentKind::Image) {
      hasImage = true;
      break;
    }
  }

  StrBuf_AppendCStr(out, "{\"type\":\"tool_result\",\"tool_use_id\":");
  Json_WriteString(out, Wire_SanitizeToolId(arena, message->ToolCallId, 64));
  if (message->IsError) StrBuf_AppendCStr(out, ",\"is_error\":true");
  StrBuf_AppendCStr(out, ",\"content\":");
  if (!hasImage) {
    Json_WriteString(out, Wire_JoinMessageText(arena, message));
  } else {
    StrBuf_AppendChar(out, '[');
    bool firstPart = true;
    for (u32 i = 0; i < message->Content.Count; i++) {
      const Content* c = &message->Content.Data[i];
      if (c->Kind != ContentKind::Text && c->Kind != ContentKind::Image) continue;
      if (!firstPart) StrBuf_AppendChar(out, ',');
      firstPart = false;
      WriteMediaBlock(out, c, false);
    }
    StrBuf_AppendChar(out, ']');
  }
  if (addCacheControl)
    StrBuf_AppendCStr(out, ",\"cache_control\":{\"type\":\"ephemeral\"}");
  StrBuf_AppendChar(out, '}');
}

bool WriteAssistantTurn(StrBuf* out, Arena* arena, const Model* model,
                        const Message* message, bool replayThinking) {
  bool replayable = replayThinking && Wire_SignaturesReplayable(message, model);
  StrBuf blocks = StrBuf_Make(arena, 512);
  bool first = true;

  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* c = &message->Content.Data[i];
    if (c->Kind == ContentKind::Thinking) {
      if (!replayable || !c->Signature.Length) continue;
      if (!first) StrBuf_AppendChar(&blocks, ',');
      first = false;
      StrBuf_AppendCStr(&blocks, "{\"type\":\"thinking\",\"thinking\":");
      Json_WriteString(&blocks, c->Text);
      StrBuf_AppendCStr(&blocks, ",\"signature\":");
      Json_WriteString(&blocks, c->Signature);
      StrBuf_AppendChar(&blocks, '}');
    } else if (c->Kind == ContentKind::Text && c->Text.Length) {
      if (!first) StrBuf_AppendChar(&blocks, ',');
      first = false;
      StrBuf_AppendCStr(&blocks, "{\"type\":\"text\",\"text\":");
      Json_WriteString(&blocks, c->Text);
      StrBuf_AppendChar(&blocks, '}');
    } else if (c->Kind == ContentKind::ToolCall) {
      if (!first) StrBuf_AppendChar(&blocks, ',');
      first = false;
      StrBuf_AppendCStr(&blocks, "{\"type\":\"tool_use\",\"id\":");
      Json_WriteString(&blocks, Wire_SanitizeToolId(arena, c->ToolId, 64));
      StrBuf_AppendCStr(&blocks, ",\"name\":");
      Json_WriteString(&blocks, c->ToolName);
      StrBuf_AppendCStr(&blocks, ",\"input\":");
      Wire_WriteCanonicalObject(&blocks, c->ToolArgsJson, SVL("{}"));
      StrBuf_AppendChar(&blocks, '}');
    }
  }
  if (first) return false;
  StrBuf_AppendCStr(out, "{\"role\":\"assistant\",\"content\":[");
  StrBuf_Append(out, StrBuf_View(&blocks));
  StrBuf_AppendCStr(out, "]}");
  return true;
}

struct AnthropicBlock {
  i64 Index;
  u8 Kind;
  u32 ContentIndex;
  StrView ToolId;
  StrView ToolName;
  StrBuf Value;
  StrBuf Signature;
  bool Finished;
};

struct AnthropicParser {
  WireStreamBase Base;
  Array<AnthropicBlock> Blocks;
};

AnthropicBlock* FindBlock(AnthropicParser* state, i64 index) {
  for (u32 i = 0; i < state->Blocks.Count; i++) {
    if (state->Blocks.Data[i].Index == index) return &state->Blocks.Data[i];
  }
  return nullptr;
}

void CloseBlock(AnthropicParser* state, AnthropicBlock* block) {
  if (!block || block->Finished) return;
  block->Finished = true;
  WireStreamBase* b = &state->Base;
  if (block->Kind == 1) {
    b->Msg->Content.Data[block->ContentIndex] =
        Content_Text(StrView_Dup(b->Mem, StrBuf_View(&block->Value)));
    WireStream_Emit(b, StreamEventKind::TextEnd, block->ContentIndex);
  } else if (block->Kind == 2) {
    Content thinking =
        Content_Thinking(StrView_Dup(b->Mem, StrBuf_View(&block->Value)));
    if (block->Signature.Length)
      thinking.Signature = StrView_Dup(b->Mem, StrBuf_View(&block->Signature));
    b->Msg->Content.Data[block->ContentIndex] = thinking;
    WireStream_Emit(b, StreamEventKind::ThinkingEnd, block->ContentIndex);
  } else if (block->Kind == 3) {
    StrView args = block->Value.Length
                       ? StrView_Dup(b->Mem, StrBuf_View(&block->Value))
                       : SVL("{}");
    b->Msg->Content.Data[block->ContentIndex] =
        Content_ToolCall(block->ToolId, block->ToolName, args);
    b->SawTool = true;
    WireStream_Emit(b, StreamEventKind::ToolCallEnd, block->ContentIndex);
  }
}

void Anthropic_FeedEvent(void* rawState, StrView eventName, StrView data) {
  AnthropicParser* state = (AnthropicParser*)rawState;
  WireStreamBase* b = &state->Base;
  JsonValue* root = WireStream_ParseEvent(b, data);
  if (!root) return;

  StrView type = Json_GetStr(root, "type");
  if (!type.Length) type = eventName;

  if (Eq(type, "message_start")) {
    JsonValue* usage = Json_Get(Json_Get(root, "message"), "usage");
    if (Json_IsObject(usage)) {
      b->Use.Input = Wire_JsonU32(usage, "input_tokens");
      b->Use.CacheRead = Wire_JsonU32(usage, "cache_read_input_tokens");
      b->Use.CacheWrite = Wire_JsonU32(usage, "cache_creation_input_tokens");
      u32 out = Wire_JsonU32(usage, "output_tokens");
      if (out) b->Use.Output = out;
    }
  } else if (Eq(type, "content_block_start")) {
    i64 index = Json_GetInt(root, "index", (i64)state->Blocks.Count);
    JsonValue* cb = Json_Get(root, "content_block");
    if (Json_IsObject(cb)) {
      StrView kind = Json_GetStr(cb, "type");
      AnthropicBlock block = {};
      block.Index = index;
      block.ContentIndex = b->Msg->Content.Count;
      block.Value = StrBuf_Make(b->Mem, 256);
      if (Eq(kind, "text")) {
        block.Kind = 1;
        StrView initial = Json_GetStr(cb, "text");
        if (initial.Length) StrBuf_Append(&block.Value, initial);
        Array_Push(&b->Msg->Content, Content_Text({}));
        Array_Push(&state->Blocks, block);
        WireStream_Emit(b, StreamEventKind::TextStart, block.ContentIndex);
        if (initial.Length)
          WireStream_Emit(b, StreamEventKind::TextDelta, block.ContentIndex,
                          initial);
      } else if (Eq(kind, "thinking")) {
        block.Kind = 2;
        block.Signature = StrBuf_Make(b->Mem, 128);
        StrView initial = Json_GetStr(cb, "thinking");
        if (initial.Length) StrBuf_Append(&block.Value, initial);
        StrView sig = Json_GetStr(cb, "signature");
        if (sig.Length) StrBuf_Append(&block.Signature, sig);
        Array_Push(&b->Msg->Content, Content_Thinking({}));
        Array_Push(&state->Blocks, block);
        WireStream_Emit(b, StreamEventKind::ThinkingStart, block.ContentIndex);
        if (initial.Length)
          WireStream_Emit(b, StreamEventKind::ThinkingDelta, block.ContentIndex,
                          initial);
      } else if (Eq(kind, "tool_use")) {
        block.Kind = 3;
        block.ToolId = StrView_Dup(b->Mem, Json_GetStr(cb, "id"));
        block.ToolName = StrView_Dup(b->Mem, Json_GetStr(cb, "name"));
        Array_Push(&b->Msg->Content,
                   Content_ToolCall(block.ToolId, block.ToolName, {}));
        Array_Push(&state->Blocks, block);
        WireStream_Emit(b, StreamEventKind::ToolCallStart, block.ContentIndex);
      }
    }
  } else if (Eq(type, "content_block_delta")) {
    AnthropicBlock* block = FindBlock(state, Json_GetInt(root, "index", -1));
    JsonValue* delta = Json_Get(root, "delta");
    if (block && Json_IsObject(delta)) {
      StrView dType = Json_GetStr(delta, "type");
      if (Eq(dType, "text_delta")) {
        StrView text = Json_GetStr(delta, "text");
        if (text.Length) {
          StrBuf_Append(&block->Value, text);
          WireStream_Emit(b, StreamEventKind::TextDelta, block->ContentIndex,
                          text);
        }
      } else if (Eq(dType, "thinking_delta")) {
        StrView thinking = Json_GetStr(delta, "thinking");
        if (thinking.Length) {
          StrBuf_Append(&block->Value, thinking);
          WireStream_Emit(b, StreamEventKind::ThinkingDelta,
                          block->ContentIndex, thinking);
        }
      } else if (Eq(dType, "signature_delta")) {
        StrView sig = Json_GetStr(delta, "signature");
        if (sig.Length) StrBuf_Append(&block->Signature, sig);
      } else if (Eq(dType, "input_json_delta")) {
        StrView partial = Json_GetStr(delta, "partial_json");
        if (partial.Length) {
          StrBuf_Append(&block->Value, partial);
          WireStream_Emit(b, StreamEventKind::ToolCallDelta,
                          block->ContentIndex, partial);
        }
      }
    }
  } else if (Eq(type, "content_block_stop")) {
    CloseBlock(state, FindBlock(state, Json_GetInt(root, "index", -1)));
  } else if (Eq(type, "message_delta")) {
    StrView reason = Json_GetStr(Json_Get(root, "delta"), "stop_reason");
    if (reason.Length) {
      if (Eq(reason, "max_tokens"))
        b->Stop = StopReason::Length;
      else if (Eq(reason, "tool_use"))
        b->Stop = StopReason::ToolUse;
      else if (Eq(reason, "refusal"))
        WireStream_SetError(b, SVL("model refused to complete the response"));
      else if (Eq(reason, "model_context_window_exceeded")) {
        WireStream_SetError(b, SVL("the response filled the model's context window"));
        b->Msg->ContextOverflow = true;
      } else
        b->Stop = b->SawTool ? StopReason::ToolUse : StopReason::Stop;
    }
    JsonValue* usage = Json_Get(root, "usage");
    if (Json_IsObject(usage)) {
      if (u32 v = Wire_JsonU32(usage, "output_tokens")) b->Use.Output = v;
      if (u32 v = Wire_JsonU32(usage, "input_tokens")) b->Use.Input = v;
      if (u32 v = Wire_JsonU32(usage, "cache_read_input_tokens"))
        b->Use.CacheRead = v;
      if (u32 v = Wire_JsonU32(usage, "cache_creation_input_tokens"))
        b->Use.CacheWrite = v;
    }
    b->Use.TotalTokens =
        b->Use.Input + b->Use.CacheRead + b->Use.CacheWrite + b->Use.Output;
  } else if (Eq(type, "message_stop")) {
    b->SawTerminal = true;
  } else if (Eq(type, "error")) {
    StrView msg = Json_GetStr(Json_Get(root, "error"), "message");
    if (!msg.Length) msg = Json_GetStr(root, "message");
    WireStream_SetError(b, msg, root);
  }
  WireStream_ResetEvent(b);
}

WireParseResult Anthropic_Finish(void* rawState) {
  AnthropicParser* state = (AnthropicParser*)rawState;
  if (state && !state->Base.Finished) {
    state->Base.Finished = true;
    for (u32 i = 0; i < state->Blocks.Count; i++)
      CloseBlock(state, &state->Blocks.Data[i]);
    if (!state->Base.Use.TotalTokens) {
      Usage* u = &state->Base.Use;
      u->TotalTokens = u->Input + u->CacheRead + u->CacheWrite + u->Output;
    }
  }
  return WireStream_ToResult(state ? &state->Base : nullptr);
}

WireRequest Anthropic_BuildRequest(Arena* arena, const Model* model,
                                   const LlmContext* context,
                                   const StreamOptions* options,
                                   StrView baseUrl, const ProviderAuth* auth) {
  ModelRequestProfile profile = Model_ResolveRequestProfile(
      model, options ? options->Profile : ModelRequestProfile{});
  LlmRequestControls request =
      options ? options->Request : LlmRequestControls{};

  u32 maxTokens = Wire_EffectiveMaxTokens(model, options, 16384u);
  bool adaptive = model->AdaptiveThinking ||
                  Wire_AnthropicSupportsAdaptiveThinking(model->Id);
  u32 budget = 0;
  if (profile.Effort != ModelEffort::None && !adaptive) {
    budget = ThinkingBudgetForEffort(profile.Effort);
    if (maxTokens <= budget) maxTokens = budget + 4096;
  }
  bool thinkingEnabled =
      profile.Effort != ModelEffort::None && (adaptive || budget > 0);
  bool useBlockBinding = thinkingEnabled && IsAnthropicEndpoint(baseUrl);

  WireRequest req = {};
  req.Method = SVL("POST");
  req.Url = Wire_VersionedUrl(arena, baseUrl, "messages");
  req.Headers = ArenaPushArray(arena, WireHeader, 8);
  req.HeaderCount =
      BuildAnthropicHeaders(arena, req.Headers, true, auth, useBlockBinding);

  StrBuf out = StrBuf_Make(arena, Wire_EstimateRequestBytes(context));
  StrBuf_AppendCStr(&out, "{\"model\":");
  Json_WriteString(&out, model->Id);
  StrBuf_AppendCStr(&out, ",\"max_tokens\":");
  StrBuf_AppendU64(&out, maxTokens);
  StrBuf_AppendCStr(&out, ",\"stream\":true");

  if (context->SystemPrompt.Length) {
    StrBuf_AppendCStr(&out, ",\"system\":[{\"type\":\"text\",\"text\":");
    Json_WriteString(&out, context->SystemPrompt);
    StrBuf_AppendCStr(&out, ",\"cache_control\":{\"type\":\"ephemeral\"}}]");
  }

  if (thinkingEnabled) {
    if (adaptive) {
      StrBuf_AppendCStr(&out, ",\"thinking\":{\"type\":\"adaptive\"");
    } else {
      StrBuf_AppendCStr(
          &out, ",\"thinking\":{\"type\":\"enabled\",\"budget_tokens\":");
      StrBuf_AppendU64(&out, budget);
    }
    if (useBlockBinding) {
      StrBuf_AppendCStr(
          &out,
          ",\"block_binding\":{\"prefix_mismatch_behavior\":\"drop_block\"}");
    }
    StrBuf_AppendChar(&out, '}');
    if (adaptive) {
      StrView effortName = AnthropicEffortName(profile.Effort);
      if (effortName.Length) {
        StrBuf_AppendCStr(&out, ",\"output_config\":{\"effort\":");
        Json_WriteString(&out, effortName);
        StrBuf_AppendChar(&out, '}');
      }
    }
  }

  if (context->ToolCount) {
    StrBuf_AppendCStr(&out, ",\"tools\":[");
    for (u32 i = 0; i < context->ToolCount; i++) {
      if (i) StrBuf_AppendChar(&out, ',');
      const ToolDef* tool = &context->Tools[i];
      StrBuf_AppendCStr(&out, "{\"name\":");
      Json_WriteString(&out, tool->Name);
      StrBuf_AppendCStr(&out, ",\"description\":");
      Json_WriteString(&out, tool->Description);
      StrBuf_AppendCStr(&out, ",\"input_schema\":");
      Wire_WriteCanonicalObject(&out, tool->ParamsJsonSchema,
                                SVL("{\"type\":\"object\",\"properties\":{}}"));
      if (i + 1 == context->ToolCount)
        StrBuf_AppendCStr(&out, ",\"cache_control\":{\"type\":\"ephemeral\"}");
      StrBuf_AppendChar(&out, '}');
    }
    StrBuf_AppendChar(&out, ']');

    if (request.ToolChoice == LlmToolChoice::NamedFunction) {
      StrBuf_AppendCStr(&out, ",\"tool_choice\":{\"type\":\"tool\",\"name\":");
      Json_WriteString(&out, request.ToolName);
      if (request.DisableParallelToolCalls)
        StrBuf_AppendCStr(&out, ",\"disable_parallel_tool_use\":true");
      StrBuf_AppendChar(&out, '}');
    } else if (request.DisableParallelToolCalls) {
      StrBuf_AppendCStr(
          &out,
          ",\"tool_choice\":{\"type\":\"auto\",\"disable_parallel_tool_use\":true}");
    }
  }

  u32 lastUserGroupEnd = 0xFFFFFFFFu;
  for (u32 i = 0; i < context->MessageCount; i++) {
    Role r = context->Messages[i].Kind;
    if (r == Role::User || r == Role::ToolResult) lastUserGroupEnd = i;
  }

  StrBuf_AppendCStr(&out, ",\"messages\":[");
  bool firstMsg = true;
  for (u32 i = 0; i < context->MessageCount;) {
    const Message* msg = &context->Messages[i];
    if (msg->Kind == Role::Assistant) {
      if (Wire_AssistantIsSendable(msg)) {
        StrBuf turn = StrBuf_Make(arena, 512);
        if (WriteAssistantTurn(&turn, arena, model, msg, thinkingEnabled)) {
          if (!firstMsg) StrBuf_AppendChar(&out, ',');
          firstMsg = false;
          StrBuf_Append(&out, StrBuf_View(&turn));
        }
      }
      i++;
      continue;
    }

    u32 groupStart = i;
    while (i < context->MessageCount &&
           (context->Messages[i].Kind == Role::User ||
            context->Messages[i].Kind == Role::ToolResult))
      i++;

    StrBuf content = StrBuf_Make(arena, 512);
    bool wroteAny = false;
    for (u32 k = groupStart; k < i; k++) {
      bool cacheHere = k == lastUserGroupEnd;
      const Message* part = &context->Messages[k];
      if (part->Kind == Role::ToolResult)
        WriteToolResultPart(&content, arena, part, cacheHere, &wroteAny);
      else
        WriteUserParts(&content, part, cacheHere, &wroteAny);
    }
    if (wroteAny) {
      if (!firstMsg) StrBuf_AppendChar(&out, ',');
      firstMsg = false;
      StrBuf_AppendCStr(&out, "{\"role\":\"user\",\"content\":[");
      StrBuf_Append(&out, StrBuf_View(&content));
      StrBuf_AppendCStr(&out, "]}");
    }
  }
  StrBuf_AppendCStr(&out, "]}");
  req.Body = StrBuf_View(&out);
  return req;
}

WireStreamParser Anthropic_BeginStream(Arena* arena, const Model*,
                                       Message* message, StreamSink sink) {
  AnthropicParser* state = ArenaPushStruct(arena, AnthropicParser);
  *state = {};
  WireStream_Init(&state->Base, arena, message, sink);
  state->Blocks = Array_Make<AnthropicBlock>(arena, 8);
  return {state, Anthropic_FeedEvent, Anthropic_Finish};
}

WireModelsRequest Anthropic_BuildModelsRequest(Arena* arena, StrView,
                                               StrView baseUrl,
                                               const ProviderAuth* auth,
                                               StrView) {
  WireModelsRequest req = {};
  req.Supported = true;
  req.Url = Wire_VersionedUrl(arena, baseUrl, "models?limit=100");
  req.Headers = ArenaPushArray(arena, WireHeader, 6);
  req.HeaderCount = BuildAnthropicHeaders(arena, req.Headers, false, auth, false);
  return req;
}

bool Anthropic_ParseModels(Arena* arena, StrView providerId, StrView baseUrl,
                           StrView responseBody, ProviderModelList* out) {
  JsonValue* values = Wire_OpenModelsArray(arena, responseBody, "data", out);
  if (!values) return false;
  for (u32 i = 0; i < values->Count; i++) {
    JsonValue* v = values->Items[i];
    if (!Json_IsObject(v)) continue;
    if (Eq(Json_GetStr(v, "lifecycle"), "retired")) continue;
    StrView id = Json_GetStr(v, "id");
    if (!id.Length) continue;
    Model m = Wire_MakeListedModel(arena, id, Json_GetStr(v, "display_name"),
                                   providerId, baseUrl,
                                   WireApi::AnthropicMessages);
    m.ContextWindow = Wire_JsonU32(v, "max_input_tokens");
    m.MaxTokens = Wire_JsonU32(v, "max_tokens");

    JsonValue* caps = Json_Get(v, "capabilities");
    if (Json_IsObject(caps)) {
      JsonValue* imageInput = Json_Get(caps, "image_input");
      if (Json_IsObject(imageInput)) {
        m.Vision = Json_GetBool(imageInput, "supported", false)
                       ? ModelVision::Supported
                       : ModelVision::Unsupported;
      }
      JsonValue* thinking = Json_Get(caps, "thinking");
      bool thinkingSupported =
          Json_IsObject(thinking) && Json_GetBool(thinking, "supported", false);
      if (thinkingSupported) {
        m.Reasoning = true;
        JsonValue* types = Json_Get(thinking, "types");
        if (Json_IsObject(types) && CapSupported(types, "adaptive"))
          m.AdaptiveThinking = true;
      }
      JsonValue* effort = Json_Get(caps, "effort");
      if (Json_IsObject(effort) && Json_GetBool(effort, "supported", false)) {
        for (u8 e = (u8)ModelEffort::Low; e <= (u8)ModelEffort::Max; e++) {
          ModelEffort eff = (ModelEffort)e;
          if (CapSupported(effort, ModelEffort_Name(eff).Data))
            m.EffortMask |= ModelEffort_Bit(eff);
        }
        if (m.EffortMask) m.Reasoning = true;
      }
      if (!m.EffortMask && thinkingSupported)
        m.EffortMask = MODEL_EFFORT_STANDARD_MASK;
      m.DefaultEffort = Wire_DefaultEffortForMask(m.EffortMask);
    } else {
      Wire_InferModelCapabilities(&m);
    }
    out->Models[out->Count++] = m;
  }
  out->Status = ProviderModelListStatus::Success;
  return true;
}

const WireAdapter kAnthropicAdapter = {
    WireApi::AnthropicMessages,
    Anthropic_BuildRequest,
    Anthropic_BeginStream,
    Anthropic_BuildModelsRequest,
    Anthropic_ParseModels,
};

}

const WireAdapter* Wire_AnthropicAdapter() { return &kAnthropicAdapter; }
