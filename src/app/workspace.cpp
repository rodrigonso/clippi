#include "app/workspace.h"

Workspace* Workspace_Create(StrView projectKey, StrView directory, StrView memoryStore,
                            bool trusted, bool hasResources,
                            ProjectTrustOverride overrideValue) {
  Arena mem = ArenaCreate((usize)1 << 20);
  Workspace* workspace = ArenaPushStruct(&mem, Workspace);
  *workspace = {};
  workspace->Mem = mem;
  workspace->ProjectKey = StrView_Dup(&workspace->Mem, projectKey);
  workspace->WorkingDirectory = StrView_Dup(&workspace->Mem, directory);
  workspace->MemoryStore = StrView_Dup(&workspace->Mem, memoryStore);
  workspace->ProjectTrusted = trusted;
  workspace->HasProjectResources = hasResources;
  workspace->TrustCoversProjectResources =
      hasResources || overrideValue != ProjectTrustOverride::Unspecified;
  return workspace;
}

void Workspace_Destroy(Workspace* workspace) {
  if (!workspace) return;
  Arena mem = workspace->Mem;
  ArenaRelease(&mem);
}
