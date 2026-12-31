#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#endif

#include "agent/driver.h"
#include "agent/harness.h"
#include "agent/hook_chain.h"
#include "base/arena.h"
#include "base/thread.h"
#include "check.h"
#include "script_provider.h"
#include "llm/retry.h"
#include "session/memory_repository.h"
#include "session/metadata.h"

namespace {

SessionResult CreateSession(SessionRepository* repository, Arena* arena, SessionLog* out) {
  SessionCreateOptions options = {};
  options.ProjectKey = SVL("harness-tests");
  options.WorkingDirectory = SVL("C:\\work\\clippi");
  options.Label = SVL("harness");
  SessionInfo info = {};
  return repository->Create(repository->Ctx, arena, &options, out, &info);
}

bool EchoExec(void* context, Arena* arena, StrView id, const ToolArgs* args, volatile i32* abort,
             const ToolUpdateSink* updates, ToolResult* out, StrBuf* error) {
  (void)id;
  (void)abort;
  (void)updates;
  (void)error;
  if (context) (*(u32*)context)++;
  StrBuf text = StrBuf_Make(arena, 32);
  StrBuf_AppendCStr(&text, "echo:");
  StrBuf_Append(&text, args->Json);
  out->Content = Array_Make<Content>(arena, 1);
  Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
  return true;
}

bool SteerExec(void* context, Arena* arena, StrView id, const ToolArgs* args, volatile i32* abort,
              const ToolUpdateSink* updates, ToolResult* out, StrBuf* error) {
  (void)id;
  (void)args;
  (void)abort;
  (void)updates;
  AgentHarness* harness = (AgentHarness*)context;
  SessionResult queued = AgentHarness_QueueSteering(harness, SVL("steered durably"));
  if (!SessionResult_IsOk(queued)) {
    StrBuf_Append(error, queued.Message);
    return false;
  }
  out->Content = Array_Make<Content>(arena, 1);
  Array_Push(&out->Content, Content_Text(SVL("queued")));
  return true;
}

bool CountExec(void* context, Arena* arena, StrView id, const ToolArgs* args, volatile i32* abort,
              const ToolUpdateSink* updates, ToolResult* out, StrBuf* error) {
  (void)id;
  (void)args;
  (void)abort;
  (void)updates;
  (void)error;
  (*(u32*)context)++;
  out->Content = Array_Make<Content>(arena, 1);
  Array_Push(&out->Content, Content_Text(SVL("ran")));
  return true;
}

struct ExecutionCounter {
  Mutex Lock;
  u32 Value;
};

u32 ExecutionCounter_Read(ExecutionCounter* counter) {
  ScopedLock lock(&counter->Lock);
  return counter->Value;
}

bool DelayExec(void* context, Arena* arena, StrView id, const ToolArgs* args, volatile i32* abort,
              const ToolUpdateSink* updates, ToolResult* out, StrBuf* error) {
  (void)id;
  (void)abort;
  (void)error;
  ExecutionCounter* executions = (ExecutionCounter*)context;
  {
    ScopedLock lock(&executions->Lock);
    executions->Value++;
  }
  StrView label = ToolArgs_GetStr(args, "label");
  StrBuf updateText = StrBuf_Make(arena, label.Length + 16);
  StrBuf_AppendCStr(&updateText, "started:");
  StrBuf_Append(&updateText, label);
  ToolResult partial = {};
  partial.Content = Array_Make<Content>(arena, 1);
  Array_Push(&partial.Content, Content_Text(StrBuf_View(&updateText)));
  ToolUpdateSink_Emit(updates, &partial);
  Sleep_Ms((u32)ToolArgs_GetInt(args, "delay", 0));
  out->Content = Array_Make<Content>(arena, 1);
  Array_Push(&out->Content, Content_Text(label));
  return true;
}

struct HarnessHookState {
  u32 BeforeRunCount;
  u32 BeforeContextCount;
  u32 BeforeProviderCount;
  u32 AfterProviderCount;
  u32 RewriteCount;
  u32 AfterTurnCount;
  u32 FirstContextCount;
  u32 LastContextCount;
};

SessionResult HookBeforeRun(void* context, Arena* arena, Message* prompt) {
  HarnessHookState* state = (HarnessHookState*)context;
  state->BeforeRunCount++;
  prompt->Content.Data[0].Text = StrView_Dup(arena, SVL("hooked durable prompt"));
  return SessionResult_Ok();
}

SessionResult FailAfterTurn(void*, Arena*, AgentTurnKind, AgentTurnOutcome,
                            StrView) {
  return SessionResult_Error(SessionStatus::InvalidArgument,
                             SVL("after-turn hook failed"));
}

SessionResult HookBeforeContext(void* context, Arena* arena, AgentTurnKind turn, DurableId headId,
                                Array<Message>* messages) {
  (void)turn;
  (void)headId;
  HarnessHookState* state = (HarnessHookState*)context;
  state->BeforeContextCount++;
  Array_Push(messages, Message_User(arena, SVL("request-only hook context")));
  if (state->BeforeContextCount == 1) state->FirstContextCount = messages->Count;
  state->LastContextCount = messages->Count;
  return SessionResult_Ok();
}

SessionResult HookBeforeProvider(void* context, Arena* arena, AgentTurnKind turn, u32 attemptIndex,
                                 AgentHarnessProviderInput* input) {
  (void)turn;
  (void)attemptIndex;
  HarnessHookState* state = (HarnessHookState*)context;
  state->BeforeProviderCount++;
  input->ModelInfo.Provider = StrView_Dup(arena, SVL("hook-provider"));
  input->ModelInfo.Id = StrView_Dup(arena, SVL("hook-model"));
  input->Options.MaxTokens = 321;
  return SessionResult_Ok();
}

SessionResult HookAfterProvider(void* context, Arena* arena, AgentTurnKind turn, u32 attemptIndex,
                                Message* assistant) {
  (void)arena;
  (void)turn;
  (void)attemptIndex;
  (void)assistant;
  ((HarnessHookState*)context)->AfterProviderCount++;
  return SessionResult_Ok();
}

SessionResult HookRewriteArguments(void* context, Arena* arena, StrView toolName, StrView* argumentsJson) {
  (void)toolName;
  HarnessHookState* state = (HarnessHookState*)context;
  state->RewriteCount++;
  *argumentsJson = StrView_Dup(arena, SVL("{\"hooked\":true}"));
  return SessionResult_Ok();
}

SessionResult HookAfterTurn(void* context, Arena* arena, AgentTurnKind turn, AgentTurnOutcome outcome,
                            StrView error) {
  (void)arena;
  (void)turn;
  (void)outcome;
  (void)error;
  ((HarnessHookState*)context)->AfterTurnCount++;
  return SessionResult_Ok();
}

SessionResult FailRewriteArguments(void* context, Arena* arena, StrView toolName, StrView* argumentsJson) {
  (void)arena;
  (void)toolName;
  (void)argumentsJson;
  (*(u32*)context)++;
  return SessionResult_Error(SessionStatus::InvalidArgument, SVL("tool hook failed"));
}

struct GateScript {
  StrView BlockTool;
  StrView Reason;
  bool Terminate;
  StrView TerminateOnlyTool;
  u32 Calls;
  char LastCallId[64];
  u32 LastCallIdLength;
  char LastArgumentsJson[128];
  u32 LastArgumentsJsonLength;
};

void GateRecord(char* destination, u32 capacity, u32* outLength, StrView value) {
  *outLength = value.Length < capacity ? value.Length : capacity;
  if (*outLength) memcpy(destination, value.Data, *outLength);
}

void ScriptedToolGate(void* user, Arena* arena, StrView toolName, StrView toolCallId,
                      const ToolArgs* args, AgentToolGateDecision* out) {
  (void)arena;
  GateScript* script = (GateScript*)user;
  script->Calls++;
  GateRecord(script->LastCallId, sizeof(script->LastCallId), &script->LastCallIdLength,
             toolCallId);
  GateRecord(script->LastArgumentsJson, sizeof(script->LastArgumentsJson),
             &script->LastArgumentsJsonLength, args ? args->Json : StrView{});
  if (!StrView_Eq(toolName, script->BlockTool)) return;
  out->Block = true;
  out->Reason = script->Reason;
  out->Terminate = script->Terminate ||
                   (script->TerminateOnlyTool.Length &&
                    StrView_Eq(toolName, script->TerminateOnlyTool));
}

struct BlockingRewriteState {
  volatile i32 Entered;
  volatile i32 Release;
};

SessionResult BlockingRewriteArguments(void* context, Arena* arena, StrView toolName,
                                 StrView* argumentsJson) {
  (void)arena;
  (void)toolName;
  (void)argumentsJson;
  BlockingRewriteState* state = (BlockingRewriteState*)context;
  Atomic_StoreI32(&state->Entered, 1);
  while (!Atomic_LoadI32(&state->Release)) Sleep_Ms(1);
  return SessionResult_Ok();
}

SessionResult BlockingAfterTurn(void* context, Arena* arena,
                                AgentTurnKind turn,
                                AgentTurnOutcome outcome, StrView error) {
  (void)arena;
  (void)turn;
  (void)outcome;
  (void)error;
  BlockingRewriteState* state = (BlockingRewriteState*)context;
  Atomic_StoreI32(&state->Entered, 1);
  while (!Atomic_LoadI32(&state->Release)) Sleep_Ms(1);
  return SessionResult_Ok();
}

struct TurnHookState {
  u32 PrepareCount;
  u32 ShouldStopCount;
  u32 SteeringCount;
  u32 FollowUpCount;
  u32 ConvertCount;
  u32 BeforeContextCount;
  u32 StopAfterTurn;
  u32 SteeringBudget;
  u32 FollowUpBudget;
  bool OverrideNextTurn;
  bool OverrideContext;
  bool KeepAssistantInOverride;
  u32 StopSeenContext[8];
  u32 StopSeenCount;
  u32 LastToolResults;
  u32 LastContextCount;
  u32 LastNewMessages;
  bool LastAssistantSeen;
  u32 BeforeContextLastCount;
  u32 ConvertLastCount;
  bool ProviderSawOverride[8];
  ModelEffort ProviderEffort[8];
  u32 ProviderMessageCount[8];
  u32 ProviderTurnCount;
};

SessionResult HookCountBeforeContext(void* context, Arena* arena, AgentTurnKind turn,
                                     DurableId headId, Array<Message>* messages) {
  (void)turn;
  (void)headId;
  TurnHookState* state = (TurnHookState*)context;
  state->BeforeContextCount++;
  Array_Push(messages, Message_User(arena, SVL("before-context marker")));
  state->BeforeContextLastCount = messages->Count;
  return SessionResult_Ok();
}

SessionResult HookConvertToLlm(void* context, Arena* arena, AgentTurnKind turn, DurableId headId,
                               Array<Message>* messages) {
  (void)turn;
  (void)headId;
  TurnHookState* state = (TurnHookState*)context;
  state->ConvertCount++;
  state->ConvertLastCount = messages->Count;
  Array_Push(messages, Message_User(arena, SVL("convert-to-llm marker")));
  return SessionResult_Ok();
}

SessionResult HookObserveProvider(void* context, Arena* arena, AgentTurnKind turn,
                                  u32 attemptIndex, AgentHarnessProviderInput* input) {
  (void)arena;
  (void)turn;
  TurnHookState* state = (TurnHookState*)context;
  if (attemptIndex != 0 || state->ProviderTurnCount >= 8) return SessionResult_Ok();
  u32 index = state->ProviderTurnCount++;
  state->ProviderSawOverride[index] = StrView_EqCStr(input->ModelInfo.Id, "override-model");
  state->ProviderEffort[index] = input->Options.Profile.Effort;
  state->ProviderMessageCount[index] = input->Context.MessageCount;
  return SessionResult_Ok();
}

SessionResult HookPrepareNextTurn(void* context, Arena* arena, const AgentTurnContext* turn,
                                  AgentNextTurnUpdate* out) {
  TurnHookState* state = (TurnHookState*)context;
  state->PrepareCount++;
  state->LastToolResults = turn->ToolResults.Count;
  state->LastContextCount = turn->Context.Count;
  state->LastNewMessages = turn->NewMessages.Count;
  state->LastAssistantSeen = turn->Assistant && turn->Assistant->Kind == Role::Assistant;
  if (state->OverrideNextTurn) {
    out->HasModel = true;
    out->ModelInfo.Id = StrView_Dup(arena, SVL("override-model"));
    out->ModelInfo.Provider = StrView_Dup(arena, SVL("script"));
    out->ModelInfo.EffortMask = ModelEffort_Bit(ModelEffort::Medium);
    out->ModelInfo.DefaultEffort = ModelEffort::Medium;
    out->HasProfile = true;
    out->Profile.Effort = ModelEffort::Medium;
  }
  if (state->OverrideContext && state->PrepareCount == 1) {
    out->HasContext = true;
    out->Context = Array_Make<Message>(arena, 2);
    Array_Push(&out->Context, Message_User(arena, SVL("override context")));
    if (state->KeepAssistantInOverride && turn->Assistant)
      Array_Push(&out->Context, *turn->Assistant);
  }
  return SessionResult_Ok();
}

SessionResult HookShouldStopAfterTurn(void* context, Arena* arena, const AgentTurnContext* turn,
                                      bool* outStop) {
  (void)arena;
  TurnHookState* state = (TurnHookState*)context;
  state->ShouldStopCount++;
  if (state->StopSeenCount < 8) state->StopSeenContext[state->StopSeenCount++] = turn->Context.Count;
  *outStop = state->StopAfterTurn != 0 && state->ShouldStopCount == state->StopAfterTurn;
  return SessionResult_Ok();
}

SessionResult HookSteeringMessages(void* context, Arena* arena, Array<Message>* out) {
  TurnHookState* state = (TurnHookState*)context;
  state->SteeringCount++;
  if (state->SteeringBudget == 0) return SessionResult_Ok();
  state->SteeringBudget--;
  Array_Push(out, Message_User(arena, SVL("hook steering")));
  return SessionResult_Ok();
}

SessionResult HookFollowUpMessages(void* context, Arena* arena, Array<Message>* out) {
  TurnHookState* state = (TurnHookState*)context;
  state->FollowUpCount++;
  if (state->FollowUpBudget == 0) return SessionResult_Ok();
  state->FollowUpBudget--;
  Array_Push(out, Message_User(arena, SVL("hook follow-up")));
  return SessionResult_Ok();
}

SessionResult FailPrepareNextTurn(void* context, Arena*, const AgentTurnContext*,
                                  AgentNextTurnUpdate*) {
  (*(u32*)context)++;
  return SessionResult_Error(SessionStatus::InvalidArgument,
                             SVL("prepare-next-turn hook failed"));
}

SessionResult FailSteeringMessages(void* context, Arena*, Array<Message>*) {
  (*(u32*)context)++;
  return SessionResult_Error(SessionStatus::InvalidArgument,
                             SVL("steering source failed"));
}

AgentHarnessConfig ScriptConfig(ScriptProvider* script, Tool* tools, u32 toolCount) {
  AgentHarnessConfig config = {};
  config.SystemPrompt = SVL("durable system");
  config.ModelInfo.Id = SVL("script-model");
  config.ModelInfo.Provider = SVL("script");
  config.Tools = tools;
  config.ToolCount = toolCount;
  config.ProviderImpl = ScriptProvider_Make(script);
  config.ToolExec = ToolExecution::Parallel;
  config.Retry.Enabled = true;
  config.Retry.MaxRetries = 3;
  config.Retry.BaseDelayMs = 1;
  config.Retry.MaxDelayMs = 4;
  return config;
}

struct LimitPrompter {
  u32 ContinueTimes;
  u32 Calls;
  char Questions[8][160];
  u32 LastChoiceCount;
  bool Unavailable;
};

bool LimitPrompterAsk(void* user, Arena* arena, const AgentAskRequest* request,
                      AgentAskResponse* out) {
  LimitPrompter* prompter = (LimitPrompter*)user;
  prompter->Calls++;
  if (prompter->Calls <= 8) {
    char* slot = prompter->Questions[prompter->Calls - 1];
    u32 n = request->Question.Length;
    if (n > 159) n = 159;
    for (u32 i = 0; i < n; i++) slot[i] = request->Question.Data[i];
    slot[n] = '\0';
  }
  prompter->LastChoiceCount = request->ChoiceCount;
  if (prompter->Unavailable) return false;
  bool keepGoing = prompter->Calls <= prompter->ContinueTimes;
  out->Status = AgentAskStatus::Answered;
  out->ChoiceIndex = keepGoing ? 0u : 1u;
  if (request->ChoiceCount > out->ChoiceIndex)
    out->Answer = StrView_Dup(arena, request->Choices[out->ChoiceIndex]);
  return true;
}

bool AllNonRootAreMessages(const Array<SessionRecord>* records) {
  for (u32 i = 1; i < records->Count; i++)
    if (records->Data[i].Kind != SessionRecordKind::Message) return false;
  return true;
}

bool ContextTextEq(const Array<Message>* messages, u32 index, Role role, const char* text) {
  if (index >= messages->Count) return false;
  const Message* message = &messages->Data[index];
  return message->Kind == role && message->Content.Count > 0 &&
         StrView_EqCStr(message->Content.Data[0].Text, text);
}

struct WatchTally {
  u32 Durable;
  u32 AgentStart, AgentEnd, TurnStart, TurnEnd;
  u32 ToolStart, ToolUpdate, ToolEnd;
  u32 RetryStart, RetryEnd;
  u32 QueueUpdate, CancelRequested;
  u32 StreamEvents;
  u64 LastDurableCursor;
  bool CursorMonotonic;
  RetryLayer LastRetryLayer;
  u32 LastRetryAttempt;
  u32 LastRetryMaxAttempts;
  bool RetryErrorMentionsOverload;
  AgentTurnOutcome AgentEndOutcome;
  bool AgentEndHasError;
  bool AgentEndErrorMentionsHook;
};

void TallyEvent(WatchTally* tally, const AgentHarnessEvent* event) {
  switch (event->Kind) {
    case AgentHarnessEventKind::DurableRecord:
      tally->Durable++;
      if (event->Cursor <= tally->LastDurableCursor) tally->CursorMonotonic = false;
      tally->LastDurableCursor = event->Cursor;
      break;
    case AgentHarnessEventKind::TransientAgentStart: tally->AgentStart++; break;
    case AgentHarnessEventKind::TransientAgentEnd:
      tally->AgentEnd++;
      tally->AgentEndOutcome = event->Turn.Outcome;
      tally->AgentEndHasError = event->Turn.Error.Length > 0;
      if (StrView_Contains(event->Turn.Error, "after-turn hook failed"))
        tally->AgentEndErrorMentionsHook = true;
      break;
    case AgentHarnessEventKind::TransientTurnStart: tally->TurnStart++; break;
    case AgentHarnessEventKind::TransientTurnEnd: tally->TurnEnd++; break;
    case AgentHarnessEventKind::TransientStream: tally->StreamEvents++; break;
    case AgentHarnessEventKind::TransientToolStart: tally->ToolStart++; break;
    case AgentHarnessEventKind::TransientToolUpdate: tally->ToolUpdate++; break;
    case AgentHarnessEventKind::TransientToolEnd: tally->ToolEnd++; break;
    case AgentHarnessEventKind::TransientRetryStart:
      tally->RetryStart++;
      tally->LastRetryLayer = event->Retry.Layer;
      tally->LastRetryAttempt = event->Retry.Attempt;
      tally->LastRetryMaxAttempts = event->Retry.MaxAttempts;
      if (StrView_Contains(event->Retry.Error, "overloaded")) tally->RetryErrorMentionsOverload = true;
      break;
    case AgentHarnessEventKind::TransientRetryEnd: tally->RetryEnd++; break;
    case AgentHarnessEventKind::TransientQueueUpdate: tally->QueueUpdate++; break;
    case AgentHarnessEventKind::TransientCancelRequested: tally->CancelRequested++; break;
    case AgentHarnessEventKind::TransientPermissionReviewStart:
    case AgentHarnessEventKind::TransientPermissionReviewEnd:
    case AgentHarnessEventKind::TransientEventsDropped: break;
  }
}

WatchTally DrainUntilAgentEnd(Arena* arena, AgentHarnessWatch* watch) {
  WatchTally tally = {};
  tally.CursorMonotonic = true;
  for (;;) {
    AgentHarnessEvent event = {};
    SessionResult next = AgentHarness_WatchNext(arena, watch, &event);
    if (!SessionResult_IsOk(next)) break;
    TallyEvent(&tally, &event);
    if (event.Kind == AgentHarnessEventKind::TransientAgentEnd) break;
  }
  return tally;
}

struct CancelProviderState {
  volatile i32 Started;
};

bool CancelProviderStream(void* context, Arena* arena, const Model* model, const LlmContext* llm,
                          const StreamOptions* options, StreamSink sink, Message* out) {
  (void)arena;
  (void)model;
  (void)llm;
  (void)sink;
  CancelProviderState* state = (CancelProviderState*)context;
  Atomic_StoreI32(&state->Started, 1);
  while (!options->Abort || !Atomic_LoadI32(options->Abort)) Sleep_Ms(1);
  *out = Message{};
  out->Kind = Role::Assistant;
  out->Stop = StopReason::Aborted;
  out->Timestamp = NowMillis();
  return false;
}

struct AbortContinueProviderState {
  volatile i32 Started;
  u32 Calls;
  bool FollowUpContextValid;
};

bool AbortContinueProviderStream(void* context, Arena* arena, const Model* model,
                                 const LlmContext* llm, const StreamOptions* options,
                                 StreamSink sink, Message* out) {
  (void)sink;
  AbortContinueProviderState* state = (AbortContinueProviderState*)context;
  state->Calls++;
  if (state->Calls == 1) {
    Atomic_StoreI32(&state->Started, 1);
    while (!options->Abort || !Atomic_LoadI32(options->Abort)) Sleep_Ms(1);
    *out = Message_AssistantEmpty(arena);
    out->Provider = model->Provider;
    out->Model = model->Id;
    out->Stop = StopReason::Aborted;
    out->ErrorMessage = SVL("aborted");
    return false;
  }

  state->FollowUpContextValid =
      llm->MessageCount == 2 && llm->Messages[0].Kind == Role::User &&
      llm->Messages[0].Content.Count == 1 &&
      StrView_EqCStr(llm->Messages[0].Content.Data[0].Text, "cancel me") &&
      llm->Messages[1].Kind == Role::User && llm->Messages[1].Content.Count == 1 &&
      StrView_EqCStr(llm->Messages[1].Content.Data[0].Text, "after cancel");
  *out = Message_AssistantEmpty(arena);
  out->Provider = model->Provider;
  out->Model = model->Id;
  out->Stop = StopReason::Stop;
  Array_Push(&out->Content, Content_Text(SVL("continued")));
  return true;
}

struct UsageRetryProviderState {
  u32 Calls;
};

bool UsageRetryProviderStream(void* context, Arena* arena, const Model* model, const LlmContext* llm,
                              const StreamOptions* options, StreamSink sink, Message* out) {
  (void)llm;
  (void)options;
  (void)sink;
  UsageRetryProviderState* state = (UsageRetryProviderState*)context;
  *out = Message_AssistantEmpty(arena);
  out->Provider = model->Provider;
  out->Model = model->Id;
  if (state->Calls++ == 0) {
    out->Stop = StopReason::Error;
    out->ErrorMessage = SVL("provider overloaded; please retry");
    out->Use = Usage{3, 2, 1, 0, 9, 0};
    return false;
  }
  out->Stop = StopReason::Stop;
  out->Use = Usage{5, 4, 2, 3, 0, 0};
  Array_Push(&out->Content, Content_Text(SVL("completed")));
  return true;
}

bool PartialStreamDropProviderStream(void* context, Arena* arena, const Model* model,
                                     const LlmContext* llm, const StreamOptions* options,
                                     StreamSink sink, Message* out) {
  (void)llm;
  (void)options;
  (void)sink;
  UsageRetryProviderState* state = (UsageRetryProviderState*)context;
  *out = Message_AssistantEmpty(arena);
  out->Provider = model->Provider;
  out->Model = model->Id;
  if (state->Calls++ == 0) {
    Array_Push(&out->Content, Content_Thinking(SVL("half thought")));
    Array_Push(&out->Content, Content_Text(SVL("truncated")));
    out->Stop = StopReason::Error;
    out->ErrorMessage = SVL("Transferred a partial file");
    return false;
  }
  out->Stop = StopReason::Stop;
  Array_Push(&out->Content, Content_Text(SVL("recovered")));
  return true;
}

struct RetryPolicyCaptureState {
  const HttpRetryPolicy* Expected;
  bool WasCopied;
  bool Enabled;
  bool HasEvent;
  u32 MaxRetries;
};

bool RetryPolicyCaptureStream(void* context, Arena* arena, const Model* model, const LlmContext* llm,
                              const StreamOptions* options, StreamSink sink, Message* out) {
  (void)model;
  (void)llm;
  (void)sink;
  RetryPolicyCaptureState* state = (RetryPolicyCaptureState*)context;
  state->WasCopied = options->Retry != state->Expected;
  state->Enabled = options->Retry->Enabled;
  state->HasEvent = options->Retry->OnEvent != nullptr;
  state->MaxRetries = options->Retry->MaxRetries;
  HttpRetryEvent start = {};
  start.Kind = HttpRetryEventKind::Start;
  start.Attempt = 1;
  start.MaxRetries = options->Retry->MaxRetries;
  start.DelayMs = 1;
  start.Status = 429;
  start.Error = SVL("provider overloaded");
  options->Retry->OnEvent(options->Retry->EventUser, &start);
  HttpRetryEvent end = start;
  end.Kind = HttpRetryEventKind::End;
  options->Retry->OnEvent(options->Retry->EventUser, &end);
  *out = Message_AssistantEmpty(arena);
  out->Stop = StopReason::Stop;
  Array_Push(&out->Content, Content_Text(SVL("ok")));
  return true;
}

bool ImmediateErrorProviderStream(void* context, Arena* arena, const Model* model,
                                  const LlmContext* llm, const StreamOptions* options,
                                  StreamSink sink, Message* out) {
  (void)context;
  (void)llm;
  (void)options;
  (void)sink;
  *out = Message_AssistantEmpty(arena);
  out->Provider = model->Provider;
  out->Model = model->Id;
  out->Stop = StopReason::Error;
  out->ErrorMessage = SVL("immediate failure for lifecycle test");
  return false;
}

bool TruncatedLengthProviderStream(void* context, Arena* arena, const Model* model,
                                   const LlmContext* llm, const StreamOptions* options,
                                   StreamSink sink, Message* out) {
  (void)context;
  (void)llm;
  (void)options;
  (void)sink;
  *out = Message_AssistantEmpty(arena);
  out->Provider = model->Provider;
  out->Model = model->Id;
  out->Stop = StopReason::Length;
  Array_Push(&out->Content, Content_Text(SVL("Let me create the test file:")));
  return true;
}

struct OrphanCaptureState {
  Arena* Mem;
  Message Captured[8];
  u32 CapturedCount;
};

bool OrphanCaptureStream(void* context, Arena* arena, const Model* model, const LlmContext* llm,
                         const StreamOptions* options, StreamSink sink, Message* out) {
  (void)model;
  (void)options;
  (void)sink;
  OrphanCaptureState* state = (OrphanCaptureState*)context;
  state->CapturedCount = llm->MessageCount < 8 ? llm->MessageCount : 8;
  for (u32 i = 0; i < state->CapturedCount; i++)
    state->Captured[i] = Message_Clone(state->Mem, llm->Messages[i]);
  Message m = Message_AssistantEmpty(arena);
  m.Stop = StopReason::Stop;
  Array_Push(&m.Content, Content_Text(SVL("continued after restart")));
  *out = m;
  return true;
}

struct CountingToolCallProviderState {
  u32 Calls;
};

bool CountingToolCallProviderStream(void* context, Arena* arena, const Model* model,
                                    const LlmContext* llm, const StreamOptions* options,
                                    StreamSink sink, Message* out) {
  (void)llm;
  (void)options;
  (void)sink;
  CountingToolCallProviderState* state = (CountingToolCallProviderState*)context;
  state->Calls++;
  Message m = Message_AssistantEmpty(arena);
  m.Provider = model->Provider;
  m.Model = model->Id;
  m.Stop = StopReason::ToolUse;
  Array_Push(&m.Content, Content_ToolCall(SVL("call-x"), SVL("delay"), SVL("{\"label\":\"x\",\"delay\":30}")));
  Array_Push(&m.Content, Content_ToolCall(SVL("call-y"), SVL("delay"), SVL("{\"label\":\"y\",\"delay\":30}")));
  *out = m;
  return true;
}

struct HarnessRunThread {
  AgentHarness* Harness;
  StrView Prompt;
  SessionResult Result;
};

void RunHarnessThread(void* context) {
  HarnessRunThread* run = (HarnessRunThread*)context;
  run->Result = AgentHarness_Run(run->Harness, run->Prompt);
}

struct WatchWaitThread {
  AgentHarnessWatch* Watch;
  volatile i32 Started;
  SessionResult Result;
};

void WaitForWatchThread(void* context) {
  WatchWaitThread* wait = (WatchWaitThread*)context;
  Arena arena = ArenaCreate();
  AgentHarnessEvent event = {};
  wait->Started = 1;
  wait->Result = AgentHarness_WatchNext(&arena, wait->Watch, &event);
  ArenaRelease(&arena);
}

}

