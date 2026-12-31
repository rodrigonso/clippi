#include "app/event_pump.h"

#include <stdio.h>
#if !defined(_WIN32)
#include <signal.h>
#endif

#include "agent/event_json.h"
#include "term/sanitize.h"

namespace {

void PrintPreview(StrView t) {
  Arena scratch = ArenaCreate((usize)1 << 20);
  StrView clipped = StrView_ClampUtf8(t, 1024);
  StrBuf sb = StrBuf_Make(&scratch, clipped.Length + 32);
  Sanitize_Display(&sb, clipped);
  StrView s = StrBuf_View(&sb);
  u32 n = s.Length > 200 ? 200 : s.Length;
  fputs("\x1b[90m", stdout);
  for (u32 i = 0; i < n; i++) {
    char c = s.Data[i];
    putchar(c == '\n' ? ' ' : c);
  }
  if (s.Length > 200 || clipped.Length < t.Length) fputs("\xe2\x80\xa6", stdout);
  fputs("\x1b[0m\n", stdout);
  ArenaRelease(&scratch);
}

}

void ReplSink(void*, const AgentHarnessEvent* ev) {
  switch (ev->Kind) {
    case AgentHarnessEventKind::TransientStream:
      if (ev->Stream.Kind == StreamEventKind::TextDelta) {
        fwrite(ev->Stream.Delta.Data, 1, ev->Stream.Delta.Length, stdout);
        fflush(stdout);
      }
      break;
    case AgentHarnessEventKind::TransientToolStart:
      printf("\n\x1b[36m\xe2\x9a\x99 %.*s\x1b[0m \x1b[90m%.*s\x1b[0m\n",
             (int)ev->Tool.Name.Length, ev->Tool.Name.Data,
             (int)ev->Tool.ArgumentsJson.Length, ev->Tool.ArgumentsJson.Data);
      break;
    case AgentHarnessEventKind::TransientToolEnd:
      if (ev->Tool.Result.Content.Count > 0)
        PrintPreview(ev->Tool.Result.Content.Data[0].Text);
      break;
    case AgentHarnessEventKind::DurableRecord:
      if (ev->Record->Kind == SessionRecordKind::Message &&
          ev->Record->MessageEntry.Value.Kind == Role::Assistant)
        putchar('\n');
      break;
    case AgentHarnessEventKind::TransientRetryStart:
      if (ev->Retry.Layer == RetryLayer::ContextOverflow) {
        fprintf(stderr, "\n%s (retry %u of %u)\n", CONTEXT_TRIMMED_NOTICE,
                ev->Retry.Attempt, ev->Retry.MaxAttempts);
        break;
      }
      fprintf(stderr, "\nretrying %s in %u ms (retry %u of %u): %.*s\n",
              ev->Retry.Layer == RetryLayer::ProviderRequest
                  ? "provider request"
                  : "assistant turn",
              ev->Retry.DelayMs, ev->Retry.Attempt, ev->Retry.MaxAttempts,
              (int)ev->Retry.Error.Length, ev->Retry.Error.Data);
      break;
    case AgentHarnessEventKind::TransientPermissionReviewStart:
      fprintf(stderr, "\nreviewing %.*s permission with %.*s\n",
              (int)ev->PermissionReview.ToolName.Length,
              ev->PermissionReview.ToolName.Data,
              (int)ev->PermissionReview.Model.Length,
              ev->PermissionReview.Model.Data);
      break;
    default:
      break;
  }
}

void ReportHarnessResult(SessionResult result) {
  if (SessionResult_IsOk(result)) {
    if (result.Message.Length)
      printf("\n%.*s\n", (int)result.Message.Length, result.Message.Data);
    return;
  }
  fprintf(stderr, "\nerror: %.*s\n", (int)result.Message.Length,
          result.Message.Data);
}

