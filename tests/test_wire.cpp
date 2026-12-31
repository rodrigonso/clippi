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

  Model cbModel = {};
  cbModel.Id = SVL("qwen-3.8-27b");
  cbModel.Provider = SVL("cerebras");
  cbModel.Api = WireApi::OpenAICompletions;
  cbModel.Reasoning = true;
  Message cbReply = Message_AssistantEmpty(&a);
  cbReply.Wire = cbModel.Api;
  cbReply.Provider = cbModel.Provider;
  cbReply.Model = cbModel.Id;
  WireStreamParser cbParser = adapter->BeginStream(&a, &cbModel, &cbReply, sink);
  FeedWireSse(
      &a, &cbParser,
      SVL("data: {\"choices\":[{\"delta\":{\"reasoning\":\"look \"},\"finish_reason\":null}]}\n\n"
          "data: {\"choices\":[{\"delta\":{\"reasoning\":\"first\"},\"finish_reason\":null}]}\n\n"
          "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}],"
          "\"usage\":{\"prompt_tokens\":50,\"completion_tokens\":5,\"cached_tokens\":30}}\n\n"
          "data: [DONE]\n\n"),
      17);
  WireParseResult cbRes = cbParser.Finish(cbParser.State);
  CHECK_ALL(cbRes.Use.CacheRead == 30, cbRes.Use.Input == 20);
  LlmContext cbCtx = {};
  cbCtx.Messages = &cbReply;
  cbCtx.MessageCount = 1;
  WireRequest cbReq = adapter->BuildRequest(
      &a, &cbModel, &cbCtx, &opts, SVL("https://api.cerebras.ai/v1"), &auth);
  CHECK_ALL(StrView_Contains(cbReq.Body, "\"reasoning\":\"look first\""),
            !StrView_Contains(cbReq.Body, "\"reasoning_content\""));

  ProviderModelList bareList = {};
  CHECK(adapter->ParseModels(
      &a, SVL("together"), SVL("https://api.together.ai/v1"),
      SVL("[{\"id\":\"zai-org/GLM-5.3\",\"type\":\"chat\",\"display_name\":\"GLM 5.3\",\"context_length\":1048575},"
          "{\"id\":\"vendor/embedder\",\"type\":\"embedding\",\"context_length\":512}]"),
      &bareList));
  CHECK(bareList.Count == 1);
  if (bareList.Count == 1) {
    CHECK_ALL(StrView_EqCStr(bareList.Models[0].Name, "GLM 5.3"),
              bareList.Models[0].ContextWindow == 1048575);
  }

  ProviderModelList taggedList = {};
  CHECK(adapter->ParseModels(
      &a, SVL("deepinfra"), SVL("https://api.deepinfra.com/v1/openai"),
      SVL("{\"data\":["
          "{\"id\":\"vendor/thinker\",\"metadata\":{\"context_length\":262144,\"tags\":[\"chat\",\"vlm\",\"vision\",\"reasoning\"]}},"
          "{\"id\":\"vendor/tts\",\"metadata\":{\"tags\":[\"tts\"]}},"
          "{\"id\":\"vendor/untagged\",\"metadata\":null}]}"),
      &taggedList));
  CHECK(taggedList.Count == 2);
  if (taggedList.Count == 2) {
    CHECK_ALL(taggedList.Models[0].ContextWindow == 262144,
              taggedList.Models[0].Vision == ModelVision::Supported,
              taggedList.Models[0].Reasoning,
              taggedList.Models[0].EffortMask == 0,
              StrView_EqCStr(taggedList.Models[1].Id, "vendor/untagged"));
  }

  ProviderModelList orList = {};
  CHECK(adapter->ParseModels(
      &a, SVL("openrouter"), SVL("https://openrouter.ai/api/v1"),
      SVL("{\"data\":["
          "{\"id\":\"minimax/minimax-m2.7\",\"architecture\":{\"input_modalities\":[\"text\"],\"output_modalities\":[\"text\"]},\"supported_parameters\":[\"tools\"]},"
          "{\"id\":\"openai/gpt-5\",\"architecture\":{\"input_modalities\":[\"text\",\"image\"],\"output_modalities\":[\"text\"]},\"supported_parameters\":[\"tools\"]},"
          "{\"id\":\"anthropic/claude-opus-5-5\",\"supported_parameters\":[\"tools\",\"reasoning\"]},"
          "{\"id\":\"custom/thinker\",\"supported_parameters\":[\"tools\",\"reasoning\"]},"
          "{\"id\":\"custom/unknown\",\"supported_parameters\":[\"tools\"]}"
          "]}"),
      &orList));
  CHECK(orList.Count == 5);
  if (orList.Count == 5) {
    CHECK_ALL(orList.Models[0].Vision == ModelVision::Unsupported,
              orList.Models[0].EffortMask == 0,
              orList.Models[1].Vision == ModelVision::Supported,
              orList.Models[1].EffortMask == 0,
              orList.Models[2].Reasoning,
              orList.Models[2].AdaptiveThinking,
              orList.Models[2].EffortMask == MODEL_EFFORT_THROUGH_MAX_MASK,
              orList.Models[2].DefaultEffort == ModelEffort::Medium,
              orList.Models[3].Reasoning,
              orList.Models[3].EffortMask == MODEL_EFFORT_STANDARD_MASK,
              orList.Models[3].DefaultEffort == ModelEffort::Medium,
              orList.Models[4].Vision == ModelVision::Unknown);
  }

  ProviderModelList oaList = {};
  CHECK(adapter->ParseModels(
      &a, SVL("openai"), SVL("https://api.openai.com/v1"),
      SVL("{\"data\":[{\"id\":\"o3\"},{\"id\":\"gpt-5.5\"},{\"id\":\"gpt-4.1\"}]}"),
      &oaList));
  CHECK(oaList.Count == 3);
  if (oaList.Count == 3) {
    CHECK_ALL(oaList.Models[0].EffortMask == MODEL_EFFORT_STANDARD_MASK,
              oaList.Models[1].EffortMask ==
                  (MODEL_EFFORT_STANDARD_MASK | ModelEffort_Bit(ModelEffort::XHigh)),
              oaList.Models[2].EffortMask == 0);
  }

  ProviderModelList xaiList = {};
  CHECK(adapter->ParseModels(
      &a, SVL("xai"), SVL("https://api.x.ai/v1"),
      SVL("{\"data\":[{\"id\":\"grok-5\"},{\"id\":\"grok-3-mini\"},{\"id\":\"grok-2\"}]}"),
      &xaiList));
  CHECK(xaiList.Count == 3);
  if (xaiList.Count == 3) {
    CHECK_ALL(xaiList.Models[0].EffortMask == MODEL_EFFORT_STANDARD_MASK,
              xaiList.Models[1].EffortMask == MODEL_EFFORT_STANDARD_MASK,
              xaiList.Models[2].EffortMask == 0);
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
            StrView_Contains(req.Body, "\"budget_tokens\""),
            StrView_Contains(
                req.Body,
                "\"block_binding\":{\"prefix_mismatch_behavior\":\"drop_block\"}"));
  StrView keyHdr = {}, verHdr = {}, betaHdr = {};
  CHECK(FindHeader(req.Headers, req.HeaderCount, "x-api-key", &keyHdr));
  CHECK(FindHeader(req.Headers, req.HeaderCount, "anthropic-version", &verHdr));
  CHECK(FindHeader(req.Headers, req.HeaderCount, "anthropic-beta", &betaHdr));
  CHECK_ALL(StrView_EqCStr(keyHdr, "sk-ant-test"), verHdr.Length > 0,
            StrView_EqCStr(betaHdr, "thinking-binding-controls-2026-08-01"));

  Model adaptiveModel = model;
  adaptiveModel.Id = SVL("claude-sonnet-4-6");
  ProviderAuth oauthAuth = {SVL("sk-ant-oat-test"), {}};
  WireRequest adaptiveReq = adapter->BuildRequest(
      &a, &adaptiveModel, &ctx, &opts, SVL("https://api.anthropic.com"),
      &oauthAuth);
  StrView oauthBeta = {};
  CHECK(FindHeader(adaptiveReq.Headers, adaptiveReq.HeaderCount,
                   "anthropic-beta", &oauthBeta));
  CHECK_ALL(
      StrView_Contains(
          adaptiveReq.Body,
          "\"thinking\":{\"type\":\"adaptive\","
          "\"block_binding\":{\"prefix_mismatch_behavior\":\"drop_block\"}}"),
      StrView_EqCStr(
          oauthBeta,
          "oauth-2025-04-20,thinking-binding-controls-2026-08-01"));

  WireRequest proxyReq = adapter->BuildRequest(
      &a, &model, &ctx, &opts, SVL("https://proxy.example.com/v1"), &auth);
  StrView proxyBeta = {};
  CHECK_ALL(!StrView_Contains(proxyReq.Body, "block_binding"),
            !FindHeader(proxyReq.Headers, proxyReq.HeaderCount,
                        "anthropic-beta", &proxyBeta));

  StreamOptions noThinkOpts = {};
  WireRequest noThinkReq = adapter->BuildRequest(
      &a, &model, &ctx, &noThinkOpts,
      SVL("https://api.anthropic.com/v1"), &auth);
  StrView noThinkBeta = {};
  CHECK_ALL(!StrView_Contains(noThinkReq.Body, "block_binding"),
            !StrView_Contains(noThinkReq.Body, "\"type\":\"thinking\""),
            !FindHeader(noThinkReq.Headers, noThinkReq.HeaderCount,
                        "anthropic-beta", &noThinkBeta));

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
  Model opus55 = model;
  opus55.Id = SVL("claude-opus-5-5");
  opus55.AdaptiveThinking = true;
  opus55.EffortMask = MODEL_EFFORT_THROUGH_MAX_MASK;
  StreamOptions xhighOpts = {};
  xhighOpts.Profile.Effort = ModelEffort::XHigh;
  WireRequest opus55Req = adapter->BuildRequest(
      &a, &opus55, &ctx, &xhighOpts, SVL("https://api.anthropic.com"), &auth);
  CHECK_ALL(
      StrView_Contains(opus55Req.Body, "\"thinking\":{\"type\":\"adaptive\""),
      StrView_Contains(opus55Req.Body, "\"output_config\":{\"effort\":\"xhigh\"}"));

  WireModelsRequest anthModels = adapter->BuildModelsRequest(
      &a, SVL("anthropic"), SVL("https://api.anthropic.com"), &auth, {});
  CHECK_ALL(anthModels.Supported,
            StrView_EqCStr(anthModels.Url,
                           "https://api.anthropic.com/v1/models?limit=100"));

  ProviderModelList anthList = {};
  CHECK(adapter->ParseModels(
      &a, SVL("anthropic"), SVL("https://api.anthropic.com"),
      SVL("{\"data\":["
          "{\"id\":\"claude-opus-5-5\",\"display_name\":\"Claude Opus 5.5\","
          "\"lifecycle\":\"active\",\"max_input_tokens\":1000000,\"max_tokens\":128000,"
          "\"capabilities\":{"
          "\"image_input\":{\"supported\":true},"
          "\"thinking\":{\"supported\":true,\"types\":{\"adaptive\":{\"supported\":true},\"enabled\":{\"supported\":true}}},"
          "\"effort\":{\"supported\":true,\"low\":{\"supported\":true},\"medium\":{\"supported\":true},"
          "\"high\":{\"supported\":true},\"xhigh\":{\"supported\":true},\"max\":{\"supported\":true}}}},"
          "{\"id\":\"claude-sonnet-4-5\",\"display_name\":\"Claude Sonnet 4.5\","
          "\"capabilities\":{"
          "\"image_input\":{\"supported\":true},"
          "\"thinking\":{\"supported\":true,\"types\":{\"adaptive\":{\"supported\":false},\"enabled\":{\"supported\":true}}},"
          "\"effort\":{\"supported\":false}}},"
          "{\"id\":\"claude-3-5-haiku\",\"display_name\":\"Claude 3.5 Haiku\","
          "\"capabilities\":{\"image_input\":{\"supported\":false},\"thinking\":{\"supported\":false},\"effort\":{\"supported\":false}}},"
          "{\"id\":\"claude-legacy-retired\",\"lifecycle\":\"retired\"},"
          "{\"id\":\"claude-sonnet-5-5\",\"display_name\":\"Claude Sonnet 5.5\"}"
          "]}"),
      &anthList));
  CHECK(anthList.Count == 4);
  if (anthList.Count == 4) {
    CHECK_ALL(StrView_EqCStr(anthList.Models[0].Id, "claude-opus-5-5"),
              anthList.Models[0].ContextWindow == 1000000,
              anthList.Models[0].MaxTokens == 128000,
              anthList.Models[0].Vision == ModelVision::Supported,
              anthList.Models[0].Reasoning,
              anthList.Models[0].AdaptiveThinking,
              anthList.Models[0].EffortMask == MODEL_EFFORT_THROUGH_MAX_MASK,
              anthList.Models[0].DefaultEffort == ModelEffort::Medium,
              StrView_EqCStr(anthList.Models[1].Id, "claude-sonnet-4-5"),
              anthList.Models[1].Reasoning,
              !anthList.Models[1].AdaptiveThinking,
              anthList.Models[1].EffortMask == MODEL_EFFORT_STANDARD_MASK,
              StrView_EqCStr(anthList.Models[2].Id, "claude-3-5-haiku"),
              anthList.Models[2].Vision == ModelVision::Unsupported,
              !anthList.Models[2].Reasoning,
              anthList.Models[2].EffortMask == 0,
              StrView_EqCStr(anthList.Models[3].Id, "claude-sonnet-5-5"),
              anthList.Models[3].Reasoning,
              anthList.Models[3].AdaptiveThinking,
              anthList.Models[3].EffortMask == MODEL_EFFORT_THROUGH_MAX_MASK);
  }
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
      SVL("{\"models\":["
          "{\"name\":\"models/gemini-2.5-pro\",\"displayName\":\"Gemini 2.5 Pro\","
          "\"inputTokenLimit\":1048576,\"outputTokenLimit\":65536,"
          "\"supportedGenerationMethods\":[\"generateContent\"]},"
          "{\"name\":\"models/gemini-4-pro\",\"displayName\":\"Gemini 4 Pro\","
          "\"inputTokenLimit\":2097152,\"outputTokenLimit\":65536,"
          "\"supportedGenerationMethods\":[\"generateContent\"]},"
          "{\"name\":\"models/gemini-2.5-nothink\",\"thinking\":false,"
          "\"supportedGenerationMethods\":[\"generateContent\"]},"
          "{\"name\":\"models/text-embedding-004\",\"supportedGenerationMethods\":[\"embedContent\"]}]}"),
      &list));
  CHECK(list.Count == 3);
  if (list.Count == 3) {
    CHECK_ALL(StrView_EqCStr(list.Models[0].Id, "gemini-2.5-pro"),
              list.Models[0].ContextWindow == 1048576,
              list.Models[0].EffortMask == MODEL_EFFORT_STANDARD_MASK,
              StrView_EqCStr(list.Models[1].Id, "gemini-4-pro"),
              list.Models[1].EffortMask == MODEL_EFFORT_STANDARD_MASK,
              StrView_EqCStr(list.Models[2].Id, "gemini-2.5-nothink"),
              list.Models[2].EffortMask == 0);
  }
  ArenaRelease(&a);
}