static void TestHarnessReplayAndIncremental() {
  {
    Arena arena = ArenaCreate();
    Message messages[5];
    messages[0] = Message_User(&arena, SVL("first"));
    messages[1] = Message_AssistantEmpty(&arena);
    messages[1].Stop = StopReason::Aborted;
    Array_Push(&messages[1].Content, Content_Text(SVL("partial abort")));
    messages[2] = Message_User(&arena, SVL("second"));
    messages[3] = Message_AssistantEmpty(&arena);
    messages[3].Stop = StopReason::Error;
    Array_Push(&messages[3].Content, Content_Text(SVL("partial error")));
    messages[4] = Message_User(&arena, SVL("third"));
    AgentProviderRequest request = {};
    AgentProvider_BuildRequest(&arena, SVL("system"), messages, 5, nullptr, 0, &request);
    const Message* replay = request.Context.Messages;
    CHECK_ALL(request.Context.MessageCount == 3, replay[0].Kind == Role::User,
              StrView_EqCStr(replay[0].Content.Data[0].Text, "first"), replay[1].Kind == Role::User,
              StrView_EqCStr(replay[1].Content.Data[0].Text, "second"), replay[2].Kind == Role::User,
              StrView_EqCStr(replay[2].Content.Data[0].Text, "third"));
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep step = {};
    step.Text = SVL("snapshot survives close");
    step.Stop = StopReason::Stop;
    ScriptProvider script = {&step, 1, 0};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("snapshot me"))));
    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(
        AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));

    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(
        &arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(context.Count == 2,
              ContextTextEq(&context, 0, Role::User, "snapshot me"),
              ContextTextEq(&context, 1, Role::Assistant,
                            "snapshot survives close"));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

    u32 executions = 0;
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("echo arguments");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Ctx = &executions;
    echo.Execute = EchoExec;
    ScriptToolCall calls[1] = {ScriptToolCall{SVL("echo"), SVL("call-1"), SVL("{\"x\":1}")}};
    ScriptStep steps[2] = {};
    steps[0].Tools = calls;
    steps[0].ToolCount = 1;
    steps[1].Text = SVL("done");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    u64 baseline = memory.ReadAllCalls;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(memory.ReadAllCalls == baseline + 1);

    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("hello"))));
    CHECK(memory.ReadAllCalls == baseline + 1);

    Array<SessionRecord> afterRun = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &afterRun)));
    u64 afterRunCalls = memory.ReadAllCalls;
    CHECK(afterRunCalls == baseline + 2);
    CHECK_ALL(executions == 1, afterRun.Count == 5, AllNonRootAreMessages(&afterRun));

    SessionReduction snap = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snap)));
    CHECK(memory.ReadAllCalls == afterRunCalls);
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snap, snap.HeadId, &context)));
    CHECK_ALL(context.Count == 4, ContextTextEq(&context, 0, Role::User, "hello"),
              context.Data[1].Kind == Role::Assistant,
              ContextTextEq(&context, 2, Role::ToolResult, "echo:{\"x\":1}"),
              ContextTextEq(&context, 3, Role::Assistant, "done"));
    DurableId runHead = snap.HeadId;

    CHECK(SessionResult_IsOk(AgentHarness_LabelBranch(&harness, SVL("main"))));
    CHECK(SessionResult_IsOk(AgentHarness_SetName(&harness, SVL("deterministic"))));
    CHECK(memory.ReadAllCalls == afterRunCalls);

    Model model = {};
    model.Provider = SVL("script-2");
    model.Id = SVL("model-2");
    ScriptProvider second = {};
    Provider secondProvider = ScriptProvider_Make(&second);
    CHECK(SessionResult_IsOk(
        AgentHarness_SetModel(&harness, model, secondProvider, ModelRequestProfile{})));
    CHECK(memory.ReadAllCalls == afterRunCalls);

    CHECK(SessionResult_IsOk(AgentHarness_Navigate(&harness, runHead)));
    CHECK(memory.ReadAllCalls == afterRunCalls);

    AgentTranscriptSnapshot full = {};
    CHECK(SessionResult_IsOk(AgentHarness_SnapshotTranscript(&arena, &harness, 0, &full)));
    CHECK(memory.ReadAllCalls == afterRunCalls);

    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 16, &watch)));
    CHECK(memory.ReadAllCalls == afterRunCalls);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));

    SessionLog forkLog = {};
    SessionInfo forkInfo = {};
    CHECK(SessionResult_IsOk(AgentHarness_Fork(&arena, &harness, &repository, DurableId{}, DurableId{},
                                              SVL("forked"), &forkLog, &forkInfo)));
    CHECK(memory.ReadAllCalls == afterRunCalls);
    SessionLog_Close(&forkLog);

    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    UsageRetryProviderState providerState = {};
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("usage");
    config.ModelInfo.Id = SVL("usage-model");
    config.ModelInfo.Provider = SVL("usage-provider");
    config.ProviderImpl.Ctx = &providerState;
    config.ProviderImpl.Stream = UsageRetryProviderStream;
    config.Retry.Enabled = true;
    config.Retry.MaxRetries = 1;
    config.Retry.BaseDelayMs = 1;
    config.Retry.MaxDelayMs = 1;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("go"))));
    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    SessionMetadataBuildOptions build = {};
    SessionInfo info = {};
    CHECK(SessionResult_IsOk(
        SessionMetadata_Build(&arena, records.Data, records.Count, &build, &info)));
    CHECK_ALL(providerState.Calls == 2, info.AssistantMessageCount == 1, info.TotalTokens == 11,
              info.InputTokens == 5, info.OutputTokens == 4, info.CacheReadTokens == 2,
              info.ReasoningTokens == 3);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    UsageRetryProviderState providerState = {};
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("retry events");
    config.ModelInfo.Id = SVL("retry-model");
    config.ModelInfo.Provider = SVL("retry-provider");
    config.ProviderImpl.Ctx = &providerState;
    config.ProviderImpl.Stream = UsageRetryProviderStream;
    config.Retry.Enabled = true;
    config.Retry.MaxRetries = 1;
    config.Retry.BaseDelayMs = 1;
    config.Retry.MaxDelayMs = 2;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 32, &watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("go"))));

    WatchTally tally = DrainUntilAgentEnd(&arena, &watch);
    CHECK_ALL(tally.RetryStart == 1, tally.RetryEnd == 1, tally.AgentEnd == 1,
              tally.LastRetryLayer == RetryLayer::AssistantTurn, tally.LastRetryAttempt == 1,
              tally.LastRetryMaxAttempts == 1, tally.RetryErrorMentionsOverload);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    CHECK_ALL(IsRetryableError(SVL("Transferred a partial file")),
              IsRetryableError(SVL("Failure when receiving data from the peer")),
              IsRetryableError(SVL("Stream error in the HTTP/2 framing layer")),
              IsRetryableError(SVL("Server returned nothing (no headers, no data)")),
              IsRetryableError(SVL("SSL connect error")),
              IsRetryableError(SVL("Could not resolve hostname")),
              !IsRetryableError(SVL("invalid_request_error: bad schema")),
              !IsRetryableError(SVL("insufficient_quota: billing limit")));

    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    UsageRetryProviderState providerState = {};
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("partial stream drop");
    config.ModelInfo.Id = SVL("retry-model");
    config.ModelInfo.Provider = SVL("retry-provider");
    config.ProviderImpl.Ctx = &providerState;
    config.ProviderImpl.Stream = PartialStreamDropProviderStream;
    config.Retry.Enabled = true;
    config.Retry.MaxRetries = 1;
    config.Retry.BaseDelayMs = 1;
    config.Retry.MaxDelayMs = 2;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("go"))));
    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    u32 assistantCount = 0;
    StrView assistantText = {};
    for (u32 i = 0; i < records.Count; i++) {
      if (records.Data[i].Kind == SessionRecordKind::Message &&
          records.Data[i].MessageEntry.Value.Kind == Role::Assistant) {
        assistantCount++;
        const Message* m = &records.Data[i].MessageEntry.Value;
        if (m->Content.Count == 1) assistantText = m->Content.Data[0].Text;
      }
    }
    CHECK_ALL(providerState.Calls == 2, assistantCount == 1,
              StrView_EqCStr(assistantText, "recovered"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    HttpRetryPolicy policy = HttpRetryPolicy_Default();
    policy.Enabled = true;
    RetryPolicyCaptureState providerState = {};
    providerState.Expected = &policy;
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("provider request retry");
    config.ModelInfo.Id = SVL("capture-model");
    config.ModelInfo.Provider = SVL("capture-provider");
    config.ProviderImpl.Ctx = &providerState;
    config.ProviderImpl.Stream = RetryPolicyCaptureStream;
    config.Stream.Retry = &policy;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 32, &watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("go"))));
    WatchTally tally = DrainUntilAgentEnd(&arena, &watch);
    CHECK_ALL(providerState.WasCopied, providerState.Enabled,
              providerState.HasEvent, providerState.MaxRetries == policy.MaxRetries,
              tally.RetryStart == 1, tally.RetryEnd == 1,
              tally.LastRetryLayer == RetryLayer::ProviderRequest,
              tally.LastRetryAttempt == 1,
              tally.LastRetryMaxAttempts == policy.MaxRetries,
              tally.RetryErrorMentionsOverload);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

}

static void TestHarnessLifecycle() {
  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

    u32 executions = 0;
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("echo arguments");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Ctx = &executions;
    echo.Execute = EchoExec;
    ScriptToolCall calls[1] = {ScriptToolCall{SVL("echo"), SVL("call-lifecycle"), SVL("{\"y\":2}")}};
    ScriptStep steps[2] = {};
    steps[0].Tools = calls;
    steps[0].ToolCount = 1;
    steps[1].Text = SVL("lifecycle done");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 64, &watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("lifecycle prompt"))));

    bool sawAgentStart = false, sawTurnStart = false, sawToolStart = false, sawAgentEnd = false;
    AgentTurnKind agentStartTurn = {}, turnStartTurn = {}, agentEndTurn = {};
    AgentTurnOutcome agentEndOutcome = {};
    StrView toolStartCallId = {}, toolStartName = {}, toolStartArgs = {};
    u32 turnStartCount = 0, turnEndCount = 0;
    bool finished = false;
    while (!finished) {
      AgentHarnessEvent event = {};
      CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
      switch (event.Kind) {
        case AgentHarnessEventKind::TransientAgentStart:
          sawAgentStart = true;
          agentStartTurn = event.Turn.Kind;
          break;
        case AgentHarnessEventKind::TransientTurnStart:
          sawTurnStart = true;
          turnStartTurn = event.Turn.Kind;
          turnStartCount++;
          break;
        case AgentHarnessEventKind::TransientTurnEnd:
          turnEndCount++;
          break;
        case AgentHarnessEventKind::TransientToolStart:
          sawToolStart = true;
          toolStartCallId = StrView_Dup(&arena, event.Tool.CallId);
          toolStartName = StrView_Dup(&arena, event.Tool.Name);
          toolStartArgs = StrView_Dup(&arena, event.Tool.ArgumentsJson);
          break;
        case AgentHarnessEventKind::TransientAgentEnd:
          sawAgentEnd = true;
          agentEndTurn = event.Turn.Kind;
          agentEndOutcome = event.Turn.Outcome;
          finished = true;
          break;
        default:
          break;
      }
    }
    CHECK_ALL(sawAgentStart, agentStartTurn == AgentTurnKind::Run, sawTurnStart,
              turnStartTurn == AgentTurnKind::Run, turnStartCount == 2, turnEndCount == 2,
              sawToolStart, StrView_EqCStr(toolStartCallId, "call-lifecycle"),
              StrView_EqCStr(toolStartName, "echo"), StrView_Contains(toolStartArgs, "\"y\":2"),
              sawAgentEnd, agentEndTurn == AgentTurnKind::Run,
              agentEndOutcome == AgentTurnOutcome::Succeeded);

    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("lifecycle failure");
    config.ModelInfo.Id = SVL("fail-model");
    config.ModelInfo.Provider = SVL("test");
    config.ProviderImpl.Stream = ImmediateErrorProviderStream;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 32, &watch)));
    CHECK(AgentHarness_Run(&harness, SVL("will fail")).Status == SessionStatus::ProviderError);

    bool sawFailedTurnEnd = false, sawFailedAgentEnd = false;
    StrView turnEndError = {}, agentEndError = {};
    bool finished = false;
    while (!finished) {
      AgentHarnessEvent event = {};
      CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
      if (event.Kind == AgentHarnessEventKind::TransientTurnEnd &&
          event.Turn.Outcome == AgentTurnOutcome::Failed) {
        sawFailedTurnEnd = true;
        turnEndError = StrView_Dup(&arena, event.Turn.Error);
      } else if (event.Kind == AgentHarnessEventKind::TransientAgentEnd) {
        sawFailedAgentEnd = event.Turn.Outcome == AgentTurnOutcome::Failed;
        agentEndError = StrView_Dup(&arena, event.Turn.Error);
        finished = true;
      }
    }
    CHECK_ALL(sawFailedTurnEnd, StrView_Contains(turnEndError, "immediate failure"),
              sawFailedAgentEnd, StrView_Contains(agentEndError, "immediate failure"));

    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("truncated response");
    config.ModelInfo.Id = SVL("truncating-model");
    config.ModelInfo.Provider = SVL("test");
    config.ProviderImpl.Stream = TruncatedLengthProviderStream;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 32, &watch)));
    CHECK(AgentHarness_Run(&harness, SVL("write a large file")).Status ==
          SessionStatus::ProviderError);

    bool sawFailedTurnEnd = false, sawFailedAgentEnd = false;
    StrView turnEndError = {};
    bool finished = false;
    while (!finished) {
      AgentHarnessEvent event = {};
      CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
      if (event.Kind == AgentHarnessEventKind::TransientTurnEnd &&
          event.Turn.Outcome == AgentTurnOutcome::Failed) {
        sawFailedTurnEnd = true;
        turnEndError = StrView_Dup(&arena, event.Turn.Error);
      } else if (event.Kind == AgentHarnessEventKind::TransientAgentEnd) {
        sawFailedAgentEnd = event.Turn.Outcome == AgentTurnOutcome::Failed;
        finished = true;
      }
    }
    CHECK_ALL(sawFailedTurnEnd, StrView_Contains(turnEndError, "output token limit"),
              sawFailedAgentEnd);

    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep step = {};
    step.Text = SVL("lifecycle summary");
    step.Stop = StopReason::Stop;
    ScriptProvider script = {&step, 1, 0};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 32, &watch)));

    CHECK(SessionResult_IsOk(AgentHarness_QueueSteering(&harness, SVL("idle steer"))));
    CHECK(SessionResult_IsOk(AgentHarness_QueueFollowUp(&harness, SVL("idle follow-up"))));
    CHECK(SessionResult_IsOk(AgentHarness_QueueNextTurn(&harness, SVL("idle next-turn"))));
    u32 lastSteer = 0, lastFollowUp = 0, lastNextTurn = 0;
    u32 queueUpdateCount = 0;
    for (u32 i = 0; i < 3; i++) {
      AgentHarnessEvent event = {};
      CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
      CHECK(event.Kind == AgentHarnessEventKind::TransientQueueUpdate);
      queueUpdateCount++;
      lastSteer = event.Queue.SteerCount;
      lastFollowUp = event.Queue.FollowUpCount;
      lastNextTurn = event.Queue.NextTurnCount;
    }
    CHECK_ALL(queueUpdateCount == 3, lastSteer == 1, lastFollowUp == 1, lastNextTurn == 1);

    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

}

static DurableId AppendSnapshotMessage(AgentHarness* harness, DurableId parent,
                                        Message message) {
  SessionRecord record = {};
  record.EntryId = DurableId_Generate();
  record.Kind = SessionRecordKind::Message;
  record.MessageEntry.ParentId = parent;
  record.MessageEntry.Value = message;
  CHECK(SessionResult_IsOk(AgentHarness_Append(harness, &record, 1)));
  return record.EntryId;
}

static bool SnapshotMessageEq(const Message& actual, const Message& expected) {
  if (actual.Kind != expected.Kind || actual.Stop != expected.Stop ||
      actual.Timestamp != expected.Timestamp || actual.IsError != expected.IsError ||
      actual.Use.Input != expected.Use.Input || actual.Use.Output != expected.Use.Output ||
      actual.Use.CacheRead != expected.Use.CacheRead ||
      actual.Use.Reasoning != expected.Use.Reasoning ||
      actual.Use.TotalTokens != expected.Use.TotalTokens ||
      !StrView_Eq(actual.ErrorMessage, expected.ErrorMessage) ||
      !StrView_Eq(actual.Model, expected.Model) ||
      !StrView_Eq(actual.Provider, expected.Provider) ||
      !StrView_Eq(actual.ToolCallId, expected.ToolCallId) ||
      !StrView_Eq(actual.ToolName, expected.ToolName) ||
      !StrView_Eq(actual.Process.SessionId, expected.Process.SessionId) ||
      actual.Process.State != expected.Process.State ||
      actual.Process.HasExitCode != expected.Process.HasExitCode ||
      actual.Process.ExitCode != expected.Process.ExitCode ||
      actual.Process.HeaderBytes != expected.Process.HeaderBytes ||
      actual.Content.Count != expected.Content.Count)
    return false;
  for (u32 i = 0; i < actual.Content.Count; i++) {
    const Content& a = actual.Content.Data[i];
    const Content& e = expected.Content.Data[i];
    if (a.Kind != e.Kind || !StrView_Eq(a.Text, e.Text) ||
        !StrView_Eq(a.ToolId, e.ToolId) || !StrView_Eq(a.ToolName, e.ToolName) ||
        !StrView_Eq(a.ToolArgsJson, e.ToolArgsJson) ||
        !StrView_Eq(a.ImageData, e.ImageData) ||
        !StrView_Eq(a.ImageMimeType, e.ImageMimeType) ||
        !StrView_Eq(a.Signature, e.Signature))
      return false;
  }
  return true;
}

