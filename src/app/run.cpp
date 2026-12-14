#include "app/run.h"

static void RunWorker(void* user) {
  AppRun* run = (AppRun*)user;
  run->Result = AgentHarness_Run(run->Harness, run->Prompt, run->Interrupt);
  Atomic_StoreI32(&run->Finished, 1);
  run->Notify(run->User);
}

bool AppRun_Start(AppRun* run, AgentHarness* harness, StrView prompt, volatile i32* interrupt,
                  void* user, void (*notify)(void*)) {
  FFI(run->Worker.Started || !interrupt || !notify);
  *run = {};
  run->Harness = harness;
  run->Interrupt = interrupt;
  run->User = user;
  run->Notify = notify;
  run->StartGeneration = AgentHarness_RunGeneration(harness);
  run->PromptMem = ArenaCreate((usize)prompt.Length + 4096);
  run->Prompt = StrView_Dup(&run->PromptMem, prompt);
  if (Thread_Start(&run->Worker, RunWorker, run)) return true;
  ArenaRelease(&run->PromptMem);
  return false;
}

void AppRun_Cancel(AppRun* run) {
  if (!run->Worker.Started || Atomic_LoadI32(&run->Finished)) return;
  if (!SessionResult_IsOk(AgentHarness_RequestCancel(run->Harness)))
    Atomic_StoreI32(run->Interrupt, 1);
}

SessionResult AppRun_Join(AppRun* run) {
  FFI(!run->Worker.Started);
  Thread_Join(&run->Worker);
  ArenaRelease(&run->PromptMem);
  return run->Result;
}
