#pragma once
#include "agent/ask.h"
#include "agent/tool.h"

struct ExecSandbox;
struct ShellCaptureIo;
struct AgentPermissionEngine;
struct PersistentShellManager;

inline ToolProcess ToolProcess_Exited(StrView sessionId, i32 code) {
  ToolProcess process = {};
  process.SessionId = sessionId;
  process.State = ProcessState::Exited;
  process.ExitCode = code;
#if defined(_WIN32)
  process.HasExitCode = true;
#else
  // A negative code means a signal ended the process.
  process.HasExitCode = code >= 0;
#endif
  return process;
}

struct ShellToolContext {
  StrView Directory;
  StrView WorkingDirectory;
  const ShellCaptureIo* OutputIo;
  bool SandboxEnabled;
  bool NetworkOnApproval;
  const StrView* WritableRoots;
  u32 WritableRootCount;
  const StrView* DeniedReadPaths;
  u32 DeniedReadPathCount;
  const AgentPermissionEngine* Permissions;
};

Tool ShellTool(ShellToolContext* context = nullptr);

// Returns false when the command runs unsandboxed; paths in out borrow from arena and shell.
bool ShellSandbox_Resolve(Arena* arena, const ShellToolContext* shell,
                          bool approved, ExecSandbox* out);
StrView ShellSandbox_ApprovalNetwork(const ShellToolContext* shell);

struct PersistentShellToolContext {
  PersistentShellManager* Manager;
  const ShellToolContext* Shell;
};

PersistentShellManager* PersistentShellManager_Create();
void PersistentShellManager_KillAll(PersistentShellManager* manager);
void PersistentShellManager_Destroy(PersistentShellManager* manager);

Tool PersistentShellTool(PersistentShellToolContext* context = nullptr);

struct AskUserToolContext {
  AgentAskUser Ask;
  AgentPermissionEngine* Permissions;
};

Tool AskUserTool(AskUserToolContext* context = nullptr);
