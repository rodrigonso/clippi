#include "agent/harness.h"

#include "agent/driver.h"
#include "base/thread.h"

namespace {

SessionResult EnsureIdleLocked(const AgentHarness* harness, StrView busyMessage) {
  if (harness->Faulted)
    return SessionResult_Error(SessionStatus::Faulted,
                               SVL("agent harness is faulted"));
  if (harness->Running) return SessionResult_Error(SessionStatus::Busy, busyMessage);
  return SessionResult_Ok();
}

SessionResult CloneHarnessEvent(Arena* arena, const AgentHarnessEvent* source,
                                AgentHarnessEvent* out) {
  AgentHarnessEvent clone = *source;
  switch (source->Kind) {
    case AgentHarnessEventKind::DurableRecord: {
      SessionRecord* record = ArenaPushStruct(arena, SessionRecord);
      SessionResult copied = SessionRecord_Clone(arena, source->Record, record);
      if (!SessionResult_IsOk(copied)) return copied;
      clone.Record = record;
      break;
    }
    case AgentHarnessEventKind::TransientStream:
      clone.Stream.Delta = StrView_Dup(arena, source->Stream.Delta);
      break;
    case AgentHarnessEventKind::TransientAgentStart:
    case AgentHarnessEventKind::TransientAgentEnd:
    case AgentHarnessEventKind::TransientTurnStart:
    case AgentHarnessEventKind::TransientTurnEnd:
      clone.Turn.Error = StrView_Dup(arena, source->Turn.Error);
      break;
    case AgentHarnessEventKind::TransientToolStart:
    case AgentHarnessEventKind::TransientToolUpdate:
    case AgentHarnessEventKind::TransientToolEnd: {
      clone.Tool.CallId = StrView_Dup(arena, source->Tool.CallId);
      clone.Tool.Name = StrView_Dup(arena, source->Tool.Name);
      clone.Tool.ArgumentsJson = StrView_Dup(arena, source->Tool.ArgumentsJson);
      clone.Tool.Result.Content =
          Content_CloneArray(arena, source->Tool.Result.Content);
      clone.Tool.Result.Process.SessionId =
          StrView_Dup(arena, source->Tool.Result.Process.SessionId);
      break;
    }
    case AgentHarnessEventKind::TransientRetryStart:
    case AgentHarnessEventKind::TransientRetryEnd:
      clone.Retry.Error = StrView_Dup(arena, source->Retry.Error);
      break;
    case AgentHarnessEventKind::TransientPermissionReviewStart:
    case AgentHarnessEventKind::TransientPermissionReviewEnd:
      clone.PermissionReview.ToolName =
          StrView_Dup(arena, source->PermissionReview.ToolName);
      clone.PermissionReview.Model =
          StrView_Dup(arena, source->PermissionReview.Model);
      clone.PermissionReview.Rationale =
          StrView_Dup(arena, source->PermissionReview.Rationale);
      break;
    case AgentHarnessEventKind::TransientQueueUpdate:
    case AgentHarnessEventKind::TransientCancelRequested:
    case AgentHarnessEventKind::TransientEventsDropped:
      break;
  }
  *out = clone;
  return SessionResult_Ok(source->Cursor);
}

void MarkWatcherLagged(AgentHarnessWatch* watch) {
  watch->Lagged = true;
  watch->Count = 0;
  watch->Head = 0;
  watch->DroppedTransient = 0;
  ArenaReset(&watch->Mem);
  ArenaTrim(&watch->Mem, (usize)256 << 10);
  Cond_Broadcast(&watch->Changed);
}

constexpr u32 WATCH_COALESCE_LIMIT = (u32)64 << 10;

constexpr usize WATCH_ARENA_SOFT_LIMIT = (usize)32 << 20;

bool CoalesceStreamDelta(AgentHarnessWatch* watch, const AgentHarnessEvent* event) {
  if (watch->Count == 0) return false;
  if (event->Kind != AgentHarnessEventKind::TransientStream) return false;
  if (event->Stream.Kind != StreamEventKind::TextDelta) return false;
  AgentHarnessWatchSlot* slot =
      &watch->Slots[(watch->Head + watch->Count - 1) % watch->Capacity];
  AgentHarnessEvent* tail = &slot->Event;
  if (tail->Kind != AgentHarnessEventKind::TransientStream) return false;
  if (tail->Stream.Kind != StreamEventKind::TextDelta) return false;
  if (tail->Stream.ContentIndex != event->Stream.ContentIndex) return false;
  u64 merged = (u64)tail->Stream.Delta.Length + event->Stream.Delta.Length;
  if (merged > WATCH_COALESCE_LIMIT) return false;

  if (merged > slot->StreamCapacity) {
    u32 capacity = slot->StreamCapacity ? slot->StreamCapacity : 256;
    while (capacity < merged) capacity *= 2;
    if (capacity > WATCH_COALESCE_LIMIT) capacity = WATCH_COALESCE_LIMIT;
    char* grown = (char*)ArenaAlloc(&watch->Mem, capacity, 1);
    memcpy(grown, tail->Stream.Delta.Data, tail->Stream.Delta.Length);
    tail->Stream.Delta.Data = grown;
    slot->StreamCapacity = capacity;
  }
  memcpy((char*)tail->Stream.Delta.Data + tail->Stream.Delta.Length,
         event->Stream.Delta.Data, event->Stream.Delta.Length);
  tail->Stream.Delta.Length = (u32)merged;
  return true;
}

bool DropOldestTransient(AgentHarnessWatch* watch) {
  for (u32 i = 0; i < watch->Count; i++) {
    u32 index = (watch->Head + i) % watch->Capacity;
    if (watch->Slots[index].Event.Kind == AgentHarnessEventKind::DurableRecord)
      continue;
    for (u32 j = i; j > 0; j--) {
      u32 to = (watch->Head + j) % watch->Capacity;
      u32 from = (watch->Head + j - 1) % watch->Capacity;
      watch->Slots[to] = watch->Slots[from];
    }
    watch->Head = (watch->Head + 1) % watch->Capacity;
    watch->Count--;
    watch->DroppedTransient++;
    return true;
  }
  return false;
}

void EnqueueWatcherEvent(AgentHarnessWatch* watch, const AgentHarnessEvent* event) {
  ScopedLock lock(&watch->Lock);
  if (watch->Closed || watch->Lagged) return;
  if (CoalesceStreamDelta(watch, event)) {
    Cond_Signal(&watch->Changed);
    return;
  }
  if (watch->Mem.Used > WATCH_ARENA_SOFT_LIMIT) {
    MarkWatcherLagged(watch);
    return;
  }
  if (watch->Count == watch->Capacity && !DropOldestTransient(watch)) {
    MarkWatcherLagged(watch);
    return;
  }
  u32 index = (watch->Head + watch->Count) % watch->Capacity;
  AgentHarnessWatchSlot* slot = &watch->Slots[index];
  SessionResult copied = CloneHarnessEvent(&watch->Mem, event, &slot->Event);
  if (!SessionResult_IsOk(copied)) {
    MarkWatcherLagged(watch);
    return;
  }
  slot->StreamCapacity = 0;
  watch->Count++;
  if (event->Kind == AgentHarnessEventKind::DurableRecord) watch->Cursor = event->Cursor;
  Cond_Signal(&watch->Changed);
}

SessionResult CloneReduction(Arena* arena, const SessionReduction* source,
                             SessionReduction* out) {
  SessionReduction copy = *source;
  SessionRecord* records =
      ArenaPushArray(arena, SessionRecord, source->RecordCount);
  for (u32 i = 0; i < source->RecordCount; i++) {
    SessionResult cloned =
        SessionRecord_Clone(arena, &source->Records[i], &records[i]);
    if (!SessionResult_IsOk(cloned)) return cloned;
  }
  copy.Records = records;

  auto cloneIndex = [&](const DurableIdIndex& sourceIndex,
                        DurableIdIndex* destination) {
    *destination = DurableIdIndex{};
    destination->Mem = arena;
    destination->Capacity = sourceIndex.Capacity;
    destination->Count = sourceIndex.Count;
    destination->Slots = ArenaPushArray(
        arena, DurableIdIndexSlot, sourceIndex.Capacity);
    for (u32 i = 0; i < sourceIndex.Capacity; i++)
      destination->Slots[i] = sourceIndex.Slots[i];
  };
  cloneIndex(source->Index, &copy.Index);

  copy.Provider = StrView_Dup(arena, source->Provider);
  copy.Model = StrView_Dup(arena, source->Model);
  copy.ThinkingLevel = StrView_Dup(arena, source->ThinkingLevel);
  copy.ToolNames =
      Array_Make<StrView>(arena, source->ToolNames.Count
                                     ? source->ToolNames.Count
                                     : 1);
  for (u32 i = 0; i < source->ToolNames.Count; i++)
    Array_Push(&copy.ToolNames,
               StrView_Dup(arena, source->ToolNames.Data[i]));
  *out = copy;
  return SessionResult_Ok(copy.RecordCount);
}

SessionResult BuildTranscriptLocked(Arena* arena, AgentHarness* harness,
                                    u32 maxMessages,
                                    AgentTranscriptSnapshot* out) {
  Arena scratch = ArenaCreate();
  Array<Message> transcript = {};
  SessionResult context =
      SessionReducer_Context(&scratch, &harness->Reduction,
                             harness->Reduction.HeadId, &transcript);
  if (!SessionResult_IsOk(context)) {
    ArenaRelease(&scratch);
    return context;
  }
  u32 count = transcript.Count;
  if (maxMessages && count > maxMessages) count = maxMessages;
  u32 first = transcript.Count - count;
  AgentTranscriptSnapshot snapshot = {};
  snapshot.Transcript = Array_Make<Message>(arena, count);
  for (u32 i = first; i < transcript.Count; i++)
    Array_Push(&snapshot.Transcript, Message_Clone(arena, transcript.Data[i]));
  snapshot.HeadId = harness->Reduction.HeadId;
  Array<const SessionRecord*> records = {};
  if (SessionResult_IsOk(SessionReducer_Ancestry(
          &harness->Reduction, &scratch, harness->Reduction.HeadId, &records))) {
    u32 trailing = 0;
    u32 contextTokens = 0;
    for (u32 i = records.Count; i > 0; i--) {
      const SessionRecord* record = records.Data[i - 1];
      if (!record || record->Kind != SessionRecordKind::Message) continue;
      const Message* message = &record->MessageEntry.Value;
      if (message->Kind == Role::Assistant &&
          message->Stop != StopReason::Error &&
          message->Stop != StopReason::Aborted) {
        u32 reported = AgentContext_UsageTokens(&message->Use);
        if (reported > 0) {
          u64 sum = (u64)reported + (u64)trailing;
          contextTokens = sum > 0xffffffffu ? 0xffffffffu : (u32)sum;
          break;
        }
      }
      u64 sum = (u64)trailing + (u64)AgentContext_EstimateMessageTokens(message);
      trailing = sum > 0xffffffffu ? 0xffffffffu : (u32)sum;
    }
    snapshot.ContextTokens = contextTokens;
  }
  snapshot.Cursor =
      harness->Records.Count ? harness->Records.Data[harness->Records.Count - 1].Seq : 0;
  snapshot.Running = harness->Running;
  snapshot.Faulted = harness->Faulted;
  snapshot.HasEarlierMessages = first != 0;
  ArenaRelease(&scratch);
  *out = snapshot;
  return SessionResult_Ok(snapshot.Cursor);
}

void CloseRegisteredWatchers(AgentHarness* harness) {
  ScopedLock registry(&harness->WatcherLock);
  for (u32 i = 0; i < harness->WatcherCount; i++) {
    AgentHarnessWatch* watch = harness->Watchers[i];
    ScopedLock lock(&watch->Lock);
    watch->Owner = nullptr;
    watch->Registered = false;
    watch->Closed = true;
    Cond_Broadcast(&watch->Changed);
  }
  harness->WatcherCount = 0;
}

void PublishToWatchersLocked(AgentHarness* harness, AgentHarnessEvent* event) {
  if (event->Kind == AgentHarnessEventKind::DurableRecord)
    harness->PublishedCursor = event->Record->Seq;
  event->Cursor = harness->PublishedCursor;
  const AgentHarnessEventObserver& observer = harness->Config.Events;
  if (observer.OnEvent) observer.OnEvent(observer.User, event);
  for (u32 i = 0; i < harness->WatcherCount; i++) {
    AgentHarnessWatch* watch = harness->Watchers[i];
    if (event->Kind == AgentHarnessEventKind::DurableRecord &&
        event->Cursor <= watch->Cursor)
      continue;
    EnqueueWatcherEvent(watch, event);
  }
}

void PublishToWatchers(AgentHarness* harness, AgentHarnessEvent* event) {
  ScopedLock lock(&harness->WatcherLock);
  PublishToWatchersLocked(harness, event);
}

SessionResult QueueMessage(AgentHarness* harness, Array<Message>* queue, StrView text) {
  if (!harness || !harness->Initialized || !queue || text.Length == 0)
    return SessionResult_Invalid("queue arguments are invalid");
  {
    ScopedLock lock(&harness->StateLock);
    if (harness->Faulted)
      return SessionResult_Error(SessionStatus::Faulted, SVL("agent harness is faulted"));
    Message message = Message_User(&harness->Queued, StrView_Dup(&harness->Queued, text));
    Array_Push(queue, message);
  }
  AgentHarness_PublishQueueUpdate(harness);
  return SessionResult_Ok();
}

void ResetLastResultLocked(AgentHarness* harness) {
  ArenaReset(&harness->LastResult);
  ArenaTrim(&harness->LastResult, (usize)64 << 10);
}

void ResetQueuesIfEmptyLocked(AgentHarness* harness) {
  if (harness->Queues.Steering.Count || harness->Queues.FollowUp.Count ||
      harness->Queues.NextTurn.Count) {
    return;
  }
  ArenaReset(&harness->Queued);
  ArenaTrim(&harness->Queued, (usize)64 << 10);
  harness->Queues.Steering = Array_Make<Message>(&harness->Queued, 4);
  harness->Queues.FollowUp = Array_Make<Message>(&harness->Queued, 4);
  harness->Queues.NextTurn = Array_Make<Message>(&harness->Queued, 4);
}

void CompleteAgentTurnLocked(AgentHarness* harness, AgentTurnKind turn,
                             SessionResult* result,
                             const AgentRunMetrics* metrics) {
  AgentTurnOutcome outcome =
      SessionResult_IsOk(*result)
          ? AgentTurnOutcome::Succeeded
          : result->Status == SessionStatus::Cancelled
                ? AgentTurnOutcome::Aborted
                : AgentTurnOutcome::Failed;
  if (result->Message.Length)
    result->Message = StrView_Dup(&harness->LastResult, result->Message);
  AgentHarness_PublishAgentEnd(harness, turn, outcome, result->Message,
                               metrics);
  ArenaReset(&harness->Work);
  ArenaTrim(&harness->Work, WORK_ARENA_KEEP_BYTES);
  ArenaReset(&harness->Run.Mem);
  ArenaTrim(&harness->Run.Mem, WORK_ARENA_KEEP_BYTES);
  harness->AcceptingSteering = false;
  Atomic_StoreI32(&harness->Running, 0);
}

void ApplyAcceptedCancellationLocked(AgentHarness* harness,
                                     SessionResult* result) {
  if (Atomic_LoadI32(harness->Run.Abort()) && result->Status != SessionStatus::IoError &&
      result->Status != SessionStatus::Faulted) {
    *result = SessionResult_Error(SessionStatus::Cancelled,
                                  SVL("operation cancelled"));
  }
}

}

