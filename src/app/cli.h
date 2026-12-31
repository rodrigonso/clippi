#pragma once

#include <stdio.h>

#include "agent/permissions.h"
#include "app/project_trust.h"
#include "base/arena.h"
#include "base/array.h"
#include "base/str.h"
#include "llm/types.h"

enum class CliParseStatus : u8 {
  Ok,
  Help,
  Version,
  Upgrade,
  ModelsSync,
  Error,
};

struct CliOptions {
  const char* UpgradeVersion;
  const char* ProviderOverride;
  const char* ModelOverride;
  bool HasEffortOverride;
  ModelEffort EffortOverride;
  bool HasPermissionModeOverride;
  AgentPermissionMode PermissionModeOverride;
  const char* OnePrompt;
  bool JsonMode;
  const char* LogoutProvider;
  const char* ResumeSession;
  bool HasExplicitSystemPrompt;
  StrView ExplicitSystemPrompt;
  Array<StrView> ExplicitAppendPrompts;
  ProjectTrustOverride TrustOverride;
  bool NoSession;
  bool NoContextFiles;
  bool NoSkills;
  Array<StrView> ExplicitSkills;
  bool NoPromptTemplates;
  Array<StrView> ExplicitPromptTemplates;
  Array<StrView> ToolAllow;
  Array<StrView> ToolExclude;
  bool NoTools;
  bool ContinueSession;
  bool HasMaxTurnsOverride;
  u32 MaxTurnsOverride;
  bool NoMemory;
  bool Dream;
  const char* TrajectoryPath;
};

CliParseStatus Cli_ParseArgs(Arena* arena, int argc, char** argv,
                             CliOptions* out, StrBuf* error);

bool ParseEffortOverride(StrView value, ModelEffort* out);

bool ApplyEffortOverride(Model* model, ModelRequestProfile* preference,
                         ModelRequestProfile* profile, ModelEffort effort,
                         StrBuf* error);

bool ResolvePromptInput(Arena* arena, StrView raw, FILE* stdinStream,
                        StrView* out, StrBuf* error);
