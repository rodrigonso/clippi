#pragma once

#include "app/extensions.h"
#include "crypto/sha256.h"

struct AgentHarnessConfig;

struct FreehandSigEntry {
  StrView Id;
  StrView Provider;
  StrView Model;
  WireApi Wire;
  StrView Fingerprint;
  Array<Content> OriginalContent;
};

struct FreehandContextExtension {
  Arena SessionMem;
  Arena OverrideMem;
  Arena SentMem;

  // Borrowed from the harness and application so model changes and /reload stay in sync.
  const Model* HandoffModel;
  const bool* HandoffEnabled;
  StrView ContextPath;
  StrView WorkingDirectory;
  bool OwnedTempPath;
  Array<StrView> TempOutputs;

  bool HasLastWrittenHash;
  byte LastWrittenHash[SHA256_DIGEST_SIZE];

  bool HasOverride;
  bool RunHasActiveContext;
  u32 OverrideDurableCount;
  Array<Message> ActiveOverride;

  Array<Message> LastSentMessages;

  Array<FreehandSigEntry> Signatures;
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

void FreehandContext_Init(FreehandContextExtension* state,
                          const AgentHarnessConfig* config = nullptr,
                          const bool* handoffEnabled = nullptr);

AppExtension FreehandContext_Make(FreehandContextExtension* state);

StrView FreehandContext_FormatMeter(Arena* arena,
                                    const FreehandContextExtension* state,
                                    u64 nowMs);