SessionResult AgentHarness_Append(AgentHarness* harness, SessionRecord* records,
                                  u32 count, bool rejectIfCancelled) {
  ScopedLock lock(&harness->StateLock);
  if (harness->Faulted)
    return SessionResult_Error(SessionStatus::Faulted, SVL("agent harness is faulted"));
  if (rejectIfCancelled && Atomic_LoadI32(harness->Run.Abort()))
    return SessionResult_Error(SessionStatus::Cancelled,
                               SVL("operation cancelled before commit"));
  SessionResult result = count == 1 ? SessionLog_Append(&harness->Log, &records[0])
                                    : SessionLog_AppendBatch(&harness->Log, records, count);
  if (result.Status == SessionStatus::IoError || result.Status == SessionStatus::Faulted) {
    harness->Faulted = true;
    return result;
  }
  if (!SessionResult_IsOk(result)) return result;

  for (u32 i = 0; i < count; i++) {
    SessionRecord persistent = {};
    SessionResult cloned = SessionRecord_Clone(&harness->State, &records[i], &persistent);
    if (!SessionResult_IsOk(cloned)) {
      harness->Faulted = true;
      return SessionResult_Error(SessionStatus::Faulted,
                                 SVL("harness state clone failed"));
    }
    Array_Push(&harness->Records, persistent);
    SessionReducer_Fold(&harness->Reduction, harness->Records.Data, harness->Records.Count);
    records[i] = persistent;
  }

  for (u32 i = 0; i < count; i++) {
    AgentHarnessEvent event = {};
    event.Kind = AgentHarnessEventKind::DurableRecord;
    event.Cursor = records[i].Seq;
    event.Record = &records[i];
    ScopedLock registry(&harness->WatcherLock);
    PublishToWatchersLocked(harness, &event);
  }
  return SessionResult_Ok(records[count - 1].Seq);
}

