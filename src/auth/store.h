#pragma once
#include "auth/credential.h"
#include "base/arena.h"
#include "base/process_file_lock.h"
#include "base/str.h"

StrView AuthStore_DefaultPath(Arena* arena);

constexpr u64 AUTH_STORE_LOCK_WAIT_MS = 65 * 1000;

struct AuthStoreLock {
  ProcessFileLock Lock;
  StrView Path;
};

bool AuthStore_Lock(Arena* scratch, StrView path, u64 waitMs, volatile i32* abort,
                    AuthStoreLock* out);
void AuthStore_Unlock(AuthStoreLock* lock);

bool AuthStore_Read(Arena* arena, StrView path, StrView providerId, Credential* out);
bool AuthStore_Write(Arena* arena, StrView path, StrView providerId, const Credential* cred);
bool AuthStore_Delete(Arena* arena, StrView path, StrView providerId);
bool AuthStore_WriteLocked(Arena* arena, const AuthStoreLock* held, StrView path,
                           StrView providerId, const Credential* cred);

// One `security -i` input line, or empty if the secret would not survive the trip.
StrView AuthStore_SecurityAddCommand(Arena* arena, StrView name, StrView secret);
bool AuthStore_ReadKeychain(Arena* arena, StrView fallbackAuthPath, StrView name,
                            StrView* outSecret);
bool AuthStore_WriteKeychain(Arena* arena, StrView fallbackAuthPath, StrView name,
                             StrView secret);
bool AuthStore_DeleteKeychain(Arena* arena, StrView fallbackAuthPath, StrView name);

bool AuthStore_ReadProvider(Arena* arena, StrView authPath, StrView providerId,
                            Credential* out);
bool AuthStore_WriteProvider(Arena* arena, StrView authPath, StrView providerId,
                             const Credential* cred);
bool AuthStore_WriteProviderLocked(Arena* arena, const AuthStoreLock* held,
                                   StrView authPath, StrView providerId,
                                   const Credential* cred);
bool AuthStore_DeleteProvider(Arena* arena, StrView authPath, StrView providerId);
