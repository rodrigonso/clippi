#pragma once

#include "agent/harness.h"

struct AppRun {
  Thread Worker;
  AgentHarness* Harness;
  volatile i32* Interrupt;
  Arena PromptMem;
  StrView Prompt;
  SessionResult Result;
  u64 StartGeneration;
  volatile i32 Finished;
  void* User;
  void (*Notify)(void* user);
};

bool AppRun_Start(AppRun* run, AgentHarness* harness, StrView prompt, volatile i32* interrupt,
                  void* user, void (*notify)(void*));
void AppRun_Cancel(AppRun* run);
SessionResult AppRun_Join(AppRun* run);
