#include "app/hook_runner.h"

#include "base/thread.h"
#include "json/json.h"
#include "tools/exec.h"

namespace {

constexpr u32 HOOK_QUEUE_CAPACITY = 64;
constexpr u32 HOOK_TOOL_NAME_CAPACITY = 256;
constexpr u32 HOOK_SHUTDOWN_DRAIN_MS = 5000;

struct HookQueueItem {
  HookEvent Event;
  char ToolName[HOOK_TOOL_NAME_CAPACITY];
  u32 ToolNameLength;
};

}

struct HookRunner {
  const HookConfig* Config;
  HookSessionInfo Session;

  Mutex Lock;
  CondVar Changed;
  HookQueueItem Items[HOOK_QUEUE_CAPACITY];
  u32 Head;
  u32 Count;
  bool StopRequested;
  bool Abandon;
  bool Busy;
  volatile i32 Abort;

  Thread Worker;
  bool Started;
};

StrView HookEvent_Name(HookEvent event) {
  switch (event) {
    case HookEvent::SessionStart: return SVL("SessionStart");
    case HookEvent::UserPromptSubmit: return SVL("UserPromptSubmit");
    case HookEvent::PreToolUse: return SVL("PreToolUse");
    case HookEvent::PostToolUse: return SVL("PostToolUse");
    case HookEvent::Stop: return SVL("Stop");
    case HookEvent::StopFailure: return SVL("StopFailure");
    case HookEvent::SessionEnd: return SVL("SessionEnd");
  }
  return StrView{};
}

void HookRunner_BuildPayload(StrBuf* out, HookEvent event, const HookSessionInfo* session,
                             const HookToolInfo* tool) {
  JsonWriter w;
  JsonWrite_Begin(&w, out);
  JsonWrite_String(&w, "hook_event_name", HookEvent_Name(event));
  if (session) {
    if (session->SessionId.Length) JsonWrite_String(&w, "session_id", session->SessionId);
    if (session->WorkingDirectory.Length)
      JsonWrite_String(&w, "cwd", session->WorkingDirectory);
    if (session->TranscriptPath.Length && session->TranscriptPath.Length <= 1024)
      JsonWrite_String(&w, "transcript_path", session->TranscriptPath);
  }
  if (tool && tool->Name.Length) {
    JsonWrite_String(&w, "tool_name", tool->Name);
    if (tool->CallId.Length) JsonWrite_String(&w, "tool_call_id", tool->CallId);
    if (tool->InputJson.Length) {
      JsonWrite_Key(&w, "tool_input");
      StrBuf_Append(out, tool->InputJson);
    }
    if (tool->InputOmitted) JsonWrite_Bool(&w, "tool_input_omitted", true);
  }
  if (session && event == HookEvent::PreToolUse)
    JsonWrite_Bool(&w, "interactive", session->Interactive);
  JsonWrite_End(&w);
}

namespace {

void RunOne(HookRunner* runner, Arena* scratch, const HookQueueItem* item,
            volatile i32* abort) {
  const HookSessionInfo& session = runner->Session;
  StrView toolName = {item->ToolName, item->ToolNameLength};
  u32 capacity = runner->Config->CommandCount;
  if (!capacity) return;
  const HookCommand** commands = ArenaPushArray(scratch, const HookCommand*, capacity);
  u32 count = HookConfig_Select(runner->Config, HookEvent_Name(item->Event), toolName,
                                commands, capacity);
  if (!count) return;

  StrBuf payload = StrBuf_Make(scratch, 512);
  HookToolInfo toolInfo = {};
  toolInfo.Name = toolName;
  HookRunner_BuildPayload(&payload, item->Event, &session, &toolInfo);
  StrView payloadView = StrBuf_View(&payload);

  for (u32 i = 0; i < count; i++) {
    if (abort && Atomic_LoadI32(abort)) break;
    Exec_RunShellInput(scratch, session.WorkingDirectory, commands[i]->Command,
                       payloadView, commands[i]->TimeoutMs, abort);
  }
}

void RunHookWorker(void* user) {
  HookRunner* runner = (HookRunner*)user;
  Arena scratch = ArenaCreate((usize)1 << 20);
  for (;;) {
    Mutex_Lock(&runner->Lock);
    while (!runner->Count && !runner->StopRequested) Cond_Wait(&runner->Changed, &runner->Lock);
    if (!runner->Count || runner->Abandon) {
      Mutex_Unlock(&runner->Lock);
      break;
    }
    HookQueueItem item = runner->Items[runner->Head];
    runner->Head = (runner->Head + 1) % HOOK_QUEUE_CAPACITY;
    runner->Count--;
    runner->Busy = true;
    Mutex_Unlock(&runner->Lock);

    ArenaReset(&scratch);
    RunOne(runner, &scratch, &item, &runner->Abort);

    Mutex_Lock(&runner->Lock);
    runner->Busy = false;
    Cond_Broadcast(&runner->Changed);
    Mutex_Unlock(&runner->Lock);
  }
  ArenaRelease(&scratch);
}

}

