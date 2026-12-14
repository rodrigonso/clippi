#pragma once

#include "agent/harness_event.h"
#include "agent/hook_chain.h"
#include "base/str.h"

struct AppSessionContext {
  StrView SessionId;
  StrView ProjectKey;
  StrView WorkingDirectory;
  StrView TranscriptPath;
  StrView ArtifactDirectory;
  bool Interactive;
};

struct AppExtension {
  void* User;
  AgentHarnessHooks Hooks;
  void (*SessionChanged)(void* user, const AppSessionContext* session);
  void (*Activated)(void* user);
  void (*OnEvent)(void* user, const AgentHarnessEvent* event);
  void (*Shutdown)(void* user);
};

constexpr u32 APP_EXTENSION_CAPACITY = AGENT_HOOK_CHAIN_CAPACITY;

struct AppExtensions {
  AppExtension Items[APP_EXTENSION_CAPACITY];
  u32 Count;
  AgentHookChain Chain;
  bool Active;
  bool ShutDown;
};

bool AppExtensions_Add(AppExtensions* extensions, const AppExtension* extension);

AgentHarnessHooks AppExtensions_Hooks(AppExtensions* extensions);

void AppExtensions_SessionChanged(AppExtensions* extensions,
                                  const AppSessionContext* session);
void AppExtensions_Activate(AppExtensions* extensions);
void AppExtensions_OnEvent(AppExtensions* extensions, const AgentHarnessEvent* event);
void AppExtensions_Shutdown(AppExtensions* extensions);
