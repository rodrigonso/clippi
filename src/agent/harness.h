#pragma once

#include "agent/ask.h"
#include "agent/harness_event.h"
#include "agent/hooks.h"
#include "agent/permissions.h"
#include "agent/primitives.h"
#include "session/reducer.h"
#include "session/repository.h"

struct AgentHarnessConfig {
  StrView SystemPrompt;
  Model ModelInfo;
  const Tool* Tools;
  u32 ToolCount;
  Provider ProviderImpl;
  StreamOptions Stream;
  ToolExecution ToolExec;
  u32 MaxParallelTools;
  AgentRetryPolicy Retry;
  AgentTurnLimitPolicy TurnLimit;
  AgentHarnessHooks Hooks;
  AgentHarnessEventObserver Events;
  AgentAskUser AskUser;
  AgentPermissionMode PermissionMode = AgentPermissionMode::Yolo;
  StrView PermissionReviewerModel;
  AgentPermissionReviewer PermissionReviewer;
  StrView WorkingDirectory;
  const StrView* WritableRoots;
  u32 WritableRootCount;
  void* AuthUser;
  AgentResolveAuthFn ResolveAuth;
};

struct AgentHarnessQueues {
  Array<Message> Steering;
  Array<Message> FollowUp;
  Array<Message> NextTurn;
};

struct AgentRunResources {
  Arena Mem;
  volatile i32 Cancelled;
  volatile i32* Interrupt;

  volatile i32* Abort() { return Interrupt ? Interrupt : &Cancelled; }
};

struct AgentHarness {
  SessionLog Log;
  AgentHarnessConfig Config;
  Arena Runtime;
  Arena State;
  Arena Queued;
  Arena Work;
  AgentRunResources Run;
  Arena LastResult;
  ToolRuntime* RuntimeTools;
  Mutex StateLock;
  Mutex WatcherLock;

  Array<SessionRecord> Records;
  SessionReduction Reduction;
  AgentHarnessQueues Queues;
  AgentPermissionEngine Permissions;

  volatile i32 Running;
  bool AcceptingSteering;
  u64 RunGeneration;
  bool Faulted;

  AgentHarnessWatch* Watchers[AGENT_HARNESS_MAX_WATCHERS];
  u32 WatcherCount;
  u64 PublishedCursor;
  bool Initialized;
};

SessionResult AgentHarness_Init(AgentHarness* harness, SessionLog log,
                                const AgentHarnessConfig* config);
SessionResult AgentHarness_Close(AgentHarness* harness);

SessionResult AgentHarness_Snapshot(Arena* arena, AgentHarness* harness,
                                    SessionReduction* out);

struct AgentHarnessSummary {
  DurableId SessionId;
  DurableId HeadId;
  StrView Provider;
  StrView Model;
  u32 RecordCount;
  u64 Cursor;
  bool Running;
  bool Faulted;
};
SessionResult AgentHarness_Summarize(Arena* arena, AgentHarness* harness,
                                     AgentHarnessSummary* out);
SessionResult AgentHarness_DescribeSession(Arena* arena, AgentHarness* harness,
                                           SessionInfo* out);
SessionResult AgentHarness_SnapshotTranscript(Arena* arena, AgentHarness* harness,
                                              u32 maxMessages,
                                              AgentTranscriptSnapshot* out);
SessionResult AgentHarness_Watch(AgentHarness* harness, u32 capacity,
                                 AgentHarnessWatch* outWatch);
SessionResult AgentHarness_WatchTranscript(Arena* arena, AgentHarness* harness,
                                           u32 capacity, u32 maxMessages,
                                           AgentTranscriptSnapshot* outSnapshot,
                                           AgentHarnessWatch* outWatch);
SessionResult AgentHarness_WatchNext(Arena* arena, AgentHarnessWatch* watch,
                                     AgentHarnessEvent* out);
SessionResult AgentHarness_WatchRequestClose(AgentHarnessWatch* watch);
SessionResult AgentHarness_WatchClose(AgentHarnessWatch* watch);
SessionResult AgentHarness_Run(AgentHarness* harness, StrView prompt,
                               volatile i32* interrupt = nullptr);
SessionResult AgentHarness_Navigate(AgentHarness* harness, DurableId targetEntryId);
SessionResult AgentHarness_LabelBranch(AgentHarness* harness, StrView label);
SessionResult AgentHarness_SetName(AgentHarness* harness, StrView name);
SessionResult AgentHarness_SetModel(AgentHarness* harness, Model model,
                                    Provider provider,
                                    ModelRequestProfile profile);
SessionResult AgentHarness_Fork(Arena* arena, AgentHarness* harness,
                                SessionRepository* repository,
                                DurableId sourceHeadId,
                                DurableId requestedSessionId, StrView label,
                                SessionLog* outLog, SessionInfo* outInfo);
SessionResult AgentHarness_RequestCancel(AgentHarness* harness);

AgentPermissionMode AgentHarness_GetPermissionMode(AgentHarness* harness);
AgentPermissionMode AgentHarness_SetPermissionMode(AgentHarness* harness,
                                                   AgentPermissionMode mode);
AgentPermissionMode AgentHarness_CyclePermissionMode(AgentHarness* harness);
AgentPermissionMode AgentHarness_ResetPermissions(AgentHarness* harness);
u32 AgentHarness_PermissionGrantCount(AgentHarness* harness);
void AgentHarness_SetWritableRoots(AgentHarness* harness, const StrView* roots,
                                   u32 count);

SessionResult AgentHarness_QueueSteering(AgentHarness* harness, StrView text);
SessionResult AgentHarness_QueueSteeringIfRunning(AgentHarness* harness,
                                                  StrView text,
                                                  u64 startGeneration);
u64 AgentHarness_RunGeneration(AgentHarness* harness);
SessionResult AgentHarness_QueueFollowUp(AgentHarness* harness, StrView text);
SessionResult AgentHarness_QueueNextTurn(AgentHarness* harness, StrView text);

inline u32 AgentContext_UsageTokens(const Usage* use) {
  if (!use) return 0;
  return AddSaturated(AddSaturated(use->Input, use->CacheRead), use->Output);
}

u32 AgentContext_EstimateMessageTokens(const Message* message);
u32 AgentContext_EstimateContextTokens(const Message* messages, u32 count);
