#pragma once
#include "base/arena.h"
#include "base/str.h"

struct ExecSandbox;

long Landlock_Abi();

// Returns a ruleset descriptor to enforce after fork, or -1. An empty error with -1 means this
// kernel has no Landlock; otherwise the command must not run.
int Landlock_Build(Arena* arena, const ExecSandbox* sandbox, StrView* error);

// Async-signal-safe. Returns 0 or an errno value.
i32 Landlock_Enforce(int rulesetFd);

StrView Landlock_Error(Arena* arena, const char* step, StrView path, i32 error);

// Existing denied paths that Landlock can't hide in this setup, comma separated.
StrView Landlock_ReadableDenied(Arena* arena, const ExecSandbox* sandbox);
