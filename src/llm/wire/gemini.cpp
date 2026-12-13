#include "llm/wire/wire.h"

#include <string.h>

#include "json/json.h"

namespace {

bool Eq(StrView value, const char* expected) {
  return StrView_EqCStr(value, expected);
}

u32 GeminiThinkingBudget(ModelEffort effort) {
  switch (effort) {
    case ModelEffort::Low: return 2048;
    case ModelEffort::Medium: return 8192;
    case ModelEffort::High: return 24576;
    case ModelEffort::XHigh:
    case ModelEffort::Max:
    case ModelEffort::Ultra: return 32768;
    case ModelEffort::None: return 0;
  }
  return 0;
}

StrView GeminiUrl(Arena* arena, StrView baseUrl, StrView suffix) {
  StrView base = Wire_TrimTrailingSlash(baseUrl);
  StrBuf url = StrBuf_Make(arena, base.Length + suffix.Length + 16);
  StrBuf_Append(&url, base);
  if (!StrView_EndsWith(base, SVL("/v1beta")) &&
      !StrView_EndsWith(base, SVL("/v1")) &&
      !StrView_EndsWith(base, SVL("/v1alpha"))) {
    StrBuf_AppendCStr(&url, "/v1beta");
  }
  StrBuf_Append(&url, suffix);
  return StrBuf_View(&url);
}

void WriteUserParts(StrBuf* out, const Message* message, bool* wroteAny) {
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* c = &message->Content.Data[i];
    if (c->Kind != ContentKind::Text && c->Kind != ContentKind::Image) continue;
    if (*wroteAny) StrBuf_AppendChar(out, ',');
    *wroteAny = true;
    if (c->Kind == ContentKind::Text) {
      StrBuf_AppendCStr(out, "{\"text\":");
      Json_WriteString(out, c->Text);
      StrBuf_AppendChar(out, '}');
    } else {
      StrBuf_AppendCStr(out, "{\"inlineData\":{\"mimeType\":");
      Json_WriteString(out, c->ImageMimeType);
      StrBuf_AppendCStr(out, ",\"data\":");
      Json_WriteString(out, c->ImageData);
      StrBuf_AppendCStr(out, "}}");
    }
  }
}

void WriteFunctionResponsePart(StrBuf* out, Arena* arena,
                               const Message* message, bool* wroteAny) {
  if (*wroteAny) StrBuf_AppendChar(out, ',');
  *wroteAny = true;
  StrBuf_AppendCStr(out, "{\"functionResponse\":{\"name\":");
  Json_WriteString(out, message->ToolName);
  if (message->ToolCallId.Length) {
    StrBuf_AppendCStr(out, ",\"id\":");
    Json_WriteString(out, Wire_SanitizeToolId(arena, message->ToolCallId, 64));
  }
  StrBuf_AppendCStr(out, message->IsError ? ",\"response\":{\"error\":"
                                          : ",\"response\":{\"output\":");
  Json_WriteString(out, Wire_JoinMessageText(arena, message));
  StrBuf_AppendCStr(out, "}}}");
}

