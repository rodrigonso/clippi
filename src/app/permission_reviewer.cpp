#include "app/permission_reviewer.h"

#include "base/thread.h"
#include "json/json.h"
#include "llm/retry.h"
#include "prompts/prompts.h"

namespace {

constexpr u32 kMaxActionBytes = 2048;
constexpr u32 kMaxUserTextBytes = 8192;
constexpr u32 kMaxRationaleBytes = 300;

struct ReviewerContext {
  Provider ProviderImpl;
  Model ModelInfo;
  void* AuthUser;
  AgentResolveAuthFn ResolveAuth;
};

constexpr StrView kDecisionSchema = SVL(
    "{\"type\":\"object\",\"properties\":{\"decision\":{\"type\":\"string\","
    "\"enum\":[\"allow\",\"ask\"]},\"reason\":{\"type\":\"string\"}},"
    "\"required\":[\"decision\",\"reason\"],\"additionalProperties\":false}");

bool Unavailable(AgentPermissionReviewResult* out, StrView reason) {
  out->Decision = AgentPermissionReviewDecision::Ask;
  out->Rationale = reason;
  return false;
}

void AppendJsonField(StrBuf* out, const char* key, StrView value, bool first) {
  if (!first) StrBuf_AppendChar(out, ',');
  StrBuf_AppendChar(out, '"');
  StrBuf_AppendCStr(out, key);
  StrBuf_AppendCStr(out, "\":");
  StrBuf encoded = StrBuf_Make(out->Backing, value.Length + 16);
  Json_WriteString(&encoded, value);
  for (u32 i = 0; i < encoded.Length; i++) {
    if (encoded.Data[i] == '<') StrBuf_AppendCStr(out, "\\u003c");
    else StrBuf_AppendChar(out, encoded.Data[i]);
  }
}

StrView ReviewInput(Arena* arena, const AgentPermissionReviewRequest* request) {
  StrBuf text = StrBuf_Make(arena, request->Action.Length +
                                       request->TrustedUserText.Length + 128);
  StrBuf_AppendCStr(&text, "<review_input>\n{");
  AppendJsonField(&text, "tool", request->ToolName, true);
  AppendJsonField(&text, "action", request->Action, false);
  if (request->Network.Length)
    AppendJsonField(&text, "network_if_allowed", request->Network, false);
  AppendJsonField(&text, "user_request", request->TrustedUserText, false);
  StrBuf_AppendCStr(&text, "}\n</review_input>");
  return StrBuf_View(&text);
}

ModelRequestProfile CheapestProfile(const Model* model) {
  ModelRequestProfile profile = {};
  for (u8 i = (u8)ModelEffort::Low; i <= (u8)ModelEffort::Ultra; i++) {
    if (!Model_SupportsEffort(model, (ModelEffort)i)) continue;
    profile.Effort = (ModelEffort)i;
    break;
  }
  return Model_ResolveRequestProfile(model, profile);
}

StrView OneLine(Arena* arena, StrView text) {
  text = StrView_ClampUtf8(StrView_Trim(text), kMaxRationaleBytes);
  StrBuf line = StrBuf_Make(arena, text.Length + 1);
  for (u32 i = 0; i < text.Length; i++) {
    u8 c = (u8)text.Data[i];
    StrBuf_AppendChar(&line, c < 0x20 || c == 0x7f ? ' ' : (char)c);
  }
  return StrBuf_View(&line);
}

bool ParseDecision(Arena* arena, const Message* reply, AgentPermissionReviewResult* out) {
  for (u32 i = 0; i < reply->Content.Count; i++) {
    const Content& content = reply->Content.Data[i];
    if (content.Kind != ContentKind::ToolCall ||
        !StrView_Eq(content.ToolName, PERMISSION_REVIEWER_DECISION_TOOL))
      continue;
    JsonValue* args = Json_ParseCopy(arena, content.ToolArgsJson);
    if (!Json_IsObject(args)) break;
    StrView decision = Json_GetStr(args, "decision");
    StrView reason = OneLine(arena, Json_GetStr(args, "reason"));
    if (StrView_Eq(decision, SVL("allow"))) {
      out->Decision = AgentPermissionReviewDecision::Allow;
    } else if (StrView_Eq(decision, SVL("ask"))) {
      out->Decision = AgentPermissionReviewDecision::Ask;
    } else {
      break;
    }
    out->Rationale = reason.Length ? reason : SVL("No reason given.");
    return true;
  }
  return Unavailable(out, SVL("The permission reviewer did not return a valid decision."));
}

bool Review(void* user, Arena* arena, const AgentPermissionReviewRequest* request,
            volatile i32* abort, AgentPermissionReviewResult* out) {
  *out = {};
  const ReviewerContext* context = (const ReviewerContext*)user;
  if (!context || !context->ProviderImpl.Stream || !context->ModelInfo.Id.Length)
    return Unavailable(out, SVL("No permission reviewer model is configured."));
  out->Model = context->ModelInfo.Id;
  if (request->ActionIncomplete || request->TrustedUserTextIncomplete ||
      !request->ToolName.Length || !request->Action.Length ||
      !request->TrustedUserText.Length || request->Action.Length > kMaxActionBytes ||
      request->TrustedUserText.Length > kMaxUserTextBytes) {
    out->Decision = AgentPermissionReviewDecision::Ask;
    out->Rationale = SVL("The action or user request is incomplete; human approval is required.");
    return true;
  }
  if (abort && Atomic_LoadI32(abort))
    return Unavailable(out, SVL("Permission review was cancelled."));

  Arena scratch = ArenaCreate((usize)8 << 20);
  Message input = Message_User(&scratch, ReviewInput(&scratch, request));
  ToolDef decision = {PERMISSION_REVIEWER_DECISION_TOOL,
                      SVL("Record whether to allow the action or ask the user."),
                      kDecisionSchema};
  LlmContext llm = {};
  llm.SystemPrompt = PROMPT_PERMISSION_REVIEWER;
  llm.Messages = &input;
  llm.MessageCount = 1;
  llm.Tools = &decision;
  llm.ToolCount = 1;

  HttpRetryPolicy retry = HttpRetryPolicy_Default();
  retry.Enabled = true;
  AgentProviderAttemptInput attempt = {};
  attempt.Mem = &scratch;
  attempt.ProviderImpl = context->ProviderImpl;
  attempt.ModelInfo = &context->ModelInfo;
  attempt.Context = &llm;
  attempt.Options.Profile = CheapestProfile(&context->ModelInfo);
  attempt.Options.Request.ToolChoice = LlmToolChoice::NamedFunction;
  attempt.Options.Request.ToolName = PERMISSION_REVIEWER_DECISION_TOOL;
  attempt.Options.Request.StrictTools = true;
  attempt.Options.Request.DisableParallelToolCalls = true;
  attempt.Options.Abort = abort;
  attempt.Options.Retry = &retry;
  attempt.AuthUser = context->AuthUser;
  attempt.ResolveAuth = context->ResolveAuth;
  AgentProviderAttemptResult reply = AgentProvider_RunAttempt(&attempt);

  bool ok = false;
  if (abort && Atomic_LoadI32(abort)) {
    Unavailable(out, SVL("Permission review was cancelled."));
  } else if (!reply.Ok || reply.Assistant.Stop == StopReason::Error ||
             reply.Assistant.Stop == StopReason::Aborted) {
    Unavailable(out, SVL("The permission reviewer request failed."));
  } else {
    ok = ParseDecision(arena, &reply.Assistant, out);
  }
  ArenaRelease(&scratch);
  return ok;
}

}

