#include "llm/wire/wire.h"

#include <limits.h>
#include <string.h>

#include "json/json.h"

namespace {

bool Eq(StrView value, const char* expected) {
  return StrView_EqCStr(value, expected);
}

bool IsCodexEndpoint(StrView providerId, StrView baseUrl) {
  return Eq(providerId, "openai-codex") ||
         StrView_ContainsInsensitiveAscii(baseUrl, SVL("chatgpt.com/backend-api"));
}

bool IsOpenRouterEndpoint(StrView providerId, StrView baseUrl) {
  return Eq(providerId, "openrouter") ||
         StrView_ContainsInsensitiveAscii(baseUrl, SVL("openrouter.ai"));
}

void WriteUserContent(StrBuf* out, Arena* arena, const Message* message) {
  bool first = true;
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* content = &message->Content.Data[i];
    if (content->Kind != ContentKind::Text &&
        content->Kind != ContentKind::Image)
      continue;
    if (!first) StrBuf_AppendChar(out, ',');
    first = false;
    if (content->Kind == ContentKind::Text) {
      StrBuf_AppendCStr(out, "{\"type\":\"input_text\",\"text\":");
      Json_WriteString(out, content->Text);
      StrBuf_AppendChar(out, '}');
    } else {
      StrBuf_AppendCStr(
          out, "{\"type\":\"input_image\",\"detail\":\"auto\",\"image_url\":");
      Json_WriteString(out, Wire_FormatDataUrl(arena, content->ImageMimeType,
                                               content->ImageData));
      StrBuf_AppendChar(out, '}');
    }
  }
}

void WriteTextItem(StrBuf* out, Arena* arena, const Content* content,
                   u32 messageIndex, u32 blockIndex, bool replayable) {
  u32 reserve = content->Signature.Length <= (UINT_MAX - 256) / 6
                    ? content->Signature.Length * 6 + 256
                    : content->Signature.Length;
  StrBuf_Ensure(out, reserve);
  usize mark = arena->Used;
  StrView id = {};
  StrView phase = {};
  if (replayable && content->Signature.Length) {
    JsonValue* signature = Json_Parse(arena, content->Signature);
    if (Json_IsObject(signature)) {
      id = Json_GetStr(signature, "id");
      phase = Json_GetStr(signature, "phase");
    }
  }
  if (!id.Length || id.Length > 64) {
    StrBuf fallbackId = StrBuf_Make(arena, 48);
    StrBuf_AppendCStr(&fallbackId, "msg_clippi_");
    StrBuf_AppendU64(&fallbackId, messageIndex);
    StrBuf_AppendChar(&fallbackId, '_');
    StrBuf_AppendU64(&fallbackId, blockIndex);
    id = StrBuf_View(&fallbackId);
  }

  StrBuf_AppendCStr(out,
                    "{\"type\":\"message\",\"role\":\"assistant\","
                    "\"status\":\"completed\",\"id\":");
  Json_WriteString(out, id);
  if (phase.Length) {
    StrBuf_AppendCStr(out, ",\"phase\":");
    Json_WriteString(out, phase);
  }
  ArenaRestore(arena, mark);
  StrBuf_AppendCStr(out, ",\"content\":[{\"type\":\"output_text\",\"text\":");
  Json_WriteString(out, content->Text);
  StrBuf_AppendCStr(out, ",\"annotations\":[]}]}");
}

