#include "base/arena.h"
#include "base/array.h"
#include "base/str.h"
#include "check.h"
#include "json/json.h"
#include "llm/sse.h"
#include "llm/wire/wire.h"

namespace {

struct CapturedSseEvent {
  StrView Name;
  StrView Data;
};

struct SseCapture {
  Arena* Mem;
  Array<CapturedSseEvent> Events;
};

void OnSseEvent(void* user, StrView eventName, StrView data) {
  SseCapture* cap = (SseCapture*)user;
  CapturedSseEvent ev = {StrView_Dup(cap->Mem, eventName),
                         StrView_Dup(cap->Mem, data)};
  Array_Push(&cap->Events, ev);
}

struct StreamCapture {
  u32 TextDeltas;
  u32 ThinkingDeltas;
  u32 ToolCallStarts;
  u32 ToolCallDeltas;
  u32 ToolCallEnds;
};

void OnStreamEvent(void* user, const StreamEvent& ev) {
  StreamCapture* cap = (StreamCapture*)user;
  switch (ev.Kind) {
    case StreamEventKind::TextDelta: cap->TextDeltas++; break;
    case StreamEventKind::ThinkingDelta: cap->ThinkingDeltas++; break;
    case StreamEventKind::ToolCallStart: cap->ToolCallStarts++; break;
    case StreamEventKind::ToolCallDelta: cap->ToolCallDeltas++; break;
    case StreamEventKind::ToolCallEnd: cap->ToolCallEnds++; break;
    default: break;
  }
}

bool FindHeader(const WireHeader* headers, u32 count, const char* name, StrView* outValue) {
  for (u32 i = 0; i < count; i++) {
    if (StrView_EqInsensitiveAscii(headers[i].Name, SV(name))) {
      if (outValue) *outValue = headers[i].Value;
      return true;
    }
  }
  return false;
}

void FeedWireSse(Arena* a, const WireStreamParser* wp, StrView rawSse, u32 chunkSize) {
  struct Bridge {
    const WireStreamParser* Parser;
  } bridge = {wp};
  SseParser sse = {};
  SseParser_Init(&sse, a, &bridge, [](void* user, StrView eventName, StrView data) {
    Bridge* b = (Bridge*)user;
    b->Parser->FeedEvent(b->Parser->State, eventName, data);
  });
  for (u32 off = 0; off < rawSse.Length; off += chunkSize) {
    u32 n = rawSse.Length - off;
    if (n > chunkSize) n = chunkSize;
    SseParser_Feed(&sse, {rawSse.Data + off, n});
  }
  SseParser_Finish(&sse);
}

LlmContext MakeSampleContext(Arena* a, WireApi prevWire, StrView prevProvider,
                             StrView prevModel, StrView prevSig) {
  Message* msgs = (Message*)ArenaAlloc(a, sizeof(Message) * 3, alignof(Message));
  msgs[0] = Message_User(a, SVL("Inspect the repo."));

  msgs[1] = Message_AssistantEmpty(a);
  msgs[1].Wire = prevWire;
  msgs[1].Provider = prevProvider;
  msgs[1].Model = prevModel;
  Content thinking = Content_Thinking(SVL("Let me inspect."));
  thinking.Signature = prevSig;
  Array_Push(&msgs[1].Content, thinking);
  Array_Push(&msgs[1].Content, Content_Text(SVL("Checking now.")));
  Array_Push(&msgs[1].Content,
             Content_ToolCall(SVL("call_1"), SVL("shell"), SVL("{\"command\":\"ls\"}")));

  msgs[2] = Message_ToolResult(a, SVL("call_1"), SVL("shell"), SVL("README.md\n"), false);

  ToolDef* tools = (ToolDef*)ArenaAlloc(a, sizeof(ToolDef), alignof(ToolDef));
  tools[0].Name = SVL("shell");
  tools[0].Description = SVL("Run a shell command");
  tools[0].ParamsJsonSchema =
      SVL("{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"}},\"required\":[\"command\"]}");

  LlmContext ctx = {};
  ctx.SystemPrompt = SVL("You are a helpful coding assistant.");
  ctx.Messages = msgs;
  ctx.MessageCount = 3;
  ctx.Tools = tools;
  ctx.ToolCount = 1;
  return ctx;
}

