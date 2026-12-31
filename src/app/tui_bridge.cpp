#include "app/tui_bridge.h"

namespace {

StrView FirstText(const ToolResult& result) {
  if (result.Content.Count == 0) return StrView{};
  return result.Content.Data[0].Text;
}

bool BridgeRequestCancel(void* user) {
  AgentHarness* harness = (AgentHarness*)user;
  return SessionResult_IsOk(AgentHarness_RequestCancel(harness));
}

bool BridgeIsBusy(void* user) {
  AgentHarness* harness = (AgentHarness*)user;
  return harness && Atomic_LoadI32(&harness->Running) != 0;
}

}

TuiPermissionMode TuiBridge_ToTuiPermissionMode(AgentPermissionMode mode) {
  switch (mode) {
    case AgentPermissionMode::Ask: return TuiPermissionMode::Ask;
    case AgentPermissionMode::Auto: return TuiPermissionMode::Auto;
    case AgentPermissionMode::Yolo: return TuiPermissionMode::Yolo;
  }
  return TuiPermissionMode::Auto;
}

TuiAgentHooks TuiBridge_AgentHooks(AgentHarness* harness) {
  TuiAgentHooks hooks = {};
  hooks.User = harness;
  hooks.RequestCancel = BridgeRequestCancel;
  hooks.IsBusy = BridgeIsBusy;
  return hooks;
}

void TuiBridge_HarnessEvent(void* user, const AgentHarnessEvent* ev) {
  Tui* t = (Tui*)user;
  switch (ev->Kind) {
    case AgentHarnessEventKind::TransientAgentStart:
      Tui_TurnStarted(t);
      break;
    case AgentHarnessEventKind::TransientStream:
      if (ev->Stream.Kind == StreamEventKind::TextDelta)
        Tui_AppendAssistantText(t, ev->Stream.Delta);
      else if (ev->Stream.Kind == StreamEventKind::ThinkingDelta)
        Tui_AppendThinkingText(t, ev->Stream.Delta);
      break;
    case AgentHarnessEventKind::DurableRecord: {
      if (ev->Record->Kind != SessionRecordKind::Message) break;
      const Message* message = &ev->Record->MessageEntry.Value;
      if (message->Kind != Role::Assistant) break;
      u32 reported = AgentContext_UsageTokens(&message->Use);
      if (reported)
        Tui_SetContextTokens(t, reported);
      else
        Tui_AddContextTokens(t, AgentContext_EstimateMessageTokens(message));
      Tui_AssistantMessageEnded(t, message->Stop, message->Use,
                                message->ErrorMessage);
      break;
    }

    case AgentHarnessEventKind::TransientToolStart:
      Tui_ToolStarted(t, ev->Tool.CallId, ev->Tool.Name, ev->Tool.ArgumentsJson);
      break;
    case AgentHarnessEventKind::TransientToolUpdate:
      Tui_ToolProgress(t, ev->Tool.CallId, FirstText(ev->Tool.Result));
      break;
    case AgentHarnessEventKind::TransientToolEnd: {
      Message result = {};
      result.Kind = Role::ToolResult;
      result.Content = ev->Tool.Result.Content;
      result.ToolName = ev->Tool.Name;
      Tui_AddContextTokens(t, AgentContext_EstimateMessageTokens(&result));
      Tui_ToolEnded(t, ev->Tool.CallId, FirstText(ev->Tool.Result),
                    ev->Tool.IsError);
      break;
    }
    case AgentHarnessEventKind::TransientTurnEnd:
      break;
    case AgentHarnessEventKind::TransientAgentEnd: {
      TuiTurnOutcome outcome =
          ev->Turn.Outcome == AgentTurnOutcome::Aborted
              ? TuiTurnOutcome::Aborted
              : ev->Turn.Outcome == AgentTurnOutcome::Failed
                    ? TuiTurnOutcome::Failed
                    : TuiTurnOutcome::Succeeded;
      Tui_TurnEnded(t, outcome, ev->Turn.Error);
      break;
    }
    case AgentHarnessEventKind::TransientRetryStart:
      if (ev->Retry.Layer == RetryLayer::ContextOverflow) {
        if (ev->Retry.Attempt == 1) Tui_CommandNotice(t, SV(CONTEXT_TRIMMED_NOTICE));
        break;
      }
      Tui_RetryStarted(t, ev->Retry.Layer == RetryLayer::ProviderRequest,
                       ev->Retry.DelayMs, ev->Retry.Attempt,
                       ev->Retry.MaxAttempts);
      break;
    case AgentHarnessEventKind::TransientRetryEnd:
      Tui_RetryEnded(t);
      break;
    case AgentHarnessEventKind::TransientPermissionReviewStart:
      Tui_PermissionReviewStarted(t, ev->PermissionReview.ToolName);
      break;
    case AgentHarnessEventKind::TransientPermissionReviewEnd:
      Tui_PermissionReviewEnded(t);
      break;
    case AgentHarnessEventKind::TransientEventsDropped:
      Tui_NoticeDroppedEvents(t, ev->Dropped.Count);
      break;
    default:
      break;
  }
}

HarnessEventSink TuiBridge_Sink(Tui* tui) {
  HarnessEventSink sink = {tui, TuiBridge_HarnessEvent};
  sink.OnSnapshot = [](void* user, const AgentTranscriptSnapshot* snapshot) {
    Tui* view = (Tui*)user;
    Tui_ReplaceTranscript(view, snapshot->Transcript.Data, snapshot->Transcript.Count);
    Tui_SetContextTokens(view, snapshot->ContextTokens);
  };
  sink.OnMissedEnd = [](void* user) { Tui_TurnEnded((Tui*)user, TuiTurnOutcome::Succeeded); };
  return sink;
}