SessionReduction AgentHarness_ReduceSnapshot(AgentHarness* harness) {
  ScopedLock lock(&harness->StateLock);
  return harness->Reduction;
}

SessionResult AgentHarness_FlushQueue(AgentHarness* harness, Array<Message>* queue,
                                     DurableId* ioHead, u32* outFlushedCount,
                                     Array<Message>* outMessages) {
  Arena scratch = ArenaCreate();
  Array<Message> pending = {};
  {
    ScopedLock lock(&harness->StateLock);
    if (queue->Count == 0) {
      if (outFlushedCount) *outFlushedCount = 0;
      ArenaRelease(&scratch);
      return SessionResult_Ok();
    }
    pending = Array_Make<Message>(&scratch, queue->Count);
    for (u32 i = 0; i < queue->Count; i++) Array_Push(&pending, queue->Data[i]);
    queue->Count = 0;
  }
  Array<SessionRecord> records = Array_Make<SessionRecord>(&scratch, pending.Count);
  DurableId head = *ioHead;
  for (u32 i = 0; i < pending.Count; i++) {
    SessionRecord record = {};
    record.EntryId = DurableId_Generate();
    record.Kind = SessionRecordKind::Message;
    record.MessageEntry.ParentId = head;
    record.MessageEntry.Value = pending.Data[i];
    Array_Push(&records, record);
    head = record.EntryId;
  }
  SessionResult appended = AgentHarness_Append(harness, records.Data, records.Count);
  if (!SessionResult_IsOk(appended)) {
    {
      ScopedLock lock(&harness->StateLock);
      u32 added = queue->Count;
      for (u32 i = 0; i < pending.Count; i++) Array_Push(queue, Message{});
      if (added) memmove(queue->Data + pending.Count, queue->Data, sizeof(Message) * added);
      memcpy(queue->Data, pending.Data, sizeof(Message) * pending.Count);
    }
    ArenaRelease(&scratch);
    return appended;
  }
  {
    ScopedLock lock(&harness->StateLock);
    ResetQueuesIfEmptyLocked(harness);
  }
  if (outMessages) {
    for (u32 i = 0; i < records.Count; i++)
      Array_Push(outMessages, records.Data[i].MessageEntry.Value);
  }
  ArenaRelease(&scratch);
  *ioHead = head;
  if (outFlushedCount) *outFlushedCount = pending.Count;
  AgentHarness_PublishQueueUpdate(harness);
  return SessionResult_Ok();
}

