#pragma once
#include "agent/ask.h"
#include "agent/tool.h"

struct ExecSandbox;
struct ShellCaptureIo;
struct AgentPermissionEngine;
struct PersistentShellManager;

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