namespace {

static bool WriteJsonFile(void* user, StrView line) {
  FILE* file = (FILE*)user;
  return fwrite(line.Data, 1, line.Length, file) == line.Length &&
         fflush(file) == 0;
}

static void FailJsonOutput(HarnessJsonOutput* output, SessionResult failure) {
  output->Failure = failure;
  Atomic_StoreI32(output->Harness->Run.Abort(), 1);
}

static void WriteJsonLine(HarnessJsonOutput* output, StrBuf* line) {
  StrBuf_AppendChar(line, '\n');
  if (!output->Writer.Write(output->Writer.User, StrBuf_View(line)))
    FailJsonOutput(output, SessionResult_Error(
                              SessionStatus::IoError,
                              SVL("failed to write or flush JSON output")));
}

static void ObserveJsonEvent(void* user, const AgentHarnessEvent* event) {
  HarnessJsonOutput* output = (HarnessJsonOutput*)user;
  AppExtensions_OnEvent(output->Extensions, event);
  if (!SessionResult_IsOk(output->Failure)) return;
  ArenaReset(&output->Scratch);
  ArenaTrim(&output->Scratch, 64 * 1024);
  StrBuf line = StrBuf_Make(&output->Scratch, 256);
  SessionResult encoded = AgentEventJson_Write(&line, event);
  if (!SessionResult_IsOk(encoded)) {
    FailJsonOutput(output, SessionResult_Error(
                              encoded.Status, SVL("failed to encode JSON event")));
    return;
  }
  if (line.Length) WriteJsonLine(output, &line);
}

static void ClearLiveToolEnds(HarnessEventPump* pump) {
  ArenaReset(&pump->CompletionMem);
  pump->LiveToolEnds = Array_Make<StrView>(&pump->CompletionMem, 16);
}

static void RememberLiveToolEnd(HarnessEventPump* pump, StrView toolCallId) {
  Array_Push(&pump->LiveToolEnds,
             StrView_Dup(&pump->CompletionMem, toolCallId));
}

static bool ConsumeLiveToolEnd(HarnessEventPump* pump, StrView toolCallId) {
  for (u32 i = 0; i < pump->LiveToolEnds.Count; i++) {
    if (!StrView_Eq(pump->LiveToolEnds.Data[i], toolCallId)) continue;
    for (u32 j = i + 1; j < pump->LiveToolEnds.Count; j++)
      pump->LiveToolEnds.Data[j - 1] = pump->LiveToolEnds.Data[j];
    pump->LiveToolEnds.Count--;
    if (pump->LiveToolEnds.Count == 0) ClearLiveToolEnds(pump);
    return true;
  }
  return false;
}

static void PumpHarnessEvent(HarnessEventPump* pump,
                             const AgentHarnessEvent* event) {
  if (event->Kind == AgentHarnessEventKind::TransientToolEnd) {
    HarnessEventSink_Emit(pump->Sink, event);
    RememberLiveToolEnd(pump, event->Tool.CallId);
    return;
  }
  if (event->Kind == AgentHarnessEventKind::TransientAgentEnd) {
    HarnessEventSink_Emit(pump->Sink, event);
    ClearLiveToolEnds(pump);
    return;
  }
  if (event->Kind != AgentHarnessEventKind::DurableRecord) {
    HarnessEventSink_Emit(pump->Sink, event);
    return;
  }

  const SessionRecord* record = event->Record;
  if (record->Kind != SessionRecordKind::Message) return;
  const Message* message = &record->MessageEntry.Value;
  if (message->Kind == Role::Assistant) {
    HarnessEventSink_Emit(pump->Sink, event);
    return;
  }
  if (message->Kind != Role::ToolResult) return;
  if (ConsumeLiveToolEnd(pump, message->ToolCallId)) return;
  AgentHarnessEvent replay = {};
  replay.Kind = AgentHarnessEventKind::TransientToolEnd;
  replay.Cursor = event->Cursor;
  replay.Tool.CallId = message->ToolCallId;
  replay.Tool.Name = message->ToolName;
  replay.Tool.Result.Content = message->Content;
  replay.Tool.Result.Process = message->Process;
  replay.Tool.IsError = message->IsError;
  HarnessEventSink_Emit(pump->Sink, &replay);
}

constexpr usize PUMP_SCRATCH_KEEP_BYTES = (usize)1 << 20;

static SessionResult RegisterHarnessWatch(HarnessEventPump* pump,
                                          bool* outSnapshotRunning = nullptr) {
  if (!pump->Sink.OnSnapshot)
    return AgentHarness_Watch(pump->Harness, AGENT_HARNESS_MAX_WATCH_EVENTS,
                              &pump->Watch);

  Arena snapshotMem = ArenaCreate();
  AgentTranscriptSnapshot snapshot = {};
  SessionResult watched = AgentHarness_WatchTranscript(
      &snapshotMem, pump->Harness, AGENT_HARNESS_MAX_WATCH_EVENTS, 0,
      &snapshot, &pump->Watch);
  if (SessionResult_IsOk(watched)) {
    pump->Sink.OnSnapshot(pump->Sink.User, &snapshot);
    if (outSnapshotRunning) *outSnapshotRunning = snapshot.Running;
  }
  ArenaRelease(&snapshotMem);
  return watched;
}

static void SignalPumpTurnEnded(HarnessEventPump* pump) {
  Mutex_Lock(&pump->WatchGuard);
  pump->CompletedTurns++;
  Cond_Broadcast(&pump->TurnEndCv);
  Mutex_Unlock(&pump->WatchGuard);
}

static void RunHarnessEventPump(void* user) {
  HarnessEventPump* pump = (HarnessEventPump*)user;
  Arena scratch = ArenaCreate();
  for (;;) {
    ArenaReset(&scratch);
    ArenaTrim(&scratch, PUMP_SCRATCH_KEEP_BYTES);
    AgentHarnessEvent event = {};
    SessionResult next =
        AgentHarness_WatchNext(&scratch, &pump->Watch, &event);
    if (next.Status == SessionStatus::WatcherLagged) {
      Mutex_Lock(&pump->WatchGuard);
      if (pump->StopRequested) {
        Mutex_Unlock(&pump->WatchGuard);
        break;
      }
      AgentHarness_WatchClose(&pump->Watch);
      bool running = false;
      SessionResult watched = RegisterHarnessWatch(pump, &running);
      ClearLiveToolEnds(pump);
      bool missedTurnEnd = SessionResult_IsOk(watched) && !running;
      if (missedTurnEnd) {
        if (pump->Sink.OnMissedEnd) pump->Sink.OnMissedEnd(pump->Sink.User);
        pump->CompletedTurns++;
        Cond_Broadcast(&pump->TurnEndCv);
      }
      Mutex_Unlock(&pump->WatchGuard);
      if (!SessionResult_IsOk(watched)) break;
      continue;
    }
    if (!SessionResult_IsOk(next)) break;
    AppExtensions_OnEvent(pump->Extensions, &event);
    PumpHarnessEvent(pump, &event);
    if (event.Kind == AgentHarnessEventKind::TransientAgentEnd)
      SignalPumpTurnEnded(pump);
  }
  Mutex_Lock(&pump->WatchGuard);
  pump->Exited = true;
  Cond_Broadcast(&pump->TurnEndCv);
  Mutex_Unlock(&pump->WatchGuard);
  ArenaRelease(&scratch);
}

}

