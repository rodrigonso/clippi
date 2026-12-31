#pragma once
#include "auth/credential.h"
#include "base/arena.h"
#include "base/str.h"
#include "llm/catalog.h"
#include "llm/types.h"

struct AuthTokenCache {
  StrView Provider;
  StrView Value;
  StrView AccountId;
  u64 ExpiresAtMs;
};

void AuthTokenCache_Invalidate(AuthTokenCache* cache);
bool AuthTokenCache_Store(Arena* arena, AuthTokenCache* cache, StrView provider,
                          StrView token, StrView accountId = {},
                          u64 expiresAtMs = 0);
bool AuthTokenCache_Get(const AuthTokenCache* cache, StrView provider,
                        StrView* out);

// Hides every catalog provider's key variables from child processes.
void Auth_RegisterCatalogEnvNames(const Catalog* catalog);

StrView Auth_ResolveToken(Arena* arena, StrView authPath, StrView providerId,
                          const char* envVar);

enum class AuthResolveStatus : u8 {
  Success,
  Missing,
  RefreshFailed,
};

struct AuthResolveResult {
  AuthResolveStatus Status;
  ProviderAuth Auth;
  u64 ExpiresAtMs;
  bool IsOAuth;
  StrView Error;
};

AuthResolveResult Auth_ResolveProvider(Arena* arena,
                                       const ProviderEntry* provider,
                                       StrView authPath, bool forceRefresh,
                                       volatile i32* abort);