StrView PermissionReviewer_ModelId(const ProviderEntry* provider,
                                   StrView configured) {
  if (configured.Length && !PermissionReviewer_IsRetiredModel(configured))
    return configured;
  if (!provider) return StrView{};
  if (StrView_EqCStr(provider->Id, "openrouter")) return SVL("openai/gpt-6-luna");
  if (StrView_EqCStr(provider->Id, "openai") ||
      StrView_EqCStr(provider->Id, "openai-codex"))
    return SVL("gpt-6-luna");
  if (StrView_EqCStr(provider->Id, "anthropic")) return SVL("claude-haiku-4-5");
  if (StrView_EqCStr(provider->Id, "google")) return SVL("gemini-2.5-flash");
  return provider->DefaultModel;
}

bool PermissionReviewer_IsRetiredModel(StrView model) {
  return StrView_StartsWith(model, SVL("jev-"));
}

AgentPermissionReviewer ModelPermissionReviewer_Make(
    Arena* arena, const ModelPermissionReviewerConfig* config) {
  ReviewerContext* context = ArenaPushStruct(arena, ReviewerContext);
  context->ProviderImpl = config->ProviderImpl;
  context->ModelInfo = config->ModelInfo;
  context->AuthUser = config->AuthUser;
  context->ResolveAuth = config->ResolveAuth;
  return AgentPermissionReviewer{context, Review};
}

AgentPermissionReviewer PermissionReviewer_ForProvider(
    Arena* arena, const Catalog* catalog, const ProviderEntry* providerEntry,
    StrView configured, Provider provider, void* authUser,
    AgentResolveAuthFn resolveAuth, StrView* outModelId) {
  StrView modelId =
      StrView_Dup(arena, PermissionReviewer_ModelId(providerEntry, configured));
  if (outModelId) *outModelId = modelId;
  ModelPermissionReviewerConfig config = {};
  config.ProviderImpl = provider;
  if (providerEntry && modelId.Length) {
    if (!catalog ||
        !Catalog_ResolveModel(catalog, arena, providerEntry->Id, modelId,
                              nullptr, &config.ModelInfo)) {
      config.ModelInfo = {};
      config.ModelInfo.Id = modelId;
      config.ModelInfo.Name = modelId;
      config.ModelInfo.Provider = providerEntry->Id;
      config.ModelInfo.BaseUrl = Catalog_ResolveBaseUrl(arena, providerEntry);
      config.ModelInfo.Api = providerEntry->Api;
    }
  }
  config.AuthUser = authUser;
  config.ResolveAuth = resolveAuth;
  return ModelPermissionReviewer_Make(arena, &config);
}
