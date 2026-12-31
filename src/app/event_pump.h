#pragma once

#include "app/extensions.h"
#include "agent/harness.h"

inline constexpr const char* CONTEXT_TRIMMED_NOTICE =
    "Older context was trimmed to fit the model's context window.";

struct HarnessEventSink {
  void* User;
  void (*OnEvent)(void* user, const AgentHarnessEvent* ev);
  void (*OnSnapshot)(void* user, const AgentTranscriptSnapshot* snapshot) = nullptr;
  void (*OnMissedEnd)(void* user) = nullptr;
};

inline void HarnessEventSink_Emit(const HarnessEventSink& sink,
                                  const AgentHarnessEvent* ev) {
  if (sink.OnEvent) sink.OnEvent(sink.User, ev);
}

struct HarnessEventPump {
  AgentHarnessWatch Watch;
  AgentHarness* Harness;
  HarnessEventSink Sink;
  AppExtensions* Extensions;
  Arena CompletionMem;
  Array<StrView> LiveToolEnds;
  Thread Worker;
  Mutex WatchGuard;
  CondVar TurnEndCv;
  u64 CompletedTurns;
  bool StopRequested;
  bool Exited;
};

SessionResult StartHarnessEventPump(AgentHarness* harness,
                                    HarnessEventSink sink,
                                    HarnessEventPump* pump,
                                    AppExtensions* extensions = nullptr,
                                    bool deferSnapshot = false);
void StopHarnessEventPump(HarnessEventPump* pump);
u64 HarnessEventPump_CompletedTurns(HarnessEventPump* pump);
void HarnessEventPump_WaitTurnEnd(HarnessEventPump* pump, u64 targetTurn);

struct HarnessJsonWriter {
  void* User;
  bool (*Write)(void* user, StrView line);
};

struct HarnessJsonOutput {
  AgentHarness* Harness;
  AppExtensions* Extensions;
  Arena Scratch;
  HarnessJsonWriter Writer;
  SessionResult Failure;
  bool Started;
};

SessionResult StartHarnessJsonOutput(AgentHarness* harness,
                                     HarnessJsonOutput* output,
                                     HarnessJsonWriter writer = {},
                                     AppExtensions* extensions = nullptr);
SessionResult FinishHarnessJsonOutput(HarnessJsonOutput* output,
                                      SessionResult result);

void ReplSink(void* user, const AgentHarnessEvent* ev);

void ReportHarnessResult(SessionResult result);
