#pragma once

#include "app/extensions.h"

enum class AtifStepSource : u8 { System, User, Agent };

struct AtifToolCall {
  StrView RawId;
  StrView Id;
  StrView Name;
  StrView ArgumentsJson;
  bool HasResult;
};

struct AtifObservationResult {
  StrView SourceCallId;
  StrView Content;
};

struct AtifStep {
  AtifStepSource Source;
  u64 TimestampMs;
  StrView ModelName;
  ModelEffort Effort;
  StrView Message;
  StrView ReasoningContent;
  Array<AtifToolCall> ToolCalls;
  Array<AtifObservationResult> Results;
  bool HasMetrics;
  u64 PromptTokens;
  u64 CompletionTokens;
  u64 CachedTokens;
  u64 ReasoningTokens;
  u64 CacheCreationTokens;
  StopReason Stop;
  bool HasStop;
  StrView ErrorMessage;
};

struct AtifExtension {
  Arena ConfigMem;
  Arena StepMem;
  StrView OutputPath;
  StrView AgentName;
  StrView AgentVersion;
  StrView SessionId;
  StrView ModelName;
  StrView ActiveModel;
  ModelEffort ActiveEffort;
  Array<AtifStep> Steps;
  bool HasPendingAttempt;
  u32 PendingStepIndex;
  bool WriteFailed;
};

void AtifExtension_Init(AtifExtension* state, StrView outputPath,
                        StrView agentVersion, StrView initialModel);

AppExtension AtifExtension_Make(AtifExtension* state);

bool AtifExtension_WriteJson(Arena* arena, const AtifExtension* state, StrBuf* out);