SessionResult StartHarnessEventPump(AgentHarness* harness,
                                    HarnessEventSink sink,
                                    HarnessEventPump* pump,
                                    AppExtensions* extensions, bool deferSnapshot) {
  *pump = {};
  pump->Harness = harness;
  pump->Sink = sink;
  pump->Extensions = extensions;
  pump->CompletionMem = ArenaCreate((usize)4 << 20);
  ClearLiveToolEnds(pump);
  Mutex_Init(&pump->WatchGuard);
  Cond_Init(&pump->TurnEndCv);
  SessionResult watched = deferSnapshot
      ? AgentHarness_Watch(harness, AGENT_HARNESS_MAX_WATCH_EVENTS, &pump->Watch)
      : RegisterHarnessWatch(pump);
  if (SessionResult_IsOk(watched) && !Thread_Start(&pump->Worker, RunHarnessEventPump, pump)) {
    AgentHarness_WatchClose(&pump->Watch);
    watched = SessionResult_Error(SessionStatus::IoError,
                                  SVL("failed to start session event pump"));
  }
  if (!SessionResult_IsOk(watched)) {
    Cond_Destroy(&pump->TurnEndCv);
    Mutex_Destroy(&pump->WatchGuard);
    ArenaRelease(&pump->CompletionMem);
  }
  return watched;
}