static bool SnapshotArenaOwns(const Arena* arena, const void* data, usize size) {
  if (!size) return true;
  usize begin = (usize)data;
  usize base = (usize)arena->Base;
  return begin >= base && begin - base <= arena->Used &&
         size <= arena->Used - (begin - base);
}

static bool SnapshotIsOwned(const Arena* arena, const AgentTranscriptSnapshot& snapshot) {
  const Array<Message>& messages = snapshot.Transcript;
  if ((messages.Count && messages.Backing != arena) ||
      !SnapshotArenaOwns(arena, messages.Data, sizeof(Message) * messages.Count))
    return false;
  for (u32 i = 0; i < messages.Count; i++) {
    const Message& message = messages.Data[i];
    if ((message.Content.Count && message.Content.Backing != arena) ||
        !SnapshotArenaOwns(arena, message.Content.Data,
                          sizeof(Content) * message.Content.Count))
      return false;
    StrView fields[] = {message.ErrorMessage, message.Model, message.Provider,
                        message.ToolCallId, message.ToolName,
                        message.Process.SessionId};
    for (StrView field : fields)
      if (!SnapshotArenaOwns(arena, field.Data, field.Length)) return false;
    for (u32 j = 0; j < message.Content.Count; j++) {
      const Content& content = message.Content.Data[j];
      StrView nested[] = {content.Text, content.ToolId, content.ToolName,
                          content.ToolArgsJson, content.ImageData,
                          content.ImageMimeType, content.Signature};
      for (StrView field : nested)
        if (!SnapshotArenaOwns(arena, field.Data, field.Length)) return false;
    }
  }
  return true;
}

static void CheckTranscriptSuffixes(AgentHarness* harness) {
  Arena oracleArena = ArenaCreate();
  Array<Message> oracle = {};
  CHECK(SessionResult_IsOk(SessionReducer_Context(
      &oracleArena, &harness->Reduction, harness->Reduction.HeadId, &oracle)));
  u32 limits[] = {0, 1, 2, oracle.Count, oracle.Count + 3};
  for (u32 limit : limits) {
    for (u32 withWatch = 0; withWatch < 2; withWatch++) {
      Arena output = ArenaCreate();
      AgentTranscriptSnapshot snapshot = {};
      AgentHarnessWatch watch = {};
      SessionResult result =
          withWatch ? AgentHarness_WatchTranscript(&output, harness, 1, limit,
                                                    &snapshot, &watch)
                    : AgentHarness_SnapshotTranscript(&output, harness, limit, &snapshot);
      CHECK(SessionResult_IsOk(result));
      u32 count = limit && limit < oracle.Count ? limit : oracle.Count;
      CHECK_ALL(snapshot.Transcript.Count == count,
                snapshot.HasEarlierMessages == (count < oracle.Count),
                DurableId_Eq(snapshot.HeadId, harness->Reduction.HeadId),
                snapshot.Cursor == harness->Records.Data[harness->Records.Count - 1].Seq,
                !snapshot.Running, !snapshot.Faulted, SnapshotIsOwned(&output, snapshot));
      if (snapshot.Transcript.Count == count) {
        for (u32 i = 0; i < count; i++)
          CHECK(SnapshotMessageEq(snapshot.Transcript.Data[i],
                                  oracle.Data[oracle.Count - count + i]));
      }
      if (withWatch) {
        CHECK_ALL(watch.Cursor == snapshot.Cursor, watch.Count == 0);
        CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
      }
      ArenaRelease(&output);
    }
  }
  ArenaRelease(&oracleArena);
}

static void TestHarnessTranscriptProjection() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
  ScriptProvider script = {};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  DurableId root = harness.Reduction.HeadId;
  CheckTranscriptSuffixes(&harness);

  DurableId first = AppendSnapshotMessage(&harness, root, Message_User(&arena, SVL("one")));
  Message call = Message_AssistantEmpty(&arena);
  call.Stop = StopReason::ToolUse;
  Array_Push(&call.Content, Content_ToolCall(SVL("call"), SVL("echo"), SVL("{\"x\":1}")));
  DurableId assistant = AppendSnapshotMessage(&harness, first, call);
  DurableId result = AppendSnapshotMessage(
      &harness, assistant, Message_ToolResult(&arena, SVL("call"), SVL("echo"),
                                             SVL("tool result"), false));
  CheckTranscriptSuffixes(&harness);
  DurableId second = AppendSnapshotMessage(&harness, result, Message_User(&arena, SVL("two")));
  Message reply = Message_AssistantEmpty(&arena);
  Array_Push(&reply.Content, Content_Text(SVL("reply")));
  DurableId tail = AppendSnapshotMessage(&harness, second, reply);
  DurableId sibling = AppendSnapshotMessage(
      &harness, first, Message_User(&arena, SVL("inactive sibling")));
  CHECK(DurableId_Eq(harness.Reduction.HeadId, tail));
  CheckTranscriptSuffixes(&harness);
  CHECK(SessionResult_IsOk(AgentHarness_SetName(&harness, SVL("non-message tail"))));
  CheckTranscriptSuffixes(&harness);

  DurableId third = AppendSnapshotMessage(
      &harness, tail, Message_User(&arena, SVL("three")));
  DurableId thirdReply = AppendSnapshotMessage(&harness, third, reply);
  CheckTranscriptSuffixes(&harness);

  DurableId heads[] = {sibling, result, tail, root, thirdReply};
  for (DurableId head : heads) {
    CHECK(SessionResult_IsOk(AgentHarness_Navigate(&harness, head)));
    CheckTranscriptSuffixes(&harness);
  }
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  repository.Close(repository.Ctx);
  ArenaRelease(&arena);
}

static void TestHarnessTranscriptOwnership() {
  Arena arena = ArenaCreate();
  Arena output = ArenaCreate();
  Arena watchedOutput = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
  ScriptProvider script = {};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  Message expected[3] = {};
  expected[0] = Message_User(&arena, SVL("owned user text"));
  Array_Push(&expected[0].Content, Content_Image(SVL("dXNlcg=="), SVL("image/png")));
  expected[1] = Message_AssistantEmpty(&arena);
  expected[1].Stop = StopReason::ToolUse;
  expected[1].Use = Usage{7, 5, 3, 2, 17, 0};
  expected[1].Model = SVL("owned-model");
  expected[1].Provider = SVL("owned-provider");
  expected[1].ErrorMessage = SVL("owned diagnostic");
  Array_Push(&expected[1].Content, Content_Text(SVL("owned assistant text")));
  Array_Push(&expected[1].Content, Content_Thinking(SVL("owned thinking")));
  Array_Push(&expected[1].Content,
             Content_ToolCall(SVL("owned-call"), SVL("echo"), SVL("{\"nested\":{\"x\":[1,2]}}")));
  expected[1].Content.Data[0].Signature = SVL("text-item");
  expected[1].Content.Data[1].Signature = SVL("{\"encrypted_content\":\"opaque-reasoning\"}");
  expected[1].Content.Data[2].Signature = SVL("tool-item");
  expected[2] = Message_ToolResult(&arena, SVL("owned-call"), SVL("echo"),
                                   SVL("owned tool result"), true);
  expected[2].Process = {SVL("owned-session"), 3, 5, ProcessState::Exited, true};
  Array_Push(&expected[2].Content, Content_Image(SVL("cmVzdWx0"), SVL("image/jpeg")));
  DurableId head = harness.Reduction.HeadId;
  for (u32 i = 0; i < 3; i++) head = AppendSnapshotMessage(&harness, head, expected[i]);
  AgentTranscriptSnapshot snapshot = {};
  AgentTranscriptSnapshot watched = {};
  AgentHarnessWatch watch = {};
  CHECK(SessionResult_IsOk(
      AgentHarness_SnapshotTranscript(&output, &harness, 0, &snapshot)));
  CHECK(SessionResult_IsOk(
      AgentHarness_WatchTranscript(&watchedOutput, &harness, 4, 2, &watched, &watch)));
  bool owned = SnapshotIsOwned(&output, snapshot) && SnapshotIsOwned(&watchedOutput, watched);
  CHECK_ALL(owned, snapshot.Transcript.Count == 3, watched.Transcript.Count == 2,
            watched.HasEarlierMessages, !snapshot.HasEarlierMessages);

  for (u32 i = 1; i < harness.Records.Count; i++) {
    Message& source = harness.Records.Data[i].MessageEntry.Value;
    StrView fields[] = {source.ErrorMessage, source.Model, source.Provider,
                        source.ToolCallId, source.ToolName, source.Process.SessionId};
    for (StrView field : fields)
      if (field.Length) memset((void*)field.Data, '!', field.Length);
    for (u32 j = 0; j < source.Content.Count; j++) {
      Content& content = source.Content.Data[j];
      StrView nested[] = {content.Text, content.ToolId, content.ToolName,
                          content.ToolArgsJson, content.ImageData,
                          content.ImageMimeType, content.Signature};
      for (StrView field : nested)
        if (field.Length) memset((void*)field.Data, '!', field.Length);
      content = {};
    }
    source.Content.Count = 0;
  }
  AppendSnapshotMessage(&harness, head, Message_User(&arena, SVL("after snapshot")));
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  repository.Close(repository.Ctx);
  CHECK_ALL(DurableId_Eq(snapshot.HeadId, head), DurableId_Eq(watched.HeadId, head),
            snapshot.Cursor == 4, watched.Cursor == 4);
  if (owned && snapshot.Transcript.Count == 3 && watched.Transcript.Count == 2) {
    for (u32 i = 0; i < 3; i++)
      CHECK(SnapshotMessageEq(snapshot.Transcript.Data[i], expected[i]));
    for (u32 i = 0; i < 2; i++)
      CHECK(SnapshotMessageEq(watched.Transcript.Data[i], expected[i + 1]));
  }
  u64 cursor = watched.Cursor;
  ArenaRelease(&output);
  ArenaRelease(&watchedOutput);
  AgentHarnessEvent event = {};
  CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
  CHECK_ALL(event.Kind == AgentHarnessEventKind::DurableRecord, event.Cursor == cursor + 1);
  if (event.Kind == AgentHarnessEventKind::DurableRecord)
    CHECK(StrView_EqCStr(event.Record->MessageEntry.Value.Content.Data[0].Text,
                         "after snapshot"));
  CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
  ArenaRelease(&arena);
}

static usize HarnessSnapshotArenaBytes(AgentHarness* harness, bool committed) {
  Arena* arenas[] = {&harness->State, &harness->Runtime, &harness->Queued,
                     &harness->Work, &harness->Run.Mem, &harness->LastResult};
  usize bytes = 0;
  for (Arena* arena : arenas) bytes += committed ? arena->Committed : arena->Used;
  return bytes;
}

static void TestHarnessTranscriptMemory() {
  Arena arena = ArenaCreate();
  Arena output = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
  ScriptProvider script = {};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  AgentHarnessWatch watch = {};
  CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 4, &watch)));
  usize emptyWatchUsed = watch.Mem.Used;
  usize emptyWatchCommitted = watch.Mem.Committed;
  CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));

  const u32 payloadBytes = 4 * 1024 * 1024;
  char* payload = ArenaPushArray(&arena, char, payloadBytes + 1);
  memset(payload, 'x', payloadBytes);
  payload[payloadBytes] = 0;
  Message huge = Message_User(&arena, StrView{payload, payloadBytes});
  DurableId root = harness.Reduction.HeadId;
  DurableId first = AppendSnapshotMessage(&harness, root, huge);
  DurableId older = first;
  for (u32 i = 0; i < 1024; i++)
    older = AppendSnapshotMessage(&harness, older,
                                   Message_User(&arena, SVL("suffix-excluded message")));
  DurableId second = AppendSnapshotMessage(&harness, older, huge);
  AppendSnapshotMessage(
      &harness, second, Message_ToolResult(&arena, SVL("tail"), SVL("echo"), SVL("tiny"), false));
  AppendSnapshotMessage(&harness, root, huge);
  CHECK(SessionResult_IsOk(AgentHarness_SetName(&harness, StrView{payload, payloadBytes})));
  CHECK(harness.State.Used >= (usize)payloadBytes * 4);

  usize used = HarnessSnapshotArenaBytes(&harness, false);
  usize committed = HarnessSnapshotArenaBytes(&harness, true);
  usize callerUsed = arena.Used;
  usize callerCommitted = arena.Committed;
  u64 reads = memory.ReadAllCalls;
  for (u32 repetition = 0; repetition < 24; repetition++) {
    u32 limit = 1;
    AgentTranscriptSnapshot snapshot = {};
    SessionResult result =
        repetition % 2
            ? AgentHarness_WatchTranscript(&output, &harness, 4, limit, &snapshot, &watch)
            : AgentHarness_SnapshotTranscript(&output, &harness, limit, &snapshot);
    CHECK(SessionResult_IsOk(result));
    CHECK_ALL(snapshot.Transcript.Count == 1u,
              snapshot.HasEarlierMessages,
              SnapshotIsOwned(&output, snapshot),
              ContextTextEq(&snapshot.Transcript, snapshot.Transcript.Count - 1,
                            Role::ToolResult, "tiny"),
              output.Used < (usize)64 * 1024, output.Committed <= (usize)128 * 1024);
      if (repetition % 2)
        CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
      ArenaReset(&output);
      ArenaTrim(&output, 0);
      CHECK_ALL(output.Used == 0, output.Committed == 0);
      CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 4, &watch)));
      CHECK_ALL(watch.Count == 0, watch.Mem.Used == emptyWatchUsed,
                watch.Mem.Committed == emptyWatchCommitted,
                watch.Cursor == harness.Records.Data[harness.Records.Count - 1].Seq);
      CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
      CHECK_ALL(HarnessSnapshotArenaBytes(&harness, false) == used,
                HarnessSnapshotArenaBytes(&harness, true) == committed,
                arena.Used == callerUsed, arena.Committed == callerCommitted,
                memory.ReadAllCalls == reads, harness.WatcherCount == 0);
  }

  MemoryRepository_FailAfterAppends(&memory, 0);
  CHECK(AgentHarness_SetName(&harness, SVL("cannot persist")).Status == SessionStatus::IoError);
  AgentTranscriptSnapshot faulted = {};
  CHECK(SessionResult_IsOk(
      AgentHarness_SnapshotTranscript(&output, &harness, 1, &faulted)));
  CHECK_ALL(faulted.Faulted, !faulted.Running,
            faulted.Cursor == harness.Records.Data[harness.Records.Count - 1].Seq);
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  repository.Close(repository.Ctx);
  ArenaRelease(&output);
  ArenaRelease(&arena);
}

static void TestHarnessTranscriptWatchFailures() {
  Arena arena = ArenaCreate();
  Arena output = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
  ScriptProvider script = {};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  AgentTranscriptSnapshot snapshot = {};
  AgentHarnessWatch rejected = {};
  CHECK(AgentHarness_Watch(&harness, AGENT_HARNESS_MAX_WATCH_EVENTS + 1, &rejected).Status ==
        SessionStatus::InvalidArgument);
  CHECK(AgentHarness_WatchTranscript(&output, &harness, AGENT_HARNESS_MAX_WATCH_EVENTS + 1,
                                     0, &snapshot, &rejected).Status ==
        SessionStatus::InvalidArgument);
  CHECK_ALL(!rejected.Initialized, !rejected.Registered, rejected.Mem.Base == nullptr,
            harness.WatcherCount == 0, output.Used == 0, output.Committed == 0);
  AgentHarnessWatch* watches = ArenaPushArray(&arena, AgentHarnessWatch,
                                             AGENT_HARNESS_MAX_WATCHERS);
  for (u32 i = 0; i < AGENT_HARNESS_MAX_WATCHERS; i++) {
    watches[i] = {};
    CHECK(SessionResult_IsOk(
        i % 2 ? AgentHarness_Watch(&harness, 0, &watches[i])
              : AgentHarness_WatchTranscript(&output, &harness, AGENT_HARNESS_MAX_WATCH_EVENTS,
                                              1, &snapshot, &watches[i])));
    CHECK(watches[i].Capacity == (i % 2 ? 16u : AGENT_HARNESS_MAX_WATCH_EVENTS));
  }
  ArenaReset(&output);
  ArenaTrim(&output, 0);
  CHECK(AgentHarness_Watch(&harness, 1, &watches[0]).Status == SessionStatus::InvalidArgument);
  CHECK(AgentHarness_Watch(&harness, 1, &rejected).Status == SessionStatus::Busy);
  CHECK(AgentHarness_WatchTranscript(&output, &harness, 1, 0, &snapshot, &rejected).Status ==
        SessionStatus::Busy);
  CHECK_ALL(harness.WatcherCount == AGENT_HARNESS_MAX_WATCHERS,
            !rejected.Initialized, !rejected.Registered, rejected.Mem.Base == nullptr,
            output.Used == 0, output.Committed == 0);
  for (u32 i = 0; i < AGENT_HARNESS_MAX_WATCHERS; i++)
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watches[i])));

  DurableId root = harness.Reduction.HeadId;
  DurableId active = AppendSnapshotMessage(&harness, root, Message_User(&arena, SVL("active")));
  DurableId child = AppendSnapshotMessage(&harness, active, Message_User(&arena, SVL("child")));
  (void)child;
  SessionRecord* damaged = &harness.Records.Data[harness.Records.Count - 1];
  DurableId savedParent = damaged->MessageEntry.ParentId;
  damaged->MessageEntry.ParentId = DurableId_Generate();
  AgentHarnessWatch watch = {};
  CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 4, &watch)));
  CHECK_ALL(watch.Mem.Used == 0, watch.Mem.Committed == 0, harness.WatcherCount == 1);
  usize used = HarnessSnapshotArenaBytes(&harness, false);
  usize committed = HarnessSnapshotArenaBytes(&harness, true);
  for (u32 i = 0; i < 16; i++) {
    CHECK(AgentHarness_SnapshotTranscript(&output, &harness, 1, &snapshot).Status ==
          SessionStatus::Corrupt);
    CHECK(AgentHarness_WatchTranscript(&output, &harness, 4, 1, &snapshot, &rejected).Status ==
          SessionStatus::Corrupt);
    CHECK_ALL(!rejected.Initialized, !rejected.Registered, rejected.Owner == nullptr,
              rejected.Mem.Base == nullptr, harness.WatcherCount == 1,
              harness.Watchers[0] == &watch, output.Used == 0, output.Committed == 0,
              HarnessSnapshotArenaBytes(&harness, false) == used,
              HarnessSnapshotArenaBytes(&harness, true) == committed);
  }
  damaged->MessageEntry.ParentId = savedParent;
  u64 cursor = watch.Cursor;
  CHECK(SessionResult_IsOk(AgentHarness_SetName(&harness, SVL("still watching"))));
  AgentHarnessEvent event = {};
  CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
  CHECK_ALL(event.Kind == AgentHarnessEventKind::DurableRecord, event.Cursor == cursor + 1,
            watch.Count == 0);
  CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
  CHECK(SessionResult_IsOk(AgentHarness_Navigate(&harness, active)));
  CHECK(SessionResult_IsOk(
      AgentHarness_WatchTranscript(&output, &harness, 4, 1, &snapshot, &rejected)));
  CHECK_ALL(harness.WatcherCount == 1, rejected.Registered);
  CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&rejected)));
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  repository.Close(repository.Ctx);
  ArenaRelease(&output);
  ArenaRelease(&arena);
}

struct SnapshotAppendThread {
  AgentHarness* Harness;
  DurableId Parent;
  u32 First;
  u32 Count;
  volatile i32 Ready;
  volatile i32 Release;
  SessionResult Result;
};

static void AppendSnapshotThread(void* context) {
  SnapshotAppendThread* append = (SnapshotAppendThread*)context;
  Arena arena = ArenaCreate();
  Atomic_StoreI32(&append->Ready, 1);
  while (!Atomic_LoadI32(&append->Release)) Sleep_Ms(1);
  DurableId parent = append->Parent;
  for (u32 i = 0; i < append->Count; i++) {
    ArenaReset(&arena);
    SessionRecord record = {};
    record.EntryId = DurableId_Generate();
    record.Kind = SessionRecordKind::Message;
    record.MessageEntry.ParentId = parent;
    record.MessageEntry.Value = Message_User(&arena, SVL("concurrent"));
    record.MessageEntry.Value.Timestamp = append->First + i;
    append->Result = AgentHarness_Append(append->Harness, &record, 1);
    if (!SessionResult_IsOk(append->Result)) break;
    parent = record.EntryId;
  }
  ArenaRelease(&arena);
}

static void TestHarnessTranscriptWatchBoundary() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
  ScriptProvider script = {};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  for (u32 iteration = 0; iteration < 16; iteration++) {
    Arena output = ArenaCreate();
    SnapshotAppendThread append = {};
    append.Harness = &harness;
    append.Parent = harness.Reduction.HeadId;
    append.First = harness.Records.Count;
    append.Count = 32;
    Thread thread = {};
    bool started = Thread_Start(&thread, AppendSnapshotThread, &append);
    CHECK(started);
    if (!started) {
      ArenaRelease(&output);
      break;
    }
    u32 waited = 0;
    while (!Atomic_LoadI32(&append.Ready) && waited++ < 2000) Sleep_Ms(1);
    CHECK(Atomic_LoadI32(&append.Ready) != 0);
    Atomic_StoreI32(&append.Release, 1);
    AgentTranscriptSnapshot snapshot = {};
    AgentHarnessWatch watch = {};
    SessionResult subscribed =
        AgentHarness_WatchTranscript(&output, &harness, 64, 7, &snapshot, &watch);
    CHECK(SessionResult_IsOk(subscribed));
    Thread_Join(&thread);
    CHECK(SessionResult_IsOk(append.Result));
    if (!SessionResult_IsOk(subscribed)) {
      ArenaRelease(&output);
      break;
    }
    u64 cursor = snapshot.Cursor;
    u32 count = cursor - 1 < 7 ? (u32)(cursor - 1) : 7;
    CHECK_ALL(snapshot.Transcript.Count == count,
              snapshot.HasEarlierMessages == (cursor - 1 > count),
              cursor >= append.First, cursor <= harness.Records.Count,
              DurableId_Eq(snapshot.HeadId, harness.Records.Data[(u32)cursor - 1].EntryId));
    if (snapshot.Transcript.Count == count) {
      for (u32 i = 0; i < count; i++)
        CHECK(snapshot.Transcript.Data[i].Timestamp == cursor - count + i);
    }
    ArenaRelease(&output);
    Message afterRelease = Message_User(&arena, SVL("after release"));
    afterRelease.Timestamp = harness.Records.Count;
    DurableId last = AppendSnapshotMessage(&harness, harness.Reduction.HeadId, afterRelease);
    CHECK(SessionResult_IsOk(AgentHarness_WatchRequestClose(&watch)));
    u32 delivered = 0;
    for (;;) {
      Arena eventArena = ArenaCreate();
      AgentHarnessEvent event = {};
      SessionResult next = AgentHarness_WatchNext(&eventArena, &watch, &event);
      if (!SessionResult_IsOk(next)) {
        CHECK(next.Status == SessionStatus::InvalidState);
        ArenaRelease(&eventArena);
        break;
      }
      delivered++;
      CHECK_ALL(event.Kind == AgentHarnessEventKind::DurableRecord,
                event.Cursor == cursor + delivered);
      if (event.Kind == AgentHarnessEventKind::DurableRecord)
        CHECK_ALL(event.Record->Seq == event.Cursor,
                  DurableId_Eq(event.Record->EntryId,
                                harness.Records.Data[(u32)event.Cursor - 1].EntryId));
      ArenaRelease(&eventArena);
    }
    CHECK_ALL(cursor + delivered == harness.Records.Data[harness.Records.Count - 1].Seq,
              DurableId_Eq(last, harness.Reduction.HeadId), !watch.Lagged);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
  }
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  repository.Close(repository.Ctx);
  ArenaRelease(&arena);
}