void TestSseParser() {
  Arena a = ArenaCreate();
  SseCapture cap = {};
  cap.Mem = &a;
  cap.Events = Array_Make<CapturedSseEvent>(&a, 8);

  SseParser parser = {};
  SseParser_Init(&parser, &a, &cap, OnSseEvent);
  StrView raw = SVL(
      ": keep-alive comment\r\n"
      "event: message_start\r\n"
      "data: {\"a\":1}\r\n"
      "\r\n"
      "data: line1\n"
      "data: line2\n"
      "\n"
      "event: done\n"
      "data: [DONE]");
  for (u32 i = 0; i < raw.Length; i += 3) {
    u32 n = raw.Length - i < 3 ? raw.Length - i : 3;
    SseParser_Feed(&parser, {raw.Data + i, n});
  }
  SseParser_Finish(&parser);

  CHECK(cap.Events.Count == 3);
  if (cap.Events.Count == 3) {
    CHECK_ALL(StrView_EqCStr(cap.Events.Data[0].Name, "message_start"),
              StrView_EqCStr(cap.Events.Data[0].Data, "{\"a\":1}"),
              cap.Events.Data[1].Name.Length == 0,
              StrView_EqCStr(cap.Events.Data[1].Data, "line1\nline2"),
              StrView_EqCStr(cap.Events.Data[2].Name, "done"),
              StrView_EqCStr(cap.Events.Data[2].Data, "[DONE]"));
  }
  ArenaRelease(&a);
}