void TestToolProcessIsNotSent() {
  Arena a = ArenaCreate();
  const WireApi apis[] = {WireApi::OpenAIResponses, WireApi::OpenAICompletions,
                          WireApi::AnthropicMessages, WireApi::GoogleGemini};
  for (WireApi api : apis) {
    Model model = {};
    model.Id = SVL("m");
    model.Provider = SVL("p");
    model.Api = api;
    LlmContext context = MakeSampleContext(&a, api, SVL("p"), SVL("m"), {});
    StreamOptions options = {};
    ProviderAuth auth = {SVL("key"), {}};
    auto body = [&]() {
      return Wire_GetAdapter(api)
          ->BuildRequest(&a, &model, &context, &options, SVL("https://example.com"), &auth)
          .Body;
    };
    StrView plain = body();
    ((Message*)context.Messages)[2].Process = {SVL("ps-1"), 0, 4, ProcessState::Exited, true};
    CHECK_ALL(StrView_Contains(plain, "README.md"), StrView_Eq(plain, body()));
  }
  ArenaRelease(&a);
}

void TestContextOverflowErrors() {
  Arena a = ArenaCreate((usize)4 << 20);
  struct HttpCase {
    i32 Status;
    const char* Body;
    bool Overflow;
  };
  static const HttpCase kHttp[] = {
      // OpenAI and Codex
      {400, "{\"error\":{\"message\":\"Your input exceeds the context window of this model. Please adjust your input and try again.\",\"type\":\"invalid_request_error\",\"param\":\"input\",\"code\":\"context_length_exceeded\"}}", true},
      // Anthropic
      {400, "{\"type\":\"error\",\"error\":{\"type\":\"invalid_request_error\",\"message\":\"prompt is too long: 208310 tokens > 200000 maximum\"}}", true},
      {400, "{\"type\":\"error\",\"error\":{\"type\":\"invalid_request_error\",\"message\":\"input length and `max_tokens` exceed context limit: 188240 + 21333 > 200000\"}}", true},
      // Gemini
      {400, "[{\"error\":{\"code\":400,\"message\":\"The input token count (1200000) exceeds the maximum number of tokens allowed (1048576).\",\"status\":\"INVALID_ARGUMENT\"}}]", true},
      // OpenRouter
      {400, "{\"error\":{\"code\":400,\"message\":\"This endpoint's maximum context length is 131072 tokens. However, you requested about 140000 tokens\"}}", true},
      {400, "{\"error\":{\"code\":400,\"message\":\"Provider returned error\",\"metadata\":{\"error_type\":\"context_length_exceeded\"}}}", true},
      // llama.cpp, Ollama, LM Studio
      {400, "{\"error\":{\"code\":400,\"message\":\"request (9000 tokens) exceeds the available context size (4096 tokens), try increasing it\",\"type\":\"exceed_context_size_error\"}}", true},
      {400, "{\"error\":{\"message\":\"the input length exceeds the context length\",\"type\":\"invalid_request_error\"}}", true},
      {400, "{\"error\":\"The number of tokens to keep from the initial prompt is greater than the context length.\"}", true},

      {429, "{\"error\":{\"message\":\"Rate limit reached: prompt is too long for your tokens per min\",\"code\":\"rate_limit_exceeded\"}}", false},
      {413, "{\"error\":{\"message\":\"Request too large for model `m` on tokens per minute (TPM): Limit 6000, Requested 9000\",\"type\":\"tokens\",\"code\":\"rate_limit_exceeded\"}}", false},
      {400, "{\"error\":{\"message\":\"max_tokens is too large: 50000. This model's maximum context length is 32768 tokens and your request has 12 input tokens\"}}", false},
      {400, "{\"error\":{\"message\":\"max_tokens: 64000 > 32000, which is the maximum allowed number of output tokens\"}}", false},
      {400, "{\"error\":{\"code\":400,\"message\":\"Too long\",\"metadata\":{\"error_type\":\"string_too_long\"}}}", false},
      {413, "{\"type\":\"error\",\"error\":{\"type\":\"request_too_large\",\"message\":\"Request exceeds the maximum size\"}}", false},
      {400, "{\"error\":{\"message\":\"Invalid schema for function 'shell'\",\"type\":\"invalid_request_error\"},\"input\":\"prompt is too long\"}", false},
      {502, "<html>maximum context length is</html>", false},
  };
  for (const HttpCase& test : kHttp) {
    bool overflow = false;
    Wire_ExtractHttpError(&a, test.Status, SV(test.Body), &overflow);
    CHECK(overflow == test.Overflow);
  }

  struct StreamCase {
    WireApi Api;
    const char* Sse;
    bool Overflow;
  };
  static const StreamCase kStreams[] = {
      {WireApi::OpenAIResponses, "event: response.failed\ndata: {\"type\":\"response.failed\",\"response\":{\"status\":\"failed\",\"error\":{\"code\":\"context_length_exceeded\",\"message\":\"Your input exceeds the context window of this model.\"}}}\n\n", true},
      {WireApi::OpenAIResponses, "event: error\ndata: {\"type\":\"error\",\"code\":\"context_length_exceeded\",\"message\":\"too much input\"}\n\n", true},
      {WireApi::OpenAIResponses, "event: response.failed\ndata: {\"type\":\"response.failed\",\"response\":{\"status\":\"failed\",\"error\":{\"code\":\"rate_limit_exceeded\",\"message\":\"Rate limit reached\"}}}\n\n", false},
      {WireApi::OpenAICompletions, "data: {\"error\":{\"code\":400,\"message\":\"This model's maximum context length is 8192 tokens.\"}}\n\n", true},
      {WireApi::OpenAICompletions, "data: {\"error\":{\"code\":429,\"message\":\"slow down\"}}\n\n", false},
      {WireApi::AnthropicMessages, "event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"invalid_request_error\",\"message\":\"prompt is too long: 9 tokens > 8 maximum\"}}\n\n", true},
      {WireApi::AnthropicMessages, "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"model_context_window_exceeded\"}}\n\nevent: message_stop\ndata: {\"type\":\"message_stop\"}\n\n", true},
      {WireApi::AnthropicMessages, "event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}\n\n", false},
      {WireApi::GoogleGemini, "data: {\"error\":{\"code\":400,\"message\":\"The input token count (9) exceeds the maximum number of tokens allowed (8).\",\"status\":\"INVALID_ARGUMENT\"}}\n\n", true},
      {WireApi::GoogleGemini, "data: {\"error\":{\"code\":429,\"message\":\"Resource exhausted\",\"status\":\"RESOURCE_EXHAUSTED\"}}\n\n", false},
  };
  for (const StreamCase& test : kStreams) {
    Model model = {};
    model.Id = SVL("m");
    Message out = Message_AssistantEmpty(&a);
    WireStreamParser wp = Wire_GetAdapter(test.Api)->BeginStream(&a, &model, &out, {});
    FeedWireSse(&a, &wp, SV(test.Sse), 64);
    WireParseResult result = wp.Finish(wp.State);
    CHECK_ALL(result.SawError, out.ContextOverflow == test.Overflow);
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
  TestToolProcessIsNotSent();
  TestContextOverflowErrors();
}
