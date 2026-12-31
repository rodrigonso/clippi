#pragma once

#include "app/extensions.h"
#include "crypto/sha256.h"

struct AgentHarnessConfig;

struct ContextSigEntry {
  StrView Id;
  StrView Provider;
  StrView Model;
  WireApi Wire;
  StrView Fingerprint;
  Array<Content> OriginalContent;
};

struct WorkingContextExtension {
  Arena SessionMem;
  Arena OverrideMem;
  Arena SentMem;

  // Borrowed from the harness and application so model changes and /reload stay in sync.
  const Model* HandoffModel;
  const bool* HandoffEnabled;
  StrView ContextPath;
  StrView WorkingDirectory;
  StrView TranscriptPath;
  bool OwnedTempPath;
  Array<StrView> TempOutputs;

  bool HasLastWrittenHash;
  byte LastWrittenHash[SHA256_DIGEST_SIZE];

  bool HasOverride;
  bool RunHasActiveContext;
  u32 OverrideDurableCount;
  Array<Message> ActiveOverride;
  bool Trimmed;
  bool RestorePending;

  Array<Message> LastSentMessages;

  Array<ContextSigEntry> Signatures;
  u32 NextSigId;

  u32 TurnIndex;
  u32 ContextTokens;
  u32 ContextWindow;
  u32 LastTurnInput;
  u32 LastTurnCacheRead;
  u64 TotalInput;
  u64 TotalCacheRead;
  u64 TotalOutput;
  u64 StartedMs;

  u32 TurnToolCallCount;
  u32 TurnToolsCompleted;
  bool VisionUnsupported;
};

void WorkingContext_Init(WorkingContextExtension* state,
                         const AgentHarnessConfig* config = nullptr,
                         const bool* handoffEnabled = nullptr);

AppExtension WorkingContext_Make(WorkingContextExtension* state);

StrView WorkingContext_FormatMeter(Arena* arena,
                                   const WorkingContextExtension* state,
                                   u64 nowMs);