bool WriteModelTurn(StrBuf* out, Arena* arena, const Model* model,
                    const Message* message) {
  bool replayable = Wire_SignaturesReplayable(message, model);
  StrBuf parts = StrBuf_Make(arena, 512);
  bool first = true;
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* c = &message->Content.Data[i];
    if (c->Kind == ContentKind::Thinking) {
      if (!replayable || !c->Signature.Length) continue;
      if (!first) StrBuf_AppendChar(&parts, ',');
      first = false;
      StrBuf_AppendCStr(&parts, "{\"thought\":true,\"text\":");
      Json_WriteString(&parts, c->Text);
      StrBuf_AppendCStr(&parts, ",\"thoughtSignature\":");
      Json_WriteString(&parts, c->Signature);
      StrBuf_AppendChar(&parts, '}');
    } else if (c->Kind == ContentKind::Text && c->Text.Length) {
      if (!first) StrBuf_AppendChar(&parts, ',');
      first = false;
      StrBuf_AppendCStr(&parts, "{\"text\":");
      Json_WriteString(&parts, c->Text);
      if (replayable && c->Signature.Length) {
        StrBuf_AppendCStr(&parts, ",\"thoughtSignature\":");
        Json_WriteString(&parts, c->Signature);
      }
      StrBuf_AppendChar(&parts, '}');
    } else if (c->Kind == ContentKind::ToolCall) {
      if (!first) StrBuf_AppendChar(&parts, ',');
      first = false;
      StrBuf_AppendCStr(&parts, "{\"functionCall\":{\"name\":");
      Json_WriteString(&parts, c->ToolName);
      if (c->ToolId.Length) {
        StrBuf_AppendCStr(&parts, ",\"id\":");
        Json_WriteString(&parts, Wire_SanitizeToolId(arena, c->ToolId, 64));
      }
      StrBuf_AppendCStr(&parts, ",\"args\":");
      Wire_WriteCanonicalObject(&parts, c->ToolArgsJson, SVL("{}"));
      StrBuf_AppendChar(&parts, '}');
      if (replayable && c->Signature.Length) {
        StrBuf_AppendCStr(&parts, ",\"thoughtSignature\":");
        Json_WriteString(&parts, c->Signature);
      }
      StrBuf_AppendChar(&parts, '}');
    }
  }
  if (first) return false;
  StrBuf_AppendCStr(out, "{\"role\":\"model\",\"parts\":[");
  StrBuf_Append(out, StrBuf_View(&parts));
  StrBuf_AppendCStr(out, "]}");
  return true;
}

struct GeminiParser {
  WireStreamBase Base;
  WireTextBlock Text;
  WireTextBlock Thinking;
  u32 NextCallNumber;
};