static void TestHarnessWatchers() {
  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep step = {};
    step.Text = SVL("watched response");
    step.Stop = StopReason::Stop;
    ScriptProvider script = {&step, 1, 0};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

    AgentTranscriptSnapshot initial = {};
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(
        AgentHarness_WatchTranscript(&arena, &harness, 16, 0, &initial, &watch)));
    CHECK_ALL(initial.Cursor == 1, initial.Transcript.Count == 0, !initial.Running, !initial.Faulted);
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("watched prompt"))));

    u32 durableCount = 0;
    u32 transientCount = 0;
    bool sawDelta = false;
    u64 durableCursor = initial.Cursor;
    bool finished = false;
    while (!finished) {
      AgentHarnessEvent event = {};
      CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
      if (event.Kind == AgentHarnessEventKind::DurableRecord) {
        durableCount++;
        durableCursor++;
        CHECK_ALL(event.Cursor == durableCursor, event.Record->Seq == event.Cursor);
      } else {
        transientCount++;
        if (event.Kind == AgentHarnessEventKind::TransientStream &&
            event.Stream.Kind == StreamEventKind::TextDelta) {
          sawDelta = true;
          CHECK(StrView_EqCStr(event.Stream.Delta, "watched response"));
        }
        if (event.Kind == AgentHarnessEventKind::TransientAgentEnd) finished = true;
      }
    }
    CHECK_ALL(durableCount == 2, transientCount == 9, sawDelta, durableCursor == initial.Cursor + 2);

    AgentTranscriptSnapshot complete = {};
    CHECK(SessionResult_IsOk(AgentHarness_SnapshotTranscript(&arena, &harness, 0, &complete)));
    CHECK_ALL(complete.Cursor == initial.Cursor + 2, complete.Transcript.Count == 2,
              ContextTextEq(&complete.Transcript, 0, Role::User, "watched prompt"),
              ContextTextEq(&complete.Transcript, 1, Role::Assistant, "watched response"));

    AgentHarnessSummary summary = {};
    CHECK(SessionResult_IsOk(AgentHarness_Summarize(&arena, &harness, &summary)));
    CHECK_ALL(summary.Cursor == complete.Cursor, summary.RecordCount == 3,
              DurableId_IsSet(summary.SessionId), DurableId_IsSet(summary.HeadId),
              !summary.Running, !summary.Faulted);
    SessionInfo described = {};
    CHECK(SessionResult_IsOk(AgentHarness_DescribeSession(&arena, &harness, &described)));
    CHECK_ALL(DurableId_Eq(described.SessionId, summary.SessionId),
              described.UserMessageCount == 1, described.AssistantMessageCount == 1,
              !described.Busy);
    AgentHarnessWatch* barePtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *barePtr = AgentHarnessWatch{};
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 16, barePtr)));
    CHECK(barePtr->Cursor == complete.Cursor);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(barePtr)));
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep step = {};
    step.Text = SVL("overflow");
    step.Stop = StopReason::Stop;
    ScriptProvider script = {&step, 1, 0};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 2, &watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("overflow prompt"))));
    AgentHarnessEvent event = {};
    CHECK(AgentHarness_WatchNext(&arena, &watch, &event).Status == SessionStatus::WatcherLagged);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    CancelProviderState providerState = {};
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("watch concurrency");
    config.ModelInfo.Id = SVL("cancel-model");
    config.ModelInfo.Provider = SVL("test");
    config.ProviderImpl.Ctx = &providerState;
    config.ProviderImpl.Stream = CancelProviderStream;
    config.ToolExec = ToolExecution::Parallel;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 32, &watch)));

    HarnessRunThread run = {};
    run.Harness = &harness;
    run.Prompt = SVL("cancel me");
    Thread thread = {};
    CHECK(Thread_Start(&thread, RunHarnessThread, &run));
    u32 waited = 0;
    while (!Atomic_LoadI32(&providerState.Started) && waited < 2000) {
      Sleep_Ms(1);
      waited++;
    }
    CHECK(Atomic_LoadI32(&providerState.Started) != 0);
    AgentTranscriptSnapshot running = {};
    CHECK(SessionResult_IsOk(
        AgentHarness_SnapshotTranscript(&arena, &harness, 1, &running)));
    CHECK_ALL(running.Running, !running.Faulted, running.Cursor == 2,
              running.Transcript.Count == 1,
              ContextTextEq(&running.Transcript, 0, Role::User, "cancel me"));
    CHECK(SessionResult_IsOk(AgentHarness_QueueSteering(&harness, SVL("queued concurrently"))));
    CHECK(SessionResult_IsOk(AgentHarness_RequestCancel(&harness)));
    Thread_Join(&thread);
    CHECK(run.Result.Status == SessionStatus::Cancelled);

    WatchTally tally = DrainUntilAgentEnd(&arena, &watch);
    CHECK_ALL(tally.CursorMonotonic, tally.Durable == 2, tally.AgentStart == 1, tally.AgentEnd == 1,
              tally.TurnStart == 1, tally.TurnEnd == 1, tally.QueueUpdate >= 1,
              tally.CancelRequested >= 1);

    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    CHECK(tally.LastDurableCursor == records.Data[records.Count - 1].Seq);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptProvider script = {};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 4, &watch)));
    WatchWaitThread wait = {};
    wait.Watch = &watch;
    Thread thread = {};
    CHECK(Thread_Start(&thread, WaitForWatchThread, &wait));
    u32 waited = 0;
    bool consumerWaiting = false;
    while (!consumerWaiting && waited < 2000) {
      Mutex_Lock(&watch.Lock);
      consumerWaiting = watch.Waiting != 0;
      Mutex_Unlock(&watch.Lock);
      if (!consumerWaiting) Sleep_Ms(1);
      waited++;
    }
    CHECK_ALL(wait.Started != 0, consumerWaiting);
    CHECK(SessionResult_IsOk(AgentHarness_WatchRequestClose(&watch)));
    SessionResult closeWhileWaiting = AgentHarness_WatchClose(&watch);
    CHECK(closeWhileWaiting.Status == SessionStatus::Busy || SessionResult_IsOk(closeWhileWaiting));
    Thread_Join(&thread);
    CHECK(wait.Result.Status == SessionStatus::InvalidState);
    if (closeWhileWaiting.Status == SessionStatus::Busy)
      closeWhileWaiting = AgentHarness_WatchClose(&watch);
    CHECK(SessionResult_IsOk(closeWhileWaiting));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptProvider first = {};
    ScriptProvider second = {};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&first, nullptr, 0);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    Model model = {};
    model.Provider = SVL("script-next");
    model.Id = SVL("model-next");
    model.ContextWindow = 200000;
    model.EffortMask = ModelEffort_Bit(ModelEffort::Medium);
    model.DefaultEffort = ModelEffort::Medium;
    ModelRequestProfile profile = {ModelEffort::Medium, 200000};
    Provider provider = ScriptProvider_Make(&second);
    CHECK(SessionResult_IsOk(AgentHarness_SetModel(&harness, model, provider, profile)));
    SessionReduction state = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &state)));
    CHECK_ALL(!harness.Running, StrView_Eq(state.Provider, model.Provider),
              StrView_Eq(state.Model, model.Id), StrView_Eq(harness.Config.ModelInfo.Id, model.Id),
              harness.Config.Stream.Profile.Effort == ModelEffort::Medium,
              harness.Config.Stream.Profile.ContextWindow == 200000);
    Model invalid = model;
    invalid.Id = SVL("invalid-profile");
    CHECK(AgentHarness_SetModel(&harness, invalid, provider,
                               ModelRequestProfile{ModelEffort::High, 200000})
              .Status == SessionStatus::InvalidArgument);
    CHECK_ALL(StrView_Eq(harness.Config.ModelInfo.Id, model.Id),
              harness.Config.Stream.Profile.Effort == ModelEffort::Medium);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

}

static void TestHarnessToolsAndHooks() {
  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

    ExecutionCounter executions = {};
    Mutex_Init(&executions.Lock);
    Tool delay = {};
    delay.Name = SVL("delay");
    delay.Description = SVL("delay for a test");
    delay.ParamsJsonSchema = SVL(
        "{\"type\":\"object\",\"properties\":{\"label\":{\"type\":\"string\"},"
        "\"delay\":{\"type\":\"integer\",\"minimum\":0}},\"required\":"
        "[\"label\",\"delay\"],\"additionalProperties\":false}");
    delay.Ctx = &executions;
    delay.Execute = DelayExec;

    ScriptToolCall calls[2] = {};
    calls[0] = ScriptToolCall{SVL("delay"), SVL("slow"), SVL("{\"label\":\"slow\",\"delay\":40}")};
    calls[1] = ScriptToolCall{SVL("delay"), SVL("fast"), SVL("{\"label\":\"fast\",\"delay\":1}")};
    ScriptStep steps[2] = {};
    steps[0].Tools = calls;
    steps[0].ToolCount = 2;
    steps[1].Text = SVL("complete");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &delay, 1);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(AgentHarness_Watch(&harness, 64, &watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("run parallel tools"))));

    StrView liveEnds[2] = {};
    StrView durableResults[2] = {};
    u32 liveEndCount = 0;
    u32 durableResultCount = 0;
    u32 updateCount = 0;
    bool finished = false;
    while (!finished) {
      AgentHarnessEvent event = {};
      CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
      if (event.Kind == AgentHarnessEventKind::TransientToolUpdate) {
        updateCount++;
      } else if (event.Kind == AgentHarnessEventKind::TransientToolEnd && liveEndCount < 2) {
        liveEnds[liveEndCount++] = StrView_Dup(&arena, event.Tool.CallId);
      } else if (event.Kind == AgentHarnessEventKind::DurableRecord) {
        if (event.Record->Kind == SessionRecordKind::Message &&
            event.Record->MessageEntry.Value.Kind == Role::ToolResult && durableResultCount < 2) {
          durableResults[durableResultCount++] =
              StrView_Dup(&arena, event.Record->MessageEntry.Value.ToolCallId);
        }
      } else if (event.Kind == AgentHarnessEventKind::TransientAgentEnd) {
        finished = true;
      }
    }
    CHECK_ALL(ExecutionCounter_Read(&executions) == 2, updateCount == 2,
              liveEndCount == 2,
              StrView_EqCStr(liveEnds[0], "fast"), StrView_EqCStr(liveEnds[1], "slow"),
              durableResultCount == 2, StrView_EqCStr(durableResults[0], "slow"),
              StrView_EqCStr(durableResults[1], "fast"));
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    Mutex_Destroy(&executions.Lock);
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ExecutionCounter executions = {};
    Mutex_Init(&executions.Lock);
    Tool delay = {};
    delay.Name = SVL("delay");
    delay.Description = SVL("validated delay");
    delay.ParamsJsonSchema = SVL(
        "{\"type\":\"object\",\"properties\":{\"label\":{\"type\":\"string\"},"
        "\"delay\":{\"type\":\"integer\"}},\"required\":[\"label\",\"delay\"]}");
    delay.Ctx = &executions;
    delay.Execute = DelayExec;
    ScriptToolCall invalidCalls[2] = {};
    invalidCalls[0] = ScriptToolCall{
        SVL("delay"), SVL("invalid-delay"),
        SVL("{\"label\":\"bad\",\"delay\":\"later\"}")};
    invalidCalls[1] =
        ScriptToolCall{SVL("delay"), SVL("malformed-delay"), SVL("not-json")};
    ScriptStep step = {};
    step.Tools = invalidCalls;
    step.ToolCount = 2;
    ScriptProvider script = {&step, 1, 0};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &delay, 1);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("validate tool"))));
    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(
        ExecutionCounter_Read(&executions) == 0, context.Count == 5,
        context.Data[2].Kind == Role::ToolResult, context.Data[2].IsError,
        StrView_Contains(context.Data[2].Content.Data[0].Text,
                         "Validation failed for tool"),
        context.Data[3].Kind == Role::ToolResult, context.Data[3].IsError,
        StrView_Contains(context.Data[3].Content.Data[0].Text,
                         "Tool arguments are invalid JSON"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    Mutex_Destroy(&executions.Lock);

    SessionLog emptySchemaLog = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &emptySchemaLog)));
    Tool emptySchema = delay;
    emptySchema.ParamsJsonSchema = {};
    AgentHarness emptySchemaHarness = {};
    AgentHarnessConfig emptySchemaConfig = ScriptConfig(&script, &emptySchema, 1);
    CHECK(SessionResult_IsOk(
        AgentHarness_Init(&emptySchemaHarness, emptySchemaLog, &emptySchemaConfig)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&emptySchemaHarness)));

    SessionLog invalidLog = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &invalidLog)));
    Tool unsupported = delay;
    unsupported.ParamsJsonSchema = SVL("{\"type\":\"string\",\"pattern\":\"x\"}");
    AgentHarness invalidHarness = {};
    AgentHarnessConfig invalidConfig = ScriptConfig(&script, &unsupported, 1);
    CHECK(AgentHarness_Init(&invalidHarness, invalidLog, &invalidConfig).Status ==
          SessionStatus::InvalidArgument);
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("echo arguments");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Execute = EchoExec;
    ScriptStep steps[2] = {};
    ScriptToolCall hookCall[1] = {ScriptToolCall{SVL("echo"), SVL("hook-call"), SVL("{}")}};
    steps[0].Tools = hookCall;
    steps[0].ToolCount = 1;
    steps[1].Text = SVL("hooked run complete");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};
    HarnessHookState hookState = {};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.Hooks.User = &hookState;
    config.Hooks.BeforeRun = HookBeforeRun;
    config.Hooks.BeforeContext = HookBeforeContext;
    config.Hooks.BeforeProvider = HookBeforeProvider;
    config.Hooks.AfterProvider = HookAfterProvider;
    config.Hooks.RewriteToolArguments = HookRewriteArguments;
    config.Hooks.AfterTurn = HookAfterTurn;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("original prompt"))));

    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(context.Count == 4,
              ContextTextEq(&context, 0, Role::User, "hooked durable prompt"),
              ContextTextEq(&context, 2, Role::ToolResult, "echo:{\"hooked\":true}"),
              ContextTextEq(&context, 3, Role::Assistant, "hooked run complete"),
              hookState.BeforeRunCount == 1, hookState.BeforeContextCount == 2,
              hookState.BeforeProviderCount == 2, hookState.AfterProviderCount == 2,
              hookState.RewriteCount == 1, hookState.AfterTurnCount == 1,
              hookState.FirstContextCount == 2, hookState.LastContextCount == 4);

    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    CHECK(AllNonRootAreMessages(&records));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep step = {};
    step.Text = SVL("completed before hook");
    step.Stop = StopReason::Stop;
    ScriptProvider script = {&step, 1, 0};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    config.Hooks.AfterTurn = FailAfterTurn;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(
        AgentHarness_Watch(&harness, 16, &watch)));
    CHECK(AgentHarness_Run(&harness, SVL("go")).Status ==
          SessionStatus::HookError);
    WatchTally tally = DrainUntilAgentEnd(&arena, &watch);
    CHECK_ALL(tally.AgentEnd == 1,
              tally.AgentEndOutcome == AgentTurnOutcome::Failed,
              tally.AgentEndErrorMentionsHook);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    u32 executions = 0;
    Tool tool = {};
    tool.Name = SVL("blocked");
    tool.Description = SVL("must not execute");
    tool.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    tool.Ctx = &executions;
    tool.Execute = CountExec;
    ScriptStep step = {};
    ScriptToolCall blockedCall[1] = {
        ScriptToolCall{SVL("blocked"), SVL("blocked-call"), SVL("{}")}};
    step.Tools = blockedCall;
    step.ToolCount = 1;
    ScriptProvider script = {&step, 1, 0};
    u32 hookCalls = 0;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &tool, 1);
    config.Hooks.User = &hookCalls;
    config.Hooks.RewriteToolArguments = FailRewriteArguments;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(AgentHarness_Run(&harness, SVL("block tool")).Status == SessionStatus::HookError);
    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    CHECK_ALL(hookCalls == 1, executions == 0, context.Count == 3,
              context.Data[2].Kind == Role::ToolResult, context.Data[2].IsError,
              ContextTextEq(&context, 2, Role::ToolResult, "tool hook failed"),
              AllNonRootAreMessages(&records), records.Count == 4);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    u32 executions = 0;
    Tool tool = {};
    tool.Name = SVL("gated");
    tool.Description = SVL("must not execute");
    tool.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    tool.Ctx = &executions;
    tool.Execute = CountExec;
    ScriptStep steps[2] = {};
    ScriptToolCall gatedCall[1] = {
        ScriptToolCall{SVL("gated"), SVL("gate-call"), SVL("{\"k\":1}")}};
    steps[0].Tools = gatedCall;
    steps[0].ToolCount = 1;
    steps[1].Text = SVL("after block");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    GateScript gate = {};
    gate.BlockTool = SVL("gated");
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &tool, 1);
    config.Hooks.User = &gate;
    config.Hooks.BeforeTool = ScriptedToolGate;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("gate me"))));
    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(gate.Calls == 1, executions == 0, context.Count == 4,
              context.Data[2].Kind == Role::ToolResult, context.Data[2].IsError,
              ContextTextEq(&context, 2, Role::ToolResult, "Tool execution was blocked"),
              ContextTextEq(&context, 3, Role::Assistant, "after block"));
    CHECK(StrView_EqCStr(StrView{gate.LastCallId, gate.LastCallIdLength}, "gate-call"));
    CHECK(StrView_EqCStr(StrView{gate.LastArgumentsJson, gate.LastArgumentsJsonLength},
                         "{\"k\":1}"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    u32 executions = 0;
    Tool tools[2] = {};
    tools[0].Name = SVL("gated");
    tools[0].Description = SVL("must not execute");
    tools[0].ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    tools[0].Ctx = &executions;
    tools[0].Execute = CountExec;
    tools[1].Name = SVL("sibling");
    tools[1].Description = SVL("must execute");
    tools[1].ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    tools[1].Ctx = &executions;
    tools[1].Execute = CountExec;
    ScriptStep steps[2] = {};
    ScriptToolCall batch[2] = {ScriptToolCall{SVL("gated"), SVL("gate-call"), SVL("{}")},
                               ScriptToolCall{SVL("sibling"), SVL("sibling-call"), SVL("{}")}};
    steps[0].Tools = batch;
    steps[0].ToolCount = 2;
    steps[1].Text = SVL("done");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    GateScript gate = {};
    gate.BlockTool = SVL("gated");
    gate.Reason = SVL("policy says no");
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, tools, 2);
    config.Hooks.User = &gate;
    config.Hooks.BeforeTool = ScriptedToolGate;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("mixed batch"))));
    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(gate.Calls == 2, executions == 1,
              ContextTextEq(&context, 2, Role::ToolResult, "policy says no"),
              context.Data[2].IsError,
              ContextTextEq(&context, 3, Role::ToolResult, "ran"),
              !context.Data[3].IsError);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    u32 executions = 0;
    Tool tools[2] = {};
    tools[0].Name = SVL("gated");
    tools[0].Description = SVL("blocked with terminate");
    tools[0].ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    tools[0].Ctx = &executions;
    tools[0].Execute = CountExec;
    tools[1].Name = SVL("sibling");
    tools[1].Description = SVL("must execute");
    tools[1].ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    tools[1].Ctx = &executions;
    tools[1].Execute = CountExec;
    ScriptStep steps[2] = {};
    ScriptToolCall batch[2] = {ScriptToolCall{SVL("gated"), SVL("gate-call"), SVL("{}")},
                               ScriptToolCall{SVL("sibling"), SVL("sibling-call"), SVL("{}")}};
    steps[0].Tools = batch;
    steps[0].ToolCount = 2;
    steps[1].Text = SVL("kept going");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    GateScript gate = {};
    gate.BlockTool = SVL("gated");
    gate.Reason = SVL("stop this one");
    gate.TerminateOnlyTool = SVL("gated");
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, tools, 2);
    config.Hooks.User = &gate;
    config.Hooks.BeforeTool = ScriptedToolGate;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("partial terminate"))));
    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(executions == 1, context.Count == 5,
              ContextTextEq(&context, 4, Role::Assistant, "kept going"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    u32 executions = 0;
    Tool tool = {};
    tool.Name = SVL("gated");
    tool.Description = SVL("blocked with terminate");
    tool.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    tool.Ctx = &executions;
    tool.Execute = CountExec;
    ScriptStep steps[2] = {};
    ScriptToolCall gatedCall[1] = {ScriptToolCall{SVL("gated"), SVL("gate-call"), SVL("{}")}};
    steps[0].Tools = gatedCall;
    steps[0].ToolCount = 1;
    steps[1].Text = SVL("never reached");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    GateScript gate = {};
    gate.BlockTool = SVL("gated");
    gate.Reason = SVL("halt");
    gate.Terminate = true;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &tool, 1);
    config.Hooks.User = &gate;
    config.Hooks.BeforeTool = ScriptedToolGate;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("full terminate"))));
    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(executions == 0, context.Count == 3,
              ContextTextEq(&context, 2, Role::ToolResult, "halt"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

    Tool steer = {};
    steer.Name = SVL("steer");
    steer.Description = SVL("queue steering");
    steer.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    steer.Execute = SteerExec;
    ScriptStep steps[2] = {};
    ScriptToolCall steerCall[1] = {ScriptToolCall{SVL("steer"), SVL("call-steer"), SVL("{}")}};
    steps[0].Tools = steerCall;
    steps[0].ToolCount = 1;
    steps[1].Text = SVL("after steering");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    AgentHarness harness = {};
    steer.Ctx = &harness;
    AgentHarnessConfig config = ScriptConfig(&script, &steer, 1);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    usize queuedBaseline = harness.Queued.Used;
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("start"))));
    CHECK(harness.Queued.Used == queuedBaseline);

    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(context.Count == 5, context.Data[1].Kind == Role::Assistant,
              ContextTextEq(&context, 2, Role::ToolResult, "queued"),
              ContextTextEq(&context, 3, Role::User, "steered durably"),
              ContextTextEq(&context, 4, Role::Assistant, "after steering"));

    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    CHECK(AllNonRootAreMessages(&records));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

}