HookRunner* HookRunner_Create(Arena* arena, const HookConfig* config,
                              const HookSessionInfo* session) {
  if (!arena || !config || !config->CommandCount || !session || !session->WorkingDirectory.Length)
    return nullptr;

  HookRunner* runner = ArenaPushStruct(arena, HookRunner);
  memset(runner, 0, sizeof(*runner));
  runner->Config = config;
  runner->Session = *session;
  Mutex_Init(&runner->Lock);
  Cond_Init(&runner->Changed);

  if (!Thread_Start(&runner->Worker, RunHookWorker, runner)) {
    Cond_Destroy(&runner->Changed);
    Mutex_Destroy(&runner->Lock);
    return nullptr;
  }
  runner->Started = true;
  return runner;
}

void HookRunner_Dispatch(HookRunner* runner, HookEvent event, StrView toolName) {
  if (!runner || !runner->Started) return;
  if (toolName.Length >= HOOK_TOOL_NAME_CAPACITY) return;

  Mutex_Lock(&runner->Lock);
  if (!runner->StopRequested && runner->Count < HOOK_QUEUE_CAPACITY) {
    HookQueueItem* item = &runner->Items[(runner->Head + runner->Count) % HOOK_QUEUE_CAPACITY];
    item->Event = event;
    item->ToolNameLength = toolName.Length;
    if (item->ToolNameLength) memcpy(item->ToolName, toolName.Data, item->ToolNameLength);
    item->ToolName[item->ToolNameLength] = '\0';
    runner->Count++;
    Cond_Signal(&runner->Changed);
  }
  Mutex_Unlock(&runner->Lock);
}

void HookRunner_Shutdown(HookRunner* runner, HookEvent finalEvent) {
  if (!runner || !runner->Started) return;

  Mutex_Lock(&runner->Lock);
  runner->StopRequested = true;
  Cond_Broadcast(&runner->Changed);
  Mutex_Unlock(&runner->Lock);

  u64 deadline = MonotonicMillis() + HOOK_SHUTDOWN_DRAIN_MS;
  for (;;) {
    Mutex_Lock(&runner->Lock);
    bool idle = !runner->Count && !runner->Busy;
    if (!idle && MonotonicMillis() >= deadline) {
      runner->Abandon = true;
      Atomic_StoreI32(&runner->Abort, 1);
      idle = true;
    }
    Mutex_Unlock(&runner->Lock);
    if (idle) break;
    Sleep_Ms(5);
  }

  Thread_Join(&runner->Worker);
  runner->Started = false;

  Atomic_StoreI32(&runner->Abort, 0);
  HookQueueItem terminal = {};
  terminal.Event = finalEvent;
  Arena scratch = ArenaCreate((usize)1 << 20);
  RunOne(runner, &scratch, &terminal, nullptr);
  ArenaRelease(&scratch);

  Cond_Destroy(&runner->Changed);
  Mutex_Destroy(&runner->Lock);
}
