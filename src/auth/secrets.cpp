#include "auth/secrets.h"

#include <string.h>

#if defined(_WIN32)
#include <intrin.h>
#endif

#include "base/thread.h"

namespace {

constexpr u32 MAX_SECRETS = 64;
constexpr u32 MIN_SECRET_LEN = 8;
constexpr u32 MIN_KEY_BODY = 12;
// No real API key is longer, so a run this long isn't worth holding back.
constexpr u32 MAX_UNFINISHED_KEY = 1024;
constexpr u32 MAX_ENV_NAMES = 64;
constexpr u32 MAX_ENV_NAME_LEN = 128;

struct SecretSlot {
  Arena Mem;
  StrView Value;
};

struct EnvNameSlot {
  char Data[MAX_ENV_NAME_LEN];
  u32 Length;
};

Mutex g_secretMutex = {};
volatile i32 g_secretInit = 0;
SecretSlot g_secrets[MAX_SECRETS] = {};
u32 g_nextSecret = 0;
EnvNameSlot g_envNames[MAX_ENV_NAMES] = {};
u32 g_envNameCount = 0;

bool TryAcquireInit(volatile i32* state) {
#if defined(_WIN32)
  return _InterlockedCompareExchange((volatile long*)state, 1, 0) == 0;
#else
  return __sync_bool_compare_and_swap(state, 0, 1);
#endif
}

void EnsureLock() {
  if (Atomic_LoadI32(&g_secretInit) == 2) return;
  if (TryAcquireInit(&g_secretInit)) {
    Mutex_Init(&g_secretMutex);
    Atomic_StoreI32(&g_secretInit, 2);
  } else {
    while (Atomic_LoadI32(&g_secretInit) != 2) Sleep_Ms(1);
  }
}

constexpr const char* CLIPPI_KEY_ENV = "CLIPPI_API_KEY";

const char* const kSecretPrefixes[] = {
    "sk-ant-",
    "sk-proj-",
    "sk-or-v1-",
    "AIzaSy",
    "ghp_",
    "gho_",
    "github_pat_",
    "xai-",
    "gsk_",
    "AKIA",
};

bool IsTokenChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
}

// Returns the length of the secret starting at `at`. Sets *unfinished when the
// text ends before a possible secret there does.
u32 MatchSecretLocked(StrView text, u32 at, bool* unfinished) {
  StrView rest = {text.Data + at, text.Length - at};
  u32 match = 0;
  for (const SecretSlot& slot : g_secrets) {
    if (!slot.Value.Length) continue;
    if (StrView_StartsWith(rest, slot.Value)) {
      if (slot.Value.Length > match) match = slot.Value.Length;
    } else if (StrView_StartsWith(slot.Value, rest)) {
      *unfinished = true;
    }
  }
  if (match || (at && IsTokenChar(text.Data[at - 1]))) return match;

  for (const char* known : kSecretPrefixes) {
    StrView prefix = SV(known);
    if (StrView_StartsWith(prefix, rest)) {
      *unfinished = true;
    } else if (StrView_StartsWith(rest, prefix)) {
      u32 end = prefix.Length;
      while (end < rest.Length && IsTokenChar(rest.Data[end])) end++;
      if (end == rest.Length && end < MAX_UNFINISHED_KEY) *unfinished = true;
      return end >= prefix.Length + MIN_KEY_BODY ? end : 0;
    }
  }
  return 0;
}

}

void SecretRegistry_RegisterValue(StrView secret) {
  if (secret.Length < MIN_SECRET_LEN) return;
  EnsureLock();
  ScopedLock lock(&g_secretMutex);
  for (const SecretSlot& slot : g_secrets)
    if (StrView_Eq(slot.Value, secret)) return;
  SecretSlot* slot = &g_secrets[g_nextSecret];
  g_nextSecret = (g_nextSecret + 1) % MAX_SECRETS;
  ArenaReleaseSecure(&slot->Mem);
  slot->Mem = ArenaCreate(secret.Length);
  slot->Value = StrView_Dup(&slot->Mem, secret);
}

