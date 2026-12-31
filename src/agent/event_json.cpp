#include "agent/event_json.h"

#include "json/json.h"

namespace {

StrView TurnKindName(AgentTurnKind) {
  return SVL("run");
}

StrView OutcomeName(AgentTurnOutcome outcome) {
  switch (outcome) {
    case AgentTurnOutcome::Succeeded: return SVL("succeeded");
    case AgentTurnOutcome::Failed: return SVL("failed");
    case AgentTurnOutcome::Aborted: return SVL("aborted");
  }
  return SVL("failed");
}

StrView RetryLayerName(RetryLayer layer) {
  switch (layer) {
    case RetryLayer::ProviderRequest: return SVL("provider_request");
    case RetryLayer::AssistantTurn: return SVL("assistant_turn");
    case RetryLayer::ContextOverflow: return SVL("context_overflow");
  }
  return SVL("provider_request");
}

StrView PermissionReviewOutcomeName(AgentPermissionReviewOutcome outcome) {
  switch (outcome) {
    case AgentPermissionReviewOutcome::Allow: return SVL("allow");
    case AgentPermissionReviewOutcome::Ask: return SVL("ask");
    case AgentPermissionReviewOutcome::Unavailable: return SVL("unavailable");
  }
  return SVL("unavailable");
}

void WritePermissionReview(JsonWriter* w, const AgentHarnessEvent* event) {
  JsonWrite_String(w, "tool", event->PermissionReview.ToolName);
  JsonWrite_String(w, "model", event->PermissionReview.Model);
  if (event->Kind == AgentHarnessEventKind::TransientPermissionReviewEnd) {
    JsonWrite_String(
        w, "outcome",
        PermissionReviewOutcomeName(event->PermissionReview.Outcome));
    if (event->PermissionReview.Rationale.Length)
      JsonWrite_String(w, "rationale", event->PermissionReview.Rationale);
  }
}

void WriteToolContent(JsonWriter* w, const ToolResult* result) {
  StrBuf text = StrBuf_Make(w->Out->Backing, 128);
  if (result) {
    for (u32 i = 0; i < result->Content.Count; i++) {
      const Content* content = &result->Content.Data[i];
      if (content->Kind == ContentKind::Text) StrBuf_Append(&text, content->Text);
    }
  }
  JsonWrite_String(w, "content", StrBuf_View(&text));
}

void WriteToolIdentity(JsonWriter* w, const AgentHarnessEvent* event) {
  JsonWrite_String(w, "id", event->Tool.CallId);
  JsonWrite_String(w, "name", event->Tool.Name);
}

void WriteOutcome(JsonWriter* w, const AgentHarnessEvent* event) {
  JsonWrite_String(w, "turn", TurnKindName(event->Turn.Kind));
  JsonWrite_String(w, "outcome", OutcomeName(event->Turn.Outcome));
  if (event->Turn.Error.Length) JsonWrite_String(w, "error", event->Turn.Error);
}

void WriteRunMetrics(JsonWriter* w, const AgentRunMetrics* metrics) {
  JsonWrite_U64(w, "turns", metrics->Turns);
  JsonWrite_U64(w, "durationMs", metrics->DurationMs);
  JsonWrite_Key(w, "usage");
  JsonWriter u = {};
  JsonWrite_Begin(&u, w->Out);
  JsonWrite_U64(&u, "input", metrics->InputTokens);
  JsonWrite_U64(&u, "output", metrics->OutputTokens);
  JsonWrite_U64(&u, "cacheRead", metrics->CacheReadTokens);
  JsonWrite_U64(&u, "reasoning", metrics->ReasoningTokens);
  JsonWrite_U64(&u, "totalTokens", metrics->TotalTokens);
  JsonWrite_End(&u);
}

void WriteRetry(JsonWriter* w, const AgentHarnessEvent* event) {
  JsonWrite_String(w, "layer", RetryLayerName(event->Retry.Layer));
  JsonWrite_U64(w, "attempt", event->Retry.Attempt);
  JsonWrite_U64(w, "maxAttempts", event->Retry.MaxAttempts);
  JsonWrite_U64(w, "delayMs", event->Retry.DelayMs);
  if (event->Retry.Error.Length) JsonWrite_String(w, "error", event->Retry.Error);
}

const char* StreamDeltaType(StreamEventKind kind) {
  switch (kind) {
    case StreamEventKind::TextDelta: return "text_delta";
    case StreamEventKind::ThinkingDelta: return "thinking_delta";
    case StreamEventKind::ToolCallDelta: return "tool_call_delta";
    default: return nullptr;
  }
}

}

