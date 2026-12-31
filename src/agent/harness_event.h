#pragma once

#include "agent/hooks.h"
#include "agent/tool.h"
#include "base/thread.h"
#include "session/reducer.h"

struct AgentHarness;

constexpr u32 AGENT_HARNESS_MAX_WATCHERS = 8;
constexpr u32 AGENT_HARNESS_MAX_WATCH_EVENTS = 256;

enum class RetryLayer : u8 { ProviderRequest, AssistantTurn, ContextOverflow };

enum class AgentPermissionReviewOutcome : u8 {
  Allow,
  Ask,
  Unavailable,
};

enum class AgentHarnessEventKind : u8 {
  DurableRecord,
  TransientAgentStart,
  TransientAgentEnd,
  TransientTurnStart,
  TransientTurnEnd,
  TransientStream,
  TransientToolStart,
  TransientToolUpdate,
  TransientToolEnd,
  TransientRetryStart,
  TransientRetryEnd,
  TransientPermissionReviewStart,
  TransientPermissionReviewEnd,
  TransientQueueUpdate,
  TransientCancelRequested,
  TransientEventsDropped,
};

struct AgentRunMetrics {
  u32 Turns;
  u64 DurationMs;
  u64 InputTokens;
  u64 OutputTokens;
  u64 CacheReadTokens;
  u64 ReasoningTokens;
  u64 TotalTokens;
};

struct AgentHarnessTurnEvent {
  AgentTurnKind Kind;
  AgentTurnOutcome Outcome;
  StrView Error;
  AgentRunMetrics Metrics;
};

struct AgentHarnessToolEvent {
  StrView CallId;
  StrView Name;
  StrView ArgumentsJson;
  ToolResult Result;
  bool IsError;
};

struct AgentHarnessRetryEvent {
  RetryLayer Layer;
  u32 Attempt;
  u32 MaxAttempts;
  u32 DelayMs;
  StrView Error;
};

struct AgentHarnessQueueEvent {
  u32 SteerCount;
  u32 FollowUpCount;
  u32 NextTurnCount;
};

struct AgentHarnessPermissionReviewEvent {
  StrView ToolName;
  StrView Model;
  AgentPermissionReviewOutcome Outcome;
  StrView Rationale;
};

struct AgentHarnessDroppedEvent {
  u32 Count;
};

struct AgentHarnessEvent {
  AgentHarnessEventKind Kind;
  u64 Cursor;
  union {
    const SessionRecord* Record;
    StreamEvent Stream;
    AgentHarnessTurnEvent Turn;
    AgentHarnessToolEvent Tool;
    AgentHarnessRetryEvent Retry;
    AgentHarnessPermissionReviewEvent PermissionReview;
    AgentHarnessQueueEvent Queue;
    AgentHarnessDroppedEvent Dropped;
  };
};

struct AgentHarnessEventObserver {
  void* User;
  void (*OnEvent)(void* user, const AgentHarnessEvent* event);
};

struct AgentTranscriptSnapshot {
  Array<Message> Transcript;
  DurableId HeadId;
  u64 Cursor;
  u32 ContextTokens;
  bool Running;
  bool Faulted;
  bool HasEarlierMessages;
};

struct AgentHarnessWatchSlot {
  AgentHarnessEvent Event;
  u32 StreamCapacity;
};

struct AgentHarnessWatch {
  AgentHarness* Owner;
  DurableId Id;
  Mutex Lock;
  CondVar Changed;
  Arena Mem;
  AgentHarnessWatchSlot Slots[AGENT_HARNESS_MAX_WATCH_EVENTS];
  u32 Capacity;
  u32 Head;
  u32 Count;
  u64 Cursor;
  u32 DroppedTransient;
  bool Initialized;
  bool Registered;
  bool Lagged;
  bool Closed;
  u32 Waiting;
};
