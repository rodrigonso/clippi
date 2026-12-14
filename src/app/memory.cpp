#include "app/memory.h"

#include "tools/fs.h"

namespace {

bool Active(const MemoryExtension* memory) {
  return memory->Enabled && memory->Pages.Length;
}

void ApplyWritableRoots(MemoryExtension* memory) {
  AgentHarness_SetWritableRoots(memory->Harness, &memory->Pages, Active(memory) ? 1 : 0);
}

void SessionChanged(void* user, const AppSessionContext* session) {
  MemoryExtension* memory = (MemoryExtension*)user;
  ArenaReset(&memory->Mem);
  memory->Location = {};
  memory->Pages = {};
  memory->Session = {};
  memory->JournaledMs = 0;
  if (Wiki_Locate(&memory->Mem, memory->Store, session->WorkingDirectory,
                  &memory->Location) &&
      Fs_MkdirP(&memory->Mem, memory->Location.Pages)) {
    StrView root = Fs_PermissionPath(&memory->Mem, memory->Location.Root,
                                     memory->Location.Root);
    StrView pages = Fs_PermissionPath(&memory->Mem, memory->Location.Root,
                                      memory->Location.Pages);
    StrView journal = Fs_PermissionPath(&memory->Mem, memory->Location.Root,
                                        memory->Location.Journal);
    StrView dreamDir = Fs_PermissionPath(&memory->Mem, memory->Location.Root,
                                         memory->Location.DreamDir);
    if (root.Length && pages.Length && Fs_PathContained(root, pages) &&
        !Fs_PathEquals(root, pages) &&
        (!journal.Length || !Fs_PathContained(pages, journal)) &&
        (!dreamDir.Length || !Fs_PathContained(pages, dreamDir))) {
      memory->Pages = pages;
    }
  }
  if (session->SessionId.Length) {
    memory->Session.Kind = WikiJournalKind::Session;
    memory->Session.SessionId = StrView_Dup(&memory->Mem, session->SessionId);
    memory->Session.ProjectKey = StrView_Dup(&memory->Mem, session->ProjectKey);
    memory->Session.WorkingDirectory = StrView_Dup(&memory->Mem, session->WorkingDirectory);
    memory->Session.TranscriptPath =
        StrView_Dup(&memory->Mem, session->TranscriptPath);
  }
  ApplyWritableRoots(memory);
}

SessionResult BeforeRun(void* user, Arena* arena, Message*) {
  MemoryExtension* memory = (MemoryExtension*)user;
  u64 now = NowMillis();
  if (Active(memory) && memory->Session.SessionId.Length &&
      (!memory->JournaledMs || now - memory->JournaledMs >= MEMORY_REJOURNAL_MS)) {
    memory->Session.TimeMs = now;
    if (WikiJournal_Append(arena, memory->Location.Journal, &memory->Session))
      memory->JournaledMs = now;
  }
  return SessionResult_Ok();
}

void Shutdown(void* user) {
  MemoryExtension* memory = (MemoryExtension*)user;
  if (memory->Harness) AgentHarness_SetWritableRoots(memory->Harness, nullptr, 0);
  ArenaRelease(&memory->Mem);
}

}

void MemoryExtension_Init(MemoryExtension* memory, AgentHarness* harness,
                          StrView store, bool enabled) {
  *memory = MemoryExtension{};
  memory->Harness = harness;
  memory->Store = store;
  memory->Enabled = enabled;
  memory->Mem = ArenaCreate((usize)16 << 20);
}

AppExtension MemoryExtension_Make(MemoryExtension* memory) {
  AppExtension extension = {};
  extension.User = memory;
  extension.Hooks.BeforeRun = BeforeRun;
  extension.SessionChanged = SessionChanged;
  extension.Shutdown = Shutdown;
  return extension;
}

void MemoryExtension_SetEnabled(MemoryExtension* memory, bool enabled) {
  if (!memory) return;
  memory->Enabled = enabled;
  ApplyWritableRoots(memory);
}