void WriteAssistantItems(StrBuf* out, Arena* arena, const Model* model,
                         const Message* message, u32 messageIndex,
                         bool* first) {
  bool replayable = Wire_SignaturesReplayable(message, model);
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* content = &message->Content.Data[i];
    if (content->Kind == ContentKind::Thinking) {
      if (!replayable || !content->Signature.Length) continue;
      u32 reserve = content->Signature.Length <= (UINT_MAX - 64) / 2
                        ? content->Signature.Length * 2 + 64
                        : content->Signature.Length;
      StrBuf_Ensure(out, reserve);
      usize mark = arena->Used;
      JsonValue* item = Json_Parse(arena, content->Signature);
      if (Json_IsObject(item) && Eq(Json_GetStr(item, "type"), "reasoning")) {
        if (!*first) StrBuf_AppendChar(out, ',');
        *first = false;
        Json_WriteValue(out, item);
      }
      ArenaRestore(arena, mark);
    } else if (content->Kind == ContentKind::Text) {
      if (!*first) StrBuf_AppendChar(out, ',');
      *first = false;
      WriteTextItem(out, arena, content, messageIndex, i, replayable);
    } else if (content->Kind == ContentKind::ToolCall) {
      if (!*first) StrBuf_AppendChar(out, ',');
      *first = false;
      StrBuf_AppendCStr(out, "{\"type\":\"function_call\"");
      if (replayable && content->Signature.Length) {
        StrBuf_AppendCStr(out, ",\"id\":");
        Json_WriteString(out, content->Signature);
      }
      StrBuf_AppendCStr(out, ",\"call_id\":");
      Json_WriteString(out, Wire_SanitizeToolId(arena, content->ToolId, 64));
      StrBuf_AppendCStr(out, ",\"name\":");
      Json_WriteString(out, content->ToolName);
      StrBuf_AppendCStr(out, ",\"arguments\":");
      Wire_WriteCanonicalString(out, arena, content->ToolArgsJson, SVL("{}"));
      StrBuf_AppendChar(out, '}');
    }
  }
}

struct ResponsesSlot {
  i64 OutputIndex;
  u8 Kind;
  u32 ContentIndex;
  StrView ItemId;
  StrView Phase;
  StrView CallId;
  StrView Name;
  StrBuf Value;
  bool Finished;
};

struct ResponsesParser {
  WireStreamBase Base;
  Array<ResponsesSlot> Slots;
};

ResponsesSlot* FindSlot(ResponsesParser* state, i64 outputIndex) {
  for (u32 i = 0; i < state->Slots.Count; i++) {
    if (state->Slots.Data[i].OutputIndex == outputIndex)
      return &state->Slots.Data[i];
  }
  return nullptr;
}

ResponsesSlot* StartSlot(ResponsesParser* state, i64 outputIndex,
                         JsonValue* item) {
  if (ResponsesSlot* existing = FindSlot(state, outputIndex)) return existing;
  if (!Json_IsObject(item)) return nullptr;

  WireStreamBase* b = &state->Base;
  StrView type = Json_GetStr(item, "type");
  ResponsesSlot slot = {};
  slot.OutputIndex = outputIndex;
  slot.Value = StrBuf_Make(b->Mem, 256);
  slot.ItemId = StrView_Dup(b->Mem, Json_GetStr(item, "id"));
  slot.ContentIndex = b->Msg->Content.Count;
  if (Eq(type, "message")) {
    slot.Kind = 1;
    slot.Phase = StrView_Dup(b->Mem, Json_GetStr(item, "phase"));
    Array_Push(&b->Msg->Content, Content_Text({}));
    WireStream_Emit(b, StreamEventKind::TextStart, slot.ContentIndex);
  } else if (Eq(type, "reasoning")) {
    slot.Kind = 2;
    Array_Push(&b->Msg->Content, Content_Thinking({}));
    WireStream_Emit(b, StreamEventKind::ThinkingStart, slot.ContentIndex);
  } else if (Eq(type, "function_call")) {
    slot.Kind = 3;
    slot.CallId = StrView_Dup(b->Mem, Json_GetStr(item, "call_id"));
    slot.Name = StrView_Dup(b->Mem, Json_GetStr(item, "name"));
    Array_Push(&b->Msg->Content, Content_ToolCall(slot.CallId, slot.Name, {}));
    WireStream_Emit(b, StreamEventKind::ToolCallStart, slot.ContentIndex);
  } else {
    return nullptr;
  }
  return Array_Push(&state->Slots, slot);
}

void AppendItemText(StrBuf* out, JsonValue* values) {
  if (!Json_IsArray(values)) return;
  bool wrote = false;
  for (u32 i = 0; i < values->Count; i++) {
    JsonValue* part = values->Items[i];
    StrView text = Json_GetStr(part, "text");
    if (!text.Length) text = Json_GetStr(part, "refusal");
    if (!text.Length) continue;
    if (wrote) StrBuf_AppendCStr(out, "\n\n");
    StrBuf_Append(out, text);
    wrote = true;
  }
}

