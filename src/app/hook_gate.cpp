#include "app/hook_gate.h"

#include "agent/harness.h"
#include "json/json.h"

namespace {

constexpr u32 HOOK_GATE_REASON_MAX_BYTES = 4096;

constexpr u32 HOOK_GATE_JSON_MAX_BYTES = 1u << 16;

constexpr u32 HOOK_GATE_CAPTURE_MAX_BYTES = HOOK_GATE_JSON_MAX_BYTES + 1u;

StrView BoundedTrim(StrView value) {
  StrView trimmed = StrView_Trim(value);
  if (trimmed.Length > HOOK_GATE_REASON_MAX_BYTES)
    trimmed.Length = HOOK_GATE_REASON_MAX_BYTES;
  return trimmed;
}

StrView BoundedDup(Arena* arena, StrView value) {
  return StrView_Dup(arena, BoundedTrim(value));
}

void BlockWith(Arena* arena, AgentToolGateDecision* out, StrView summary, StrView detail) {
  StrView trimmed = BoundedTrim(detail);
  StrBuf reason = StrBuf_Make(arena, summary.Length + trimmed.Length + 8);
  StrBuf_Append(&reason, summary);
  if (trimmed.Length) {
    StrBuf_AppendCStr(&reason, ": ");
    StrBuf_Append(&reason, trimmed);
  }
  out->Block = true;
  out->Reason = StrBuf_View(&reason);
  out->Terminate = false;
}

}

struct HookGate {
  const HookConfig* Config;
  AgentRunResources* Run;
  HookSessionInfo Session;
};

HookGate* HookGate_Create(Arena* arena, const HookConfig* config,
                          const HookSessionInfo* session, AgentRunResources* run) {
  if (!arena || !config || !config->CommandCount) return nullptr;
  const HookCommand* probe = nullptr;
  if (!HookConfig_Select(config, HookEvent_Name(HookEvent::PreToolUse), StrView{}, &probe, 1))
    return nullptr;

  HookGate* gate = ArenaPushStruct(arena, HookGate);
  memset(gate, 0, sizeof(*gate));
  gate->Config = config;
  gate->Run = run;
  if (session) gate->Session = *session;
  return gate;
}

void HookGate_Decide(Arena* arena, const ExecResult* result, AgentToolGateDecision* out) {
  *out = {};
  if (!result) {
    BlockWith(arena, out, SVL("PreToolUse hook produced no verdict"), StrView{});
    return;
  }
  if (!result->Spawned) {
    BlockWith(arena, out, SVL("PreToolUse hook failed to run"), result->Output);
    return;
  }
  if (result->TimedOut) {
    BlockWith(arena, out, SVL("PreToolUse hook timed out"), StrView{});
    return;
  }
  if (result->Output.Length > HOOK_GATE_JSON_MAX_BYTES) {
    BlockWith(arena, out, SVL("PreToolUse hook produced too much output to read a verdict from"),
              StrView{});
    return;
  }

  if (result->Output.Length) {
    JsonValue* root = Json_Parse(arena, result->Output);
    JsonValue* blocked = Json_IsObject(root) ? Json_Get(root, "block") : nullptr;
    if (blocked && blocked->Kind == JsonKind::Bool) {
      if (!blocked->Bool) return;
      out->Block = true;
      out->Reason = BoundedDup(arena, Json_GetStr(root, "reason"));
      out->Terminate = Json_GetBool(root, "terminate", false);
      return;
    }
  }

  if (result->ExitCode != 0) {
    out->Block = true;
    out->Reason = BoundedDup(arena, result->Output);
  }
}

void HookGate_BeforeTool(void* user, Arena* arena, StrView toolName, StrView toolCallId,
                         const ToolArgs* args, AgentToolGateDecision* out) {
  *out = {};
  HookGate* gate = (HookGate*)user;
  if (!gate) return;

  Arena scratch = ArenaCreate();
  u32 capacity = gate->Config->CommandCount;
  const HookCommand** commands = ArenaPushArray(&scratch, const HookCommand*, capacity);
  u32 count = HookConfig_Select(gate->Config, HookEvent_Name(HookEvent::PreToolUse), toolName,
                                commands, capacity);
  if (!count) {
    ArenaRelease(&scratch);
    return;
  }

  const HookSessionInfo& session = gate->Session;
  if (!session.WorkingDirectory.Length) {
    BlockWith(arena, out, SVL("PreToolUse hook has no working directory"), {});
    ArenaRelease(&scratch);
    return;
  }

  HookToolInfo tool = {};
  tool.Name = toolName;
  tool.CallId = toolCallId;
  tool.InputJson = args ? args->Json : StrView{};

  StrBuf payload = StrBuf_Make(&scratch, 1024);
  HookRunner_BuildPayload(&payload, HookEvent::PreToolUse, &session, &tool);
  if (payload.Length >= EXEC_INPUT_PIPE_BYTES) {
    tool.InputJson = StrView{};
    tool.InputOmitted = true;
    StrBuf_Clear(&payload);
    HookRunner_BuildPayload(&payload, HookEvent::PreToolUse, &session, &tool);
  }
  StrView payloadView = StrBuf_View(&payload);

  StrBuf captured = StrBuf_Make(&scratch, 1024);
  for (u32 i = 0; i < count; i++) {
    volatile i32* abort = gate->Run ? gate->Run->Abort() : nullptr;
    if (abort && Atomic_LoadI32(abort)) {
      BlockWith(arena, out, SVL("PreToolUse hook was cancelled"), StrView{});
      break;
    }
    StrBuf_Clear(&captured);
    ExecResult result = Exec_RunShellInput(&scratch, session.WorkingDirectory,
                                           commands[i]->Command, payloadView,
                                           commands[i]->TimeoutMs, abort, &captured,
                                           HOOK_GATE_CAPTURE_MAX_BYTES);
    HookGate_Decide(arena, &result, out);
    if (out->Block) break;
  }
  ArenaRelease(&scratch);
}
