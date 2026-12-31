#include "auth/resolve.h"

#include <stdlib.h>

#include "auth/openai_codex_oauth.h"
#include "auth/secrets.h"
#include "auth/store.h"

namespace {

constexpr u64 OAUTH_EXPIRY_SKEW_MS = 60 * 1000;

StrView ReadEnvVar(Arena* arena, StrView name) {
  if (!name.Length || name.Length >= 128) return {};
  char buf[128];
  memcpy(buf, name.Data, name.Length);
  buf[name.Length] = '\0';
  const char* val = getenv(buf);
  if (!val || !*val) return {};
  SecretRegistry_RegisterEnvName(name);
  StrView dup = StrView_Dup(arena, SV(val));
  SecretRegistry_RegisterValue(dup);
  return dup;
}

AuthResolveResult RefreshCodexLocked(Arena* arena, StrView providerId,
                                     StrView authPath, bool forceRefresh,
                                     volatile i32* abort) {
  AuthResolveResult result = {};
  result.Status = AuthResolveStatus::RefreshFailed;
  result.IsOAuth = true;

  Arena scratch = ArenaCreate((usize)2 << 20);
  AuthStoreLock lock = {};
  if (!AuthStore_Lock(&scratch, authPath, AUTH_STORE_LOCK_WAIT_MS, abort, &lock)) {
    ArenaRelease(&scratch);
    result.Error = SVL("could not lock credential store to refresh sign-in");
    return result;
  }

  Credential cred = {};
  if (!AuthStore_ReadProvider(&scratch, authPath, providerId, &cred) ||
      cred.Kind != CredentialKind::OAuth || !cred.RefreshToken.Length) {
    AuthStore_Unlock(&lock);
    ArenaReleaseSecure(&scratch);
    result.Status = AuthResolveStatus::Missing;
    result.Error = SVL("sign-in expired; run /auth to sign in again");
    return result;
  }

  u64 now = NowMillis();
  if (!forceRefresh && cred.AccessToken.Length &&
      cred.ExpiresAtMs > now + OAUTH_EXPIRY_SKEW_MS) {
    result.Status = AuthResolveStatus::Success;
    result.Auth.Token = StrView_Dup(arena, cred.AccessToken);
    result.Auth.AccountId = StrView_Dup(arena, cred.AccountId);
    result.ExpiresAtMs = cred.ExpiresAtMs;
    SecretRegistry_RegisterValue(result.Auth.Token);
    SecretRegistry_RegisterValue(cred.RefreshToken);
    AuthStore_Unlock(&lock);
    ArenaReleaseSecure(&scratch);
    return result;
  }

  OpenAICodexTokens refreshed =
      OpenAICodexOAuth_Refresh(&scratch, cred.RefreshToken, abort);
  if (!refreshed.Ok) {
    result.Error =
        StrView_Dup(arena, refreshed.Error.Length
                               ? refreshed.Error
                               : SVL("failed to refresh ChatGPT sign-in"));
    AuthStore_Unlock(&lock);
    ArenaReleaseSecure(&scratch);
    return result;
  }

  Credential updated = {};
  updated.Kind = CredentialKind::OAuth;
  updated.AccessToken = refreshed.Access;
  updated.RefreshToken = refreshed.Refresh;
  updated.AccountId = refreshed.AccountId;
  updated.ExpiresAtMs = refreshed.ExpiresAtMs;
  AuthStore_WriteProviderLocked(&scratch, &lock, authPath, providerId, &updated);
  AuthStore_Unlock(&lock);

  result.Status = AuthResolveStatus::Success;
  result.Auth.Token = StrView_Dup(arena, updated.AccessToken);
  result.Auth.AccountId = StrView_Dup(arena, updated.AccountId);
  result.ExpiresAtMs = updated.ExpiresAtMs;
  SecretRegistry_RegisterValue(result.Auth.Token);
  SecretRegistry_RegisterValue(updated.RefreshToken);
  ArenaReleaseSecure(&scratch);
  return result;
}

StrView FormatMissingMessage(Arena* arena, const ProviderEntry* provider) {
  StrBuf msg = StrBuf_Make(arena, 192);
  StrBuf_AppendCStr(&msg, "missing credentials for ");
  StrBuf_Append(&msg, provider->Name.Length ? provider->Name : provider->Id);
  if (provider->ApiKeyRef.Kind == KeyRefKind::Env) {
    StrBuf_AppendCStr(&msg, " (set ");
    StrBuf_Append(&msg, provider->ApiKeyRef.Name);
    StrBuf_AppendChar(&msg, ')');
  } else if (provider->ApiKeyRef.Kind == KeyRefKind::Keychain) {
    StrBuf_AppendCStr(&msg, " (keychain entry \"");
    StrBuf_Append(&msg, provider->ApiKeyRef.Name);
    StrBuf_AppendCStr(&msg, "\" not found)");
  } else if (provider->AuthKind == ProviderAuthKind::OAuthChatGpt) {
    StrBuf_AppendCStr(&msg, "; sign in with /auth");
  } else if (provider->EnvVarCount) {
    StrBuf_AppendCStr(&msg, "; set ");
    StrBuf_Append(&msg, provider->EnvVars[0]);
    StrBuf_AppendCStr(&msg, " or run /auth");
  } else {
    StrBuf_AppendCStr(&msg, "; run /auth");
  }
  return StrBuf_View(&msg);
}

}