void CloseSlot(ResponsesParser* state, ResponsesSlot* slot, JsonValue* item) {
  if (!slot || slot->Finished) return;
  slot->Finished = true;
  WireStreamBase* b = &state->Base;

  StrView id = Json_GetStr(item, "id");
  if (id.Length) slot->ItemId = StrView_Dup(b->Mem, id);

  if (slot->Kind == 1) {
    StrBuf finalText = StrBuf_Make(b->Mem, slot->Value.Length + 64);
    AppendItemText(&finalText, Json_Get(item, "content"));
    if (finalText.Length) slot->Value = finalText;
    StrView phase = Json_GetStr(item, "phase");
    if (phase.Length) slot->Phase = StrView_Dup(b->Mem, phase);
    Content text = Content_Text(StrView_Dup(b->Mem, StrBuf_View(&slot->Value)));
    if (slot->ItemId.Length) {
      StrBuf sig =
          StrBuf_Make(b->Mem, slot->ItemId.Length + slot->Phase.Length + 32);
      StrBuf_AppendCStr(&sig, "{\"id\":");
      Json_WriteString(&sig, slot->ItemId);
      if (slot->Phase.Length) {
        StrBuf_AppendCStr(&sig, ",\"phase\":");
        Json_WriteString(&sig, slot->Phase);
      }
      StrBuf_AppendChar(&sig, '}');
      text.Signature = StrBuf_View(&sig);
    }
    b->Msg->Content.Data[slot->ContentIndex] = text;
    WireStream_Emit(b, StreamEventKind::TextEnd, slot->ContentIndex);
  } else if (slot->Kind == 2) {
    StrBuf finalText = StrBuf_Make(b->Mem, slot->Value.Length + 64);
    AppendItemText(&finalText, Json_Get(item, "summary"));
    if (!finalText.Length) AppendItemText(&finalText, Json_Get(item, "content"));
    if (finalText.Length) slot->Value = finalText;
    Content thinking =
        Content_Thinking(StrView_Dup(b->Mem, StrBuf_View(&slot->Value)));
    if (Json_IsObject(item)) {
      StrBuf signature = StrBuf_Make(b->Mem, 256);
      Json_WriteValue(&signature, item);
      thinking.Signature = StrBuf_View(&signature);
    }
    b->Msg->Content.Data[slot->ContentIndex] = thinking;
    WireStream_Emit(b, StreamEventKind::ThinkingEnd, slot->ContentIndex);
  } else if (slot->Kind == 3) {
    if (StrView callId = Json_GetStr(item, "call_id"); callId.Length)
      slot->CallId = StrView_Dup(b->Mem, callId);
    if (StrView name = Json_GetStr(item, "name"); name.Length)
      slot->Name = StrView_Dup(b->Mem, name);
    if (StrView arguments = Json_GetStr(item, "arguments"); arguments.Length) {
      StrBuf_Clear(&slot->Value);
      StrBuf_Append(&slot->Value, arguments);
    }
    StrView args = slot->Value.Length
                       ? StrView_Dup(b->Mem, StrBuf_View(&slot->Value))
                       : SVL("{}");
    Content call = Content_ToolCall(slot->CallId, slot->Name, args);
    call.Signature = slot->ItemId;
    b->Msg->Content.Data[slot->ContentIndex] = call;
    b->SawTool = true;
    WireStream_Emit(b, StreamEventKind::ToolCallEnd, slot->ContentIndex);
  }
}

void ReadUsage(WireStreamBase* b, JsonValue* response) {
  JsonValue* usage = Json_Get(response, "usage");
  if (!Json_IsObject(usage)) return;
  u32 input = Wire_JsonU32(usage, "input_tokens");
  u32 output = Wire_JsonU32(usage, "output_tokens");
  u32 cached =
      Wire_JsonU32(Json_Get(usage, "input_tokens_details"), "cached_tokens");
  b->Use.CacheRead = cached;
  b->Use.Input = input >= cached ? input - cached : input;
  b->Use.Output = output;
  b->Use.Reasoning = Wire_JsonU32(Json_Get(usage, "output_tokens_details"),
                                  "reasoning_tokens");
  b->Use.TotalTokens = Wire_JsonU32(usage, "total_tokens");
  if (!b->Use.TotalTokens) b->Use.TotalTokens = input + output;
}

