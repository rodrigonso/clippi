#pragma once

#include "app/frontend.h"

enum class TrustChoice : u8 {
  TrustCurrent,
  TrustParent,
  TrustSession,
  UntrustCurrent,
  UntrustSession,
};

constexpr u32 TRUST_CHOICE_CAPACITY = 5;

struct TrustDecision {
  bool Trusted;
  bool Persist;
  StrView DecisionPath;
  StrView RemovePath;
};

struct SessionOptionList {
  SessionInfo** Sessions;
  StrView* Options;
  u32 Count;
};

u32 BuildTrustChoices(Arena* arena, StrView parent, bool includeSessionOnly,
                      StrView* outOptions, TrustChoice* outChoices);
TrustDecision ResolveTrustChoice(TrustChoice choice, StrView cwd, StrView parent);

SessionResult ResolveWorkspaceTrust(Frontend* rt, Arena* scratch, StrView workingDirectory,
                                    bool* trusted, bool* hasResources);

SessionResult Frontend_SwitchToLog(Frontend* rt, SessionLog target,
                                   const SessionInfo* targetInfo, const AppCommandUx* ux);

StrView FormatLocalTime(Arena* arena, u64 timestampMs);
StrView SessionTitle(const SessionInfo* info);
StrView SessionStatusText(const SessionInfo* info);
Array<StrView> SessionDetailLines(Arena* arena, const SessionInfo* info, StrView storage,
                                  StrView status);
StrView FormatSessionOption(Arena* arena, const SessionInfo* info, DurableId currentSessionId,
                            bool allProjects, bool includeFullId, u64 nowMs, StrView home);
SessionOptionList BuildSessionOptions(Arena* arena, Array<SessionInfo>* items,
                                      DurableId currentSessionId, bool allProjects,
                                      bool includeFullId, bool availableOnly, u64 nowMs,
                                      StrView home);
SessionResult CurrentSessionId(Arena* arena, Frontend* rt, DurableId* out);