SessionResult AgentEventJson_Write(StrBuf* out, const AgentHarnessEvent* event) {
  if (!out || !event) return SessionResult_Invalid("event JSON arguments are invalid");

  u32 mark = out->Length;
  auto restore = [out, mark](SessionResult result) {
    out->Length = mark;
    out->Data[mark] = '\0';
    return result;
  };

  JsonWriter w = {};
  JsonWrite_Begin(&w, out);

  switch (event->Kind) {
    case AgentHarnessEventKind::DurableRecord: {
      if (!event->Record)
        return restore(SessionResult_Invalid("event JSON record is missing"));
      JsonWrite_String(&w, "type", SVL("record"));
      JsonWrite_String(&w, "kind", SessionRecordKind_Name(event->Record->Kind));
      JsonWrite_Key(&w, "record");
      SessionResult encoded = SessionRecord_Encode(out, event->Record);
      if (!SessionResult_IsOk(encoded)) return restore(encoded);
      break;
    }
    case AgentHarnessEventKind::TransientAgentStart:
      JsonWrite_String(&w, "type", SVL("agent_start"));
      JsonWrite_String(&w, "turn", TurnKindName(event->Turn.Kind));
      break;
    case AgentHarnessEventKind::TransientAgentEnd:
      JsonWrite_String(&w, "type", SVL("agent_end"));
      WriteOutcome(&w, event);
      WriteRunMetrics(&w, &event->Turn.Metrics);
      break;
    case AgentHarnessEventKind::TransientTurnStart:
      JsonWrite_String(&w, "type", SVL("turn_start"));
      JsonWrite_String(&w, "turn", TurnKindName(event->Turn.Kind));
      break;
    case AgentHarnessEventKind::TransientTurnEnd:
      JsonWrite_String(&w, "type", SVL("turn_end"));
      WriteOutcome(&w, event);
      break;
    case AgentHarnessEventKind::TransientStream: {
      const char* type = StreamDeltaType(event->Stream.Kind);
      if (!type) return restore(SessionResult_Ok());
      JsonWrite_String(&w, "type", SV(type));
      JsonWrite_U64(&w, "index", event->Stream.ContentIndex);
      JsonWrite_String(&w, "text", event->Stream.Delta);
      break;
    }
    case AgentHarnessEventKind::TransientToolStart:
      JsonWrite_String(&w, "type", SVL("tool_start"));
      WriteToolIdentity(&w, event);
      JsonWrite_Key(&w, "arguments");
      StrBuf_Append(out, event->Tool.ArgumentsJson.Length ? event->Tool.ArgumentsJson
                                                         : SVL("{}"));
      break;
    case AgentHarnessEventKind::TransientToolUpdate:
      JsonWrite_String(&w, "type", SVL("tool_update"));
      WriteToolIdentity(&w, event);
      WriteToolContent(&w, &event->Tool.Result);
      break;
    case AgentHarnessEventKind::TransientToolEnd:
      JsonWrite_String(&w, "type", SVL("tool_end"));
      WriteToolIdentity(&w, event);
      JsonWrite_Bool(&w, "isError", event->Tool.IsError);
      WriteToolContent(&w, &event->Tool.Result);
      JsonWrite_ToolProcess(&w, event->Tool.Result.Process);
      break;
    case AgentHarnessEventKind::TransientRetryStart:
      JsonWrite_String(&w, "type", SVL("retry_start"));
      WriteRetry(&w, event);
      break;
    case AgentHarnessEventKind::TransientRetryEnd:
      JsonWrite_String(&w, "type", SVL("retry_end"));
      WriteRetry(&w, event);
      break;
    case AgentHarnessEventKind::TransientPermissionReviewStart:
      JsonWrite_String(&w, "type", SVL("permission_review_start"));
      WritePermissionReview(&w, event);
      break;
    case AgentHarnessEventKind::TransientPermissionReviewEnd:
      JsonWrite_String(&w, "type", SVL("permission_review_end"));
      WritePermissionReview(&w, event);
      break;
    case AgentHarnessEventKind::TransientQueueUpdate:
      JsonWrite_String(&w, "type", SVL("queue_update"));
      JsonWrite_U64(&w, "steer", event->Queue.SteerCount);
      JsonWrite_U64(&w, "followUp", event->Queue.FollowUpCount);
      JsonWrite_U64(&w, "nextTurn", event->Queue.NextTurnCount);
      break;
    case AgentHarnessEventKind::TransientCancelRequested:
      JsonWrite_String(&w, "type", SVL("cancel_requested"));
      break;
    case AgentHarnessEventKind::TransientEventsDropped:
      JsonWrite_String(&w, "type", SVL("events_dropped"));
      JsonWrite_U64(&w, "count", event->Dropped.Count);
      break;
    default:
      return restore(SessionResult_Invalid("event JSON kind is invalid"));
  }

  JsonWrite_End(&w);
  return SessionResult_Ok();
}

void AgentEventJson_WriteResult(StrBuf* out, SessionResult result) {
  JsonWriter w = {};
  JsonWrite_Begin(&w, out);
  JsonWrite_String(&w, "type", SVL("result"));
  JsonWrite_Bool(&w, "ok", SessionResult_IsOk(result));
  if (!SessionResult_IsOk(result))
    JsonWrite_String(&w, "error", result.Message);
  else if (result.Message.Length)
    JsonWrite_String(&w, "message", result.Message);
  JsonWrite_End(&w);
}