void Responses_FeedEvent(void* rawState, StrView, StrView data) {
  ResponsesParser* state = (ResponsesParser*)rawState;
  WireStreamBase* b = &state->Base;
  if (Eq(data, "[DONE]")) return;
  JsonValue* event = WireStream_ParseEvent(b, data);
  if (!event) return;

  StrView type = Json_GetStr(event, "type");
  i64 outputIndex = Json_GetInt(event, "output_index", -1);
  if (Eq(type, "response.output_item.added")) {
    StartSlot(state, outputIndex, Json_Get(event, "item"));
  } else if (Eq(type, "response.output_text.delta") ||
             Eq(type, "response.refusal.delta")) {
    if (ResponsesSlot* slot = FindSlot(state, outputIndex)) {
      StrView delta = Json_GetStr(event, "delta");
      StrBuf_Append(&slot->Value, delta);
      WireStream_Emit(b, StreamEventKind::TextDelta, slot->ContentIndex, delta);
    }
  } else if (Eq(type, "response.reasoning_summary_text.delta") ||
             Eq(type, "response.reasoning_text.delta")) {
    if (ResponsesSlot* slot = FindSlot(state, outputIndex)) {
      StrView delta = Json_GetStr(event, "delta");
      StrBuf_Append(&slot->Value, delta);
      WireStream_Emit(b, StreamEventKind::ThinkingDelta, slot->ContentIndex,
                      delta);
    }
  } else if (Eq(type, "response.reasoning_summary_part.done")) {
    ResponsesSlot* slot = FindSlot(state, outputIndex);
    if (slot && slot->Value.Length) {
      StrBuf_AppendCStr(&slot->Value, "\n\n");
      WireStream_Emit(b, StreamEventKind::ThinkingDelta, slot->ContentIndex,
                      SVL("\n\n"));
    }
  } else if (Eq(type, "response.function_call_arguments.delta")) {
    if (ResponsesSlot* slot = FindSlot(state, outputIndex)) {
      StrView delta = Json_GetStr(event, "delta");
      StrBuf_Append(&slot->Value, delta);
      WireStream_Emit(b, StreamEventKind::ToolCallDelta, slot->ContentIndex,
                      delta);
    }
  } else if (Eq(type, "response.function_call_arguments.done")) {
    ResponsesSlot* slot = FindSlot(state, outputIndex);
    StrView arguments = Json_GetStr(event, "arguments");
    if (slot && arguments.Length) {
      StrBuf_Clear(&slot->Value);
      StrBuf_Append(&slot->Value, arguments);
    }
  } else if (Eq(type, "response.output_item.done")) {
    JsonValue* item = Json_Get(event, "item");
    ResponsesSlot* slot = FindSlot(state, outputIndex);
    if (!slot) slot = StartSlot(state, outputIndex, item);
    CloseSlot(state, slot, item);
  } else if (Eq(type, "response.completed") || Eq(type, "response.incomplete")) {
    JsonValue* response = Json_Get(event, "response");
    ReadUsage(b, response);
    b->SawTerminal = true;
    if (Eq(type, "response.incomplete")) {
      StrView reason =
          Json_GetStr(Json_Get(response, "incomplete_details"), "reason");
      if (Eq(reason, "max_output_tokens"))
        b->Stop = StopReason::Length;
      else
        WireStream_SetError(
            b, reason.Length ? reason : SVL("the response was incomplete"));
    } else {
      b->Stop = b->SawTool ? StopReason::ToolUse : StopReason::Stop;
    }
  } else if (Eq(type, "response.failed")) {
    JsonValue* response = Json_Get(event, "response");
    ReadUsage(b, response);
    StrView message = Json_GetStr(Json_Get(response, "error"), "message");
    if (!message.Length)
      message = Json_GetStr(Json_Get(response, "incomplete_details"), "reason");
    b->SawTerminal = true;
    WireStream_SetError(b, message, event);
  } else if (Eq(type, "error")) {
    StrView message = Json_GetStr(event, "message");
    if (!message.Length) message = Json_GetStr(Json_Get(event, "error"), "message");
    WireStream_SetError(b, message, event);
  }
  WireStream_ResetEvent(b);
}