static void TestHarnessPerTurnHooks() {
  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("echo arguments");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Execute = EchoExec;
    ScriptStep steps[2] = {};
    ScriptToolCall call[1] = {ScriptToolCall{SVL("echo"), SVL("stop-call"), SVL("{}")}};
    steps[0].Tools = call;
    steps[0].ToolCount = 1;
    steps[1].Text = SVL("must never run");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    TurnHookState hooks = {};
    hooks.StopAfterTurn = 1;
    hooks.SteeringBudget = 4;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.Hooks.User = &hooks;
    config.Hooks.PrepareNextTurn = HookPrepareNextTurn;
    config.Hooks.ShouldStopAfterTurn = HookShouldStopAfterTurn;
    config.Hooks.GetSteeringMessages = HookSteeringMessages;
    config.Hooks.GetFollowUpMessages = HookFollowUpMessages;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("stop after one turn"))));

    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(script.Index == 1, hooks.PrepareCount == 1, hooks.ShouldStopCount == 1,
              hooks.SteeringCount == 1, hooks.FollowUpCount == 0, context.Count == 4,
              ContextTextEq(&context, 1, Role::User, "hook steering"),
              context.Data[2].Kind == Role::Assistant,
              context.Data[3].Kind == Role::ToolResult);
    CHECK_ALL(hooks.LastAssistantSeen, hooks.LastToolResults == 1,
              hooks.LastContextCount == 4, hooks.LastNewMessages == 4);

    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    CHECK(AllNonRootAreMessages(&records));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("echo arguments");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Execute = EchoExec;
    ScriptStep steps[3] = {};
    ScriptToolCall first[1] = {ScriptToolCall{SVL("echo"), SVL("a"), SVL("{}")}};
    ScriptToolCall second[1] = {ScriptToolCall{SVL("echo"), SVL("b"), SVL("{}")}};
    steps[0].Tools = first;
    steps[0].ToolCount = 1;
    steps[1].Tools = second;
    steps[1].ToolCount = 1;
    steps[2].Text = SVL("done");
    steps[2].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 3, 0};

    TurnHookState hooks = {};
    hooks.OverrideNextTurn = true;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.Hooks.User = &hooks;
    config.Hooks.PrepareNextTurn = HookPrepareNextTurn;
    config.Hooks.BeforeProvider = HookObserveProvider;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("override the model"))));

    CHECK_ALL(script.Index == 3, hooks.PrepareCount == 3, hooks.ProviderTurnCount == 3,
              !hooks.ProviderSawOverride[0], hooks.ProviderSawOverride[1],
              hooks.ProviderSawOverride[2],
              hooks.ProviderEffort[0] == ModelEffort::None,
              hooks.ProviderEffort[1] == ModelEffort::Medium,
              hooks.ProviderEffort[2] == ModelEffort::Medium);
    CHECK_ALL(StrView_EqCStr(harness.Config.ModelInfo.Id, "script-model"),
              harness.Config.Stream.Profile.Effort == ModelEffort::None);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("echo arguments");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Execute = EchoExec;
    ScriptStep steps[3] = {};
    ScriptToolCall first[1] = {ScriptToolCall{SVL("echo"), SVL("a"), SVL("{}")}};
    ScriptToolCall second[1] = {ScriptToolCall{SVL("echo"), SVL("b"), SVL("{}")}};
    steps[0].Tools = first;
    steps[0].ToolCount = 1;
    steps[1].Tools = second;
    steps[1].ToolCount = 1;
    steps[2].Text = SVL("done");
    steps[2].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 3, 0};

    TurnHookState hooks = {};
    hooks.OverrideContext = true;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.Hooks.User = &hooks;
    config.Hooks.PrepareNextTurn = HookPrepareNextTurn;
    config.Hooks.ShouldStopAfterTurn = HookShouldStopAfterTurn;
    config.Hooks.BeforeProvider = HookObserveProvider;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("override the context"))));

    CHECK_ALL(script.Index == 3, hooks.ProviderTurnCount == 3,
              hooks.ProviderMessageCount[0] == 1, hooks.ProviderMessageCount[1] == 1,
              hooks.ProviderMessageCount[2] == 3);
    CHECK_ALL(hooks.StopSeenCount == 3, hooks.StopSeenContext[0] == 1,
              hooks.StopSeenContext[1] == 3, hooks.StopSeenContext[2] == 4);

    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(context.Count == 6, ContextTextEq(&context, 0, Role::User, "override the context"),
              ContextTextEq(&context, 5, Role::Assistant, "done"));
    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    CHECK(AllNonRootAreMessages(&records));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep steps[2] = {};
    steps[0].Text = SVL("first");
    steps[0].Stop = StopReason::Stop;
    steps[1].Text = SVL("second");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    TurnHookState hooks = {};
    hooks.OverrideContext = true;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    config.Hooks.User = &hooks;
    config.Hooks.PrepareNextTurn = HookPrepareNextTurn;
    config.Hooks.BeforeProvider = HookObserveProvider;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_QueueFollowUp(&harness, SVL("queued follow-up"))));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("start"))));

    CHECK_ALL(script.Index == 2, hooks.ProviderTurnCount == 2,
              hooks.ProviderMessageCount[0] == 1, hooks.ProviderMessageCount[1] == 2);

    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(context.Count == 4, ContextTextEq(&context, 2, Role::User, "queued follow-up"),
              ContextTextEq(&context, 3, Role::Assistant, "second"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep steps[3] = {};
    steps[0].Text = SVL("first");
    steps[0].Stop = StopReason::Stop;
    steps[1].Text = SVL("second");
    steps[1].Stop = StopReason::Stop;
    steps[2].Text = SVL("third");
    steps[2].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 3, 0};

    TurnHookState hooks = {};
    hooks.SteeringBudget = 1;
    hooks.FollowUpBudget = 1;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    config.Hooks.User = &hooks;
    config.Hooks.GetSteeringMessages = HookSteeringMessages;
    config.Hooks.GetFollowUpMessages = HookFollowUpMessages;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("start"))));

    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(script.Index == 2, context.Count == 5,
              ContextTextEq(&context, 0, Role::User, "start"),
              ContextTextEq(&context, 1, Role::User, "hook steering"),
              ContextTextEq(&context, 2, Role::Assistant, "first"),
              ContextTextEq(&context, 3, Role::User, "hook follow-up"),
              ContextTextEq(&context, 4, Role::Assistant, "second"));
    CHECK_ALL(hooks.SteeringCount == 3, hooks.FollowUpCount == 2,
              hooks.SteeringBudget == 0, hooks.FollowUpBudget == 0);

    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    CHECK(AllNonRootAreMessages(&records));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep steps[1] = {};
    steps[0].Text = SVL("converted");
    steps[0].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 1, 0};

    TurnHookState hooks = {};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    config.Hooks.User = &hooks;
    config.Hooks.BeforeContext = HookCountBeforeContext;
    config.Hooks.ConvertToLlm = HookConvertToLlm;
    config.Hooks.BeforeProvider = HookObserveProvider;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("only prompt"))));

    CHECK_ALL(hooks.BeforeContextCount == 1, hooks.ConvertCount == 1,
              hooks.BeforeContextLastCount == 2, hooks.ConvertLastCount == 2,
              hooks.ProviderTurnCount == 1, hooks.ProviderMessageCount[0] == 3);

    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(context.Count == 2, ContextTextEq(&context, 0, Role::User, "only prompt"),
              ContextTextEq(&context, 1, Role::Assistant, "converted"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep steps[2] = {};
    steps[0].Text = SVL("first");
    steps[0].Stop = StopReason::Stop;
    steps[1].Text = SVL("never");
    steps[1].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};

    u32 prepareCalls = 0;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    config.Hooks.User = &prepareCalls;
    config.Hooks.PrepareNextTurn = FailPrepareNextTurn;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(AgentHarness_Run(&harness, SVL("fail after turn")).Status == SessionStatus::HookError);
    CHECK_ALL(prepareCalls == 1, script.Index == 1);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep steps[1] = {};
    steps[0].Text = SVL("never reached");
    steps[0].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 1, 0};

    u32 steeringCalls = 0;
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    config.Hooks.User = &steeringCalls;
    config.Hooks.GetSteeringMessages = FailSteeringMessages;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    CHECK(AgentHarness_Run(&harness, SVL("fail steering")).Status == SessionStatus::HookError);
    CHECK_ALL(steeringCalls == 1, script.Index == 0);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }
}

static void TestHarnessCancellationAndBranches() {
  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep step = {};
    step.Text = SVL("must not run");
    ScriptProvider script = {&step, 1, 0};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    MemoryRepository_FailAfterAppends(&memory, 0);
    CHECK(AgentHarness_Run(&harness, SVL("fail before effect")).Status == SessionStatus::IoError);
    CHECK_ALL(script.Index == 0, harness.Faulted);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

    u32 executions = 0;
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("must not execute after cancellation");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Ctx = &executions;
    echo.Execute = EchoExec;

    ScriptStep step = {};
    ScriptToolCall cancelCall[1] = {
        ScriptToolCall{SVL("echo"), SVL("cancel-before-dispatch"), SVL("{}")}};
    step.Tools = cancelCall;
    step.ToolCount = 1;
    ScriptProvider script = {&step, 1, 0};
    BlockingRewriteState hook = {};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.Hooks.User = &hook;
    config.Hooks.RewriteToolArguments = BlockingRewriteArguments;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

    HarnessRunThread run = {};
    run.Harness = &harness;
    run.Prompt = SVL("cancel before dispatch");
    Thread thread = {};
    CHECK(Thread_Start(&thread, RunHarnessThread, &run));
    u32 waited = 0;
    while (!Atomic_LoadI32(&hook.Entered) && waited < 2000) {
      Sleep_Ms(1);
      waited++;
    }
    CHECK(Atomic_LoadI32(&hook.Entered) != 0);
    CHECK(SessionResult_IsOk(AgentHarness_RequestCancel(&harness)));
    Atomic_StoreI32(&hook.Release, 1);
    Thread_Join(&thread);
    CHECK_ALL(run.Result.Status == SessionStatus::Cancelled,
              executions == 0);

    SessionReduction snapshot = {};
    CHECK(SessionResult_IsOk(
        AgentHarness_Snapshot(&arena, &harness, &snapshot)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(
        &arena, &snapshot, snapshot.HeadId, &context)));
    CHECK_ALL(
        context.Count == 3, context.Data[2].Kind == Role::ToolResult,
        context.Data[2].IsError,
        StrView_Contains(context.Data[2].Content.Data[0].Text,
                         "Tool execution cancelled"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

    ExecutionCounter executions = {};
    Mutex_Init(&executions.Lock);
    Tool delay = {};
    delay.Name = SVL("delay");
    delay.Description = SVL("delay for a test");
    delay.ParamsJsonSchema = SVL(
        "{\"type\":\"object\",\"properties\":{\"label\":{\"type\":\"string\"},"
        "\"delay\":{\"type\":\"integer\"}},\"required\":[\"label\",\"delay\"]}");
    delay.Ctx = &executions;
    delay.Execute = DelayExec;

    CountingToolCallProviderState providerState = {};
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("cancel mid batch");
    config.ModelInfo.Id = SVL("counting-model");
    config.ModelInfo.Provider = SVL("test");
    config.Tools = &delay;
    config.ToolCount = 1;
    config.ProviderImpl.Ctx = &providerState;
    config.ProviderImpl.Stream = CountingToolCallProviderStream;
    config.ToolExec = ToolExecution::Parallel;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

    HarnessRunThread run = {};
    run.Harness = &harness;
    run.Prompt = SVL("run then cancel mid-batch");
    Thread thread = {};
    CHECK(Thread_Start(&thread, RunHarnessThread, &run));
    u32 waited = 0;
    while (ExecutionCounter_Read(&executions) == 0 && waited < 2000) {
      Sleep_Ms(1);
      waited++;
    }
    CHECK(SessionResult_IsOk(AgentHarness_RequestCancel(&harness)));
    Thread_Join(&thread);
    CHECK(run.Result.Status == SessionStatus::Cancelled);

    Array<SessionRecord> records = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &records)));
    u32 toolResultCount = 0;
    for (u32 i = 0; i < records.Count; i++)
      if (records.Data[i].Kind == SessionRecordKind::Message &&
          records.Data[i].MessageEntry.Value.Kind == Role::ToolResult)
        toolResultCount++;
    u32 executionCount = ExecutionCounter_Read(&executions);
    CHECK_ALL(executionCount >= 1, executionCount <= 2,
              toolResultCount == 2, providerState.Calls == 1);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    Mutex_Destroy(&executions.Lock);
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep step = {};
    step.Text = SVL("completed response");
    step.Stop = StopReason::Stop;
    ScriptProvider script = {&step, 1, 0};
    BlockingRewriteState hook = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    config.Hooks.User = &hook;
    config.Hooks.AfterTurn = BlockingAfterTurn;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    AgentHarnessWatch* watchPtr =
        ArenaPushStruct(&arena, AgentHarnessWatch);
    *watchPtr = AgentHarnessWatch{};
    AgentHarnessWatch& watch = *watchPtr;
    CHECK(SessionResult_IsOk(
        AgentHarness_Watch(&harness, 32, &watch)));

    HarnessRunThread run = {};
    run.Harness = &harness;
    run.Prompt = SVL("cancel during finalization");
    Thread thread = {};
    CHECK(Thread_Start(&thread, RunHarnessThread, &run));
    u32 waited = 0;
    while (!Atomic_LoadI32(&hook.Entered) && waited < 2000) {
      Sleep_Ms(1);
      waited++;
    }
    CHECK(Atomic_LoadI32(&hook.Entered) != 0);
    CHECK(SessionResult_IsOk(AgentHarness_RequestCancel(&harness)));
    Atomic_StoreI32(&hook.Release, 1);
    Thread_Join(&thread);
    CHECK(run.Result.Status == SessionStatus::Cancelled);

    WatchTally tally = DrainUntilAgentEnd(&arena, &watch);
    CHECK_ALL(tally.CancelRequested == 1, tally.AgentEnd == 1,
              tally.AgentEndOutcome == AgentTurnOutcome::Aborted);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    AbortContinueProviderState providerState = {};
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("abort continuation");
    config.ModelInfo.Id = SVL("abort-model");
    config.ModelInfo.Provider = SVL("test");
    config.ProviderImpl.Ctx = &providerState;
    config.ProviderImpl.Stream = AbortContinueProviderStream;
    config.ToolExec = ToolExecution::Parallel;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    HarnessRunThread first = {};
    first.Harness = &harness;
    first.Prompt = SVL("cancel me");
    Thread thread = {};
    CHECK(Thread_Start(&thread, RunHarnessThread, &first));
    u32 waited = 0;
    while (!Atomic_LoadI32(&providerState.Started) && waited < 2000) {
      Sleep_Ms(1);
      waited++;
    }
    CHECK(Atomic_LoadI32(&providerState.Started) != 0);
    CHECK(SessionResult_IsOk(AgentHarness_RequestCancel(&harness)));
    Thread_Join(&thread);
    CHECK(first.Result.Status == SessionStatus::Cancelled);
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("after cancel"))));

    AgentTranscriptSnapshot snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_SnapshotTranscript(&arena, &harness, 0, &snapshot)));
    CHECK_ALL(providerState.Calls == 2, providerState.FollowUpContextValid,
              snapshot.Transcript.Count == 4,
              ContextTextEq(&snapshot.Transcript, 0, Role::User, "cancel me"),
              snapshot.Transcript.Data[1].Kind == Role::Assistant,
              snapshot.Transcript.Data[1].Stop == StopReason::Aborted,
              snapshot.Transcript.Data[1].Content.Count == 0,
              ContextTextEq(&snapshot.Transcript, 2, Role::User, "after cancel"),
              ContextTextEq(&snapshot.Transcript, 3, Role::Assistant, "continued"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    Array<SessionRecord> root = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&log, &arena, &root)));

    SessionRecord userRecord = {};
    userRecord.EntryId = DurableId_Generate();
    userRecord.Kind = SessionRecordKind::Message;
    userRecord.MessageEntry.ParentId = root.Data[0].EntryId;
    userRecord.MessageEntry.Value = Message_User(&arena, SVL("before crash"));

    Message assistantMsg = Message_AssistantEmpty(&arena);
    assistantMsg.Stop = StopReason::ToolUse;
    Array_Push(&assistantMsg.Content, Content_ToolCall(SVL("call-orphan"), SVL("read"), SVL("{}")));
    SessionRecord assistantRecord = {};
    assistantRecord.EntryId = DurableId_Generate();
    assistantRecord.Kind = SessionRecordKind::Message;
    assistantRecord.MessageEntry.ParentId = userRecord.EntryId;
    assistantRecord.MessageEntry.Value = assistantMsg;

    SessionRecord seed[2] = {userRecord, assistantRecord};
    CHECK(SessionResult_IsOk(SessionLog_AppendBatch(&log, seed, 2)));
    DurableId sessionId = root.Data[0].SessionId;
    StrView projectKey = root.Data[0].SessionStarted.ProjectKey;
    SessionLog_Close(&log);

    SessionOpenOptions openOptions = {};
    openOptions.SessionId = sessionId;
    openOptions.ProjectKey = projectKey;
    openOptions.Writable = true;
    SessionLog reopened = {};
    SessionInfo reopenedInfo = {};
    CHECK(SessionResult_IsOk(
        repository.Open(repository.Ctx, &arena, &openOptions, &reopened, &reopenedInfo)));

    OrphanCaptureState providerState = {};
    providerState.Mem = &arena;
    AgentHarnessConfig config = {};
    config.SystemPrompt = SVL("restart");
    config.ModelInfo.Id = SVL("restart-model");
    config.ModelInfo.Provider = SVL("test");
    config.ProviderImpl.Ctx = &providerState;
    config.ProviderImpl.Stream = OrphanCaptureStream;
    AgentHarness harness = {};
    u64 baseline = memory.ReadAllCalls;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, reopened, &config)));
    CHECK_ALL(memory.ReadAllCalls == baseline + 1, !harness.Faulted);

    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("next"))));
    CHECK(memory.ReadAllCalls == baseline + 1);
    CHECK_ALL(providerState.CapturedCount == 4, providerState.Captured[0].Kind == Role::User,
              providerState.Captured[1].Kind == Role::Assistant,
              providerState.Captured[2].Kind == Role::ToolResult, providerState.Captured[2].IsError,
              StrView_EqCStr(providerState.Captured[2].Content.Data[0].Text, "No result provided"),
              StrView_EqCStr(providerState.Captured[2].ToolCallId, "call-orphan"),
              providerState.Captured[3].Kind == Role::User);

    Array<SessionRecord> after = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &after)));
    bool foundSynthetic = false;
    for (u32 i = 0; i < after.Count; i++) {
      if (after.Data[i].Kind != SessionRecordKind::Message) continue;
      const Message& value = after.Data[i].MessageEntry.Value;
      for (u32 c = 0; c < value.Content.Count; c++)
        if (StrView_Contains(value.Content.Data[c].Text, "No result provided")) foundSynthetic = true;
    }
    CHECK(!foundSynthetic);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }

  {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep step = {};
    step.Text = SVL("branched response");
    step.Stop = StopReason::Stop;
    ScriptProvider script = {&step, 1, 0};
    AgentHarness harness = {};
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

    SessionReduction initial = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &initial)));
    DurableId rootId = initial.HeadId;
    DurableId sourceSessionId = initial.Records[0].SessionId;
    StrView oldToolNames[] = {SVL("read")};
    StrView newToolNames[] = {SVL("write")};
    SessionRecord entries[8] = {};
    entries[0].EntryId = DurableId_Generate();
    entries[0].Kind = SessionRecordKind::Model;
    entries[0].ModelEntry.ParentId = rootId;
    entries[0].ModelEntry.Provider = SVL("provider-old");
    entries[0].ModelEntry.Model = SVL("model-old");
    entries[1].EntryId = DurableId_Generate();
    entries[1].Kind = SessionRecordKind::Thinking;
    entries[1].ThinkingEntry.ParentId = entries[0].EntryId;
    entries[1].ThinkingEntry.Level = SVL("high");
    entries[2].EntryId = DurableId_Generate();
    entries[2].Kind = SessionRecordKind::Tools;
    entries[2].ToolsEntry.ParentId = entries[1].EntryId;
    entries[2].ToolsEntry.ToolNames = Array<StrView>{oldToolNames, 1, 1, nullptr};
    entries[3].EntryId = DurableId_Generate();
    entries[3].Kind = SessionRecordKind::Message;
    entries[3].MessageEntry.ParentId = entries[2].EntryId;
    entries[3].MessageEntry.Value = Message_User(&arena, SVL("old branch message"));
    entries[4].EntryId = DurableId_Generate();
    entries[4].Kind = SessionRecordKind::Model;
    entries[4].ModelEntry.ParentId = rootId;
    entries[4].ModelEntry.Provider = SVL("provider-new");
    entries[4].ModelEntry.Model = SVL("model-new");
    entries[5].EntryId = DurableId_Generate();
    entries[5].Kind = SessionRecordKind::Thinking;
    entries[5].ThinkingEntry.ParentId = entries[4].EntryId;
    entries[5].ThinkingEntry.Level = SVL("low");
    entries[6].EntryId = DurableId_Generate();
    entries[6].Kind = SessionRecordKind::Tools;
    entries[6].ToolsEntry.ParentId = entries[5].EntryId;
    entries[6].ToolsEntry.ToolNames = Array<StrView>{newToolNames, 1, 1, nullptr};
    entries[7].EntryId = DurableId_Generate();
    entries[7].Kind = SessionRecordKind::Message;
    entries[7].MessageEntry.ParentId = entries[6].EntryId;
    entries[7].MessageEntry.Value = Message_User(&arena, SVL("new branch message"));
    CHECK(SessionResult_IsOk(AgentHarness_Append(&harness, entries, 8)));
    CHECK(SessionResult_IsOk(AgentHarness_Navigate(&harness, entries[7].EntryId)));

    SessionReduction beforeNavigation = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &beforeNavigation)));
    CHECK_ALL(StrView_EqCStr(beforeNavigation.Provider, "provider-new"),
              StrView_EqCStr(beforeNavigation.Model, "model-new"),
              StrView_EqCStr(beforeNavigation.ThinkingLevel, "low"),
              beforeNavigation.ToolNames.Count == 1,
              StrView_EqCStr(beforeNavigation.ToolNames.Data[0], "write"));

    CHECK(SessionResult_IsOk(AgentHarness_Navigate(&harness, entries[3].EntryId)));
    SessionReduction afterNavigation = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &afterNavigation)));
    CHECK_ALL(DurableId_Eq(afterNavigation.HeadId, entries[3].EntryId),
              StrView_EqCStr(afterNavigation.Provider, "provider-old"),
              StrView_EqCStr(afterNavigation.Model, "model-old"),
              StrView_EqCStr(afterNavigation.ThinkingLevel, "high"),
              afterNavigation.ToolNames.Count == 1,
              StrView_EqCStr(afterNavigation.ToolNames.Data[0], "read"));

    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("continue old branch"))));
    SessionReduction branched = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &branched)));
    Array<Message> context = {};
    CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &branched, branched.HeadId, &context)));
    CHECK_ALL(context.Count == 3, ContextTextEq(&context, 0, Role::User, "old branch message"),
              ContextTextEq(&context, 1, Role::User, "continue old branch"),
              ContextTextEq(&context, 2, Role::Assistant, "branched response"),
              StrView_EqCStr(branched.Provider, "provider-old"),
              StrView_EqCStr(branched.Model, "model-old"));
    CHECK(SessionResult_IsOk(AgentHarness_LabelBranch(&harness, SVL("old-branch"))));
    SessionReduction labeled = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &labeled)));
    Array<const SessionRecord*> labeledAncestry = {};
    CHECK(SessionResult_IsOk(
        SessionReducer_Ancestry(&labeled, &arena, labeled.HeadId, &labeledAncestry)));
    CHECK_ALL(labeledAncestry.Count > 0,
              labeledAncestry.Data[labeledAncestry.Count - 1]->Kind == SessionRecordKind::BranchLabel,
              StrView_EqCStr(
                  labeledAncestry.Data[labeledAncestry.Count - 1]->BranchLabelEntry.Label,
                  "old-branch"));

    SessionLog forkLog = {};
    SessionInfo forkInfo = {};
    CHECK(SessionResult_IsOk(AgentHarness_Fork(&arena, &harness, &repository, labeled.HeadId,
                                              DurableId{}, SVL("branched fork"), &forkLog,
                                              &forkInfo)));
    Array<SessionRecord> forkRecords = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&forkLog, &arena, &forkRecords)));
    CHECK_ALL(forkRecords.Count == 8,
              DurableId_Eq(forkRecords.Data[0].SessionStarted.ForkedFromSessionId, sourceSessionId),
              DurableId_Eq(forkRecords.Data[0].SessionStarted.ForkedFromEntryId, labeled.HeadId));
    SessionLog_Close(&forkLog);

    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    repository.Close(repository.Ctx);
    ArenaRelease(&arena);
  }
}