void AuthTokenCache_Invalidate(AuthTokenCache* cache) {
  if (!cache) return;
  if (cache->Value.Length) Memory_Zero((void*)cache->Value.Data, cache->Value.Length);
  *cache = {};
}

bool AuthTokenCache_Store(Arena* arena, AuthTokenCache* cache, StrView provider,
                          StrView token, StrView accountId, u64 expiresAtMs) {
  if (!arena || !cache || !provider.Length || !token.Length) return false;
  StrView nextProvider = StrView_Dup(arena, provider);
  StrView nextValue = StrView_Dup(arena, token);
  StrView nextAccount = accountId.Length ? StrView_Dup(arena, accountId) : StrView{};
  AuthTokenCache_Invalidate(cache);
  cache->Provider = nextProvider;
  cache->Value = nextValue;
  cache->AccountId = nextAccount;
  cache->ExpiresAtMs = expiresAtMs;
  return true;
}

bool AuthTokenCache_Get(const AuthTokenCache* cache, StrView provider,
                        StrView* out) {
  if (out) *out = {};
  if (!cache || !out || !cache->Value.Length ||
      !StrView_Eq(cache->Provider, provider))
    return false;
  *out = cache->Value;
  return true;
}

void Auth_RegisterCatalogEnvNames(const Catalog* catalog) {
  for (u32 i = 0; i < catalog->Providers.Count; i++) {
    const ProviderEntry& provider = catalog->Providers.Data[i];
    for (u32 e = 0; e < provider.EnvVarCount; e++)
      SecretRegistry_RegisterEnvName(provider.EnvVars[e]);
  }
}

StrView Auth_ResolveToken(Arena* a, StrView authPath, StrView providerId,
                          const char* envVar) {
  if (!a) return StrView{};
  if (envVar) {
    StrView fromEnv = ReadEnvVar(a, SV(envVar));
    if (fromEnv.Length) return fromEnv;
  }
  Credential c;
  if (AuthStore_ReadProvider(a, authPath, providerId, &c) &&
      c.Kind == CredentialKind::ApiKey && c.ApiKey.Length) {
    SecretRegistry_RegisterValue(c.ApiKey);
    return c.ApiKey;
  }
  return StrView{};
}

AuthResolveResult Auth_ResolveProvider(Arena* arena,
                                       const ProviderEntry* provider,
                                       StrView authPath, bool forceRefresh,
                                       volatile i32* abort) {
  AuthResolveResult result = {};
  result.Status = AuthResolveStatus::Missing;
  if (!arena || !provider) {
    result.Error = SVL("unknown provider");
    return result;
  }

  if (provider->ApiKeyRef.Kind == KeyRefKind::Env) {
    StrView token = ReadEnvVar(arena, provider->ApiKeyRef.Name);
    if (token.Length) {
      result.Status = AuthResolveStatus::Success;
      result.Auth.Token = token;
      return result;
    }
    result.Error = FormatMissingMessage(arena, provider);
    return result;
  }
  if (provider->ApiKeyRef.Kind == KeyRefKind::Keychain) {
    StrView secret = {};
    if (AuthStore_ReadKeychain(arena, authPath, provider->ApiKeyRef.Name,
                               &secret) &&
        secret.Length) {
      SecretRegistry_RegisterValue(secret);
      result.Status = AuthResolveStatus::Success;
      result.Auth.Token = secret;
      return result;
    }
    result.Error = FormatMissingMessage(arena, provider);
    return result;
  }

  for (u32 i = 0; i < provider->EnvVarCount; i++) {
    StrView token = ReadEnvVar(arena, provider->EnvVars[i]);
    if (token.Length) {
      result.Status = AuthResolveStatus::Success;
      result.Auth.Token = token;
      return result;
    }
  }

  Credential cred = {};
  if (AuthStore_ReadProvider(arena, authPath, provider->Id, &cred)) {
    if (cred.Kind == CredentialKind::OAuth) {
      result.IsOAuth = true;
      u64 now = NowMillis();
      if (!forceRefresh && cred.AccessToken.Length &&
          cred.ExpiresAtMs > now + OAUTH_EXPIRY_SKEW_MS) {
        SecretRegistry_RegisterValue(cred.AccessToken);
        SecretRegistry_RegisterValue(cred.RefreshToken);
        result.Status = AuthResolveStatus::Success;
        result.Auth.Token = cred.AccessToken;
        result.Auth.AccountId = cred.AccountId;
        result.ExpiresAtMs = cred.ExpiresAtMs;
        return result;
      }
      return RefreshCodexLocked(arena, provider->Id, authPath, forceRefresh,
                                abort);
    }
    if (cred.Kind == CredentialKind::ApiKey && cred.ApiKey.Length) {
      SecretRegistry_RegisterValue(cred.ApiKey);
      result.Status = AuthResolveStatus::Success;
      result.Auth.Token = cred.ApiKey;
      return result;
    }
  }

  StrView baseUrl = Catalog_ResolveBaseUrl(arena, provider);
  if (provider->Local || provider->AuthKind == ProviderAuthKind::None ||
      Catalog_IsLoopbackUrl(baseUrl)) {
    result.Status = AuthResolveStatus::Success;
    return result;
  }

  result.Error = FormatMissingMessage(arena, provider);
  return result;
}
