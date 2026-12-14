#pragma once

#include "app/project_trust.h"

struct Workspace {
  Arena Mem;
  StrView ProjectKey;
  StrView WorkingDirectory;
  StrView MemoryStore;
  bool ProjectTrusted;
  bool HasProjectResources;
  bool TrustCoversProjectResources;
};

Workspace* Workspace_Create(StrView projectKey, StrView directory, StrView memoryStore,
                            bool trusted, bool hasResources,
                            ProjectTrustOverride overrideValue);
void Workspace_Destroy(Workspace* workspace);
