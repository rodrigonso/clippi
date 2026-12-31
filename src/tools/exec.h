#pragma once
#include "base/arena.h"
#include "base/str.h"

constexpr u32 EXEC_INPUT_PIPE_BYTES = 1u << 14;

struct ExecResult {
  i32 ExitCode;
  bool TimedOut;
  bool Spawned;
  StrView Output;
};

typedef bool (*ExecChunkFn)(void* user, StrView chunk);

struct ExecSandbox {
  bool Enabled;
  bool AllowNetwork;
  const StrView* WritableRoots;
  u32 WritableRootCount;
  const StrView* DeniedReadPaths;
  u32 DeniedReadPathCount;
};

StrView Exec_BuildMacOSSandboxProfile(Arena* arena, const ExecSandbox* sandbox);
bool Exec_SandboxLimitsNetwork();
StrView Exec_SandboxWarning(Arena* arena, const ExecSandbox* sandbox);
bool Exec_UsesPowerShell();
StrView Exec_ShellLabel();

ExecResult Exec_RunStreaming(Arena* arena, StrView workingDirectory, StrView command, u32 timeoutMs,
                             volatile i32* abort, ExecChunkFn onData,
                             void* user, const ExecSandbox* sandbox = nullptr);

ExecResult Exec_RunShellInput(Arena* arena, StrView workingDirectory, StrView command, StrView input,
                              u32 timeoutMs, volatile i32* abort,
                              StrBuf* output = nullptr, u32 outputLimit = 0);

bool Exec_SpawnDetached(Arena* arena, StrView program, const StrView* args,
                        u32 argCount, StrView workingDirectory);

struct ExecProcess;

ExecProcess* Exec_ProcessStart(StrView workingDirectory, StrView command,
                               const ExecSandbox* sandbox, StrBuf* err);
bool Exec_ProcessWrite(ExecProcess* proc, StrView data, volatile i32* abort);
void Exec_ProcessCloseStdin(ExecProcess* proc);
i32 Exec_ProcessRead(ExecProcess* proc, char* buf, u32 cap);
void Exec_ProcessKill(ExecProcess* proc);
i32 Exec_ProcessWait(ExecProcess* proc);
void Exec_ProcessDestroy(ExecProcess* proc);