void TestResponsesAdapter() {
  Arena a = ArenaCreate();
  const WireAdapter* adapter = Wire_GetAdapter(WireApi::OpenAIResponses);
  CHECK(adapter != nullptr);

  Model model = {};
  model.Id = SVL("gpt-5.4");
  model.Provider = SVL("openai");
  model.Api = WireApi::OpenAIResponses;
  model.Reasoning = true;
  model.EffortMask = ModelEffort_Bit(ModelEffort::Medium) | ModelEffort_Bit(ModelEffort::High);
  model.DefaultEffort = ModelEffort::High;

  LlmContext ctx = MakeSampleContext(
      &a, WireApi::OpenAIResponses, SVL("openai"), SVL("gpt-5.4"),
      SVL("{\"type\":\"reasoning\",\"id\":\"rs_1\",\"encrypted_content\":\"enc-sig-123\"}"));
  StreamOptions opts = {};
  opts.Profile.Effort = ModelEffort::High;
  opts.Request.PromptCacheKey = SVL("sess-1");
  ProviderAuth auth = {SVL("sk-test"), {}};

  WireRequest req = adapter->BuildRequest(&a, &model, &ctx, &opts,
                                          SVL("https://api.openai.com/v1"), &auth);
  CHECK_ALL(req.Error.Length == 0,
            StrView_EqCStr(req.Url, "https://api.openai.com/v1/responses"),
            StrView_Contains(req.Body, "\"model\":\"gpt-5.4\""),
            StrView_Contains(req.Body, "\"encrypted_content\":\"enc-sig-123\""),
            StrView_Contains(req.Body, "\"function_call\""),
            StrView_Contains(req.Body, "\"function_call_output\""),
            StrView_Contains(req.Body, "\"effort\":\"high\""));
  StrView authHeader = {};
  CHECK(FindHeader(req.Headers, req.HeaderCount, "Authorization", &authHeader));
  CHECK(StrView_EqCStr(authHeader, "Bearer sk-test"));

  LlmContext crossCtx = MakeSampleContext(&a, WireApi::AnthropicMessages,
                                          SVL("anthropic"), SVL("claude-sonnet-4-5"),
                                          SVL("anth-sig"));
  WireRequest crossReq = adapter->BuildRequest(&a, &model, &crossCtx, &opts,
                                               SVL("https://api.openai.com/v1"), &auth);
  CHECK(!StrView_Contains(crossReq.Body, "anth-sig"));

  Model codexModel = model;
  codexModel.Provider = SVL("openai-codex");
  codexModel.Api = WireApi::OpenAIResponses;
  ProviderAuth codexAuth = {SVL("jwt-tok"), SVL("acct-42")};
  WireRequest codexReq = adapter->BuildRequest(
      &a, &codexModel, &ctx, &opts, SVL("https://chatgpt.com/backend-api"), &codexAuth);
  CHECK_ALL(codexReq.Error.Length == 0,
            StrView_EqCStr(codexReq.Url, "https://chatgpt.com/backend-api/codex/responses"),
            StrView_Contains(codexReq.Body, "\"store\":false"),
            StrView_Contains(codexReq.Body, "\"instructions\""));
  StrView acctHdr = {};
  CHECK(FindHeader(codexReq.Headers, codexReq.HeaderCount, "chatgpt-account-id", &acctHdr));
  CHECK(StrView_EqCStr(acctHdr, "acct-42"));

  Message out = Message_AssistantEmpty(&a);
  StreamCapture cap = {};
  StreamSink sink = {&cap, OnStreamEvent};
  WireStreamParser wp = adapter->BeginStream(&a, &model, &out, sink);
  StrView sse = SVL(
      "event: response.output_item.added\n"
      "data: {\"type\":\"response.output_item.added\",\"output_index\":0,\"item\":{\"type\":\"reasoning\",\"id\":\"rs_1\"}}\n\n"
      "event: response.reasoning_summary_text.delta\n"
      "data: {\"type\":\"response.reasoning_summary_text.delta\",\"output_index\":0,\"delta\":\"thinking...\"}\n\n"
      "event: response.output_item.done\n"
      "data: {\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"reasoning\",\"id\":\"rs_1\",\"encrypted_content\":\"enc-blob\"}}\n\n"
      "event: response.output_item.added\n"
      "data: {\"type\":\"response.output_item.added\",\"output_index\":1,\"item\":{\"type\":\"message\",\"id\":\"msg_1\"}}\n\n"
      "event: response.output_text.delta\n"
      "data: {\"type\":\"response.output_text.delta\",\"output_index\":1,\"delta\":\"Hello \"}\n\n"
      "event: response.output_text.delta\n"
      "data: {\"type\":\"response.output_text.delta\",\"output_index\":1,\"delta\":\"world\"}\n\n"
      "event: response.output_item.done\n"
      "data: {\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":{\"type\":\"message\",\"id\":\"msg_1\"}}\n\n"
      "event: response.output_item.added\n"
      "data: {\"type\":\"response.output_item.added\",\"output_index\":2,\"item\":{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"call_99\",\"name\":\"shell\"}}\n\n"
      "event: response.function_call_arguments.delta\n"
      "data: {\"type\":\"response.function_call_arguments.delta\",\"output_index\":2,\"delta\":\"{\\\"command\\\":\\\"pwd\\\"}\"}\n\n"
      "event: response.output_item.done\n"
      "data: {\"type\":\"response.output_item.done\",\"output_index\":2,\"item\":{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"call_99\",\"name\":\"shell\",\"arguments\":\"{\\\"command\\\":\\\"pwd\\\"}\"}}\n\n"
      "event: response.completed\n"
      "data: {\"type\":\"response.completed\",\"response\":{\"status\":\"completed\",\"usage\":{\"input_tokens\":120,\"output_tokens\":30,\"total_tokens\":150,\"input_tokens_details\":{\"cached_tokens\":40},\"output_tokens_details\":{\"reasoning_tokens\":10}}}}\n\n");
  FeedWireSse(&a, &wp, sse, 19);
  WireParseResult res = wp.Finish(wp.State);

  CHECK_ALL(res.SawTerminal, !res.SawError, res.Stop == StopReason::ToolUse,
            res.Use.Input == 80, res.Use.CacheRead == 40, res.Use.Output == 30,
            res.Use.Reasoning == 10, res.Use.TotalTokens == 150,
            cap.TextDeltas == 2, cap.ThinkingDeltas == 1, cap.ToolCallEnds == 1);
  bool sawSig = false, sawText = false, sawTool = false;
  for (u32 i = 0; i < out.Content.Count; i++) {
    const Content& c = out.Content.Data[i];
    if (c.Kind == ContentKind::Thinking && StrView_Contains(c.Signature, "enc-blob")) sawSig = true;
    if (c.Kind == ContentKind::Text && StrView_EqCStr(c.Text, "Hello world")) sawText = true;
    if (c.Kind == ContentKind::ToolCall && StrView_EqCStr(c.ToolId, "call_99") &&
        StrView_EqCStr(c.ToolName, "shell")) sawTool = true;
  }
  CHECK_ALL(sawSig, sawText, sawTool);

  ProviderModelList list = {};
  CHECK(adapter->ParseModels(&a, SVL("openai"), SVL("https://api.openai.com/v1"),
                             SVL("{\"data\":[{\"id\":\"gpt-5.4\"},{\"id\":\"gpt-5.4-mini\"}]}"),
                             &list));
  CHECK(list.Count == 2);

  WireModelsRequest codexModelsDefault = adapter->BuildModelsRequest(
      &a, SVL("openai-codex"), SVL("https://chatgpt.com/backend-api"),
      &codexAuth, {});
  CHECK_ALL(codexModelsDefault.Supported,
            StrView_Contains(codexModelsDefault.Url, "client_version="),
            StrView_Contains(codexModelsDefault.Url, WIRE_CODEX_CLIENT_VERSION));

  WireModelsRequest codexModelsCustom = adapter->BuildModelsRequest(
      &a, SVL("openai-codex"), SVL("https://chatgpt.com/backend-api"),
      &codexAuth, SVL("0.185.0"));
  CHECK_ALL(codexModelsCustom.Supported,
            StrView_EqCStr(
                codexModelsCustom.Url,
                "https://chatgpt.com/backend-api/codex/models?client_version=0.185.0"));

  ProviderModelList codexList = {};
  CHECK(adapter->ParseModels(
      &a, SVL("openai-codex"), SVL("https://chatgpt.com/backend-api"),
      SVL("{\"models\":["
          "{\"slug\":\"gpt-6.1\",\"display_name\":\"GPT-6.1\",\"visibility\":\"list\","
          "\"priority\":1,\"context_window\":500000,\"input_modalities\":[\"text\",\"image\"],"
          "\"supported_reasoning_levels\":[{\"effort\":\"low\"},{\"effort\":\"high\"}],"
          "\"default_reasoning_level\":\"high\"},"
          "{\"slug\":\"gpt-text-only\",\"display_name\":\"Text Only\",\"visibility\":\"list\","
          "\"priority\":2,\"input_modalities\":[\"text\"]},"
          "{\"slug\":\"hidden-model\",\"visibility\":\"hide\",\"priority\":0}"
          "]}"),
      &codexList));
  CHECK(codexList.Count == 2);
  if (codexList.Count == 2) {
    CHECK_ALL(StrView_EqCStr(codexList.Models[0].Id, "gpt-6.1"),
              codexList.Models[0].ContextWindow == 500000,
              codexList.Models[0].Vision == ModelVision::Supported,
              codexList.Models[0].DefaultEffort == ModelEffort::High,
              StrView_EqCStr(codexList.Models[1].Id, "gpt-text-only"),
              codexList.Models[1].Vision == ModelVision::Unsupported);
  }
  ArenaRelease(&a);
}

void TestCompletionsAdapter() {
  Arena a = ArenaCreate();
  const WireAdapter* adapter = Wire_GetAdapter(WireApi::OpenAICompletions);
  CHECK(adapter != nullptr);

  Model model = {};
  model.Id = SVL("deepseek-r1");
  model.Provider = SVL("deepseek");
  model.Api = WireApi::OpenAICompletions;
  model.Reasoning = true;

  LlmContext ctx = MakeSampleContext(&a, WireApi::OpenAICompletions,
                                     SVL("openrouter"), SVL("openai/gpt-5.4"), {});
  StreamOptions opts = {};
  ProviderAuth auth = {SVL("sk-ds"), {}};

  WireRequest req = adapter->BuildRequest(&a, &model, &ctx, &opts,
                                          SVL("https://api.deepseek.com/v1"), &auth);
  CHECK_ALL(req.Error.Length == 0,
            StrView_EqCStr(req.Url, "https://api.deepseek.com/v1/chat/completions"),
            StrView_Contains(req.Body, "\"role\":\"system\""),
            StrView_Contains(req.Body, "\"tool_calls\""),
            StrView_Contains(req.Body, "\"role\":\"tool\""),
            StrView_Contains(req.Body, "\"include_usage\":true"));

  Message out = Message_AssistantEmpty(&a);
  StreamCapture cap = {};
  StreamSink sink = {&cap, OnStreamEvent};
  WireStreamParser wp = adapter->BeginStream(&a, &model, &out, sink);
  StrView sse = SVL(
      "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"plan\"},\"finish_reason\":null}]}\n\n"
      "data: {\"choices\":[{\"delta\":{\"content\":\"Hi \"},\"finish_reason\":null}]}\n\n"
      "data: {\"choices\":[{\"delta\":{\"content\":\"there\"},\"finish_reason\":null}]}\n\n"
      "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"tc_1\",\"type\":\"function\",\"function\":{\"name\":\"shell\",\"arguments\":\"{\\\"com\"}}]},\"finish_reason\":null}]}\n\n"
      "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"mand\\\":\\\"id\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
      "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":25,\"total_tokens\":125,\"prompt_tokens_details\":{\"cached_tokens\":20}}}\n\n"
      "data: [DONE]\n\n");
  FeedWireSse(&a, &wp, sse, 17);
  WireParseResult res = wp.Finish(wp.State);

  CHECK_ALL(res.SawTerminal, !res.SawError, res.Stop == StopReason::ToolUse,
            res.Use.Input == 80, res.Use.CacheRead == 20, res.Use.Output == 25,
            res.Use.TotalTokens == 125, cap.ThinkingDeltas == 1, cap.TextDeltas == 2,
            cap.ToolCallStarts == 1, cap.ToolCallEnds == 1);
  bool sawTool = false;
  for (u32 i = 0; i < out.Content.Count; i++) {
    const Content& c = out.Content.Data[i];
    if (c.Kind == ContentKind::ToolCall && StrView_EqCStr(c.ToolId, "tc_1") &&
        StrView_EqCStr(c.ToolArgsJson, "{\"command\":\"id\"}")) sawTool = true;
  }
  CHECK(sawTool);

  Model hfModel = {};
  hfModel.Id = SVL("zai-org/GLM-5.3-Flash:zai-org");
  hfModel.Provider = SVL("huggingface");
  hfModel.Api = WireApi::OpenAICompletions;
  hfModel.Reasoning = true;
  hfModel.EffortMask = MODEL_EFFORT_STANDARD_MASK;
  hfModel.DefaultEffort = ModelEffort::High;
  LlmContext hfCtx = MakeSampleContext(&a, WireApi::OpenAICompletions,
                                       hfModel.Provider, hfModel.Id, {});
  StreamOptions hfOpts = {};
  hfOpts.Profile.Effort = ModelEffort::High;
  ProviderAuth hfAuth = {SVL("hf_test"), {}};
  WireRequest hfReq = adapter->BuildRequest(
      &a, &hfModel, &hfCtx, &hfOpts, SVL("https://router.huggingface.co/v1"),
      &hfAuth);
  CHECK_ALL(hfReq.Error.Length == 0,
            StrView_Contains(hfReq.Body, "\"reasoning_effort\":\"high\""),
            StrView_Contains(hfReq.Body, "\"reasoning_content\":\"Let me inspect.\""));

  ProviderModelList orList = {};
  CHECK(adapter->ParseModels(
      &a, SVL("openrouter"), SVL("https://openrouter.ai/api/v1"),
      SVL("{\"data\":["
          "{\"id\":\"minimax/minimax-m2.7\",\"architecture\":{\"input_modalities\":[\"text\"],\"output_modalities\":[\"text\"]},\"supported_parameters\":[\"tools\"]},"
          "{\"id\":\"openai/gpt-5\",\"architecture\":{\"input_modalities\":[\"text\",\"image\"],\"output_modalities\":[\"text\"]},\"supported_parameters\":[\"tools\"]},"
          "{\"id\":\"custom/unknown\",\"supported_parameters\":[\"tools\"]}"
          "]}"),
      &orList));
  CHECK(orList.Count == 3);
  if (orList.Count == 3) {
    CHECK_ALL(orList.Models[0].Vision == ModelVision::Unsupported,
              orList.Models[1].Vision == ModelVision::Supported,
              orList.Models[2].Vision == ModelVision::Unknown);
  }
  ArenaRelease(&a);
}

void TestAnthropicAdapter() {
  Arena a = ArenaCreate();
  const WireAdapter* adapter = Wire_GetAdapter(WireApi::AnthropicMessages);
  CHECK(adapter != nullptr);

  Model model = {};
  model.Id = SVL("claude-sonnet-4-5");
  model.Provider = SVL("anthropic");
  model.Api = WireApi::AnthropicMessages;
  model.MaxTokens = 16384;
  model.Reasoning = true;
  model.EffortMask = ModelEffort_Bit(ModelEffort::Medium) | ModelEffort_Bit(ModelEffort::High);

  LlmContext ctx = MakeSampleContext(&a, WireApi::AnthropicMessages,
                                     SVL("anthropic"), SVL("claude-sonnet-4-5"),
                                     SVL("sig-anth-99"));
  StreamOptions opts = {};
  opts.Profile.Effort = ModelEffort::High;
  ProviderAuth auth = {SVL("sk-ant-test"), {}};

  WireRequest req = adapter->BuildRequest(&a, &model, &ctx, &opts,
                                          SVL("https://api.anthropic.com/v1"), &auth);
  CHECK_ALL(req.Error.Length == 0,
            StrView_EqCStr(req.Url, "https://api.anthropic.com/v1/messages"),
            StrView_Contains(req.Body, "\"type\":\"thinking\""),
            StrView_Contains(req.Body, "\"signature\":\"sig-anth-99\""),
            StrView_Contains(req.Body, "\"type\":\"tool_use\""),
            StrView_Contains(req.Body, "\"type\":\"tool_result\""),
            StrView_Contains(req.Body, "\"budget_tokens\""));
  StrView keyHdr = {}, verHdr = {};
  CHECK(FindHeader(req.Headers, req.HeaderCount, "x-api-key", &keyHdr));
  CHECK(FindHeader(req.Headers, req.HeaderCount, "anthropic-version", &verHdr));
  CHECK_ALL(StrView_EqCStr(keyHdr, "sk-ant-test"), verHdr.Length > 0);

  Message out = Message_AssistantEmpty(&a);
  StreamCapture cap = {};
  StreamSink sink = {&cap, OnStreamEvent};
  WireStreamParser wp = adapter->BeginStream(&a, &model, &out, sink);
  StrView sse = SVL(
      "event: message_start\n"
      "data: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":50,\"cache_read_input_tokens\":30,\"cache_creation_input_tokens\":20}}}\n\n"
      "event: content_block_start\n"
      "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"deep thought\"}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"signature_delta\",\"signature\":\"sig-xyz\"}}\n\n"
      "event: content_block_stop\n"
      "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
      "event: content_block_start\n"
      "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"text_delta\",\"text\":\"Done.\"}}\n\n"
      "event: content_block_stop\n"
      "data: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
      "event: content_block_start\n"
      "data: {\"type\":\"content_block_start\",\"index\":2,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"shell\"}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"command\\\":\\\"ls\\\"}\"}}\n\n"
      "event: content_block_stop\n"
      "data: {\"type\":\"content_block_stop\",\"index\":2}\n\n"
      "event: message_delta\n"
      "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":45}}\n\n"
      "event: message_stop\n"
      "data: {\"type\":\"message_stop\"}\n\n");
  FeedWireSse(&a, &wp, sse, 23);
  WireParseResult res = wp.Finish(wp.State);

  CHECK_ALL(res.SawTerminal, !res.SawError, res.Stop == StopReason::ToolUse,
            res.Use.Input == 50, res.Use.CacheRead == 30, res.Use.CacheWrite == 20,
            res.Use.Output == 45, res.Use.TotalTokens == 145,
            cap.ThinkingDeltas == 1, cap.TextDeltas == 1, cap.ToolCallEnds == 1);
  bool sawThink = false, sawTool = false;
  for (u32 i = 0; i < out.Content.Count; i++) {
    const Content& c = out.Content.Data[i];
    if (c.Kind == ContentKind::Thinking && StrView_EqCStr(c.Text, "deep thought") &&
        StrView_EqCStr(c.Signature, "sig-xyz")) sawThink = true;
    if (c.Kind == ContentKind::ToolCall && StrView_EqCStr(c.ToolId, "toolu_1") &&
        StrView_EqCStr(c.ToolArgsJson, "{\"command\":\"ls\"}")) sawTool = true;
  }
  CHECK_ALL(sawThink, sawTool);
  WireModelsRequest anthModels = adapter->BuildModelsRequest(
      &a, SVL("anthropic"), SVL("https://api.anthropic.com"), &auth, {});
  CHECK_ALL(anthModels.Supported,
            StrView_EqCStr(anthModels.Url,
                           "https://api.anthropic.com/v1/models?limit=100"));
  ArenaRelease(&a);
}

