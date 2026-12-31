#pragma once

#include "app/application.h"
#include "app/extensions.h"
#include "app/prompt_context.h"
#include "app/workspace.h"
#include "agent/harness.h"
#include "tools/tools.h"

struct WorkingContextExtension;
struct MemoryExtension;

struct AppSession {
  Arena Mem;
  Workspace* Project;
  AgentHarness* Harness;
  PromptContext* Prompt;
  PromptContextOptions PromptOptions;
  const ProviderEntry* ProviderInfo;
  ModelRequestProfile PreferredProfile;
  AppExtensions Extensions;
  WorkingContextExtension* WorkingContext;
  MemoryExtension* Memory;
  ShellToolContext Shell;
  StrView WritableRoots[2];
  PersistentShellManager* PersistentShell;
  bool SandboxWarned;
};

struct AppSessionOptions {
  const ProviderEntry* ProviderInfo;
  Model ModelInfo;
  ModelRequestProfile Preference;
  ModelRequestProfile Profile;
  AgentPermissionMode PermissionMode;
  AgentRetryPolicy Retry;
  AgentTurnLimitPolicy TurnLimit;
  PromptContextOptions Prompt;
  AgentAskUser Ask;
  bool Interactive;
  bool PersistModel;
};

SessionResult AppSession_Open(const Application* app, Workspace* project, SessionLog log,
                              DurableId id, const AppSessionOptions& options, Arena* errors,
                              AppSession** out);
void AppSession_Close(AppSession* session);
void AppSession_SetMemoryEnabled(AppSession* session, bool enabled);
void AppSession_CommitPrompt(AppSession* session, const PromptContextOptions& options,
                             PromptContext* previous);
bool AppSession_RebuildPrompt(AppSession* session, StrBuf* error);