WireParseResult Responses_Finish(void* rawState) {
  ResponsesParser* state = (ResponsesParser*)rawState;
  if (state && !state->Base.Finished) {
    state->Base.Finished = true;
    if (state->Base.Msg) {
      for (u32 i = 0; i < state->Slots.Count; i++)
        CloseSlot(state, &state->Slots.Data[i], nullptr);
    }
  }
  return WireStream_ToResult(state ? &state->Base : nullptr);
}

WireRequest Responses_BuildRequest(Arena* arena, const Model* model,
                                   const LlmContext* context,
                                   const StreamOptions* options,
                                   StrView baseUrl, const ProviderAuth* auth) {
  WireRequest req = {};
  req.Method = SVL("POST");
  bool codex = IsCodexEndpoint(model->Provider, baseUrl);
  bool openrouter = IsOpenRouterEndpoint(model->Provider, baseUrl);

  if (codex && (!auth || !auth->AccountId.Length)) {
    req.Error = SVL("ChatGPT account ID is missing; sign in again with /auth");
    return req;
  }

  req.Url = codex ? Wire_CodexUrl(arena, baseUrl, "responses")
                  : Wire_VersionedUrl(arena, baseUrl, "responses");

  ModelRequestProfile profile = Model_ResolveRequestProfile(
      model, options ? options->Profile : ModelRequestProfile{});
  LlmRequestControls request =
      options ? options->Request : LlmRequestControls{};
  StrView cacheKey = Wire_NormalizeCacheKey(request.PromptCacheKey);

  WireHeader* headers = ArenaPushArray(arena, WireHeader, 10);
  u32 hc = 0;
  headers[hc++] = {SVL("content-type"), SVL("application/json")};
  headers[hc++] = {SVL("accept"), SVL("text/event-stream")};
  if (auth && auth->Token.Length)
    headers[hc++] = {SVL("authorization"),
                     Wire_FormatBearer(arena, auth->Token)};
  if (codex) {
    headers[hc++] = {SVL("chatgpt-account-id"), auth->AccountId};
    headers[hc++] = {SVL("OpenAI-Beta"), SVL("responses=experimental")};
    headers[hc++] = {SVL("originator"), SVL("clippi")};
    if (cacheKey.Length) {
      headers[hc++] = {SVL("session-id"), cacheKey};
      headers[hc++] = {SVL("thread-id"), cacheKey};
    }
  } else if (openrouter) {
    headers[hc++] = {SVL("HTTP-Referer"),
                     SVL("https://github.com/rodrigonso/clippi")};
    headers[hc++] = {SVL("X-Title"), SVL("Clippi")};
  }
  req.Headers = headers;
  req.HeaderCount = hc;

  StrBuf out = StrBuf_Make(arena, Wire_EstimateRequestBytes(context));
  StrBuf_AppendCStr(&out, "{\"model\":");
  Json_WriteString(&out, model->Id);
  StrBuf_AppendCStr(&out, ",\"store\":false,\"stream\":true");

  if (context->SystemPrompt.Length) {
    StrBuf_AppendCStr(&out, ",\"instructions\":");
    Json_WriteString(&out, context->SystemPrompt);
  } else if (codex) {
    StrBuf_AppendCStr(&out,
                      ",\"instructions\":\"You are a helpful assistant.\"");
  }

  u32 maxTokens = Wire_EffectiveMaxTokens(model, options, 0);
  if (maxTokens && !codex) {
    StrBuf_AppendCStr(&out, ",\"max_output_tokens\":");
    StrBuf_AppendU64(&out, maxTokens);
  }

  if (profile.Effort != ModelEffort::None) {
    ModelEffort wireEffort =
        profile.Effort == ModelEffort::Ultra && !codex ? ModelEffort::Max
                                                       : profile.Effort;
    StrBuf_AppendCStr(&out, ",\"reasoning\":{\"effort\":");
    Json_WriteString(&out, ModelEffort_Name(wireEffort));
    StrBuf_AppendCStr(&out, ",\"summary\":\"auto\"}");
  }

  StrBuf_AppendCStr(&out, ",\"include\":[\"reasoning.encrypted_content\"],");
  if (request.ToolChoice == LlmToolChoice::NamedFunction) {
    StrBuf_AppendCStr(&out, "\"tool_choice\":{\"type\":\"function\",\"name\":");
    Json_WriteString(&out, request.ToolName);
    StrBuf_AppendChar(&out, '}');
  } else {
    StrBuf_AppendCStr(&out, "\"tool_choice\":\"auto\"");
  }
  StrBuf_AppendCStr(&out, request.DisableParallelToolCalls
                              ? ",\"parallel_tool_calls\":false"
                              : ",\"parallel_tool_calls\":true");
  if (cacheKey.Length) {
    StrBuf_AppendCStr(&out, ",\"prompt_cache_key\":");
    Json_WriteString(&out, cacheKey);
  }

  if (context->ToolCount) {
    StrBuf_AppendCStr(&out, ",\"tools\":[");
    for (u32 i = 0; i < context->ToolCount; i++) {
      if (i) StrBuf_AppendChar(&out, ',');
      const ToolDef* tool = &context->Tools[i];
      StrBuf_AppendCStr(&out, "{\"type\":\"function\",\"name\":");
      Json_WriteString(&out, tool->Name);
      StrBuf_AppendCStr(&out, ",\"description\":");
      Json_WriteString(&out, tool->Description);
      StrBuf_AppendCStr(&out, ",\"parameters\":");
      Wire_WriteCanonicalObject(&out, tool->ParamsJsonSchema,
                                SVL("{\"type\":\"object\",\"properties\":{}}"));
      StrBuf_AppendCStr(&out, request.StrictTools ? ",\"strict\":true}"
                                                  : ",\"strict\":false}");
    }
    StrBuf_AppendChar(&out, ']');
  }

  StrBuf_AppendCStr(&out, ",\"input\":[");
  bool first = true;
  for (u32 i = 0; i < context->MessageCount; i++) {
    const Message* message = &context->Messages[i];
    if (message->Kind == Role::User) {
      if (!first) StrBuf_AppendChar(&out, ',');
      first = false;
      StrBuf_AppendCStr(
          &out, "{\"type\":\"message\",\"role\":\"user\",\"content\":[");
      WriteUserContent(&out, arena, message);
      StrBuf_AppendCStr(&out, "]}");
    } else if (message->Kind == Role::Assistant) {
      if (Wire_AssistantIsSendable(message))
        WriteAssistantItems(&out, arena, model, message, i, &first);
    } else if (message->Kind == Role::ToolResult) {
      if (!first) StrBuf_AppendChar(&out, ',');
      first = false;
      StrBuf_AppendCStr(&out,
                        "{\"type\":\"function_call_output\",\"call_id\":");
      Json_WriteString(&out, Wire_SanitizeToolId(arena, message->ToolCallId, 64));
      StrBuf_AppendCStr(&out, ",\"output\":");
      Json_WriteString(&out, Wire_JoinMessageText(arena, message));
      StrBuf_AppendChar(&out, '}');
    }
  }
  StrBuf_AppendCStr(&out, "]}");
  req.Body = StrBuf_View(&out);
  return req;
}