void AgentHarness_PublishAgentStart(AgentHarness* harness, AgentTurnKind turn) {
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientAgentStart;
  event.Turn.Kind = turn;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishAgentEnd(AgentHarness* harness, AgentTurnKind turn,
                                  AgentTurnOutcome outcome, StrView error,
                                  const AgentRunMetrics* metrics) {
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientAgentEnd;
  event.Turn.Kind = turn;
  event.Turn.Outcome = outcome;
  event.Turn.Error = error;
  if (metrics) event.Turn.Metrics = *metrics;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishTurnStart(AgentHarness* harness, AgentTurnKind turn) {
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientTurnStart;
  event.Turn.Kind = turn;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishTurnEnd(AgentHarness* harness, AgentTurnKind turn,
                                AgentTurnOutcome outcome, StrView error) {
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientTurnEnd;
  event.Turn.Kind = turn;
  event.Turn.Outcome = outcome;
  event.Turn.Error = error;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishStream(AgentHarness* harness, const StreamEvent* streamEvent) {
  if (!streamEvent) return;
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientStream;
  event.Stream = *streamEvent;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishToolStart(AgentHarness* harness, StrView toolCallId,
                                   StrView toolName, StrView argumentsJson) {
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientToolStart;
  event.Tool.CallId = toolCallId;
  event.Tool.Name = toolName;
  event.Tool.ArgumentsJson = argumentsJson;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishToolUpdate(AgentHarness* harness, StrView toolCallId,
                                    StrView toolName, const ToolResult* partial) {
  if (!partial) return;
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientToolUpdate;
  event.Tool.CallId = toolCallId;
  event.Tool.Name = toolName;
  event.Tool.Result = *partial;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishToolEnd(AgentHarness* harness, StrView toolCallId,
                                StrView toolName, const ToolResult* result,
                                bool isError) {
  if (!result) return;
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientToolEnd;
  event.Tool.CallId = toolCallId;
  event.Tool.Name = toolName;
  event.Tool.Result = *result;
  event.Tool.IsError = isError;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishRetry(AgentHarness* harness, AgentHarnessEventKind kind,
                               RetryLayer layer, u32 attempt, u32 maxAttempts,
                               u32 delayMs, StrView error) {
  AgentHarnessEvent event = {};
  event.Kind = kind;
  event.Retry.Layer = layer;
  event.Retry.Attempt = attempt;
  event.Retry.MaxAttempts = maxAttempts;
  event.Retry.DelayMs = delayMs;
  event.Retry.Error = error;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishPermissionReviewStart(AgentHarness* harness,
                                               StrView toolName,
                                               StrView model) {
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientPermissionReviewStart;
  event.PermissionReview.ToolName = toolName;
  event.PermissionReview.Model = model;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishPermissionReviewEnd(
    AgentHarness* harness, StrView toolName, StrView model,
    AgentPermissionReviewOutcome outcome, StrView rationale) {
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientPermissionReviewEnd;
  event.PermissionReview.ToolName = toolName;
  event.PermissionReview.Model = model;
  event.PermissionReview.Outcome = outcome;
  event.PermissionReview.Rationale = rationale;
  PublishToWatchers(harness, &event);
}

void AgentHarness_PublishQueueUpdate(AgentHarness* harness) {
  AgentHarnessEvent event = {};
  event.Kind = AgentHarnessEventKind::TransientQueueUpdate;
  ScopedLock lock(&harness->StateLock);
  event.Queue.SteerCount = harness->Queues.Steering.Count;
  event.Queue.FollowUpCount = harness->Queues.FollowUp.Count;
  event.Queue.NextTurnCount = harness->Queues.NextTurn.Count;
  PublishToWatchers(harness, &event);
}

SessionResult AgentHarness_Init(AgentHarness* harness, SessionLog log,
                                const AgentHarnessConfig* config) {
  if (!harness || !config || !log.ReadAll || !log.Append || !log.Writable ||
      !Model_RequestProfileIsValid(&config->ModelInfo, config->Stream.Profile))
    return SessionResult_Invalid("harness initialization arguments are invalid");
  *harness = AgentHarness{};
  harness->Log = log;
  harness->Config = *config;
  harness->Config.Stream.Profile = Model_ResolveRequestProfile(
      &harness->Config.ModelInfo, harness->Config.Stream.Profile);
  harness->Runtime = ArenaCreate();
  harness->State = ArenaCreate();
  harness->Queued = ArenaCreate();
  harness->Work = ArenaCreate();
  harness->Run.Mem = ArenaCreate();
  harness->LastResult = ArenaCreate();
  Mutex_Init(&harness->StateLock);
  Mutex_Init(&harness->WatcherLock);
  harness->Initialized = true;
  harness->Queues.Steering = Array_Make<Message>(&harness->Queued, 4);
  harness->Queues.FollowUp = Array_Make<Message>(&harness->Queued, 4);
  harness->Queues.NextTurn = Array_Make<Message>(&harness->Queued, 4);
  AgentPermissionReviewer reviewer = {};
  reviewer.User = harness;
  reviewer.Review = AgentDriver_ReviewPermission;
  AgentPermissionEngine_Init(&harness->Permissions, config->PermissionMode,
                             config->WorkingDirectory,
                             &harness->Config.AskUser, reviewer);
  AgentPermissionEngine_SetWritableRoots(&harness->Permissions,
                                         config->WritableRoots,
                                         config->WritableRootCount);

  if (config->ToolCount) {
    harness->RuntimeTools = ArenaPushArray(&harness->Runtime, ToolRuntime, config->ToolCount);
    for (u32 i = 0; i < config->ToolCount; i++) {
      ToolRuntime* runtime = &harness->RuntimeTools[i];
      *runtime = ToolRuntime{};
      runtime->Definition = &config->Tools[i];
      StrBuf schemaError = StrBuf_Make(&harness->Runtime, 128);
      StrView schema = config->Tools[i].ParamsJsonSchema.Length
                           ? config->Tools[i].ParamsJsonSchema
                           : SVL("{\"type\":\"object\",\"properties\":{}}");
      if (!JsonSchema_Compile(&harness->Runtime, schema, &runtime->Schema, &schemaError)) {
        AgentHarness_Close(harness);
        return SessionResult_Invalid("tool parameter schema is invalid or unsupported");
      }
    }
  }

  Array<SessionRecord> loaded = {};
  SessionResult read = SessionLog_ReadAll(&harness->Log, &harness->State, &loaded);
  if (!SessionResult_IsOk(read)) {
    AgentHarness_Close(harness);
    return read;
  }
  harness->Records = loaded;

  SessionResult reduced = SessionReducer_Reduce(&harness->State, harness->Records.Data,
                                                harness->Records.Count, &harness->Reduction);
  if (!SessionResult_IsOk(reduced)) {
    AgentHarness_Close(harness);
    return reduced;
  }
  harness->PublishedCursor = loaded.Count ? loaded.Data[loaded.Count - 1].Seq : 0;
  return reduced;
}

SessionResult AgentHarness_Close(AgentHarness* harness) {
  if (!harness || !harness->Initialized)
    return SessionResult_Error(SessionStatus::InvalidState,
                               SVL("agent harness is not initialized"));
  {
    ScopedLock lock(&harness->StateLock);
    if (harness->Running)
      return SessionResult_Error(SessionStatus::Busy, SVL("agent harness is running"));
    CloseRegisteredWatchers(harness);
  }
  SessionLog_Close(&harness->Log);
  AgentPermissionEngine_Close(&harness->Permissions);
  Mutex_Destroy(&harness->StateLock);
  Mutex_Destroy(&harness->WatcherLock);
  ArenaRelease(&harness->Runtime);
  ArenaRelease(&harness->State);
  ArenaRelease(&harness->Queued);
  ArenaRelease(&harness->Work);
  ArenaRelease(&harness->Run.Mem);
  ArenaRelease(&harness->LastResult);
  *harness = AgentHarness{};
  return SessionResult_Ok();
}

SessionResult AgentHarness_Snapshot(Arena* arena, AgentHarness* harness,
                                    SessionReduction* out) {
  if (!arena || !harness || !harness->Initialized || !out)
    return SessionResult_Invalid("snapshot arguments are invalid");
  ScopedLock lock(&harness->StateLock);
  return CloneReduction(arena, &harness->Reduction, out);
}

SessionResult AgentHarness_SnapshotTranscript(Arena* arena, AgentHarness* harness,
                                              u32 maxMessages,
                                              AgentTranscriptSnapshot* out) {
  if (!arena || !harness || !harness->Initialized || !out)
    return SessionResult_Invalid("snapshot arguments are invalid");
  ScopedLock lock(&harness->StateLock);
  return BuildTranscriptLocked(arena, harness, maxMessages, out);
}

SessionResult AgentHarness_Summarize(Arena* arena, AgentHarness* harness,
                                     AgentHarnessSummary* out) {
  if (!arena || !harness || !harness->Initialized || !out)
    return SessionResult_Invalid("summary arguments are invalid");
  ScopedLock lock(&harness->StateLock);
  AgentHarnessSummary summary = {};
  if (harness->Records.Count) {
    summary.SessionId = harness->Records.Data[0].SessionId;
    summary.Cursor = harness->Records.Data[harness->Records.Count - 1].Seq;
  }
  summary.HeadId = harness->Reduction.HeadId;
  summary.Provider = StrView_Dup(arena, harness->Reduction.Provider);
  summary.Model = StrView_Dup(arena, harness->Reduction.Model);
  summary.RecordCount = harness->Records.Count;
  summary.Running = harness->Running;
  summary.Faulted = harness->Faulted;
  *out = summary;
  return SessionResult_Ok(summary.Cursor);
}

SessionResult AgentHarness_DescribeSession(Arena* arena, AgentHarness* harness,
                                           SessionInfo* out) {
  if (!arena || !harness || !harness->Initialized || !out)
    return SessionResult_Invalid("describe arguments are invalid");
  ScopedLock lock(&harness->StateLock);
  SessionMetadataBuildOptions options = {};
  options.Busy = harness->Running;
  options.NowMs = NowMillis();
  return SessionMetadata_Build(arena, harness->Records.Data,
                               harness->Records.Count, &options, out);
}

static SessionResult StartWatch(Arena* arena, AgentHarness* harness, u32 capacity,
                                 u32 maxMessages,
                                 AgentTranscriptSnapshot* outSnapshot,
                                 AgentHarnessWatch* outWatch) {
  if (!harness || !harness->Initialized || (outSnapshot && !arena) || !outWatch ||
      outWatch->Initialized)
    return SessionResult_Invalid("watch arguments are invalid");
  if (capacity == 0) capacity = 16;
  if (capacity > AGENT_HARNESS_MAX_WATCH_EVENTS)
    return SessionResult_Invalid("watch capacity exceeds the supported maximum");

  *outWatch = AgentHarnessWatch{};
  outWatch->Owner = harness;
  outWatch->Id = DurableId_Generate();
  outWatch->Capacity = capacity;
  outWatch->Mem = ArenaCreate((usize)256 << 20);
  Mutex_Init(&outWatch->Lock);
  Cond_Init(&outWatch->Changed);
  outWatch->Initialized = true;

  SessionResult result = {};
  {
    ScopedLock lock(&harness->StateLock);
    bool full = false;
    {
      ScopedLock registry(&harness->WatcherLock);
      full = harness->WatcherCount == AGENT_HARNESS_MAX_WATCHERS;
    }
    u64 cursor = harness->Records.Count
                     ? harness->Records.Data[harness->Records.Count - 1].Seq
                     : 0;
    if (full)
      result = SessionResult_Error(SessionStatus::Busy, SVL("watcher limit reached"));
    else
      result = outSnapshot
                   ? BuildTranscriptLocked(arena, harness, maxMessages, outSnapshot)
                   : SessionResult_Ok(cursor);
    if (SessionResult_IsOk(result)) {
      ScopedLock registry(&harness->WatcherLock);
      outWatch->Cursor = cursor;
      outWatch->Registered = true;
      harness->Watchers[harness->WatcherCount++] = outWatch;
    }
  }
  if (!SessionResult_IsOk(result)) {
    ArenaRelease(&outWatch->Mem);
    Cond_Destroy(&outWatch->Changed);
    Mutex_Destroy(&outWatch->Lock);
    *outWatch = AgentHarnessWatch{};
  }
  return result;
}

SessionResult AgentHarness_Watch(AgentHarness* harness, u32 capacity,
                                 AgentHarnessWatch* outWatch) {
  return StartWatch(nullptr, harness, capacity, 0, nullptr, outWatch);
}

SessionResult AgentHarness_WatchTranscript(Arena* arena, AgentHarness* harness,
                                           u32 capacity, u32 maxMessages,
                                           AgentTranscriptSnapshot* outSnapshot,
                                           AgentHarnessWatch* outWatch) {
  if (!arena || !outSnapshot)
    return SessionResult_Invalid("watch transcript arguments are invalid");
  return StartWatch(arena, harness, capacity, maxMessages, outSnapshot, outWatch);
}

SessionResult AgentHarness_WatchNext(Arena* arena, AgentHarnessWatch* watch,
                                     AgentHarnessEvent* out) {
  if (!arena || !watch || !watch->Initialized || !out)
    return SessionResult_Invalid("watch next arguments are invalid");
  Mutex_Lock(&watch->Lock);
  watch->Waiting++;
  while (watch->Count == 0 && watch->DroppedTransient == 0 && !watch->Lagged &&
         !watch->Closed)
    Cond_Wait(&watch->Changed, &watch->Lock);
  if (watch->Lagged) {
    watch->Waiting--;
    Mutex_Unlock(&watch->Lock);
    return SessionResult_Error(SessionStatus::WatcherLagged,
                               SVL("watcher fell behind; take a new snapshot"));
  }
  if (watch->DroppedTransient) {
    AgentHarnessEvent dropped = {};
    dropped.Kind = AgentHarnessEventKind::TransientEventsDropped;
    dropped.Cursor = watch->Cursor;
    dropped.Dropped.Count = watch->DroppedTransient;
    watch->DroppedTransient = 0;
    *out = dropped;
    watch->Waiting--;
    Mutex_Unlock(&watch->Lock);
    return SessionResult_Ok(dropped.Cursor);
  }
  if (watch->Count == 0) {
    watch->Waiting--;
    Mutex_Unlock(&watch->Lock);
    return SessionResult_Error(SessionStatus::InvalidState, SVL("watcher is closed"));
  }
  AgentHarnessWatchSlot* slot = &watch->Slots[watch->Head];
  SessionResult copied = CloneHarnessEvent(arena, &slot->Event, out);
  if (SessionResult_IsOk(copied)) {
    watch->Head = (watch->Head + 1) % watch->Capacity;
    watch->Count--;
    if (watch->Count == 0) {
      watch->Head = 0;
      ArenaReset(&watch->Mem);
      ArenaTrim(&watch->Mem, (usize)256 << 10);
    }
  }
  watch->Waiting--;
  Mutex_Unlock(&watch->Lock);
  return copied;
}

SessionResult AgentHarness_WatchRequestClose(AgentHarnessWatch* watch) {
  if (!watch || !watch->Initialized) return SessionResult_Invalid("watch close arguments are invalid");
  AgentHarness* owner = watch->Owner;
  if (owner) {
    ScopedLock ownerLock(&owner->WatcherLock);
    for (u32 i = 0; i < owner->WatcherCount; i++) {
      if (owner->Watchers[i] != watch) continue;
      for (u32 j = i + 1; j < owner->WatcherCount; j++) owner->Watchers[j - 1] = owner->Watchers[j];
      owner->WatcherCount--;
      break;
    }
    ScopedLock watchLock(&watch->Lock);
    watch->Owner = nullptr;
    watch->Registered = false;
    watch->Closed = true;
    Cond_Broadcast(&watch->Changed);
  } else {
    ScopedLock watchLock(&watch->Lock);
    watch->Closed = true;
    Cond_Broadcast(&watch->Changed);
  }
  return SessionResult_Ok();
}

SessionResult AgentHarness_WatchClose(AgentHarnessWatch* watch) {
  SessionResult closed = AgentHarness_WatchRequestClose(watch);
  if (!SessionResult_IsOk(closed)) return closed;
  {
    ScopedLock watchLock(&watch->Lock);
    if (watch->Waiting)
      return SessionResult_Error(SessionStatus::Busy,
                                 SVL("watcher still has a waiting consumer"));
  }
  ArenaRelease(&watch->Mem);
  Cond_Destroy(&watch->Changed);
  Mutex_Destroy(&watch->Lock);
  *watch = AgentHarnessWatch{};
  return SessionResult_Ok();
}

SessionResult AgentHarness_Run(AgentHarness* harness, StrView prompt,
                               volatile i32* interrupt) {
  if (!harness || !harness->Initialized || prompt.Length == 0)
    return SessionResult_Invalid("run arguments are invalid");
  {
    ScopedLock lock(&harness->StateLock);
    SessionResult idle = EnsureIdleLocked(harness, SVL("agent harness is already running"));
    if (!SessionResult_IsOk(idle)) return idle;
    harness->RunGeneration++;
    harness->AcceptingSteering = true;
    Atomic_StoreI32(&harness->Running, 1);
    ResetLastResultLocked(harness);
    harness->Run.Interrupt = interrupt;
    if (!interrupt) Atomic_StoreI32(&harness->Run.Cancelled, 0);
  }

  u64 startMs = MonotonicMillis();
  AgentRunMetrics metrics = {};
  AgentPermissionEngine_BeginRun(&harness->Permissions);
  SessionResult result = AgentDriver_Run(harness, prompt, &metrics);
  AgentPermissionEngine_EndRun(&harness->Permissions);
  u64 endMs = MonotonicMillis();
  metrics.DurationMs = endMs >= startMs ? endMs - startMs : 0;

  {
    ScopedLock lock(&harness->StateLock);
    ApplyAcceptedCancellationLocked(harness, &result);
    if (result.Status == SessionStatus::IoError || result.Status == SessionStatus::Faulted)
      harness->Faulted = true;
    CompleteAgentTurnLocked(harness, AgentTurnKind::Run, &result, &metrics);
    harness->Run.Interrupt = nullptr;
  }

  return result;
}

AgentPermissionMode AgentHarness_GetPermissionMode(AgentHarness* harness) {
  return harness ? AgentPermissionEngine_GetMode(&harness->Permissions)
                 : AgentPermissionMode::Auto;
}

AgentPermissionMode AgentHarness_SetPermissionMode(AgentHarness* harness,
                                                   AgentPermissionMode mode) {
  if (!harness) return mode;
  return AgentPermissionEngine_SetMode(&harness->Permissions, mode);
}

AgentPermissionMode AgentHarness_CyclePermissionMode(AgentHarness* harness) {
  if (!harness) return AgentPermissionMode::Auto;
  return AgentPermissionEngine_CycleMode(&harness->Permissions);
}

AgentPermissionMode AgentHarness_ResetPermissions(AgentHarness* harness) {
  if (!harness) return AgentPermissionMode::Ask;
  return AgentPermissionEngine_Reset(&harness->Permissions);
}

u32 AgentHarness_PermissionGrantCount(AgentHarness* harness) {
  return harness ? AgentPermissionEngine_GrantCount(&harness->Permissions) : 0;
}

void AgentHarness_SetWritableRoots(AgentHarness* harness, const StrView* roots,
                                   u32 count) {
  if (!harness) return;
  harness->Config.WritableRoots = roots;
  harness->Config.WritableRootCount = count;
  AgentPermissionEngine_SetWritableRoots(&harness->Permissions, roots, count);
}

u32 AgentContext_EstimateMessageTokens(const Message* message) {
  if (!message) return 0;
  constexpr u32 kMessageOverheadTokens = 4;
  constexpr u32 kImageEstimateBytes = 4800;
  u32 bytes = 0;
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content* content = &message->Content.Data[i];
    if (content->Kind == ContentKind::Image) {
      bytes = AddSaturated(bytes, kImageEstimateBytes);
      continue;
    }
    bytes = AddSaturated(bytes, content->Text.Length);
    bytes = AddSaturated(bytes, content->Signature.Length);
    bytes = AddSaturated(bytes, content->ToolName.Length);
    bytes = AddSaturated(bytes, content->ToolArgsJson.Length);
  }
  bytes = AddSaturated(bytes, message->ToolName.Length);
  bytes = AddSaturated(bytes, message->ErrorMessage.Length);
  return AddSaturated(bytes / 4, kMessageOverheadTokens);
}

u32 AgentContext_EstimateContextTokens(const Message* messages, u32 count) {
  if (!messages) return 0;
  u32 total = 0;
  for (u32 i = 0; i < count; i++)
    total = AddSaturated(total, AgentContext_EstimateMessageTokens(&messages[i]));
  return total;
}

SessionResult AgentHarness_Navigate(AgentHarness* harness, DurableId targetEntryId) {
  if (!harness || !harness->Initialized || !DurableId_IsSet(targetEntryId))
    return SessionResult_Invalid("navigation arguments are invalid");
  {
    ScopedLock lock(&harness->StateLock);
    SessionResult idle = EnsureIdleLocked(harness, SVL("agent harness is already running"));
    if (!SessionResult_IsOk(idle)) return idle;
    Atomic_StoreI32(&harness->Running, 1);
    ResetLastResultLocked(harness);
    Atomic_StoreI32(harness->Run.Abort(), 0);
  }

  DurableId target = targetEntryId;
  SessionResult result = SessionResult_Ok();
  if (harness->Config.Hooks.BeforeNavigation) {
    result = AgentHook_Failure(harness->Config.Hooks.BeforeNavigation(harness->Config.Hooks.User,
                                                                &harness->Work, &target),
                         "before-navigation hook failed");
  }

  if (SessionResult_IsOk(result)) {
    ScopedLock lock(&harness->StateLock);
    u32 recordIndex = 0;
    if (!DurableIdIndex_Find(&harness->Reduction.Index, target, &recordIndex) ||
        !SessionRecord_IsTreeNode(
            harness->Reduction.Records[recordIndex].Kind))
      result = SessionResult_Error(SessionStatus::NotFound,
                                   SVL("navigation target was not found"));
  }

  if (SessionResult_IsOk(result)) {
    SessionRecord leaf = {};
    leaf.EntryId = DurableId_Generate();
    leaf.Kind = SessionRecordKind::Leaf;
    leaf.LeafEntry.LeafId = target;
    result = AgentHarness_Append(harness, &leaf, 1, true);
  }

  {
    ScopedLock lock(&harness->StateLock);
    ApplyAcceptedCancellationLocked(harness, &result);
    if (result.Status == SessionStatus::IoError || result.Status == SessionStatus::Faulted)
      harness->Faulted = true;
    if (result.Message.Length)
      result.Message = StrView_Dup(&harness->LastResult, result.Message);
    ArenaReset(&harness->Work);
    ArenaTrim(&harness->Work, WORK_ARENA_KEEP_BYTES);
    ArenaReset(&harness->Run.Mem);
    ArenaTrim(&harness->Run.Mem, WORK_ARENA_KEEP_BYTES);
    Atomic_StoreI32(&harness->Running, 0);
  }
  return result;
}

SessionResult AgentHarness_LabelBranch(AgentHarness* harness, StrView label) {
  if (!harness || !harness->Initialized || label.Length == 0)
    return SessionResult_Invalid("branch label arguments are invalid");
  DurableId head;
  {
    ScopedLock lock(&harness->StateLock);
    SessionResult idle = EnsureIdleLocked(harness, SVL("agent harness is running"));
    if (!SessionResult_IsOk(idle)) return idle;
    Atomic_StoreI32(&harness->Running, 1);
    ResetLastResultLocked(harness);
    head = harness->Reduction.HeadId;
  }
  SessionRecord branchLabel = {};
  branchLabel.EntryId = DurableId_Generate();
  branchLabel.Kind = SessionRecordKind::BranchLabel;
  branchLabel.BranchLabelEntry.ParentId = head;
  branchLabel.BranchLabelEntry.Label = label;
  SessionResult result = AgentHarness_Append(harness, &branchLabel, 1);
  {
    ScopedLock lock(&harness->StateLock);
    if (result.Message.Length)
      result.Message = StrView_Dup(&harness->LastResult, result.Message);
    Atomic_StoreI32(&harness->Running, 0);
  }
  return result;
}

SessionResult AgentHarness_SetName(AgentHarness* harness, StrView name) {
  if (!harness || !harness->Initialized) return SessionResult_Invalid("session name arguments are invalid");
  {
    ScopedLock lock(&harness->StateLock);
    SessionResult idle = EnsureIdleLocked(harness, SVL("agent harness is running"));
    if (!SessionResult_IsOk(idle)) return idle;
    Atomic_StoreI32(&harness->Running, 1);
    ResetLastResultLocked(harness);
  }
  SessionRecord record = {};
  record.EntryId = DurableId_Generate();
  record.Kind = SessionRecordKind::SessionName;
  record.SessionNameEntry.Name = name;
  SessionResult result = AgentHarness_Append(harness, &record, 1);
  {
    ScopedLock lock(&harness->StateLock);
    if (result.Message.Length)
      result.Message = StrView_Dup(&harness->LastResult, result.Message);
    Atomic_StoreI32(&harness->Running, 0);
  }
  return result;
}

SessionResult AgentHarness_SetModel(AgentHarness* harness, Model model, Provider provider,
                                    ModelRequestProfile profile) {
  if (!harness || !harness->Initialized || model.Id.Length == 0 ||
      model.Provider.Length == 0 || !provider.Stream ||
      !Model_RequestProfileIsValid(&model, profile))
    return SessionResult_Invalid("model arguments are invalid");
  profile = Model_ResolveRequestProfile(&model, profile);
  DurableId head;
  {
    ScopedLock lock(&harness->StateLock);
    SessionResult idle = EnsureIdleLocked(harness, SVL("agent harness is running"));
    if (!SessionResult_IsOk(idle)) return idle;
    Atomic_StoreI32(&harness->Running, 1);
    ResetLastResultLocked(harness);
    head = harness->Reduction.HeadId;
  }
  SessionRecord setting = {};
  setting.EntryId = DurableId_Generate();
  setting.Kind = SessionRecordKind::Model;
  setting.ModelEntry.ParentId = head;
  setting.ModelEntry.Provider = model.Provider;
  setting.ModelEntry.Model = model.Id;
  SessionResult result = AgentHarness_Append(harness, &setting, 1);
  {
    ScopedLock lock(&harness->StateLock);
    if (SessionResult_IsOk(result)) {
      harness->Config.ModelInfo = model;
      harness->Config.ProviderImpl = provider;
      harness->Config.Stream.Auth = {};
      harness->Config.Stream.Profile = profile;
    }
    if (result.Message.Length)
      result.Message = StrView_Dup(&harness->LastResult, result.Message);
    Atomic_StoreI32(&harness->Running, 0);
  }
  return result;
}

SessionResult AgentHarness_Fork(Arena* arena, AgentHarness* harness,
                                SessionRepository* repository, DurableId sourceHeadId,
                                DurableId requestedSessionId, StrView label,
                                SessionLog* outLog, SessionInfo* outInfo) {
  if (!arena || !harness || !harness->Initialized || !repository || !repository->Fork ||
      !outLog || !outInfo)
    return SessionResult_Invalid("fork arguments are invalid");

  DurableId sessionId;
  DurableId headId;
  StrView projectKey;
  StrView workingDirectory;
  {
    ScopedLock lock(&harness->StateLock);
    if (Atomic_LoadI32(&harness->Running))
      return SessionResult_Error(SessionStatus::Busy, SVL("agent harness is running"));
    if (harness->Records.Count == 0)
      return SessionResult_Error(SessionStatus::InvalidState, SVL("agent harness has no session root"));
    Atomic_StoreI32(&harness->Running, 1);
    ResetLastResultLocked(harness);
    const SessionRecord* root = &harness->Records.Data[0];
    sessionId = root->SessionId;
    headId = DurableId_IsSet(sourceHeadId) ? sourceHeadId : harness->Reduction.HeadId;
    projectKey = root->SessionStarted.ProjectKey;
    workingDirectory = root->SessionStarted.WorkingDirectory;
  }

  SessionForkOptions options = {};
  options.SourceSessionId = sessionId;
  options.SourceHeadId = headId;
  options.RequestedTargetId = requestedSessionId;
  options.ProjectKey = projectKey;
  options.WorkingDirectory = workingDirectory;
  options.Label = label;
  SessionResult result = repository->Fork(repository->Ctx, arena, &options, outLog, outInfo);
  {
    ScopedLock lock(&harness->StateLock);
    if (result.Message.Length)
      result.Message = StrView_Dup(&harness->LastResult, result.Message);
    Atomic_StoreI32(&harness->Running, 0);
  }
  return result;
}

SessionResult AgentHarness_RequestCancel(AgentHarness* harness) {
  if (!harness || !harness->Initialized) return SessionResult_Invalid("cancel arguments are invalid");
  {
    ScopedLock lock(&harness->StateLock);
    if (harness->Faulted)
      return SessionResult_Error(SessionStatus::Faulted, SVL("agent harness is faulted"));
    if (!harness->Running)
      return SessionResult_Error(SessionStatus::InvalidState, SVL("no operation is running"));
    Atomic_StoreI32(harness->Run.Abort(), 1);
    AgentHarnessEvent event = {};
    event.Kind = AgentHarnessEventKind::TransientCancelRequested;
    PublishToWatchers(harness, &event);
  }
  return SessionResult_Ok();
}

SessionResult AgentHarness_QueueSteering(AgentHarness* harness, StrView text) {
  return QueueMessage(harness, &harness->Queues.Steering, text);
}

SessionResult AgentHarness_QueueSteeringIfRunning(AgentHarness* harness,
                                                  StrView text,
                                                  u64 startGeneration) {
  if (!harness || !harness->Initialized || text.Length == 0)
    return SessionResult_Invalid("queue arguments are invalid");
  {
    ScopedLock lock(&harness->StateLock);
    if (harness->Faulted)
      return SessionResult_Error(SessionStatus::Faulted,
                                 SVL("agent harness is faulted"));
    bool preStart = harness->RunGeneration == startGeneration && !harness->Running;
    bool runningAndOpen = harness->RunGeneration > startGeneration &&
                          harness->Running && harness->AcceptingSteering;
    if (!preStart && !runningAndOpen)
      return SessionResult_Error(SessionStatus::InvalidState,
                                 SVL("agent harness is not accepting steering"));
    Message message = Message_User(
        &harness->Queued, StrView_Dup(&harness->Queued, text));
    Array_Push(&harness->Queues.Steering, message);
  }
  AgentHarness_PublishQueueUpdate(harness);
  return SessionResult_Ok();
}

u64 AgentHarness_RunGeneration(AgentHarness* harness) {
  if (!harness || !harness->Initialized) return 0;
  ScopedLock lock(&harness->StateLock);
  return harness->RunGeneration;
}

SessionResult AgentHarness_QueueFollowUp(AgentHarness* harness, StrView text) {
  return QueueMessage(harness, &harness->Queues.FollowUp, text);
}

SessionResult AgentHarness_QueueNextTurn(AgentHarness* harness, StrView text) {
  return QueueMessage(harness, &harness->Queues.NextTurn, text);
}