void Gemini_FeedEvent(void* rawState, StrView, StrView data) {
  GeminiParser* state = (GeminiParser*)rawState;
  WireStreamBase* b = &state->Base;
  JsonValue* root = WireStream_ParseEvent(b, data);
  if (!root) return;

  JsonValue* err = Json_Get(root, "error");
  if (Json_IsObject(err)) {
    WireStream_SetError(b, Json_GetStr(err, "message"));
    WireStream_ResetEvent(b);
    return;
  }

  JsonValue* usage = Json_Get(root, "usageMetadata");
  if (Json_IsObject(usage)) {
    u32 prompt = Wire_JsonU32(usage, "promptTokenCount");
    u32 cached = Wire_JsonU32(usage, "cachedContentTokenCount");
    u32 cand = Wire_JsonU32(usage, "candidatesTokenCount");
    u32 thoughts = Wire_JsonU32(usage, "thoughtsTokenCount");
    b->Use.CacheRead = cached;
    b->Use.Input = prompt >= cached ? prompt - cached : prompt;
    b->Use.Output = cand + thoughts;
    b->Use.Reasoning = thoughts;
    b->Use.TotalTokens = Wire_JsonU32(usage, "totalTokenCount");
    if (!b->Use.TotalTokens) b->Use.TotalTokens = prompt + cand + thoughts;
  }

  JsonValue* candidates = Json_Get(root, "candidates");
  if (Json_IsArray(candidates) && candidates->Count) {
    JsonValue* cand = candidates->Items[0];
    JsonValue* parts = Json_Get(Json_Get(cand, "content"), "parts");
    if (Json_IsArray(parts)) {
      for (u32 i = 0; i < parts->Count; i++) {
        JsonValue* part = parts->Items[i];
        if (!Json_IsObject(part)) continue;
        bool isThought = Json_GetBool(part, "thought", false);
        StrView sig = Json_GetStr(part, "thoughtSignature");

        JsonValue* fnCall = Json_Get(part, "functionCall");
        if (Json_IsObject(fnCall)) {
          WireTextBlock_Close(b, &state->Thinking, true);
          WireTextBlock_Close(b, &state->Text, false);
          StrView name = Json_GetStr(fnCall, "name");
          StrView callId = Json_GetStr(fnCall, "id");
          if (!callId.Length) {
            StrBuf gen = StrBuf_Make(b->Mem, 32);
            StrBuf_AppendCStr(&gen, "call_gemini_");
            StrBuf_AppendU64(&gen, ++state->NextCallNumber);
            callId = StrBuf_View(&gen);
          } else {
            callId = StrView_Dup(b->Mem, callId);
          }
          StrBuf argsBuf = StrBuf_Make(b->Mem, 128);
          JsonValue* argsVal = Json_Get(fnCall, "args");
          if (Json_IsObject(argsVal))
            Json_WriteValue(&argsBuf, argsVal);
          else
            StrBuf_AppendCStr(&argsBuf, "{}");

          u32 idx = b->Msg->Content.Count;
          Content call = Content_ToolCall(callId, StrView_Dup(b->Mem, name),
                                          StrBuf_View(&argsBuf));
          if (sig.Length) call.Signature = StrView_Dup(b->Mem, sig);
          Array_Push(&b->Msg->Content, call);
          b->SawTool = true;
          WireStream_Emit(b, StreamEventKind::ToolCallStart, idx);
          WireStream_Emit(b, StreamEventKind::ToolCallDelta, idx,
                          call.ToolArgsJson);
          WireStream_Emit(b, StreamEventKind::ToolCallEnd, idx);
          continue;
        }

        StrView text = Json_GetStr(part, "text");
        if (isThought) {
          WireTextBlock_Close(b, &state->Text, false);
          WireTextBlock_Append(b, &state->Thinking, true, text, sig);
        } else if (text.Length || sig.Length) {
          WireTextBlock_Close(b, &state->Thinking, true);
          WireTextBlock_Append(b, &state->Text, false, text, sig);
        }
      }
    }

    StrView finishReason = Json_GetStr(cand, "finishReason");
    if (finishReason.Length) {
      b->SawTerminal = true;
      if (Eq(finishReason, "MAX_TOKENS"))
        b->Stop = StopReason::Length;
      else if (Eq(finishReason, "STOP"))
        b->Stop = b->SawTool ? StopReason::ToolUse : StopReason::Stop;
      else
        WireStream_SetError(b, finishReason);
    }
  }
  WireStream_ResetEvent(b);
}

WireParseResult Gemini_Finish(void* rawState) {
  GeminiParser* state = (GeminiParser*)rawState;
  if (state && !state->Base.Finished) {
    WireStreamBase* b = &state->Base;
    b->Finished = true;
    WireTextBlock_Close(b, &state->Thinking, true);
    WireTextBlock_Close(b, &state->Text, false);
    if (!b->SawError && b->SawTool && b->Stop == StopReason::Stop)
      b->Stop = StopReason::ToolUse;
  }
  return WireStream_ToResult(state ? &state->Base : nullptr);
}