WireStreamParser Responses_BeginStream(Arena* arena, const Model*,
                                       Message* message, StreamSink sink) {
  ResponsesParser* state = ArenaPushStruct(arena, ResponsesParser);
  *state = {};
  WireStream_Init(&state->Base, arena, message, sink);
  state->Slots = Array_Make<ResponsesSlot>(arena, 8);
  return {state, Responses_FeedEvent, Responses_Finish};
}

WireModelsRequest Responses_BuildModelsRequest(Arena* arena,
                                               StrView providerId,
                                               StrView baseUrl,
                                               const ProviderAuth* auth,
                                               StrView clientVersion) {
  WireModelsRequest req = {};
  bool codex = IsCodexEndpoint(providerId, baseUrl);
  if (codex && (!auth || !auth->AccountId.Length)) {
    req.Error = SVL("ChatGPT account ID is missing; sign in again with /auth");
    return req;
  }
  req.Supported = true;
  if (codex) {
    StrView ver = clientVersion.Length ? clientVersion
                                       : SV(WIRE_CODEX_CLIENT_VERSION);
    StrBuf path = StrBuf_Make(arena, ver.Length + 32);
    StrBuf_AppendCStr(&path, "models?client_version=");
    StrBuf_Append(&path, ver);
    req.Url = Wire_CodexUrl(arena, baseUrl, StrBuf_CStr(&path));
  } else {
    req.Url = Wire_VersionedUrl(arena, baseUrl, "models");
  }

  WireHeader* headers = ArenaPushArray(arena, WireHeader, 6);
  u32 hc = 0;
  headers[hc++] = {SVL("accept"), SVL("application/json")};
  if (auth && auth->Token.Length)
    headers[hc++] = {SVL("authorization"),
                     Wire_FormatBearer(arena, auth->Token)};
  if (codex) {
    headers[hc++] = {SVL("chatgpt-account-id"), auth->AccountId};
    headers[hc++] = {SVL("originator"), SVL("clippi")};
  }
  req.Headers = headers;
  req.HeaderCount = hc;
  return req;
}

