#pragma once

#include "agent/harness.h"
#include "app/extensions.h"
#include "app/wiki.h"

struct MemoryExtension {
  AgentHarness* Harness;
  StrView Store;
  bool Enabled;
  Arena Mem;
  WikiLocation Location;
  StrView Pages;
  WikiJournalEntry Session;
  u64 JournaledMs;
};

constexpr u64 MEMORY_REJOURNAL_MS = 24ull * 60 * 60 * 1000;

void MemoryExtension_Init(MemoryExtension* memory, AgentHarness* harness,
                          StrView store, bool enabled);
AppExtension MemoryExtension_Make(MemoryExtension* memory);
void MemoryExtension_SetEnabled(MemoryExtension* memory, bool enabled);