void SecretRegistry_RegisterEnvName(StrView envName) {
  if (!envName.Length || envName.Length >= MAX_ENV_NAME_LEN) return;
  EnsureLock();
  Mutex_Lock(&g_secretMutex);
  for (u32 i = 0; i < g_envNameCount; i++) {
    if (StrView_EqInsensitiveAscii(
            StrView{g_envNames[i].Data, g_envNames[i].Length}, envName)) {
      Mutex_Unlock(&g_secretMutex);
      return;
    }
  }
  if (g_envNameCount < MAX_ENV_NAMES) {
    memcpy(g_envNames[g_envNameCount].Data, envName.Data, envName.Length);
    g_envNames[g_envNameCount].Length = envName.Length;
    g_envNameCount++;
  }
  Mutex_Unlock(&g_secretMutex);
}

bool SecretRegistry_IsScrubbedEnvName(StrView envName) {
  if (!envName.Length) return false;
  if (StrView_EqInsensitiveAscii(envName, SV(CLIPPI_KEY_ENV))) return true;
  if (Atomic_LoadI32(&g_secretInit) != 2) return false;
  Mutex_Lock(&g_secretMutex);
  bool found = false;
  for (u32 i = 0; i < g_envNameCount; i++) {
    if (StrView_EqInsensitiveAscii(
            StrView{g_envNames[i].Data, g_envNames[i].Length}, envName)) {
      found = true;
      break;
    }
  }
  Mutex_Unlock(&g_secretMutex);
  return found;
}

u32 SecretRegistry_CopyScrubbedEnvNames(Arena* arena, const char** out, u32 capacity) {
  u32 written = 0;
  if (written < capacity) out[written++] = CLIPPI_KEY_ENV;
  if (Atomic_LoadI32(&g_secretInit) != 2 || !arena) return written;
  Mutex_Lock(&g_secretMutex);
  for (u32 i = 0; i < g_envNameCount && written < capacity; i++) {
    out[written++] = StrView_DupCStr(
        arena, StrView{g_envNames[i].Data, g_envNames[i].Length});
  }
  Mutex_Unlock(&g_secretMutex);
  return written;
}

StrView SecretRegistry_Redact(Arena* arena, StrView text, u32* unfinished) {
  if (unfinished) *unfinished = 0;
  if (!arena || !text.Length) return text;

  EnsureLock();
  ScopedLock lock(&g_secretMutex);
  constexpr StrView mask = SVL("[REDACTED]");
  static_assert(mask.Length <= MIN_SECRET_LEN + MIN_SECRET_LEN / 4);
  bool starts[256] = {};
  for (const SecretSlot& slot : g_secrets)
    if (slot.Value.Length) starts[(byte)slot.Value.Data[0]] = true;
  for (const char* prefix : kSecretPrefixes) starts[(byte)prefix[0]] = true;

  StrBuf out = {};
  u32 copied = 0;
  u32 i = 0;
  while (i < text.Length) {
    bool open = false;
    u32 match = starts[(byte)text.Data[i]] ? MatchSecretLocked(text, i, &open) : 0;
    if (open && unfinished) {
      *unfinished = text.Length - i;
      text.Length = i;
      break;
    }
    if (!match) {
      i++;
      continue;
    }
    if (!out.Data) out = StrBuf_Make(arena, text.Length + text.Length / 4 + 1);
    StrBuf_Append(&out, StrView{text.Data + copied, i - copied});
    StrBuf_Append(&out, mask);
    i += match;
    copied = i;
  }

  if (!out.Data) return text;
  StrBuf_Append(&out, StrView{text.Data + copied, text.Length - copied});
  return StrBuf_View(&out);
}

void SecretRegistry_ClearForTest() {
  EnsureLock();
  ScopedLock lock(&g_secretMutex);
  for (SecretSlot& slot : g_secrets) {
    ArenaReleaseSecure(&slot.Mem);
    slot.Value = {};
  }
  g_nextSecret = 0;
  g_envNameCount = 0;
}
