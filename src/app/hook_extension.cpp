#include "app/hook_extension.h"

#include <stdio.h>
#include "agent/harness.h"

namespace {

void BeforeTool(void* user, Arena* arena, StrView toolName, StrView toolCallId,
                const ToolArgs* args, AgentToolGateDecision* out) {
  HookExtension* hooks = (HookExtension*)user;
  HookGate_BeforeTool(hooks->Gate, arena, toolName, toolCallId, args, out);
}

void SessionChanged(void* user, const AppSessionContext* session) {
  HookExtension* hooks = (HookExtension*)user;
  HookSessionInfo& info = hooks->Session;
  info.SessionId = StrView_Dup(hooks->Mem, session->SessionId);
  info.WorkingDirectory = session->WorkingDirectory;
  info.TranscriptPath = session->TranscriptPath;
  info.Interactive = session->Interactive;
  hooks->Gate = HookGate_Create(hooks->Mem, &hooks->Config, &info, &hooks->Harness->Run);
}

void Activated(void* user) {
  HookExtension* hooks = (HookExtension*)user;
  hooks->Runner = HookRunner_Create(hooks->Mem, &hooks->Config, &hooks->Session);
  if (!hooks->Runner) {
    fprintf(stderr, "warning: could not start the lifecycle hook worker\n");
    return;
  }
  HookRunner_Dispatch(hooks->Runner, HookEvent::SessionStart, StrView{});
}

void OnEvent(void* user, const AgentHarnessEvent* event) {
  HookRunner* runner = ((HookExtension*)user)->Runner;
  switch (event->Kind) {
    case AgentHarnessEventKind::TransientToolEnd:
      HookRunner_Dispatch(runner, HookEvent::PostToolUse, event->Tool.Name);
      break;
    case AgentHarnessEventKind::TransientAgentStart:
      if (event->Turn.Kind == AgentTurnKind::Run)
        HookRunner_Dispatch(runner, HookEvent::UserPromptSubmit, StrView{});
      break;
    case AgentHarnessEventKind::TransientAgentEnd:
      if (event->Turn.Kind == AgentTurnKind::Run)
        HookRunner_Dispatch(runner,
                            event->Turn.Outcome == AgentTurnOutcome::Failed
                                ? HookEvent::StopFailure
                                : HookEvent::Stop,
                            StrView{});
      break;
    default:
      break;
  }
}

void Shutdown(void* user) {
  HookExtension* hooks = (HookExtension*)user;
  if (!hooks->Runner) return;
  HookRunner_Shutdown(hooks->Runner, HookEvent::SessionEnd);
  hooks->Runner = nullptr;
}

}

void HookExtension_Init(HookExtension* hooks, Arena* arena, StrView path,
                        bool durable, AgentHarness* harness) {
  *hooks = HookExtension{};
  hooks->Mem = arena;
  hooks->Durable = durable;
  hooks->Harness = harness;
  HookConfigLoadResult loaded = HookConfig_Load(arena, path, &hooks->Config);
  if (loaded == HookConfigLoadResult::Malformed ||
      loaded == HookConfigLoadResult::ReadFailure) {
    fprintf(stderr, "warning: %s %.*s; hooks are disabled\n",
            loaded == HookConfigLoadResult::Malformed
                ? "hooks file is malformed:"
                : "could not read hooks file:",
            (int)path.Length, path.Data);
    hooks->Config = HookConfig{};
  }
}

AppExtension HookExtension_Make(HookExtension* hooks) {
  AppExtension extension = {};
  extension.User = hooks;
  if (!hooks->Config.CommandCount) return extension;
  extension.Hooks.BeforeTool = BeforeTool;
  extension.SessionChanged = SessionChanged;
  if (hooks->Durable) {
    extension.Activated = Activated;
    extension.OnEvent = OnEvent;
    extension.Shutdown = Shutdown;
  }
  return extension;
}