void StopHarnessEventPump(HarnessEventPump* pump) {
  if (!pump || !pump->Worker.Started) return;
  Mutex_Lock(&pump->WatchGuard);
  pump->StopRequested = true;
  Cond_Broadcast(&pump->TurnEndCv);
  AgentHarness_WatchRequestClose(&pump->Watch);
  Mutex_Unlock(&pump->WatchGuard);
  Thread_Join(&pump->Worker);
  Mutex_Lock(&pump->WatchGuard);
  if (pump->Watch.Initialized) AgentHarness_WatchClose(&pump->Watch);
  Mutex_Unlock(&pump->WatchGuard);
  Cond_Destroy(&pump->TurnEndCv);
  Mutex_Destroy(&pump->WatchGuard);
  ArenaRelease(&pump->CompletionMem);
}

u64 HarnessEventPump_CompletedTurns(HarnessEventPump* pump) {
  if (!pump || !pump->Worker.Started) return 0;
  Mutex_Lock(&pump->WatchGuard);
  u64 completed = pump->CompletedTurns;
  Mutex_Unlock(&pump->WatchGuard);
  return completed;
}

void HarnessEventPump_WaitTurnEnd(HarnessEventPump* pump, u64 targetTurn) {
  if (!pump || !pump->Worker.Started) return;
  Mutex_Lock(&pump->WatchGuard);
  while (pump->CompletedTurns < targetTurn && !pump->StopRequested && !pump->Exited)
    Cond_Wait(&pump->TurnEndCv, &pump->WatchGuard);
  Mutex_Unlock(&pump->WatchGuard);
}

SessionResult StartHarnessJsonOutput(AgentHarness* harness,
                                     HarnessJsonOutput* output,
                                     HarnessJsonWriter writer,
                                     AppExtensions* extensions) {
  if (!harness || !harness->Initialized || !output)
    return SessionResult_Invalid("JSON output arguments are invalid");
  ScopedLock state(&harness->StateLock);
  ScopedLock events(&harness->WatcherLock);
  if (harness->Running || harness->Config.Events.OnEvent || output->Started)
    return SessionResult_Error(SessionStatus::Busy,
                               SVL("JSON output requires an idle, unobserved harness"));
#if !defined(_WIN32)
  if (!writer.Write && signal(SIGPIPE, SIG_IGN) == SIG_ERR)
    return SessionResult_Error(SessionStatus::IoError,
                               SVL("failed to configure JSON pipe error handling"));
#endif
  *output = {};
  output->Harness = harness;
  output->Extensions = extensions;
  output->Scratch = ArenaCreate();
  output->Writer = writer.Write ? writer : HarnessJsonWriter{stdout, WriteJsonFile};
  output->Failure = SessionResult_Ok();
  output->Started = true;
  harness->Config.Events = {output, ObserveJsonEvent};
  return SessionResult_Ok();
}

SessionResult FinishHarnessJsonOutput(HarnessJsonOutput* output,
                                      SessionResult result) {
  if (!output || !output->Started)
    return SessionResult_Invalid("JSON output is not started");
  {
    ScopedLock state(&output->Harness->StateLock);
    ScopedLock events(&output->Harness->WatcherLock);
    if (output->Harness->Running)
      return SessionResult_Error(SessionStatus::Busy,
                                 SVL("cannot finish JSON output during a run"));
    output->Harness->Config.Events = {};
  }
  if (SessionResult_IsOk(output->Failure)) {
    ArenaReset(&output->Scratch);
    StrBuf line = StrBuf_Make(&output->Scratch, 128);
    AgentEventJson_WriteResult(&line, result);
    WriteJsonLine(output, &line);
  }
  if (!SessionResult_IsOk(output->Failure)) result = output->Failure;
  ArenaRelease(&output->Scratch);
  output->Started = false;
  output->Harness = nullptr;
  return result;
}