static void TestHarnessWatchDrainsAfterClose() {
  Arena arena = ArenaCreate((usize)32 << 20);
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

  ScriptStep step = {};
  step.Text = SVL("done");
  step.Stop = StopReason::Stop;
  ScriptProvider script = {&step, 1, 0};

  AgentHarness harness = {};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  AgentHarnessWatch* watchPtr = ArenaPushStruct(&arena, AgentHarnessWatch);
  *watchPtr = AgentHarnessWatch{};
  AgentHarnessWatch& watch = *watchPtr;
  CHECK(SessionResult_IsOk(
      AgentHarness_Watch(&harness, 64, &watch)));

  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("hello"))));

  CHECK(SessionResult_IsOk(AgentHarness_WatchRequestClose(&watch)));
  CHECK_ALL(watch.Closed, !watch.Registered, watch.Owner == nullptr,
            harness.WatcherCount == 0);
  CHECK(SessionResult_IsOk(AgentHarness_WatchRequestClose(&watch)));

  u32 drained = 0;
  bool sawAgentEnd = false;
  SessionResult next = SessionResult_Ok();
  for (;;) {
    AgentHarnessEvent event = {};
    next = AgentHarness_WatchNext(&arena, &watch, &event);
    if (!SessionResult_IsOk(next)) break;
    drained++;
    if (event.Kind == AgentHarnessEventKind::TransientAgentEnd) sawAgentEnd = true;
  }
  CHECK_ALL(drained > 0, sawAgentEnd, next.Status == SessionStatus::InvalidState);

  CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
  CHECK(!watch.Initialized);
  CHECK(AgentHarness_WatchClose(&watch).Status == SessionStatus::InvalidArgument);
  CHECK(AgentHarness_WatchClose(nullptr).Status == SessionStatus::InvalidArgument);
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  repository.Close(repository.Ctx);
  ArenaRelease(&arena);
}

void TestHarnessWatchOverflow() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

  ScriptStep step = {};
  step.Text = SVL("overflow");
  step.Stop = StopReason::Stop;
  ScriptProvider script = {&step, 1, 0};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  {
    AgentHarnessWatch watch = {};
    CHECK(SessionResult_IsOk(
        AgentHarness_Watch(&harness, 8, &watch)));

    for (u32 i = 0; i < 200; i++) {
      StreamEvent delta = {};
      delta.Kind = StreamEventKind::TextDelta;
      delta.ContentIndex = 0;
      delta.Delta = SVL("x");
      AgentHarness_PublishStream(&harness, &delta);
    }
    CHECK_ALL(watch.Count == 1, !watch.Lagged, watch.DroppedTransient == 0);

    AgentHarnessEvent event = {};
    CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
    CHECK_ALL(event.Kind == AgentHarnessEventKind::TransientStream,
              event.Stream.Delta.Length == 200);
    CHECK_ALL(watch.Count == 0, watch.Mem.Used == 0);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
  }

  {
    AgentHarnessWatch watch = {};
    CHECK(SessionResult_IsOk(
        AgentHarness_Watch(&harness, 8, &watch)));

    for (u32 i = 0; i < 20; i++) {
      StreamEvent delta = {};
      delta.Kind = StreamEventKind::TextDelta;
      delta.ContentIndex = i;
      delta.Delta = SVL("y");
      AgentHarness_PublishStream(&harness, &delta);
    }
    CHECK_ALL(!watch.Lagged, watch.Count == 8, watch.DroppedTransient == 12);

    AgentHarnessEvent event = {};
    CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
    CHECK_ALL(event.Kind == AgentHarnessEventKind::TransientEventsDropped,
              event.Dropped.Count == 12);
    CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
    CHECK_ALL(event.Kind == AgentHarnessEventKind::TransientStream,
              event.Stream.ContentIndex == 12);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
  }

  {
    AgentHarnessWatch watch = {};
    CHECK(SessionResult_IsOk(
        AgentHarness_Watch(&harness, 4, &watch)));

    CHECK(SessionResult_IsOk(AgentHarness_QueueNextTurn(&harness, SVL("queued"))));
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("hello"))));

    u32 durable = 0;
    u32 dropped = 0;
    for (;;) {
      AgentHarnessEvent event = {};
      SessionResult next = AgentHarness_WatchNext(&arena, &watch, &event);
      if (!SessionResult_IsOk(next)) break;
      if (event.Kind == AgentHarnessEventKind::DurableRecord) durable++;
      if (event.Kind == AgentHarnessEventKind::TransientEventsDropped)
        dropped += event.Dropped.Count;
      if (event.Kind == AgentHarnessEventKind::TransientAgentEnd) break;
    }
    SessionReduction reduction = {};
    CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &reduction)));
    CHECK_ALL(!watch.Lagged, dropped > 0, durable == reduction.RecordCount - 1);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
  }

  {
    AgentHarnessWatch watch = {};
    CHECK(SessionResult_IsOk(
        AgentHarness_Watch(&harness, 8, &watch)));

    for (u32 i = 0; i < 20000; i++) {
      StreamEvent delta = {};
      delta.Kind = StreamEventKind::TextDelta;
      delta.ContentIndex = 0;
      delta.Delta = SVL("z");
      AgentHarness_PublishStream(&harness, &delta);
    }
    CHECK_ALL(!watch.Lagged, watch.Mem.Used < ((usize)4 << 20));

    AgentHarnessEvent event = {};
    CHECK(SessionResult_IsOk(AgentHarness_WatchNext(&arena, &watch, &event)));
    CHECK(event.Kind == AgentHarnessEventKind::TransientStream);
    bool allZ = true;
    for (u32 i = 0; i < event.Stream.Delta.Length; i++)
      if (event.Stream.Delta.Data[i] != 'z') allZ = false;
    CHECK(allZ);
    CHECK(SessionResult_IsOk(AgentHarness_WatchClose(&watch)));
  }

  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  ArenaRelease(&arena);
}

void TestHarnessStateGrowthRate() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

  static char body[2048];
  for (u32 i = 0; i < sizeof(body); i++) body[i] = 'a' + (char)(i % 26);
  ScriptStep step = {};
  step.Text = StrView{body, (u32)sizeof(body)};
  step.Stop = StopReason::Stop;
  ScriptProvider script = {&step, 1, 0};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  const u32 kTurns = 100;
  for (u32 turn = 0; turn < kTurns; turn++) {
    script.Index = 0;
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("prompt"))));
  }

  usize perTurn = harness.State.Used / kTurns;
  CHECK_ALL(harness.Records.Count == kTurns * 2 + 1, perTurn > sizeof(body),
            perTurn < (usize)6 * 1024);

  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  CHECK(harness.State.Base == nullptr);
  ArenaRelease(&arena);
}

struct WorkPeakProbe {
  AgentHarness* Harness;
  usize Peak;
  u32 Calls;
};

bool WorkPeakExec(void* context, Arena* arena, StrView id, const ToolArgs* args,
                  volatile i32* abort, const ToolUpdateSink* updates, ToolResult* out,
                  StrBuf* error) {
  (void)id;
  (void)abort;
  (void)updates;
  (void)error;
  WorkPeakProbe* probe = (WorkPeakProbe*)context;
  if (probe && probe->Harness) {
    if (probe->Harness->Work.Committed > probe->Peak) probe->Peak = probe->Harness->Work.Committed;
    probe->Calls++;
  }
  StrBuf text = StrBuf_Make(arena, 32);
  StrBuf_AppendCStr(&text, "echo:");
  StrBuf_Append(&text, args->Json);
  out->Content = Array_Make<Content>(arena, 1);
  Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
  return true;
}

usize RunTurnLoopPeak(u32 turns, char* body, u32 bodyLength) {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

  WorkPeakProbe probe = {};
  Tool echo = {};
  echo.Name = SVL("echo");
  echo.Description = SVL("echo arguments");
  echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
  echo.Ctx = &probe;
  echo.Execute = WorkPeakExec;

  ScriptToolCall call[1] = {ScriptToolCall{SVL("echo"), SVL("c1"), SVL("{\"x\":1}")}};
  Array<ScriptStep> steps = Array_Make<ScriptStep>(&arena, turns + 1);
  for (u32 i = 0; i < turns; i++) {
    ScriptStep step = {};
    step.Text = StrView{body, bodyLength};
    step.Tools = call;
    step.ToolCount = 1;
    Array_Push(&steps, step);
  }
  ScriptStep last = {};
  last.Text = SVL("done");
  last.Stop = StopReason::Stop;
  Array_Push(&steps, last);

  ScriptProvider script = {steps.Data, steps.Count, 0};
  AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  probe.Harness = &harness;

  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("go"))));
  CHECK(probe.Calls == turns);
  usize peak = probe.Peak;

  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  ArenaRelease(&arena);
  return peak;
}

struct OverrideProbe {
  u32 Prepare;
  u32 Checks;
  u32 Corrupt;
  char Fill;
  u32 FillLength;
};

SessionResult OverrideKeepAssistantPrepare(void* context, Arena* arena,
                                           const AgentTurnContext* turn,
                                           AgentNextTurnUpdate* out) {
  OverrideProbe* probe = (OverrideProbe*)context;
  probe->Prepare++;
  if (probe->Prepare == 1 && turn->Assistant) {
    out->HasContext = true;
    out->Context = Array_Make<Message>(arena, 2);
    Array_Push(&out->Context, Message_User(arena, SVL("override context")));
    Array_Push(&out->Context, *turn->Assistant);
  }
  return SessionResult_Ok();
}

SessionResult OverrideKeepAssistantStop(void* context, Arena* arena,
                                        const AgentTurnContext* turn, bool* outStop) {
  (void)arena;
  OverrideProbe* probe = (OverrideProbe*)context;
  *outStop = false;
  if (turn->Context.Count < 2) return SessionResult_Ok();
  probe->Checks++;
  const Message& kept = turn->Context.Data[1];
  bool ok = kept.Content.Count > 0;
  for (u32 i = 0; i < kept.Content.Count; i++) {
    const Content& content = kept.Content.Data[i];
    if (content.Kind != ContentKind::Text) continue;
    if (content.Text.Length != probe->FillLength) {
      ok = false;
      break;
    }
    for (u32 k = 0; k < content.Text.Length; k++) {
      if (content.Text.Data[k] != probe->Fill) {
        ok = false;
        break;
      }
    }
  }
  if (!ok) probe->Corrupt++;
  return SessionResult_Ok();
}

void TestHarnessOverrideOutlivesTurnArena() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

  const u32 filledLength = 128 * 1024;
  char* filled = ArenaPushArray(&arena, char, filledLength);
  for (u32 i = 0; i < filledLength; i++) filled[i] = 'Z';

  u32 executions = 0;
  Tool echo = {};
  echo.Name = SVL("echo");
  echo.Description = SVL("echo arguments");
  echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
  echo.Ctx = &executions;
  echo.Execute = EchoExec;

  ScriptToolCall call[1] = {ScriptToolCall{SVL("echo"), SVL("c1"), SVL("{\"x\":1}")}};
  ScriptStep steps[5] = {};
  for (u32 i = 0; i < 4; i++) {
    steps[i].Text = StrView{filled, filledLength};
    steps[i].Tools = call;
    steps[i].ToolCount = 1;
  }
  steps[4].Text = SVL("done");
  steps[4].Stop = StopReason::Stop;

  OverrideProbe probe = {};
  probe.Fill = 'Z';
  probe.FillLength = filledLength;

  ScriptProvider script = {steps, 5, 0};
  AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
  config.Hooks.User = &probe;
  config.Hooks.PrepareNextTurn = OverrideKeepAssistantPrepare;
  config.Hooks.ShouldStopAfterTurn = OverrideKeepAssistantStop;

  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("go"))));

  CHECK(probe.Checks >= 2);
  CHECK(probe.Corrupt == 0);

  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  ArenaRelease(&arena);
}

StrView OverrideFilledText(Arena* arena, u32 length, char fill) {
  char* text = ArenaPushArray(arena, char, length);
  memset(text, fill, length);
  return StrView{text, length};
}

u64 OverridePrivateBytesOutsideWork(const AgentHarness* harness) {
#if defined(_WIN32) && !defined(__SANITIZE_ADDRESS__)
  PROCESS_MEMORY_COUNTERS_EX memory = {};
  memory.cb = sizeof(memory);
  CHECK(GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&memory,
                             sizeof(memory)) != 0);
  return (u64)memory.PrivateUsage - harness->Work.Committed;
#else
  (void)harness;
  return 0;
#endif
}

struct ReplacementProbe {
  AgentHarness* Harness;
  u32 Turns;
  Array<Message> Context;
  Model SeenModel;
  u32 ContextCount;
  u32 TextLength;
  char TextFill;
  u32 NameLength;
  char NameFill;
  u64 PrivateBytesBefore;
};

SessionResult ReplacementProvider(void* user, Arena* arena, AgentTurnKind kind, u32,
                                   AgentHarnessProviderInput* input) {
  ReplacementProbe* probe = (ReplacementProbe*)user;
  CHECK(kind == AgentTurnKind::Run);
  CHECK(arena == &probe->Harness->Work);
  if (probe->Turns != 1) CHECK(arena->Used < ((usize)2 << 20));
  if (probe->Turns) {
    CHECK(input->Context.MessageCount == probe->ContextCount + 1);
    if (probe->ContextCount) {
      StrView text = input->Context.Messages[0].Content.Data[0].Text;
      CHECK(text.Length == probe->TextLength);
      if (probe->TextLength == 9)
        CHECK(StrView_EqCStr(text, "follow-up"));
      else
        CHECK_ALL(text.Data[0] == probe->TextFill,
                  text.Data[text.Length - 1] == probe->TextFill);
    }
    CHECK(input->Context.Messages[input->Context.MessageCount - 1].Content.Backing ==
          arena);
    CHECK_ALL(StrView_EqCStr(input->ModelInfo.Id, "owned-model"),
              StrView_EqCStr(input->ModelInfo.Provider, "script"),
              StrView_EqCStr(input->ModelInfo.BaseUrl, "https://override.invalid"),
              input->ModelInfo.Name.Length == probe->NameLength,
              input->ModelInfo.Name.Data[0] == probe->NameFill,
              input->ModelInfo.Name.Data[probe->NameLength - 1] == probe->NameFill,
              input->Options.Profile.Effort == ModelEffort::Medium);
  }
  probe->SeenModel = input->ModelInfo;
  probe->Context = {(Message*)input->Context.Messages, input->Context.MessageCount,
                    input->Context.MessageCount, arena};
  return SessionResult_Ok();
}

SessionResult ReplacementPrepare(void* user, Arena* arena, const AgentTurnContext* turn,
                                  AgentNextTurnUpdate* out) {
  ReplacementProbe* probe = (ReplacementProbe*)user;
  probe->Turns++;
  CHECK(arena == &probe->Harness->Work);
  CHECK(turn->NewMessages.Count == probe->Turns * 2);
  CHECK(probe->Harness->Run.Mem.Used <
        ((usize)turn->NewMessages.Count + 8) * sizeof(Message) * 4);
  CHECK(probe->Harness->Run.Mem.Committed < ((usize)1 << 20));
  ArenaAlloc(arena, probe->Turns == 1 ? (usize)8 << 20 : (usize)128 << 10, 1);
  out->HasModel = probe->Turns <= 306;
  out->HasContext = probe->Turns <= 300 || probe->Turns == 307 || probe->Turns == 309;
  const u32 length = probe->Turns == 1 ? 4 * 1024 * 1024 : 64 * 1024;
  if (out->HasModel) {
    out->ModelInfo.Id = StrView_Dup(arena, SVL("owned-model"));
    out->ModelInfo.Provider = StrView_Dup(arena, SVL("script"));
    out->ModelInfo.BaseUrl = StrView_Dup(arena, SVL("https://override.invalid"));
    out->ModelInfo.Name = OverrideFilledText(arena, length, 'm');
    out->ModelInfo.EffortMask = ModelEffort_Bit(ModelEffort::Medium);
    out->ModelInfo.DefaultEffort = ModelEffort::Medium;
    if (probe->Turns == 3) {
      out->ModelInfo = probe->SeenModel;
      out->ModelInfo.Name = probe->Context.Data[0].Content.Data[0].Text;
    } else if (probe->Turns == 4) {
      out->ModelInfo = probe->SeenModel;
    }
    probe->NameLength = out->ModelInfo.Name.Length;
    probe->NameFill = out->ModelInfo.Name.Data[0];
  }
  if (probe->Turns == 1) {
    out->HasProfile = true;
    out->Profile.Effort = ModelEffort::Medium;
  }
  if (out->HasContext && probe->Turns != 307) {
    StrView text = probe->Turns == 3 || probe->Turns == 309
                       ? probe->SeenModel.Name : OverrideFilledText(arena, length, 'c');
    out->Context = Array_Make<Message>(arena, 1);
    Array_Push(&out->Context, Message_User(arena, text));
    if (probe->Turns == 4) {
      out->Context = probe->Context;
      out->Context.Count = 1;
    }
    text = out->Context.Data[0].Content.Data[0].Text;
    probe->TextLength = text.Length;
    probe->TextFill = text.Data[0];
  }
  if (!out->HasContext && probe->ContextCount == 0) {
    probe->TextLength = 9;
    probe->TextFill = 'f';
  }
  probe->ContextCount = out->HasContext ? out->Context.Count : probe->ContextCount + 2;
  return SessionResult_Ok();
}

SessionResult ReplacementStop(void* user, Arena* arena, const AgentTurnContext* turn, bool* stop) {
  ReplacementProbe* probe = (ReplacementProbe*)user;
  CHECK(turn->Context.Count == probe->ContextCount);
  CHECK(turn->Context.Backing == arena);
  for (u32 i = 0; i < turn->Context.Count; i++)
    CHECK(turn->Context.Data[i].Content.Backing == arena);
  if (probe->Turns > 2) CHECK(arena->Used < ((usize)4 << 20));
  if (probe->Turns == 3 || probe->Turns % 25 == 0)
    CHECK(OverridePrivateBytesOutsideWork(probe->Harness) <=
          probe->PrivateBytesBefore + ((u64)4 << 20));
  *stop = probe->Turns == 310;
  return SessionResult_Ok();
}

SessionResult ReplacementFollowUp(void*, Arena* arena, Array<Message>* out) {
  Array_Push(out, Message_User(arena, SVL("follow-up")));
  return SessionResult_Ok();
}

void TestHarnessReplacementOwnership() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
  ScriptStep steps[310] = {};
  for (u32 i = 0; i < 310; i++) {
    steps[i].Text = SVL("answer");
    steps[i].Stop = StopReason::Stop;
  }
  ScriptProvider script = {steps, 310, 0};
  AgentHarness harness = {};
  ReplacementProbe probe = {};
  probe.Harness = &harness;
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  config.Hooks.User = &probe;
  config.Hooks.BeforeProvider = ReplacementProvider;
  config.Hooks.PrepareNextTurn = ReplacementPrepare;
  config.Hooks.ShouldStopAfterTurn = ReplacementStop;
  config.Hooks.GetFollowUpMessages = ReplacementFollowUp;
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  probe.PrivateBytesBefore = OverridePrivateBytesOutsideWork(&harness);
  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("go"))));
  CHECK_ALL(script.Index == 310, probe.Turns == 310, harness.Run.Mem.Used == 0,
            harness.Work.Used == 0, harness.Work.Committed <= ((usize)1 << 20),
            StrView_EqCStr(harness.Config.ModelInfo.Id, "script-model"),
            harness.Config.Stream.Profile.Effort == ModelEffort::None);
  CHECK(OverridePrivateBytesOutsideWork(&harness) <=
        probe.PrivateBytesBefore + ((u64)4 << 20));
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  MemoryRepository_Destroy(&memory);
  ArenaRelease(&arena);
}

enum class OverrideExit : u8 {
  Stop, PrepareError, StopError, ProviderHookError, ProviderError, AfterError,
  InvalidUpdate, Cancel
};

struct OverrideExitProbe {
  AgentHarness* Harness;
  OverrideExit Exit;
  u32 Prepares;
  u32 Providers;
  StrView ContextError;
  Model SeenModel;
  bool AfterTurn;
};

SessionResult OverrideExitPrepare(void* user, Arena* arena, const AgentTurnContext*,
                                   AgentNextTurnUpdate* out) {
  OverrideExitProbe* probe = (OverrideExitProbe*)user;
  probe->Prepares++;
  if (probe->Prepares == 1) {
    out->HasContext = true;
    out->Context = Array_Make<Message>(arena, 1);
    Message message = Message_User(arena, SVL("override context"));
    message.ToolName = StrView_Dup(arena, SVL("owned context error"));
    message.Content.Data[0].Signature = OverrideFilledText(arena, 2 * 1024 * 1024, 's');
    Array_Push(&out->Context, message);
    out->HasModel = true;
    out->ModelInfo.Id = StrView_Dup(arena, SVL("owned model error"));
    out->ModelInfo.Provider = StrView_Dup(arena, SVL("script"));
    out->ModelInfo.Name = OverrideFilledText(arena, 2 * 1024 * 1024, 'm');
    out->ModelInfo.ContextWindow = 1000;
    out->ModelInfo.EffortMask = ModelEffort_Bit(ModelEffort::Medium);
    out->HasProfile = true;
    out->Profile.Effort = ModelEffort::Medium;
  } else if (probe->Exit == OverrideExit::PrepareError) {
    ArenaAlloc(arena, (usize)8 << 20, 1);
    return SessionResult_Error(SessionStatus::InvalidArgument, probe->ContextError);
  } else if (probe->Exit == OverrideExit::InvalidUpdate) {
    out->HasContext = true;
    out->HasModel = true;
    out->ModelInfo.Provider = SVL("script");
  } else if (probe->Exit == OverrideExit::Cancel) {
    CHECK(SessionResult_IsOk(AgentHarness_RequestCancel(probe->Harness)));
  }
  return SessionResult_Ok();
}

SessionResult OverrideExitStop(void* user, Arena*, const AgentTurnContext* turn, bool* stop) {
  OverrideExitProbe* probe = (OverrideExitProbe*)user;
  if (probe->Prepares == 1) {
    probe->ContextError = turn->Context.Data[0].ToolName;
    CHECK(turn->Context.Backing == &probe->Harness->Work);
  } else if (probe->Exit == OverrideExit::StopError) {
    return SessionResult_Error(SessionStatus::InvalidArgument, probe->ContextError);
  }
  *stop = probe->Prepares == 2 && probe->Exit != OverrideExit::Cancel;
  return SessionResult_Ok();
}

SessionResult OverrideExitProvider(void* user, Arena* arena, AgentTurnKind, u32,
                                    AgentHarnessProviderInput* input) {
  OverrideExitProbe* probe = (OverrideExitProbe*)user;
  probe->ContextError = StrView_Dup(arena, SVL("owned context error"));
  probe->Providers++;
  if (probe->Providers == 2) {
    CHECK_ALL(StrView_EqCStr(input->ModelInfo.Id, "owned model error"),
              input->ModelInfo.Name.Length == 2 * 1024 * 1024,
              input->ModelInfo.Name.Data[0] == 'm',
              input->Options.Profile.Effort == ModelEffort::Medium);
  }
  probe->SeenModel = input->ModelInfo;
  if (probe->Providers == 2 && probe->Exit == OverrideExit::ProviderHookError)
    return SessionResult_Error(SessionStatus::InvalidArgument, input->ModelInfo.Id);
  return SessionResult_Ok();
}

SessionResult OverrideExitAfterProvider(void* user, Arena*, AgentTurnKind, u32,
                                         Message* assistant) {
  OverrideExitProbe* probe = (OverrideExitProbe*)user;
  if (probe->Providers == 2 && probe->Exit == OverrideExit::ProviderError) {
    assistant->Stop = StopReason::Error;
    assistant->ErrorMessage = probe->ContextError;
  }
  return SessionResult_Ok();
}

