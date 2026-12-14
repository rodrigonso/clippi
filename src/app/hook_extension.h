#pragma once

#include "app/extensions.h"
#include "app/hook_config.h"
#include "app/hook_gate.h"
#include "app/hook_runner.h"

struct HookExtension {
  Arena* Mem;
  HookConfig Config;
  HookRunner* Runner;
  HookGate* Gate;
  HookSessionInfo Session;
  bool Durable;
  AgentHarness* Harness;
};

void HookExtension_Init(HookExtension* hooks, Arena* arena, StrView path,
                        bool durable, AgentHarness* harness);

AppExtension HookExtension_Make(HookExtension* hooks);