WireRequest Gemini_BuildRequest(Arena* arena, const Model* model,
                                const LlmContext* context,
                                const StreamOptions* options, StrView baseUrl,
                                const ProviderAuth* auth) {
  WireRequest req = {};
  req.Method = SVL("POST");
  StrBuf suffix = StrBuf_Make(arena, model->Id.Length + 40);
  StrBuf_AppendCStr(&suffix, "/models/");
  StrBuf_Append(&suffix, model->Id);
  StrBuf_AppendCStr(&suffix, ":streamGenerateContent?alt=sse");
  req.Url = GeminiUrl(arena, baseUrl, StrBuf_View(&suffix));

  WireHeader* headers = ArenaPushArray(arena, WireHeader, 4);
  u32 hc = 0;
  headers[hc++] = {SVL("content-type"), SVL("application/json")};
  headers[hc++] = {SVL("accept"), SVL("text/event-stream")};
  if (auth && auth->Token.Length)
    headers[hc++] = {SVL("x-goog-api-key"), auth->Token};
  req.Headers = headers;
  req.HeaderCount = hc;

  ModelRequestProfile profile = Model_ResolveRequestProfile(
      model, options ? options->Profile : ModelRequestProfile{});
  LlmRequestControls request =
      options ? options->Request : LlmRequestControls{};

  StrBuf out = StrBuf_Make(arena, Wire_EstimateRequestBytes(context));
  StrBuf_AppendChar(&out, '{');
  bool firstField = true;

  if (context->SystemPrompt.Length) {
    StrBuf_AppendCStr(&out, "\"systemInstruction\":{\"parts\":[{\"text\":");
    Json_WriteString(&out, context->SystemPrompt);
    StrBuf_AppendCStr(&out, "}]}");
    firstField = false;
  }

  u32 maxTokens = Wire_EffectiveMaxTokens(model, options, 0);
  u32 thinkingBudget = profile.Effort != ModelEffort::None
                           ? GeminiThinkingBudget(profile.Effort)
                           : 0;
  if (maxTokens || thinkingBudget) {
    if (!firstField) StrBuf_AppendChar(&out, ',');
    firstField = false;
    StrBuf_AppendCStr(&out, "\"generationConfig\":{");
    if (maxTokens) {
      StrBuf_AppendCStr(&out, "\"maxOutputTokens\":");
      StrBuf_AppendU64(&out, maxTokens);
    }
    if (thinkingBudget) {
      if (maxTokens) StrBuf_AppendChar(&out, ',');
      StrBuf_AppendCStr(&out,
                        "\"thinkingConfig\":{\"includeThoughts\":true,"
                        "\"thinkingBudget\":");
      StrBuf_AppendU64(&out, thinkingBudget);
      StrBuf_AppendChar(&out, '}');
    }
    StrBuf_AppendChar(&out, '}');
  }

  if (context->ToolCount) {
    if (!firstField) StrBuf_AppendChar(&out, ',');
    firstField = false;
    StrBuf_AppendCStr(&out, "\"tools\":[{\"functionDeclarations\":[");
    for (u32 i = 0; i < context->ToolCount; i++) {
      if (i) StrBuf_AppendChar(&out, ',');
      const ToolDef* tool = &context->Tools[i];
      StrBuf_AppendCStr(&out, "{\"name\":");
      Json_WriteString(&out, tool->Name);
      StrBuf_AppendCStr(&out, ",\"description\":");
      Json_WriteString(&out, tool->Description);
      StrBuf_AppendCStr(&out, ",\"parametersJsonSchema\":");
      Wire_WriteCanonicalObject(&out, tool->ParamsJsonSchema,
                                SVL("{\"type\":\"object\",\"properties\":{}}"));
      StrBuf_AppendChar(&out, '}');
    }
    StrBuf_AppendCStr(&out, "]}]");

    if (request.ToolChoice == LlmToolChoice::NamedFunction) {
      StrBuf_AppendCStr(
          &out,
          ",\"toolConfig\":{\"functionCallingConfig\":{\"mode\":\"ANY\","
          "\"allowedFunctionNames\":[");
      Json_WriteString(&out, request.ToolName);
      StrBuf_AppendCStr(&out, "]}}");
    }
  }

  if (!firstField) StrBuf_AppendChar(&out, ',');
  StrBuf_AppendCStr(&out, "\"contents\":[");
  bool firstMsg = true;
  for (u32 i = 0; i < context->MessageCount;) {
    const Message* msg = &context->Messages[i];
    if (msg->Kind == Role::Assistant) {
      if (Wire_AssistantIsSendable(msg)) {
        StrBuf turn = StrBuf_Make(arena, 512);
        if (WriteModelTurn(&turn, arena, model, msg)) {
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
    StrBuf parts = StrBuf_Make(arena, 512);
    bool wroteAny = false;
    for (u32 k = groupStart; k < i; k++) {
      const Message* part = &context->Messages[k];
      if (part->Kind == Role::ToolResult)
        WriteFunctionResponsePart(&parts, arena, part, &wroteAny);
      else
        WriteUserParts(&parts, part, &wroteAny);
    }
    if (wroteAny) {
      if (!firstMsg) StrBuf_AppendChar(&out, ',');
      firstMsg = false;
      StrBuf_AppendCStr(&out, "{\"role\":\"user\",\"parts\":[");
      StrBuf_Append(&out, StrBuf_View(&parts));
      StrBuf_AppendCStr(&out, "]}");
    }
  }
  StrBuf_AppendCStr(&out, "]}");
  req.Body = StrBuf_View(&out);
  return req;
}

WireStreamParser Gemini_BeginStream(Arena* arena, const Model*,
                                    Message* message, StreamSink sink) {
  GeminiParser* state = ArenaPushStruct(arena, GeminiParser);
  *state = {};
  WireStream_Init(&state->Base, arena, message, sink);
  return {state, Gemini_FeedEvent, Gemini_Finish};
}

WireModelsRequest Gemini_BuildModelsRequest(Arena* arena, StrView,
                                            StrView baseUrl,
                                            const ProviderAuth* auth,
                                            StrView) {
  WireModelsRequest req = {};
  req.Supported = true;
  req.Url = GeminiUrl(arena, baseUrl, SVL("/models?pageSize=1000"));
  WireHeader* headers = ArenaPushArray(arena, WireHeader, 4);
  u32 hc = 0;
  headers[hc++] = {SVL("accept"), SVL("application/json")};
  if (auth && auth->Token.Length)
    headers[hc++] = {SVL("x-goog-api-key"), auth->Token};
  req.Headers = headers;
  req.HeaderCount = hc;
  return req;
}

bool Gemini_ParseModels(Arena* arena, StrView providerId, StrView baseUrl,
                        StrView responseBody, ProviderModelList* out) {
  JsonValue* values = Wire_OpenModelsArray(arena, responseBody, "models", out);
  if (!values) return false;
  for (u32 i = 0; i < values->Count; i++) {
    JsonValue* v = values->Items[i];
    if (!Json_IsObject(v)) continue;
    JsonValue* methods = Json_Get(v, "supportedGenerationMethods");
    if (Json_IsArray(methods) &&
        !Wire_JsonArrayHasString(methods, "generateContent"))
      continue;

    StrView id = Json_GetStr(v, "name");
    if (StrView_StartsWith(id, SVL("models/"))) {
      id.Data += 7;
      id.Length -= 7;
    }
    if (!id.Length) continue;

    Model model = Wire_MakeListedModel(arena, id, Json_GetStr(v, "displayName"),
                                       providerId, baseUrl,
                                       WireApi::GoogleGemini);
    model.ContextWindow = Wire_JsonU32(v, "inputTokenLimit");
    model.MaxTokens = Wire_JsonU32(v, "outputTokenLimit");
    if (Json_GetBool(v, "thinking", false) ||
        StrView_Contains(id, "gemini-2.5") ||
        StrView_Contains(id, "gemini-3")) {
      model.Reasoning = true;
      model.EffortMask = MODEL_EFFORT_STANDARD_MASK;
      model.DefaultEffort = ModelEffort::Medium;
    }
    out->Models[out->Count++] = model;
  }
  out->Status = ProviderModelListStatus::Success;
  return true;
}

const WireAdapter kGeminiAdapter = {
    WireApi::GoogleGemini,
    Gemini_BuildRequest,
    Gemini_BeginStream,
    Gemini_BuildModelsRequest,
    Gemini_ParseModels,
};

}

const WireAdapter* Wire_GeminiAdapter() { return &kGeminiAdapter; }