bool Responses_ParseModels(Arena* arena, StrView providerId, StrView baseUrl,
                           StrView responseBody, ProviderModelList* out) {
  if (!IsCodexEndpoint(providerId, baseUrl)) {
    return Wire_ParseOpenAIModels(
        arena, WireApi::OpenAIResponses, providerId, baseUrl, responseBody,
        IsOpenRouterEndpoint(providerId, baseUrl), out);
  }

  JsonValue* values = Wire_OpenModelsArray(arena, responseBody, "models", out);
  if (!values) return false;
  f64* priorities =
      values->Count ? ArenaPushArray(arena, f64, values->Count) : nullptr;
  for (u32 i = 0; i < values->Count; i++) {
    JsonValue* value = values->Items[i];
    if (!Json_IsObject(value)) {
      out->Error = SVL("the models response contains a non-object model");
      return false;
    }
    StrView slug = Json_GetStr(value, "slug");
    if (!slug.Length) {
      out->Error = SVL("the models response contains a model without a slug");
      return false;
    }
    if (!Eq(Json_GetStr(value, "visibility"), "list")) continue;

    Model model = Wire_MakeListedModel(
        arena, slug, Json_GetStr(value, "display_name"), providerId, baseUrl,
        WireApi::OpenAIResponses);
    model.ContextWindow = Wire_JsonU32(value, "context_window");
    JsonValue* inMod = Json_Get(value, "input_modalities");
    if (Json_IsArray(inMod)) {
      model.Vision = Wire_JsonArrayHasString(inMod, "image")
                         ? ModelVision::Supported
                         : ModelVision::Unsupported;
    }
    JsonValue* levels = Json_Get(value, "supported_reasoning_levels");
    if (Json_IsArray(levels)) {
      for (u32 l = 0; l < levels->Count; l++) {
        JsonValue* entry = levels->Items[l];
        StrView name =
            Json_IsString(entry) ? entry->Str : Json_GetStr(entry, "effort");
        ModelEffort effort = ModelEffort::None;
        if (ModelEffort_Parse(name, &effort))
          model.EffortMask |= ModelEffort_Bit(effort);
      }
    }
    model.Reasoning = model.EffortMask != 0;
    ModelEffort def = ModelEffort::None;
    if (ModelEffort_Parse(Json_GetStr(value, "default_reasoning_level"), &def) &&
        Model_SupportsEffort(&model, def)) {
      model.DefaultEffort = def;
    } else if (model.EffortMask) {
      model.DefaultEffort = Wire_DefaultEffortForMask(model.EffortMask);
    }

    f64 priority = Json_GetNum(value, "priority", 0);
    u32 at = out->Count;
    while (at && priorities[at - 1] > priority) {
      out->Models[at] = out->Models[at - 1];
      priorities[at] = priorities[at - 1];
      at--;
    }
    out->Models[at] = model;
    priorities[at] = priority;
    out->Count++;
  }
  out->Status = ProviderModelListStatus::Success;
  return true;
}

const WireAdapter kResponsesAdapter = {
    WireApi::OpenAIResponses,
    Responses_BuildRequest,
    Responses_BeginStream,
    Responses_BuildModelsRequest,
    Responses_ParseModels,
};

}

const WireAdapter* Wire_ResponsesAdapter() { return &kResponsesAdapter; }