void TestGeminiAdapter() {
  Arena a = ArenaCreate();
  const WireAdapter* adapter = Wire_GetAdapter(WireApi::GoogleGemini);
  CHECK(adapter != nullptr);

  Model model = {};
  model.Id = SVL("gemini-2.5-pro");
  model.Provider = SVL("google");
  model.Api = WireApi::GoogleGemini;
  model.Reasoning = true;

  LlmContext ctx = MakeSampleContext(&a, WireApi::GoogleGemini,
                                     SVL("google"), SVL("gemini-2.5-pro"),
                                     SVL("gem-sig-1"));
  StreamOptions opts = {};
  opts.Profile.Effort = ModelEffort::Medium;
  ProviderAuth auth = {SVL("AIza-test"), {}};

  WireRequest req = adapter->BuildRequest(
      &a, &model, &ctx, &opts, SVL("https://generativelanguage.googleapis.com/v1beta"), &auth);
  CHECK_ALL(req.Error.Length == 0,
            StrView_EqCStr(req.Url,
                           "https://generativelanguage.googleapis.com/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse"),
            StrView_Contains(req.Body, "\"systemInstruction\""),
            StrView_Contains(req.Body, "\"functionDeclarations\""),
            StrView_Contains(req.Body, "\"functionCall\""),
            StrView_Contains(req.Body, "\"functionResponse\""),
            StrView_Contains(req.Body, "\"thoughtSignature\":\"gem-sig-1\""));
  StrView keyHdr = {};
  CHECK(FindHeader(req.Headers, req.HeaderCount, "x-goog-api-key", &keyHdr));
  CHECK(StrView_EqCStr(keyHdr, "AIza-test"));

  Message out = Message_AssistantEmpty(&a);
  StreamCapture cap = {};
  StreamSink sink = {&cap, OnStreamEvent};
  WireStreamParser wp = adapter->BeginStream(&a, &model, &out, sink);
  StrView sse = SVL(
      "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"thought\":true,\"text\":\"analyzing\",\"thoughtSignature\":\"gsig-2\"}]}}]}\n\n"
      "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":\"Answer\"},{\"functionCall\":{\"name\":\"shell\",\"args\":{\"command\":\"whoami\"}}}]},\"finishReason\":\"STOP\"}],\"usageMetadata\":{\"promptTokenCount\":90,\"candidatesTokenCount\":20,\"cachedContentTokenCount\":10,\"thoughtsTokenCount\":5,\"totalTokenCount\":115}}\n\n");
  FeedWireSse(&a, &wp, sse, 29);
  WireParseResult res = wp.Finish(wp.State);

  CHECK_ALL(res.SawTerminal, !res.SawError, res.Stop == StopReason::ToolUse,
            res.Use.Input == 80, res.Use.CacheRead == 10, res.Use.Output == 25,
            res.Use.Reasoning == 5, res.Use.TotalTokens == 115,
            cap.ThinkingDeltas == 1, cap.TextDeltas == 1, cap.ToolCallEnds == 1);
  bool sawThink = false, sawTool = false;
  for (u32 i = 0; i < out.Content.Count; i++) {
    const Content& c = out.Content.Data[i];
    if (c.Kind == ContentKind::Thinking && StrView_EqCStr(c.Signature, "gsig-2")) sawThink = true;
    if (c.Kind == ContentKind::ToolCall && StrView_EqCStr(c.ToolName, "shell") &&
        StrView_Contains(c.ToolArgsJson, "whoami")) sawTool = true;
  }
  CHECK_ALL(sawThink, sawTool);

  WireModelsRequest gemModels = adapter->BuildModelsRequest(
      &a, SVL("google"), SVL("https://generativelanguage.googleapis.com/v1beta"),
      &auth, {});
  CHECK_ALL(gemModels.Supported,
            StrView_EqCStr(
                gemModels.Url,
                "https://generativelanguage.googleapis.com/v1beta/models?pageSize=1000"));

  ProviderModelList list = {};
  CHECK(adapter->ParseModels(
      &a, SVL("google"), SVL("https://generativelanguage.googleapis.com/v1beta"),
      SVL("{\"models\":[{\"name\":\"models/gemini-2.5-pro\",\"displayName\":\"Gemini 2.5 Pro\","
          "\"inputTokenLimit\":1048576,\"outputTokenLimit\":65536,"
          "\"supportedGenerationMethods\":[\"generateContent\"]},"
          "{\"name\":\"models/text-embedding-004\",\"supportedGenerationMethods\":[\"embedContent\"]}]}"),
      &list));
  CHECK(list.Count == 1);
  if (list.Count == 1) {
    CHECK_ALL(StrView_EqCStr(list.Models[0].Id, "gemini-2.5-pro"),
              list.Models[0].ContextWindow == 1048576);
  }
  ArenaRelease(&a);
}

}

void TestWire() {
  TestSseParser();
  TestResponsesAdapter();
  TestCompletionsAdapter();
  TestAnthropicAdapter();
  TestGeminiAdapter();
}