SessionResult OverrideExitAfterTurn(void* user, Arena*, AgentTurnKind,
                                     AgentTurnOutcome, StrView) {
  OverrideExitProbe* probe = (OverrideExitProbe*)user;
  probe->AfterTurn = true;
  CHECK(StrView_EqCStr(probe->ContextError, "owned context error"));
  if (probe->Exit == OverrideExit::AfterError)
    return SessionResult_Error(SessionStatus::InvalidArgument, probe->SeenModel.Id);
  return SessionResult_Ok();
}

void TestHarnessOverrideExitOwnership() {
  for (u32 i = 0; i <= (u32)OverrideExit::Cancel; i++) {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep steps[2] = {};
    steps[0].Text = SVL("first assistant response");
    steps[1].Text = SVL("final response");
    for (u32 j = 0; j < 2; j++) steps[j].Stop = StopReason::Stop;
    ScriptProvider script = {steps, 2, 0};
    AgentHarness harness = {};
    OverrideExitProbe probe = {};
    probe.Harness = &harness;
    probe.Exit = (OverrideExit)i;
    AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
    config.Retry = {};
    config.Hooks.User = &probe;
    config.Hooks.PrepareNextTurn = OverrideExitPrepare;
    config.Hooks.ShouldStopAfterTurn = OverrideExitStop;
    config.Hooks.BeforeProvider = OverrideExitProvider;
    config.Hooks.AfterProvider = OverrideExitAfterProvider;
    config.Hooks.AfterTurn = OverrideExitAfterTurn;
    config.Hooks.GetFollowUpMessages = ReplacementFollowUp;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    u64 privateBytesBefore = OverridePrivateBytesOutsideWork(&harness);
    SessionResult result = AgentHarness_Run(&harness, SVL("go"));
    if (probe.Exit == OverrideExit::Stop) {
      CHECK(SessionResult_IsOk(result));
    } else if (probe.Exit == OverrideExit::Cancel) {
      CHECK(result.Status == SessionStatus::Cancelled);
    } else if (probe.Exit == OverrideExit::InvalidUpdate) {
      CHECK_ALL(result.Status == SessionStatus::HookError,
                StrView_Contains(result.Message, "invalid model"));
    } else {
      CHECK(!SessionResult_IsOk(result));
      CHECK(StrView_Contains(result.Message,
                            probe.Exit == OverrideExit::ProviderHookError ||
                                    probe.Exit == OverrideExit::AfterError
                                ? "owned model error" : "owned context error"));
    }
    CHECK_ALL(probe.AfterTurn, harness.Work.Used == 0, harness.Run.Mem.Used == 0,
              harness.Work.Committed <= ((usize)1 << 20),
              harness.Run.Mem.Committed <= ((usize)1 << 20));
    CHECK(OverridePrivateBytesOutsideWork(&harness) <=
          privateBytesBefore + ((u64)1 << 20));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    MemoryRepository_Destroy(&memory);
    ArenaRelease(&arena);
  }
}

void TestHarnessWorkArenaPerTurn() {
  Arena scratch = ArenaCreate();
  const u32 bodyLength = 256 * 1024;
  char* body = ArenaPushArray(&scratch, char, bodyLength);
  for (u32 i = 0; i < bodyLength; i++) body[i] = 'a' + (char)(i % 26);

  usize few = RunTurnLoopPeak(3, body, bodyLength);
  usize many = RunTurnLoopPeak(24, body, bodyLength);

  CHECK(few > 0);
  CHECK(many <= few * 3);
  ArenaRelease(&scratch);
}

void TestHarnessWorkArenaTrim() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

  const u32 bodyLength = 512 * 1024;
  char* body = ArenaPushArray(&arena, char, bodyLength);
  for (u32 i = 0; i < bodyLength; i++) body[i] = 'a' + (char)(i % 26);
  u32 executions = 0;
  Tool echo = {};
  echo.Name = SVL("echo");
  echo.Description = SVL("echo arguments");
  echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
  echo.Ctx = &executions;
  echo.Execute = EchoExec;

  ScriptToolCall call[1] = {ScriptToolCall{SVL("echo"), SVL("c1"), SVL("{\"x\":1}")}};
  ScriptStep steps[9] = {};
  for (u32 i = 0; i < 8; i++) {
    steps[i].Text = StrView{body, bodyLength};
    steps[i].Tools = call;
    steps[i].ToolCount = 1;
  }
  steps[8].Text = SVL("done");
  steps[8].Stop = StopReason::Stop;

  ScriptProvider script = {steps, 9, 0};
  AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
  config.Retry.Enabled = false;
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  script.Index = 8;
  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("short"))));
  usize afterShort = harness.Work.Committed;

  script.Index = 0;
  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("long"))));
  usize afterLong = harness.Work.Committed;

  usize floor = ((usize)1 << 20) + (usize)64 * 1024;
  CHECK_ALL(afterShort <= floor, afterLong <= floor, harness.Work.Used == 0);

  CHECK(executions >= 8);

  static char errText[64];
  for (u32 i = 0; i < sizeof(errText); i++) errText[i] = 'e';
  ScriptStep failSteps[4] = {};
  for (u32 i = 0; i < 3; i++) {
    failSteps[i].Text = StrView{body, bodyLength};
    failSteps[i].Tools = call;
    failSteps[i].ToolCount = 1;
  }
  failSteps[3].Error = StrView{errText, (u32)sizeof(errText)};
  script.Steps = failSteps;
  script.Count = 4;
  script.Index = 0;

  SessionResult failed = AgentHarness_Run(&harness, SVL("fail"));
  CHECK(failed.Status == SessionStatus::ProviderError);
  CHECK(failed.Message.Length == sizeof(errText));
  bool intact = failed.Message.Length == sizeof(errText);
  for (u32 i = 0; i < failed.Message.Length && intact; i++)
    if (failed.Message.Data[i] != 'e') intact = false;
  CHECK(intact);
  CHECK(harness.Work.Committed <= floor);

  usize afterFirstFailure = harness.LastResult.Used;
  for (u32 i = 0; i < 5; i++) {
    script.Index = 0;
    CHECK(!SessionResult_IsOk(AgentHarness_Run(&harness, SVL("fail"))));
  }
  CHECK(harness.LastResult.Used == afterFirstFailure);

  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  ArenaRelease(&arena);
}

void TestHarnessTurnLimit() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);

  u32 executions = 0;
  Tool echo = {};
  echo.Name = SVL("echo");
  echo.Description = SVL("echo arguments");
  echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
  echo.Ctx = &executions;
  echo.Execute = EchoExec;

  ScriptToolCall call[1] = {ScriptToolCall{SVL("echo"), SVL("c1"), SVL("{\"x\":1}")}};
  ScriptStep steps[64] = {};
  for (u32 i = 0; i < 64; i++) {
    steps[i].Text = SVL("working");
    steps[i].Tools = call;
    steps[i].ToolCount = 1;
  }

  {
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptProvider script = {steps, 64, 0};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.TurnLimit.Enabled = true;
    config.TurnLimit.MaxTurns = 3;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

    executions = 0;
    SessionResult result = AgentHarness_Run(&harness, SVL("go"));
    CHECK(result.Status == SessionStatus::Ok);
    CHECK(StrView_Contains(result.Message, "stopped after 3 turns"));
    CHECK(executions == 3);

    script.Index = 0;
    executions = 0;
    SessionResult again = AgentHarness_Run(&harness, SVL("again"));
    CHECK(again.Status == SessionStatus::Ok);
    CHECK(executions == 3);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  }

  {
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptProvider script = {steps, 64, 0};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.TurnLimit.Enabled = true;
    config.TurnLimit.MaxTurns = 3;
    LimitPrompter prompter = {};
    prompter.ContinueTimes = 2;
    config.AskUser.User = &prompter;
    config.AskUser.Ask = LimitPrompterAsk;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

    executions = 0;
    SessionResult result = AgentHarness_Run(&harness, SVL("go"));
    CHECK(result.Status == SessionStatus::Ok);
    CHECK_ALL(prompter.Calls == 3, executions == 9);
    CHECK_ALL(strstr(prompter.Questions[0], "has run 3 turns") != nullptr,
              strstr(prompter.Questions[1], "has run 6 turns") != nullptr,
              strstr(prompter.Questions[2], "has run 9 turns") != nullptr);
    CHECK(prompter.LastChoiceCount == 2);
    CHECK(StrView_Contains(result.Message, "stopped after 9 turns"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  }

  {
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    Tool pair[2] = {};
    pair[0] = echo;
    pair[1].Name = SVL("steer");
    pair[1].Description = SVL("queue steering");
    pair[1].ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    pair[1].Execute = SteerExec;

    ScriptToolCall steerCall[1] = {
        ScriptToolCall{SVL("steer"), SVL("s1"), SVL("{}")}};
    ScriptStep mixed[8] = {};
    for (u32 i = 0; i < 3; i++) {
      mixed[i].Tools = steerCall;
      mixed[i].ToolCount = 1;
    }
    for (u32 i = 3; i < 8; i++) {
      mixed[i].Tools = call;
      mixed[i].ToolCount = 1;
    }
    ScriptProvider script = {mixed, 8, 0};

    AgentHarness harness = {};
    pair[1].Ctx = &harness;
    AgentHarnessConfig config = ScriptConfig(&script, pair, 2);
    config.TurnLimit.Enabled = true;
    config.TurnLimit.MaxTurns = 2;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

    executions = 0;
    SessionResult result = AgentHarness_Run(&harness, SVL("go"));
    CHECK(result.Status == SessionStatus::Ok);
    CHECK(executions == 2);
    CHECK(StrView_Contains(result.Message, "stopped after 2 turns"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  }

  for (u32 variant = 0; variant < 2; variant++) {
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptStep bounded[5] = {};
    for (u32 i = 0; i < 4; i++) {
      bounded[i].Text = SVL("working");
      bounded[i].Tools = call;
      bounded[i].ToolCount = 1;
    }
    bounded[4].Text = SVL("done");
    bounded[4].Stop = StopReason::Stop;
    ScriptProvider script = {bounded, 5, 0};
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.TurnLimit.Enabled = variant == 1;
    config.TurnLimit.MaxTurns = variant == 1 ? 0 : 2;
    LimitPrompter prompter = {};
    config.AskUser.User = &prompter;
    config.AskUser.Ask = LimitPrompterAsk;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

    executions = 0;
    SessionResult result = AgentHarness_Run(&harness, SVL("go"));
    CHECK(result.Status == SessionStatus::Ok);
    CHECK_ALL(prompter.Calls == 0, executions == 4);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  }

  MemoryRepository_Destroy(&memory);
  ArenaRelease(&arena);
}

struct MutableHookProbe {
  AgentHarness* Harness;
  Message Borrowed;
  u32 FailAt;
  u32 ContextCalls;
  u32 ProviderCalls;
  u32 Turns;
  const Content* RetryContent;
};

void MutateHookText(StrView text, char marker) {
  CHECK(text.Length != 0);
  if (text.Length) ((char*)text.Data)[0] = marker;
}

void CheckHookSeed(const Message& message) {
  CHECK_ALL(message.Content.Count == 4,
            StrView_EqCStr(message.Content.Data[0].Text, "original"),
            StrView_EqCStr(message.Content.Data[0].Signature, "text-signature"),
            StrView_EqCStr(message.Content.Data[1].ToolArgsJson, "{\"x\":1}"),
            StrView_EqCStr(message.Content.Data[1].ToolId, "call-id"),
            StrView_EqCStr(message.Content.Data[1].ToolName, "echo"),
            StrView_EqCStr(message.Content.Data[2].ImageData, "aW1hZ2U="),
            StrView_EqCStr(message.Content.Data[2].ImageMimeType, "image/png"),
            StrView_EqCStr(message.Content.Data[3].Text, "thinking"),
            StrView_EqCStr(message.Content.Data[3].Signature, "encrypted"),
            StrView_EqCStr(message.Model, "seed-model"),
            StrView_EqCStr(message.Provider, "seed-provider"),
            StrView_EqCStr(message.ToolCallId, "seed-call"),
            StrView_EqCStr(message.ToolName, "seed-tool"),
            StrView_EqCStr(message.ErrorMessage, "seed-error"));
}

void MutateHookMessage(Arena* arena, Message* message, char marker) {
  CHECK(message->Content.Backing == arena);
  Content* content = message->Content.Data;
  MutateHookText(content[0].Text, marker);
  MutateHookText(content[0].Signature, marker);
  MutateHookText(content[1].ToolArgsJson, marker);
  MutateHookText(content[1].ToolId, marker);
  MutateHookText(content[1].ToolName, marker);
  MutateHookText(content[2].ImageData, marker);
  MutateHookText(content[2].ImageMimeType, marker);
  MutateHookText(content[3].Text, marker);
  MutateHookText(content[3].Signature, marker);
  MutateHookText(message->Model, marker);
  MutateHookText(message->Provider, marker);
  MutateHookText(message->ToolCallId, marker);
  MutateHookText(message->ToolName, marker);
  MutateHookText(message->ErrorMessage, marker);
  u32 capacity = message->Content.Capacity;
  for (u32 i = message->Content.Count; i <= capacity; i++)
    Array_Push(&message->Content, Content_Text(StrView_Dup(arena, SVL("added"))));
  CHECK(message->Content.Capacity > capacity);
}

SessionResult MutableHookFailure(Arena* arena) {
  return SessionResult_Error(SessionStatus::InvalidArgument,
                             StrView_Dup(arena, SVL("mutable hook failure")));
}

SessionResult MutableBeforeContext(void* user, Arena* arena, AgentTurnKind,
                                    DurableId, Array<Message>* messages) {
  MutableHookProbe* probe = (MutableHookProbe*)user;
  probe->ContextCalls++;
  CheckHookSeed(messages->Data[0]);
  CHECK(messages->Count == (probe->ContextCalls == 3 ? 4u : 2u));
  usize stateUsed = probe->Harness->State.Used;
  MutateHookMessage(arena, &messages->Data[0], 'B');
  CHECK(probe->Harness->State.Used == stateUsed);
  if (probe->FailAt == 1) return MutableHookFailure(arena);
  messages->Data[0] = probe->Borrowed;
  return SessionResult_Ok();
}

SessionResult MutableConvert(void* user, Arena* arena, AgentTurnKind,
                              DurableId, Array<Message>* messages) {
  MutableHookProbe* probe = (MutableHookProbe*)user;
  CheckHookSeed(messages->Data[0]);
  usize stateUsed = probe->Harness->State.Used;
  MutateHookMessage(arena, &messages->Data[0], 'C');
  CHECK(probe->Harness->State.Used == stateUsed);
  if (probe->FailAt == 2) return MutableHookFailure(arena);
  messages->Data[0] = probe->Borrowed;
  return SessionResult_Ok();
}

SessionResult MutableBeforeProvider(void* user, Arena* arena, AgentTurnKind, u32 attempt,
                                     AgentHarnessProviderInput* input) {
  MutableHookProbe* probe = (MutableHookProbe*)user;
  Message* first = (Message*)input->Context.Messages;
  if (!attempt) {
    CheckHookSeed(*first);
  } else {
    CHECK_ALL(first->Content.Data == probe->RetryContent,
              first->Content.Data[0].Text.Data[0] == 'P');
  }
  usize stateUsed = probe->Harness->State.Used;
  MutateHookMessage(arena, first, 'P');
  CHECK(probe->Harness->State.Used == stateUsed);
  probe->RetryContent = first->Content.Data;
  CHECK_ALL(StrView_EqCStr(input->ModelInfo.Id, "script-model"),
            input->Options.Profile.Effort == ModelEffort::None);
  MutateHookText(input->ModelInfo.Id, 'S');
  MutateHookText(input->ModelInfo.Name, 'N');
  MutateHookText(input->ModelInfo.Provider, 'S');
  MutateHookText(input->ModelInfo.BaseUrl, 'H');
  MutateHookText(input->Context.SystemPrompt, 'D');
  ToolDef* tool = (ToolDef*)input->Context.Tools;
  MutateHookText(tool->Name, 'E');
  MutateHookText(tool->Description, 'E');
  MutateHookText(tool->ParamsJsonSchema, ' ');
  MutateHookText(input->Options.Request.ToolName, 'E');
  CHECK(input->Options.Retry->MaxRetries == 7);
  ((HttpRetryPolicy*)input->Options.Retry)->MaxRetries = 8;
  input->Options.Profile.Effort = ModelEffort::Medium;
  if (probe->FailAt == 3) return MutableHookFailure(arena);
  return SessionResult_Ok();
}

bool MutableProvider(void* user, Arena* arena, const Model* model,
                       const LlmContext* context, const StreamOptions* options,
                       StreamSink, Message* out) {
  MutableHookProbe* probe = (MutableHookProbe*)user;
  CHECK_ALL(context->Messages[0].Content.Data[0].Text.Data[0] == 'P',
            model->Id.Data[0] == 'S', options->Profile.Effort == ModelEffort::Medium,
            options->Retry->MaxRetries == 8);
  probe->ProviderCalls++;
  if (probe->ProviderCalls == 1 && !probe->FailAt) {
    *out = Message_AssistantEmpty(arena);
    out->Stop = StopReason::Error;
    out->ErrorMessage = SVL("rate limit exceeded");
    out->Model = probe->Harness->Config.ModelInfo.Id;
    return false;
  }
  *out = probe->Borrowed;
  out->Kind = Role::Assistant;
  out->Stop = StopReason::Stop;
  return true;
}

SessionResult MutableAfterProvider(void* user, Arena* arena, AgentTurnKind, u32,
                                    Message* assistant) {
  MutableHookProbe* probe = (MutableHookProbe*)user;
  if (assistant->Stop == StopReason::Error) {
    CHECK(assistant->Content.Backing == arena);
    MutateHookText(assistant->Model, 'S');
    return SessionResult_Ok();
  }
  CheckHookSeed(*assistant);
  MutateHookMessage(arena, assistant, 'A');
  assistant->Content.Data[1].Kind = ContentKind::Text;
  if (probe->FailAt == 4) return MutableHookFailure(arena);
  return SessionResult_Ok();
}

SessionResult MutablePrepare(void* user, Arena* arena, const AgentTurnContext* turn,
                              AgentNextTurnUpdate* update) {
  MutableHookProbe* probe = (MutableHookProbe*)user;
  probe->Turns++;
  CHECK_ALL(turn->Context.Backing == arena, turn->NewMessages.Backing == arena,
            turn->Assistant->Content.Backing == arena);
  MutateHookText(turn->NewMessages.Data[0].Content.Data[0].Text, 'X');
  MutateHookText(turn->Assistant->Content.Data[0].Text, 'X');
  if (probe->Turns == 1) {
    update->HasContext = true;
    update->Context = Array_Make<Message>(arena, 1);
    Array_Push(&update->Context, probe->Borrowed);
    update->HasModel = true;
    update->ModelInfo = probe->Harness->Config.ModelInfo;
  }
  return SessionResult_Ok();
}

SessionResult MutableStop(void* user, Arena* arena, const AgentTurnContext* turn, bool* stop) {
  MutableHookProbe* probe = (MutableHookProbe*)user;
  CHECK(turn->Context.Count == probe->Turns * 2 - 1);
  CheckHookSeed(turn->Context.Data[0]);
  MutateHookMessage(arena, &turn->Context.Data[0], 'S');
  *stop = probe->Turns == 3;
  return SessionResult_Ok();
}

void TestHarnessMutableHookOwnership() {
  for (u32 failure = 0; failure <= 4; failure++) {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    ScriptProvider script = {};
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("echo arguments");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Execute = EchoExec;
    AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
    config.ModelInfo.Name = SVL("named model");
    config.ModelInfo.BaseUrl = SVL("https://example.invalid");
    config.ModelInfo.EffortMask = ModelEffort_Bit(ModelEffort::Medium);
    config.Stream.Request.ToolName = SVL("echo");
    HttpRetryPolicy httpRetry = {};
    httpRetry.MaxRetries = 7;
    config.Stream.Retry = &httpRetry;
    config.Retry.BaseDelayMs = 0;
    AgentHarness harness = {};
    MutableHookProbe probe = {};
    probe.Harness = &harness;
    probe.FailAt = failure;
    config.ProviderImpl = {&probe, MutableProvider};
    config.Hooks.User = &probe;
    config.Hooks.BeforeContext = MutableBeforeContext;
    config.Hooks.ConvertToLlm = MutableConvert;
    config.Hooks.BeforeProvider = MutableBeforeProvider;
    config.Hooks.AfterProvider = MutableAfterProvider;
    config.Hooks.PrepareNextTurn = MutablePrepare;
    config.Hooks.ShouldStopAfterTurn = MutableStop;
    config.Hooks.GetFollowUpMessages = ReplacementFollowUp;
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    Message seed = Message_User(&arena, SVL("original"));
    seed.Content.Data[0].Signature = SVL("text-signature");
    Array_Push(&seed.Content, Content_ToolCall(SVL("call-id"), SVL("echo"), SVL("{\"x\":1}")));
    Array_Push(&seed.Content, Content_Image(SVL("aW1hZ2U="), SVL("image/png")));
    Content thinking = Content_Thinking(SVL("thinking"));
    thinking.Signature = SVL("encrypted");
    Array_Push(&seed.Content, thinking);
    seed.Model = SVL("seed-model");
    seed.Provider = SVL("seed-provider");
    seed.ToolCallId = SVL("seed-call");
    seed.ToolName = SVL("seed-tool");
    seed.ErrorMessage = SVL("seed-error");
    AppendSnapshotMessage(&harness, harness.Reduction.HeadId, seed);
    probe.Borrowed = harness.Records.Data[1].MessageEntry.Value;
    SessionResult result = AgentHarness_Run(&harness, SVL("prompt"));
    if (failure) {
      CHECK_ALL(result.Status == SessionStatus::HookError,
                StrView_EqCStr(result.Message, "mutable hook failure"));
    } else {
      CHECK_ALL(SessionResult_IsOk(result), probe.Turns == 3, probe.ProviderCalls == 4);
    }
    CheckHookSeed(harness.Records.Data[1].MessageEntry.Value);
    CHECK_ALL(StrView_EqCStr(harness.Config.ModelInfo.Id, "script-model"),
              StrView_EqCStr(harness.Config.ModelInfo.Name, "named model"),
              StrView_EqCStr(harness.Config.ModelInfo.Provider, "script"),
              StrView_EqCStr(harness.Config.ModelInfo.BaseUrl, "https://example.invalid"),
              StrView_EqCStr(harness.Config.SystemPrompt, "durable system"),
              StrView_EqCStr(echo.Name, "echo"),
              StrView_EqCStr(echo.Description, "echo arguments"),
              StrView_EqCStr(echo.ParamsJsonSchema, "{\"type\":\"object\"}"),
              StrView_EqCStr(harness.Config.Stream.Request.ToolName, "echo"),
              httpRetry.MaxRetries == 7,
              harness.Config.Stream.Profile.Effort == ModelEffort::None);
    CHECK_ALL(harness.Work.Used == 0, harness.Run.Mem.Used == 0, !harness.Running);
    Array<SessionRecord> persisted = {};
    CHECK(SessionResult_IsOk(SessionLog_ReadAll(&harness.Log, &arena, &persisted)));
    CheckHookSeed(persisted.Data[1].MessageEntry.Value);
    harness.Config.Hooks = {};
    harness.Config.ProviderImpl = ScriptProvider_Make(&script);
    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("future request"))));
    Array<Message> future = {};
    CHECK(SessionResult_IsOk(
        SessionReducer_Context(&arena, &harness.Reduction, harness.Reduction.HeadId, &future)));
    CheckHookSeed(future.Data[0]);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    MemoryRepository_Destroy(&memory);
    ArenaRelease(&arena);
  }
}

struct ToolMutationProbe {
  Message Borrowed;
  u32 Calls;
  bool Fail;
};

bool ToolMutationProvider(void* user, Arena* arena, const Model*, const LlmContext*,
                            const StreamOptions*, StreamSink, Message* out) {
  ToolMutationProbe* probe = (ToolMutationProbe*)user;
  *out = probe->Calls++ == 0 ? probe->Borrowed : Message_AssistantEmpty(arena);
  return true;
}

