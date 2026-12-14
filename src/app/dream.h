#pragma once

#include "agent/harness.h"
#include "app/wiki.h"
#include "session/repository.h"

constexpr u32 DREAM_SNAPSHOTS_KEPT = 3;
constexpr u64 DREAM_RECHECK_MS = 7ull * 24 * 60 * 60 * 1000;
constexpr u64 DREAM_FORGET_MS = 90ull * 24 * 60 * 60 * 1000;

StrView Dream_ExpandPrompt(Arena* arena, StrView prompt, const WikiLocation* location);

struct DreamSessionState {
  StrView SessionId;
  StrView ProjectKey;
  StrView WorkingDirectory;
  StrView TranscriptPath;
  u64 Seq;
  u64 SeenMs;
};

struct DreamState {
  u64 JournalOffset;
  Array<DreamSessionState> Sessions;
};

bool DreamState_Load(Arena* arena, StrView path, DreamState* out);
bool DreamState_Save(Arena* arena, StrView path, const DreamState* state);

struct DreamRun {
  volatile i32* Interrupt;
  WikiLocation Location;
  SessionRepository* Sources;
  SessionRepository* Sessions;
  Provider ProviderImpl;
  Model ModelInfo;
  ModelRequestProfile Profile;
  void* AuthUser;
  AgentResolveAuthFn ResolveAuth;
  AgentPermissionReviewer Reviewer;
  StrView ReviewerModel;
  AgentRetryPolicy Retry;
  AgentTurnLimitPolicy TurnLimit;
  StrView SystemPrompt;
  AgentHarnessEventObserver Events;
  u64 NowMs;
};

enum class DreamOutcome : u8 { Dreamed, NothingToDo, Busy, Failed };

struct DreamResult {
  DreamOutcome Outcome;
  u32 Digests;
  u32 PagesChanged;
  DurableId SessionId;
  StrView Message;
};

void Dream_Execute(Arena* arena, const DreamRun* run, DreamResult* out);

enum class DreamPhase : u8 { Preparing, Dreaming, Finished };

struct DreamProgress {
  u64 StartedMs;
  DreamPhase Phase;
  StrView SessionId;
  StrView ProjectKey;
  DreamOutcome Outcome;
  u32 Digests;
  u32 PagesChanged;
  StrView Message;
};

bool DreamProgress_Load(Arena* arena, StrView path, DreamProgress* out);
bool DreamProgress_Save(Arena* arena, StrView path, const DreamProgress* progress);

enum class DreamWatchState : u8 {
  Starting,
  Preparing,
  Dreaming,
  Finished,
  Stopped,
  NotStarted,
};

constexpr u64 DREAM_WATCH_START_TIMEOUT_MS = 20000;

DreamWatchState Dream_WatchState(bool running, const DreamProgress* progress,
                                 u64 sinceMs, u64 nowMs);

bool Dream_ReadProgress(Arena* arena, const WikiLocation* location, bool* running,
                        DreamProgress* out);

SessionResult Dream_ReadMessages(Arena* arena, SessionRepository* sessions,
                                 const DreamProgress* progress, Array<Message>* out);

struct DreamCommandLine {
  volatile i32* Interrupt;
  StrView WorkingDirectory;
  StrView Store;
  StrView DataRoot;
  StrView AgentDirectory;
  StrView SettingsPath;
  StrView AuthPath;
  StrView TrustPath;
  const char* ModelOverride;
};

int Dream_RunCommandLine(Arena* arena, const DreamCommandLine* options);

bool Dream_SpawnBackground(Arena* arena, StrView workingDirectory);

enum class DreamRestoreResult : u8 { Restored, NoSnapshot, Busy, Failed };

DreamRestoreResult Dream_RestoreLatestSnapshot(Arena* arena,
                                               const WikiLocation* location,
                                               u32* restored, StrView* snapshot);

struct DreamStatus {
  bool Running;
  bool HasLastDream;
  WikiJournalEntry LastDream;
  u32 PendingSessions;
  u32 Snapshots;
};

void Dream_ReadStatus(Arena* arena, const WikiLocation* location, DreamStatus* out);
