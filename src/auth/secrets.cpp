#include "auth/secrets.h"

#include <string.h>

#if defined(_WIN32)
#include <intrin.h>
#endif

#include "base/thread.h"

namespace {

constexpr u32 MAX_SECRETS = 64;
constexpr u32 MAX_SECRET_LEN = 512;
constexpr u32 MAX_ENV_NAMES = 64;
constexpr u32 MAX_ENV_NAME_LEN = 128;

struct SecretSlot {
  char Data[MAX_SECRET_LEN];
  u32 Length;
};

struct EnvNameSlot {
  char Data[MAX_ENV_NAME_LEN];
  u32 Length;
};

Mutex g_secretMutex = {};
volatile i32 g_secretInit = 0;
SecretSlot g_secrets[MAX_SECRETS] = {};
u32 g_secretCount = 0;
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

}

void SecretRegistry_RegisterValue(StrView secret) {
  if (secret.Length < 8 || secret.Length >= MAX_SECRET_LEN) return;
  EnsureLock();
  Mutex_Lock(&g_secretMutex);
  for (u32 i = 0; i < g_secretCount; i++) {
    if (g_secrets[i].Length == secret.Length &&
        memcmp(g_secrets[i].Data, secret.Data, secret.Length) == 0) {
      Mutex_Unlock(&g_secretMutex);
      return;
    }
  }
  u32 slot = g_secretCount < MAX_SECRETS ? g_secretCount++ : (MAX_SECRETS - 1);
  memcpy(g_secrets[slot].Data, secret.Data, secret.Length);
  g_secrets[slot].Length = secret.Length;
  Mutex_Unlock(&g_secretMutex);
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

StrView SecretRegistry_Redact(Arena* arena, StrView text) {
  if (!arena || !text.Length) return text;

  SecretSlot snapshot[MAX_SECRETS];
  u32 count = 0;
  if (Atomic_LoadI32(&g_secretInit) == 2) {
    Mutex_Lock(&g_secretMutex);
    count = g_secretCount;
    if (count) memcpy(snapshot, g_secrets, count * sizeof(SecretSlot));
    Mutex_Unlock(&g_secretMutex);
  }

  StrBuf out = {};
  u32 copied = 0;
  u32 i = 0;
  while (i < text.Length) {
    u32 matchLen = 0;
    for (u32 s = 0; s < count; s++) {
      u32 len = snapshot[s].Length;
      if (len && i + len <= text.Length &&
          memcmp(text.Data + i, snapshot[s].Data, len) == 0) {
        if (len > matchLen) matchLen = len;
      }
    }
    if (!matchLen) {
      bool atBoundary = i == 0 || !IsTokenChar(text.Data[i - 1]);
      if (atBoundary) {
        for (u32 p = 0;
             p < (u32)(sizeof(kSecretPrefixes) / sizeof(kSecretPrefixes[0]));
             p++) {
          StrView prefix = SV(kSecretPrefixes[p]);
          if (i + prefix.Length < text.Length &&
              memcmp(text.Data + i, prefix.Data, prefix.Length) == 0) {
            u32 end = i + prefix.Length;
            while (end < text.Length && IsTokenChar(text.Data[end])) end++;
            if (end - i >= prefix.Length + 12) {
              matchLen = end - i;
              break;
            }
          }
        }
      }
    }
    if (matchLen) {
      if (!out.Data) out = StrBuf_Make(arena, text.Length + 32);
      if (i > copied)
        StrBuf_Append(&out, StrView{text.Data + copied, i - copied});
      StrBuf_AppendCStr(&out, "[REDACTED]");
      i += matchLen;
      copied = i;
      continue;
    }
    i++;
  }

  if (!out.Data) return text;
  if (copied < text.Length)
    StrBuf_Append(&out, StrView{text.Data + copied, text.Length - copied});
  return StrBuf_View(&out);
}

void SecretRegistry_ClearForTest() {
  if (Atomic_LoadI32(&g_secretInit) != 2) return;
  Mutex_Lock(&g_secretMutex);
  for (u32 i = 0; i < g_secretCount; i++)
    Memory_Zero(g_secrets[i].Data, sizeof(g_secrets[i].Data));
  g_secretCount = 0;
  g_envNameCount = 0;
  Mutex_Unlock(&g_secretMutex);
}