SessionResult MutableRewriteArguments(void* user, Arena* arena, StrView toolName,
                                           StrView* arguments) {
  ToolMutationProbe* probe = (ToolMutationProbe*)user;
  CHECK_ALL(StrView_EqCStr(toolName, "echo"), StrView_EqCStr(*arguments, "{\"x\":1}"));
  MutateHookText(toolName, 'E');
  ((char*)arguments->Data)[5] = '2';
  return probe->Fail ? MutableHookFailure(arena) : SessionResult_Ok();
}

void TestHarnessMutableToolArguments() {
  for (u32 failure = 0; failure < 2; failure++) {
    Arena arena = ArenaCreate();
    MemoryRepository memory = {};
    MemoryRepository_Init(&memory);
    SessionRepository repository = MemoryRepository_AsRepository(&memory);
    SessionLog log = {};
    CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
    u32 executions = 0;
    Tool echo = {};
    echo.Name = SVL("echo");
    echo.Description = SVL("echo arguments");
    echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
    echo.Execute = EchoExec;
    echo.Ctx = &executions;
    ScriptProvider unused = {};
    AgentHarnessConfig config = ScriptConfig(&unused, &echo, 1);
    ToolMutationProbe probe = {};
    probe.Fail = failure != 0;
    config.ProviderImpl = {&probe, ToolMutationProvider};
    config.Hooks.User = &probe;
    config.Hooks.RewriteToolArguments = MutableRewriteArguments;
    AgentHarness harness = {};
    CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
    Message assistant = Message_AssistantEmpty(&arena);
    assistant.Stop = StopReason::ToolUse;
    Array_Push(&assistant.Content,
               Content_ToolCall(SVL("borrowed-call"), SVL("echo"), SVL("{\"x\":1}")));
    AppendSnapshotMessage(&harness, harness.Reduction.HeadId, assistant);
    probe.Borrowed = harness.Records.Data[1].MessageEntry.Value;
    SessionResult result = AgentHarness_Run(&harness, SVL("go"));
    CHECK(result.Status == (failure ? SessionStatus::HookError : SessionStatus::Ok));
    CHECK(executions == (failure ? 0u : 1u));
    CHECK_ALL(StrView_EqCStr(probe.Borrowed.Content.Data[0].ToolName, "echo"),
              StrView_EqCStr(probe.Borrowed.Content.Data[0].ToolArgsJson, "{\"x\":1}"),
              StrView_EqCStr(harness.Records.Data[3].MessageEntry.Value.Content.Data[0].ToolName,
                            "echo"),
              StrView_EqCStr(
                  harness.Records.Data[3].MessageEntry.Value.Content.Data[0].ToolArgsJson,
                  "{\"x\":1}"));
    if (!failure)
      CHECK(StrView_EqCStr(harness.Records.Data[4].MessageEntry.Value.Content.Data[0].Text,
                          "echo:{\"x\":2}"));
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    MemoryRepository_Destroy(&memory);
    ArenaRelease(&arena);
  }
}

struct MutationAdmissionProbe {
  AgentHarness* Harness;
  SessionLog Log;
  SessionRepository Repository;
  Arena Mem;
  Mutex Lock;
  CondVar Changed;
  DurableId Head;
  bool Entered;
  bool Release;
  bool Fail;
  SessionResult Result;
  SessionLog ForkLog;
  SessionInfo ForkInfo;
};

SessionResult AdmissionAppend(void* user, SessionRecord* record) {
  MutationAdmissionProbe* probe = (MutationAdmissionProbe*)user;
  CHECK(probe->Harness->Running);
  CHECK(DurableId_Eq(probe->Harness->Reduction.HeadId, probe->Head));
  if (record->Kind != SessionRecordKind::SessionName)
    CHECK(DurableId_Eq(SessionRecord_ParentId(record), probe->Head));
  if (probe->Fail)
    return SessionResult_Error(SessionStatus::InvalidArgument,
                               StrView_Dup(&probe->Mem, SVL("admission failure")));
  return SessionLog_Append(&probe->Log, record);
}

SessionResult AdmissionFork(void* user, Arena* arena, const SessionForkOptions* options,
                             SessionLog* log, SessionInfo* info) {
  MutationAdmissionProbe* probe = (MutationAdmissionProbe*)user;
  {
    ScopedLock lock(&probe->Lock);
    probe->Entered = true;
    Cond_Signal(&probe->Changed);
    while (!probe->Release) Cond_Wait(&probe->Changed, &probe->Lock);
  }
  CHECK(DurableId_Eq(options->SourceHeadId, probe->Head));
  if (probe->Fail)
    return SessionResult_Error(SessionStatus::InvalidArgument,
                               StrView_Dup(arena, SVL("fork admission failure")));
  return probe->Repository.Fork(probe->Repository.Ctx, arena, options, log, info);
}

void AdmissionForkThread(void* user) {
  MutationAdmissionProbe* probe = (MutationAdmissionProbe*)user;
  SessionRepository blocking = {};
  blocking.Ctx = probe;
  blocking.Fork = AdmissionFork;
  probe->Result = AgentHarness_Fork(&probe->Mem, probe->Harness, &blocking, {}, {},
                                    SVL("forked"), &probe->ForkLog, &probe->ForkInfo);
}

void TestHarnessMutationAdmission() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));
  ScriptProvider script = {};
  AgentHarnessConfig config = ScriptConfig(&script, nullptr, 0);
  AgentHarness harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));
  DurableId root = harness.Reduction.HeadId;
  AppendSnapshotMessage(&harness, root, Message_User(&arena, SVL("fork source")));
  MutationAdmissionProbe probe = {};
  probe.Harness = &harness;
  probe.Log = harness.Log;
  probe.Repository = repository;
  probe.Mem = ArenaCreate();
  Mutex_Init(&probe.Lock);
  Cond_Init(&probe.Changed);
  harness.Log.Ctx = &probe;
  harness.Log.Append = AdmissionAppend;
  for (u32 operation = 0; operation < 3; operation++) {
    for (u32 failed = 0; failed < 2; failed++) {
      probe.Fail = failed == 0;
      probe.Head = harness.Reduction.HeadId;
      u32 count = harness.Records.Count;
      SessionResult result =
          operation == 0 ? AgentHarness_LabelBranch(&harness, SVL("reserved branch"))
          : operation == 1 ? AgentHarness_SetName(&harness, SVL("reserved name"))
          : AgentHarness_SetModel(&harness, config.ModelInfo, config.ProviderImpl, {});
      CHECK_ALL(!harness.Running, !harness.Faulted,
                harness.Records.Count == count + (probe.Fail ? 0u : 1u));
      ArenaReset(&probe.Mem);
      ArenaTrim(&probe.Mem, 0);
      if (probe.Fail) {
        CHECK_ALL(result.Status == SessionStatus::InvalidArgument,
                  StrView_EqCStr(result.Message, "admission failure"),
                  DurableId_Eq(harness.Reduction.HeadId, probe.Head));
      } else {
        CHECK(SessionResult_IsOk(result));
      }
    }
  }
  harness.Log = probe.Log;
  for (u32 failed = 0; failed < 2; failed++) {
    probe.Fail = failed == 0;
    probe.Head = harness.Reduction.HeadId;
    probe.Entered = false;
    probe.Release = false;
    Thread thread = {};
    CHECK(Thread_Start(&thread, AdmissionForkThread, &probe));
    {
      ScopedLock lock(&probe.Lock);
      while (!probe.Entered) Cond_Wait(&probe.Changed, &probe.Lock);
    }
    CHECK(AgentHarness_LabelBranch(&harness, SVL("race")).Status == SessionStatus::Busy);
    CHECK(AgentHarness_SetName(&harness, SVL("race")).Status == SessionStatus::Busy);
    CHECK(AgentHarness_SetModel(&harness, config.ModelInfo, config.ProviderImpl, {}).Status ==
          SessionStatus::Busy);
    CHECK(AgentHarness_Run(&harness, SVL("race")).Status == SessionStatus::Busy);
    CHECK(AgentHarness_Navigate(&harness, root).Status == SessionStatus::Busy);
    SessionLog rejectedLog = {};
    SessionInfo rejectedInfo = {};
    CHECK(AgentHarness_Fork(&arena, &harness, &repository, {}, {}, SVL("race"),
                            &rejectedLog, &rejectedInfo).Status == SessionStatus::Busy);
    CHECK(AgentHarness_Close(&harness).Status == SessionStatus::Busy);
    AgentTranscriptSnapshot snapshot = {};
    CHECK(SessionResult_IsOk(AgentHarness_SnapshotTranscript(&arena, &harness, 1, &snapshot)));
    CHECK_ALL(snapshot.Running, DurableId_Eq(snapshot.HeadId, probe.Head));
    CHECK(SessionResult_IsOk(AgentHarness_RequestCancel(&harness)));
    {
      ScopedLock lock(&probe.Lock);
      probe.Release = true;
      Cond_Signal(&probe.Changed);
    }
    Thread_Join(&thread);
    CHECK_ALL(!harness.Running, DurableId_Eq(harness.Reduction.HeadId, probe.Head));
    if (probe.Fail) {
      ArenaReset(&probe.Mem);
      ArenaTrim(&probe.Mem, 0);
      CHECK_ALL(probe.Result.Status == SessionStatus::InvalidArgument,
                StrView_EqCStr(probe.Result.Message, "fork admission failure"));
    } else {
      CHECK(SessionResult_IsOk(probe.Result));
      SessionLog_Close(&probe.ForkLog);
    }
  }
  CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SVL("after reservations"))));
  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  Cond_Destroy(&probe.Changed);
  Mutex_Destroy(&probe.Lock);
  ArenaRelease(&probe.Mem);
  MemoryRepository_Destroy(&memory);
  ArenaRelease(&arena);
}

struct ChainProbe {
  char Tag;
  bool Block;
  bool Fail;
  bool Stop;
  StrBuf* Trace;
};

static void ChainGate(void* user, Arena*, StrView, StrView, const ToolArgs*,
                      AgentToolGateDecision* out) {
  ChainProbe* probe = (ChainProbe*)user;
  StrBuf_AppendChar(probe->Trace, probe->Tag);
  if (!probe->Block) return;
  out->Block = true;
  out->Reason = SVL("blocked");
}

static void ChainAfterTool(void* user, Arena* arena, StrView, StrView,
                           const ToolArgs*, ToolOutcome* io) {
  ChainProbe* probe = (ChainProbe*)user;
  Array<Content> next = Array_Make<Content>(arena, io->Content.Count + 1);
  for (u32 i = 0; i < io->Content.Count; i++) Array_Push(&next, io->Content.Data[i]);
  Array_Push(&next, Content_Text(StrView{&probe->Tag, 1}));
  io->Content = next;
}

static SessionResult ChainAfterTurn(void* user, Arena*, AgentTurnKind,
                                    AgentTurnOutcome, StrView) {
  ChainProbe* probe = (ChainProbe*)user;
  StrBuf_AppendChar(probe->Trace, probe->Tag);
  return probe->Fail ? SessionResult_Error(SessionStatus::HookError, SVL("link failed"))
                     : SessionResult_Ok();
}

static SessionResult ChainShouldStop(void* user, Arena*, const AgentTurnContext*,
                                     bool* outStop) {
  ChainProbe* probe = (ChainProbe*)user;
  StrBuf_AppendChar(probe->Trace, probe->Tag);
  *outStop = probe->Stop;
  return SessionResult_Ok();
}

static SessionResult ChainPrepare(void* user, Arena*, const AgentTurnContext*,
                                  AgentNextTurnUpdate* out) {
  ChainProbe* probe = (ChainProbe*)user;
  out->HasModel = true;
  out->ModelInfo.Id = StrView{&probe->Tag, 1};
  if (probe->Tag == 'a') {
    out->HasProfile = true;
    out->Profile.ContextWindow = 1234;
  }
  return SessionResult_Ok();
}

static SessionResult ChainSteering(void* user, Arena* arena, Array<Message>* out) {
  ChainProbe* probe = (ChainProbe*)user;
  Message message = {};
  message.Kind = Role::User;
  message.Content = Array_Make<Content>(arena, 1);
  Array_Push(&message.Content, Content_Text(StrView{&probe->Tag, 1}));
  Array_Push(out, message);
  return SessionResult_Ok();
}

static void TestHookChain() {
  Arena arena = ArenaCreate();
  StrBuf trace = StrBuf_Make(&arena, 16);
  ChainProbe a = {'a', false, false, false, &trace};
  ChainProbe b = {'b', false, false, false, &trace};

  AgentHookChain empty = {};
  AgentHarnessHooks none = AgentHookChain_Compose(&empty);
  CHECK_ALL(!none.User, !none.BeforeTool, !none.AfterTurn);

  AgentHookChain single = {};
  AgentHarnessHooks onlyA = {};
  onlyA.User = &a;
  onlyA.BeforeTool = ChainGate;
  CHECK(AgentHookChain_Add(&single, &onlyA));
  AgentHarnessHooks direct = AgentHookChain_Compose(&single);
  CHECK_ALL(direct.User == &a, direct.BeforeTool == ChainGate);

  AgentHookChain chain = {};
  AgentHarnessHooks hooksA = {};
  hooksA.User = &a;
  hooksA.BeforeTool = ChainGate;
  hooksA.AfterTool = ChainAfterTool;
  hooksA.AfterTurn = ChainAfterTurn;
  hooksA.ShouldStopAfterTurn = ChainShouldStop;
  hooksA.PrepareNextTurn = ChainPrepare;
  hooksA.GetSteeringMessages = ChainSteering;
  AgentHarnessHooks hooksB = hooksA;
  hooksB.User = &b;
  CHECK(AgentHookChain_Add(&chain, &hooksA));
  CHECK(AgentHookChain_Add(&chain, &hooksB));
  AgentHarnessHooks composed = AgentHookChain_Compose(&chain);
  CHECK_ALL(composed.User == &chain, composed.BeforeTool, composed.AfterTool,
            !composed.BeforeRun, !composed.ConvertToLlm, !composed.GetFollowUpMessages);

  a.Block = true;
  b.Block = true;
  AgentToolGateDecision decision = {};
  composed.BeforeTool(composed.User, &arena, SVL("write"), SVL("call"), nullptr, &decision);
  CHECK_ALL(decision.Block, StrView_EqCStr(StrBuf_View(&trace), "a"));
  a.Block = false;
  StrBuf_Clear(&trace);
  decision = {};
  composed.BeforeTool(composed.User, &arena, SVL("write"), SVL("call"), nullptr, &decision);
  CHECK_ALL(decision.Block, StrView_EqCStr(StrBuf_View(&trace), "ab"));

  ToolOutcome outcome = {};
  outcome.Content = Array_Make<Content>(&arena, 1);
  composed.AfterTool(composed.User, &arena, SVL("write"), SVL("call"), nullptr, &outcome);
  CHECK(outcome.Content.Count == 2);
  CHECK_ALL(StrView_EqCStr(outcome.Content.Data[0].Text, "a"),
            StrView_EqCStr(outcome.Content.Data[1].Text, "b"));

  StrBuf_Clear(&trace);
  a.Fail = true;
  SessionResult turned = composed.AfterTurn(composed.User, &arena, AgentTurnKind::Run,
                                            AgentTurnOutcome::Succeeded, StrView{});
  CHECK_ALL(!SessionResult_IsOk(turned), StrView_EqCStr(StrBuf_View(&trace), "ab"));

  StrBuf_Clear(&trace);
  a.Stop = true;
  bool stop = false;
  CHECK(SessionResult_IsOk(composed.ShouldStopAfterTurn(composed.User, &arena,
                                                         nullptr, &stop)));
  CHECK_ALL(stop, StrView_EqCStr(StrBuf_View(&trace), "a"));

  AgentNextTurnUpdate update = {};
  CHECK(SessionResult_IsOk(composed.PrepareNextTurn(composed.User, &arena, nullptr,
                                                     &update)));
  CHECK_ALL(update.HasModel, StrView_EqCStr(update.ModelInfo.Id, "b"),
            update.HasProfile, update.Profile.ContextWindow == 1234, !update.HasContext);

  Array<Message> steering = Array_Make<Message>(&arena, 4);
  CHECK(SessionResult_IsOk(composed.GetSteeringMessages(composed.User, &arena,
                                                         &steering)));
  CHECK(steering.Count == 2);

  ArenaRelease(&arena);
}

struct CacheKeyProbe {
  Arena* Mem;
  StrView SeenKey;
  u32 Calls;
};

static bool CacheKeyProbeStream(void* ctx, Arena* arena, const Model* model,
                                const LlmContext*, const StreamOptions* options,
                                StreamSink, Message* out) {
  CacheKeyProbe* probe = (CacheKeyProbe*)ctx;
  probe->Calls++;
  probe->SeenKey = options
                       ? StrView_Dup(probe->Mem, options->Request.PromptCacheKey)
                       : StrView{};
  Message msg = Message_AssistantEmpty(arena);
  msg.Model = model->Id;
  msg.Provider = model->Provider;
  msg.Stop = StopReason::Stop;
  Array_Push(&msg.Content, Content_Text(SVL("ok")));
  *out = msg;
  return true;
}

static SessionResult OverrideCacheKeyHook(void* user, Arena* arena,
                                          AgentTurnKind, u32,
                                          AgentHarnessProviderInput* io) {
  StrView* replacement = (StrView*)user;
  io->Options.Request.PromptCacheKey = StrView_Dup(arena, *replacement);
  return SessionResult_Ok();
}

static void TestHarnessPromptCacheKey() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);

  Model model = {};
  model.Provider = SVL("test");
  model.Id = SVL("test-model");
  model.ContextWindow = 8192;

  SessionLog log1 = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log1)));
  CacheKeyProbe probe1 = {&arena, {}, 0};
  AgentHarnessConfig cfg1 = {};
  cfg1.ModelInfo = model;
  cfg1.ProviderImpl = Provider{&probe1, CacheKeyProbeStream};
  AgentHarness h1 = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&h1, log1, &cfg1)));
  AgentHarnessSummary sum1 = {};
  CHECK(SessionResult_IsOk(AgentHarness_Summarize(&arena, &h1, &sum1)));
  CHECK(SessionResult_IsOk(AgentHarness_Run(&h1, SVL("hello"))));
  CHECK(probe1.Calls == 1);
  CHECK(StrView_Eq(probe1.SeenKey, DurableId_View(&sum1.SessionId)));
  CHECK(SessionResult_IsOk(AgentHarness_Close(&h1)));

  SessionLog log2 = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log2)));
  CacheKeyProbe probe2 = {&arena, {}, 0};
  AgentHarnessConfig cfg2 = {};
  cfg2.ModelInfo = model;
  cfg2.ProviderImpl = Provider{&probe2, CacheKeyProbeStream};
  cfg2.Stream.Request.PromptCacheKey = SVL("custom-affinity-key");
  AgentHarness h2 = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(&h2, log2, &cfg2)));
  CHECK(SessionResult_IsOk(AgentHarness_Run(&h2, SVL("hello"))));
  CHECK(StrView_EqCStr(probe2.SeenKey, "custom-affinity-key"));

  StrView hookKey = SVL("hook-affinity-key");
  h2.Config.Hooks.User = &hookKey;
  h2.Config.Hooks.BeforeProvider = OverrideCacheKeyHook;
  CHECK(SessionResult_IsOk(AgentHarness_Run(&h2, SVL("hello again"))));
  CHECK(StrView_EqCStr(probe2.SeenKey, "hook-affinity-key"));
  CHECK(SessionResult_IsOk(AgentHarness_Close(&h2)));

  repository.Close(repository.Ctx);
  ArenaRelease(&arena);
}

static void TestHarnessQueueSteeringIfRunning() {
  Arena arena = ArenaCreate();
  MemoryRepository memory = {};
  MemoryRepository_Init(&memory);
  SessionRepository repository = MemoryRepository_AsRepository(&memory);
  SessionLog log = {};
  CHECK(SessionResult_IsOk(CreateSession(&repository, &arena, &log)));

  ScriptStep steps[2] = {};
  ScriptToolCall call[1] = {ScriptToolCall{SVL("echo"), SVL("c1"), SVL("{}")}};
  steps[0].Tools = call;
  steps[0].ToolCount = 1;
  steps[1].Text = SVL("steered reply");
  steps[1].Stop = StopReason::Stop;
  ScriptProvider script = {steps, 2, 0};

  Tool echo = {};
  echo.Name = SVL("echo");
  echo.Description = SVL("echo");
  echo.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
  echo.Execute = EchoExec;

  BlockingRewriteState hook = {};
  AgentHarness harness = {};
  AgentHarnessConfig config = ScriptConfig(&script, &echo, 1);
  config.Hooks.User = &hook;
  config.Hooks.RewriteToolArguments = BlockingRewriteArguments;
  CHECK(SessionResult_IsOk(AgentHarness_Init(&harness, log, &config)));

  u64 startGen = AgentHarness_RunGeneration(&harness);
  CHECK(startGen == 0);

  HarnessRunThread run = {};
  run.Harness = &harness;
  run.Prompt = SVL("initial");
  Thread thread = {};
  CHECK(Thread_Start(&thread, RunHarnessThread, &run));
  u32 waited = 0;
  while (!Atomic_LoadI32(&hook.Entered) && waited < 2000) {
    Sleep_Ms(1);
    waited++;
  }
  CHECK(Atomic_LoadI32(&hook.Entered) != 0);

  CHECK_ALL(AgentHarness_RunGeneration(&harness) == 1,
            SessionResult_IsOk(
                AgentHarness_QueueSteeringIfRunning(&harness, SVL("mid-run steer"), startGen)));
  Atomic_StoreI32(&hook.Release, 1);
  Thread_Join(&thread);
  CHECK(SessionResult_IsOk(run.Result));

  SessionReduction snapshot = {};
  CHECK(SessionResult_IsOk(AgentHarness_Snapshot(&arena, &harness, &snapshot)));
  Array<Message> context = {};
  CHECK(SessionResult_IsOk(SessionReducer_Context(&arena, &snapshot, snapshot.HeadId, &context)));
  CHECK_ALL(context.Count == 5, ContextTextEq(&context, 3, Role::User, "mid-run steer"),
            ContextTextEq(&context, 4, Role::Assistant, "steered reply"));

  CHECK(AgentHarness_QueueSteeringIfRunning(&harness, SVL("after run"), startGen).Status ==
        SessionStatus::InvalidState);

  CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
  repository.Close(repository.Ctx);
  ArenaRelease(&arena);
}

void TestHarness() {
  TestHookChain();
  TestHarnessPromptCacheKey();
  TestHarnessQueueSteeringIfRunning();
  TestHarnessReplayAndIncremental();
  TestHarnessLifecycle();
  TestHarnessTranscriptProjection();
  TestHarnessTranscriptOwnership();
  TestHarnessTranscriptMemory();
  TestHarnessTranscriptWatchFailures();
  TestHarnessTranscriptWatchBoundary();
  TestHarnessWatchers();
  TestHarnessWatchOverflow();
  TestHarnessOverrideOutlivesTurnArena();
  TestHarnessReplacementOwnership();
  TestHarnessMutableHookOwnership();
  TestHarnessMutableToolArguments();
  TestHarnessMutationAdmission();
  TestHarnessOverrideExitOwnership();
  TestHarnessWorkArenaPerTurn();
  TestHarnessWorkArenaTrim();
  TestHarnessStateGrowthRate();
  TestHarnessWatchDrainsAfterClose();
  TestHarnessToolsAndHooks();
  TestHarnessPerTurnHooks();
  TestHarnessCancellationAndBranches();
  TestHarnessTurnLimit();
}
