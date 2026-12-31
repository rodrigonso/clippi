#pragma once
#include "base/arena.h"
#include "base/str.h"

void SecretRegistry_RegisterValue(StrView secret);
void SecretRegistry_RegisterEnvName(StrView envName);
bool SecretRegistry_IsScrubbedEnvName(StrView envName);
u32 SecretRegistry_CopyScrubbedEnvNames(Arena* arena, const char** out, u32 capacity);
// With `unfinished`, stops before trailing text that may be the start of a secret
// and reports its length; pass it again with the text that follows.
StrView SecretRegistry_Redact(Arena* arena, StrView text, u32* unfinished = nullptr);
void SecretRegistry_ClearForTest();
