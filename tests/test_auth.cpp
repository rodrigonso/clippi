#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <errno.h>
#include <unistd.h>
#endif

#include "auth/openai_codex_oauth.h"
#include "auth/resolve.h"
#include "auth/store.h"
#include "base/arena.h"
#include "base/config_file.h"
#include "base/str.h"
#include "base/thread.h"
#include "check.h"
#include "crypto/base64.h"

static void SetTestEnv(const char* name, const char* value) {
#if defined(_WIN32)
  _putenv_s(name, value ? value : "");
#else
  if (value)
    setenv(name, value, 1);
  else
    unsetenv(name);
#endif
}

static void TestStore() {
  Arena a = ArenaCreate();
  StrView path = SVL("clippi_auth_test.json");
  remove("clippi_auth_test.json");

  Credential key = {};
  key.ApiKey = SVL("sk-test-123");
  CHECK(AuthStore_Write(&a, path, SVL("provider-a"), &key));

  Credential read = {};
  CHECK(AuthStore_Read(&a, path, SVL("provider-a"), &read));
  CHECK(StrView_EqCStr(read.ApiKey, "sk-test-123"));
  CHECK(StrView_EqCStr(Auth_ResolveToken(&a, path, SVL("provider-a"), nullptr),
                       "sk-test-123"));

  Credential other = {};
  other.ApiKey = SVL("sk-other");
  CHECK(AuthStore_Write(&a, path, SVL("anthropic"), &other));
  CHECK(AuthStore_Read(&a, path, SVL("provider-a"), &read));
  CHECK(StrView_EqCStr(read.ApiKey, "sk-test-123"));
  CHECK(Auth_ResolveToken(&a, path, SVL("nope"), nullptr).Length == 0);

  Credential replacement = {};
  replacement.ApiKey = SVL("sk-replaced");
  CHECK(AuthStore_Write(&a, path, SVL("provider-a"), &replacement));
  CHECK(AuthStore_Read(&a, path, SVL("provider-a"), &read));
  CHECK(StrView_EqCStr(read.ApiKey, "sk-replaced"));

  CHECK(AuthStore_Delete(&a, path, SVL("provider-a")));
  Credential gone = {};
  CHECK(!AuthStore_Read(&a, path, SVL("provider-a"), &gone));
  CHECK(AuthStore_Read(&a, path, SVL("anthropic"), &read));
  CHECK(StrView_EqCStr(read.ApiKey, "sk-other"));

  CHECK(ConfigFile_WriteAtomic(
      &a, path, SVL("{\"openai\":{\"type\":\"oauth\",\"access\":\"tok\"}}")));
  CHECK(!AuthStore_Read(&a, path, SVL("openai"), &gone));
  CHECK(Auth_ResolveToken(&a, path, SVL("openai"), nullptr).Length == 0);

  remove("clippi_auth_test.json");
  ArenaRelease(&a);
}

static void TestOAuthStore() {
  Arena a = ArenaCreate();
  StrView path = SVL("clippi_auth_oauth_test.json");
  remove("clippi_auth_oauth_test.json");

  Credential signedIn = {};
  signedIn.Kind = CredentialKind::OAuth;
  signedIn.AccessToken = SVL("acc\"ess");
  signedIn.RefreshToken = SVL("refresh-1");
  signedIn.AccountId = SVL("acct-1");
  signedIn.ExpiresAtMs = 1700000000123;
  CHECK(AuthStore_Write(&a, path, SVL("openai-codex"), &signedIn));
  StrView content = {};
  CHECK(ConfigFile_ReadAll(&a, path, &content) == ConfigFileReadResult::Success);
  CHECK(StrView_EqCStr(content,
                       "{\"openai-codex\":{\"type\":\"oauth\",\"access\":\"acc\\\"ess\","
                       "\"refresh\":\"refresh-1\",\"expires\":1700000000123,"
                       "\"accountId\":\"acct-1\"}}"));

  Credential read = {};
  CHECK(AuthStore_Read(&a, path, SVL("openai-codex"), &read));
  CHECK_ALL(read.Kind == CredentialKind::OAuth,
            StrView_EqCStr(read.AccessToken, "acc\"ess"),
            StrView_EqCStr(read.RefreshToken, "refresh-1"),
            StrView_EqCStr(read.AccountId, "acct-1"),
            read.ExpiresAtMs == 1700000000123, read.ApiKey.Length == 0);
  CHECK(Auth_ResolveToken(&a, path, SVL("openai-codex"), nullptr).Length == 0);

  Credential key = {};
  key.ApiKey = SVL("sk-key");
  CHECK(AuthStore_Write(&a, path, SVL("openrouter"), &key));
  Credential noAccount = signedIn;
  noAccount.AccountId = {};
  noAccount.ExpiresAtMs = 9007199254740992ull;
  CHECK(AuthStore_Write(&a, path, SVL("openai-codex"), &noAccount));
  CHECK(AuthStore_Read(&a, path, SVL("openai-codex"), &read));
  CHECK_ALL(read.AccountId.Length == 0, read.ExpiresAtMs == 9007199254740992ull);
  CHECK(AuthStore_Read(&a, path, SVL("openrouter"), &read));
  CHECK(StrView_EqCStr(read.ApiKey, "sk-key"));

  Credential unwritable = signedIn;
  unwritable.ExpiresAtMs = 9007199254740993ull;
  CHECK(!AuthStore_Write(&a, path, SVL("openai-codex"), &unwritable));
  unwritable = signedIn;
  unwritable.AccessToken = {};
  CHECK(!AuthStore_Write(&a, path, SVL("openai-codex"), &unwritable));
  unwritable = signedIn;
  unwritable.RefreshToken = {};
  CHECK(!AuthStore_Write(&a, path, SVL("openai-codex"), &unwritable));
  CHECK(AuthStore_Read(&a, path, SVL("openai-codex"), &read));
  CHECK(read.ExpiresAtMs == 9007199254740992ull);

  remove("clippi_auth_oauth_test.json");
  ArenaReleaseSecure(&a);
}

static void TestStoreFailurePreservesContent() {
  Arena arena = ArenaCreate();
  StrView path = SVL("clippi_auth_failure_test.json");
  Credential replacement = {};
  replacement.ApiKey = SVL("synthetic-replacement");
  const StrView invalidStores[] = {
      SVL(""), SVL("{"), SVL("{ \r\n\t"), SVL("[]"), SVL("null"),
      SVL("{\"other\":{"),
      SVL("{\"other\":{\"type\":\"api_key\",\"key\":\"synthetic-old\"}},"),
      SVL("{\"other\":{\"type\":\"api_key\",\"key\":\"synthetic-old\"},"),
      SVL("{\"other\":{\"type\":\"api_key\",\"key\":\"synthetic\nold\"}}"),
      SVL("{\"other\":{\"type\":\"api_key\",\"key\":\"synthetic\\qold\"}}"),
      SVL("{\"other\":{\"type\":\"api_key\",\"key\":42}}"),
      SVL("{\"other\":{\"type\":\"api_key\",\"key\":\"a\",\"key\":\"b\"}}"),
      SVL("{\"other\":{\"type\":\"api_key\",\"key\":\"a\",\"extra\":\"preserve\"}}"),
      SVL("{\"other\":{\"type\":\"unsupported\",\"key\":\"synthetic-old\"}}"),
      SVL("{\"other\":{\"type\":\"api_key\",\"key\":\"a\"},\"other\":{\"type\":\"api_key\",\"key\":\"b\"}}"),
      SVL("{\"other\":{\"type\":\"oauth\",\"access\":\"a\",\"refresh\":\"r\",\"expires\":1,\"extra\":true}}"),
      SVL("{\"other\":{\"type\":\"oauth\",\"access\":\"a\",\"refresh\":\"r\",\"expires\":1.5}}"),
      SVL("{\"other\":{\"type\":\"oauth\",\"access\":\"a\",\"refresh\":\"r\",\"expires\":-1}}"),
      SVL("{\"other\":{\"type\":\"oauth\",\"access\":\"a\",\"refresh\":\"r\",\"expires\":\"1\"}}"),
      SVL("{\"other\":{\"type\":\"oauth\",\"access\":\"a\",\"refresh\":\"r\",\"expires\":1e300}}"),
      SVL("{\"other\":{\"type\":\"oauth\",\"access\":\"a\",\"expires\":1}}"),
      SVL("{\"other\":{\"type\":\"oauth\",\"access\":\"\",\"refresh\":\"r\",\"expires\":1}}"),
      SVL("{\"other\":{\"type\":\"oauth\",\"access\":\"a\",\"refresh\":\"r\",\"expires\":1,\"accountId\":7}}"),
      SVL("{\"openrouter\":{\"type\":\"api_key\",\"key\":\"synthetic-old\"},\"other\":false}")};
  for (StrView content : invalidStores) {
    CHECK(ConfigFile_WriteAtomic(&arena, path, content));
    CHECK(!AuthStore_Write(&arena, path, SVL("openrouter"), &replacement));
    CHECK(!AuthStore_Delete(&arena, path, SVL("openrouter")));
    StrView after = {};
    CHECK(ConfigFile_ReadAll(&arena, path, &after) == ConfigFileReadResult::Success);
    CHECK(StrView_Eq(after, content));
  }
  Credential usable = {};
  CHECK(AuthStore_Read(&arena, path, SVL("openrouter"), &usable));
  CHECK(StrView_EqCStr(usable.ApiKey, "synthetic-old"));
  StrView complete = SVL("{\"openrouter\":{\"type\":\"api_key\",\"key\":\"synthetic-old\"}}");
  for (u32 length = 0; length < complete.Length; length++) {
    StrView truncated = {complete.Data, length};
    CHECK(ConfigFile_WriteAtomic(&arena, path, truncated));
    CHECK(!AuthStore_Write(&arena, path, SVL("openrouter"), &replacement));
    CHECK(!AuthStore_Delete(&arena, path, SVL("openrouter")));
    CHECK(!AuthStore_Read(&arena, path, SVL("openrouter"), &usable));
    StrView after = {};
    CHECK(ConfigFile_ReadAll(&arena, path, &after) == ConfigFileReadResult::Success);
    CHECK(StrView_Eq(after, truncated));
  }
  remove("clippi_auth_failure_test.json");
  CHECK(AuthStore_Write(&arena, path, SVL("openrouter"), &replacement));
  CHECK(AuthStore_Read(&arena, path, SVL("openrouter"), &usable));
  CHECK(StrView_Eq(usable.ApiKey, replacement.ApiKey));
  remove("clippi_auth_failure_test.json");
  ArenaReleaseSecure(&arena);
}

static void TestResolve() {
  Arena a = ArenaCreate();
  StrView path = SVL("clippi_auth_resolve_test.json");
  remove("clippi_auth_resolve_test.json");

  CHECK(Auth_ResolveToken(&a, path, SVL("provider-a"), nullptr).Length == 0);

  Credential key = {};
  key.ApiKey = SVL("sk-stored");
  CHECK(AuthStore_Write(&a, path, SVL("provider-a"), &key));
  CHECK(StrView_EqCStr(
      Auth_ResolveToken(&a, path, SVL("provider-a"), "CLIPPI_TEST_AUTH_KEY"),
      "sk-stored"));

  SetTestEnv("CLIPPI_TEST_AUTH_KEY", "env-key");
  CHECK(StrView_EqCStr(
      Auth_ResolveToken(&a, path, SVL("provider-a"), "CLIPPI_TEST_AUTH_KEY"),
      "env-key"));

  CHECK(AuthStore_Delete(&a, path, SVL("provider-a")));
  SetTestEnv("CLIPPI_TEST_AUTH_KEY", nullptr);
  CHECK(Auth_ResolveToken(&a, path, SVL("provider-a"), "CLIPPI_TEST_AUTH_KEY")
            .Length == 0);

  remove("clippi_auth_resolve_test.json");
  ArenaRelease(&a);
}

static void TestTokenCache() {
  Arena a = ArenaCreate();
  AuthTokenCache cache = {};
  StrView cached = {};

  CHECK(!AuthTokenCache_Get(&cache, SVL("provider-a"), &cached));

  char source[] = "cached-key";
  CHECK(AuthTokenCache_Store(&a, &cache, SVL("provider-a"), SV(source)));
  source[0] = 'X';
  CHECK(AuthTokenCache_Get(&cache, SVL("provider-a"), &cached));
  CHECK(StrView_EqCStr(cached, "cached-key"));
  StrView previous = cached;

  CHECK(!AuthTokenCache_Get(&cache, SVL("anthropic"), &cached));
  CHECK(AuthTokenCache_Store(&a, &cache, SVL("anthropic"), SVL("other-key")));
  for (u32 i = 0; i < previous.Length; i++) CHECK(previous.Data[i] == 0);
  CHECK(!AuthTokenCache_Get(&cache, SVL("provider-a"), &cached));
  CHECK(AuthTokenCache_Get(&cache, SVL("anthropic"), &cached));
  CHECK(StrView_EqCStr(cached, "other-key"));

  CHECK(!AuthTokenCache_Store(&a, &cache, SVL("anthropic"), StrView{}));
  CHECK(!AuthTokenCache_Store(&a, &cache, StrView{}, SVL("key")));

  CHECK(AuthTokenCache_Store(&a, &cache, SVL("openai-codex"), SVL("access"),
                             SVL("acct-1"), 1234));
  CHECK(AuthTokenCache_Get(&cache, SVL("openai-codex"), &cached));
  CHECK_ALL(StrView_EqCStr(cached, "access"),
            StrView_EqCStr(cache.AccountId, "acct-1"), cache.ExpiresAtMs == 1234);
  CHECK(AuthTokenCache_Store(&a, &cache, SVL("anthropic"), SVL("other-key")));
  CHECK_ALL(cache.AccountId.Length == 0, cache.ExpiresAtMs == 0);
  CHECK(AuthTokenCache_Get(&cache, SVL("anthropic"), &cached));

  previous = cached;
  AuthTokenCache_Invalidate(&cache);
  for (u32 i = 0; i < previous.Length; i++) CHECK(previous.Data[i] == 0);
  CHECK(!AuthTokenCache_Get(&cache, SVL("anthropic"), &cached));

  ArenaRelease(&a);
}

static StrView FakeJwt(Arena* a, const char* claims) {
  StrBuf jwt = StrBuf_Make(a, 256);
  StrBuf_AppendCStr(&jwt, "eyJhbGciOiJub25lIn0.");
  StrBuf_Append(&jwt, Base64UrlEncode(a, (const byte*)claims, (u32)strlen(claims)));
  StrBuf_AppendCStr(&jwt, ".sig");
  return StrBuf_View(&jwt);
}

static StrView TokenBody(Arena* a, StrView access, const char* rest) {
  StrBuf body = StrBuf_Make(a, 256);
  StrBuf_AppendCStr(&body, "{\"access_token\":\"");
  StrBuf_Append(&body, access);
  StrBuf_AppendChar(&body, '"');
  StrBuf_AppendCStr(&body, rest);
  StrBuf_AppendChar(&body, '}');
  return StrBuf_View(&body);
}

static void TestCodexOAuth() {
  Arena a = ArenaCreate();
  CHECK(StrView_EqCStr(OpenAICodexOAuth_RefreshBody(&a, SVL("r+1")),
                       "grant_type=refresh_token&refresh_token=r%2B1"
                       "&client_id=" OPENAI_CODEX_OAUTH_CLIENT_ID));

  StrView access = FakeJwt(
      &a, "{\"exp\":2000000000,\"https://api.openai.com/auth\":"
          "{\"chatgpt_account_id\":\"acct-1\"}}");
  CHECK_ALL(StrView_EqCStr(OpenAICodexOAuth_AccountId(&a, access), "acct-1"),
            OpenAICodexOAuth_TokenExpiry(&a, access) == 2000000000000ull,
            OpenAICodexOAuth_AccountId(&a, SVL("not-a-jwt")).Length == 0,
            OpenAICodexOAuth_TokenExpiry(&a, SVL("a.!!.c")) == 0);

  const u64 now = 1700000000000ull;
  OpenAICodexTokens fresh = OpenAICodexOAuth_ParseTokens(
      &a, 200, TokenBody(&a, access, ",\"refresh_token\":\"r2\",\"expires_in\":3600"),
      StrView{}, StrView{}, now);
  CHECK_ALL(fresh.Ok, StrView_Eq(fresh.Access, access),
            StrView_EqCStr(fresh.Refresh, "r2"), StrView_EqCStr(fresh.AccountId, "acct-1"),
            fresh.ExpiresAtMs == now + 3600000);

  OpenAICodexTokens kept =
      OpenAICodexOAuth_ParseTokens(&a, 200, TokenBody(&a, access, ""), StrView{},
                                   SVL("r1"), now);
  CHECK_ALL(kept.Ok, StrView_EqCStr(kept.Refresh, "r1"),
            kept.ExpiresAtMs == 2000000000000ull);
  CHECK(StrView_EqCStr(OpenAICodexOAuth_ParseTokens(&a, 200, TokenBody(&a, access, ""),
                                                    StrView{}, StrView{}, now)
                           .Error,
                       "the response did not contain a refresh token"));

  StrView noAccount = FakeJwt(&a, "{\"exp\":2000000000}");
  OpenAICodexTokens anonymous = OpenAICodexOAuth_ParseTokens(
      &a, 200, TokenBody(&a, noAccount, ",\"refresh_token\":\"r\""), StrView{},
      StrView{}, now);
  CHECK_ALL(!anonymous.Ok, StrView_EqCStr(anonymous.Error,
                                          "the access token does not identify a "
                                          "ChatGPT account"));
  StrView noExpiry = FakeJwt(
      &a, "{\"https://api.openai.com/auth\":{\"chatgpt_account_id\":\"acct-1\"}}");
  CHECK(StrView_EqCStr(
      OpenAICodexOAuth_ParseTokens(&a, 200, TokenBody(&a, noExpiry, ",\"refresh_token\":\"r\""),
                                   StrView{}, StrView{}, now)
          .Error,
      "the response did not say when the token expires"));
  CHECK(StrView_EqCStr(
      OpenAICodexOAuth_ParseTokens(&a, 200, SVL("{}"), StrView{}, SVL("r"), now).Error,
      "the response did not contain an access token"));

  CHECK(StrView_EqCStr(
      OpenAICodexOAuth_ParseTokens(
          &a, 400,
          SVL("{\"error\":\"invalid_grant\",\"error_description\":\"Refresh token expired\"}"),
          StrView{}, SVL("r"), now)
          .Error,
      "HTTP 400: Refresh token expired"));
  CHECK(StrView_EqCStr(
      OpenAICodexOAuth_ParseTokens(&a, 401,
                                   SVL("{\"error\":{\"message\":\"Bad token\",\"code\":\"x\"}}"),
                                   StrView{}, StrView{}, now)
          .Error,
      "HTTP 401: Bad token"));
  CHECK(StrView_EqCStr(
      OpenAICodexOAuth_ParseTokens(&a, 400, SVL("{\"error\":\"invalid_grant\"}"), StrView{},
                                   StrView{}, now)
          .Error,
      "HTTP 400: invalid_grant"));
  CHECK(StrView_EqCStr(
      OpenAICodexOAuth_ParseTokens(&a, 502, SVL("<html>"), StrView{}, StrView{}, now).Error,
      "HTTP 502"));
  CHECK(StrView_EqCStr(OpenAICodexOAuth_ParseTokens(&a, -1, StrView{}, SVL("timed out"),
                                                    StrView{}, now)
                           .Error,
                       "timed out"));
  CHECK(StrView_EqCStr(
      OpenAICodexOAuth_ParseTokens(&a, -1, StrView{}, StrView{}, StrView{}, now).Error,
      "the request failed"));

  StrView decoded = {};
  CHECK(Base64UrlDecode(&a, SVL("aGk_Pz4-"), &decoded));
  CHECK(StrView_EqCStr(decoded, "hi?\?>>"));
  CHECK(Base64UrlDecode(&a, SVL("aGk="), &decoded));
  CHECK(StrView_EqCStr(decoded, "hi"));
  CHECK(!Base64UrlDecode(&a, SVL("a"), &decoded));
  CHECK(!Base64UrlDecode(&a, SVL("a.bc"), &decoded));
  ArenaRelease(&a);
}

#if defined(_WIN32)
struct StoreWriter {
  StrView Path;
  volatile i32 Done;
  bool Saved;
};

static void WriteWhileLocked(void* user) {
  StoreWriter* writer = (StoreWriter*)user;
  Arena arena = ArenaCreate();
  Credential key = {};
  key.ApiKey = SVL("sk-login");
  writer->Saved = AuthStore_Write(&arena, writer->Path, SVL("openrouter"), &key);
  ArenaRelease(&arena);
  Atomic_StoreI32(&writer->Done, 1);
}
#endif

static void TestStoreLock() {
#if defined(_WIN32)
  Arena a = ArenaCreate();
  StrView path = SVL("clippi_auth_lock_test.json");
  remove("clippi_auth_lock_test.json");

  AuthStoreLock held = {};
  CHECK(AuthStore_Lock(&a, path, 0, nullptr, &held));
  StoreWriter writer = {path, 0, false};
  Thread thread = {};
  CHECK(Thread_Start(&thread, WriteWhileLocked, &writer));
  Credential rotated = {};
  rotated.Kind = CredentialKind::OAuth;
  rotated.AccessToken = SVL("access-2");
  rotated.RefreshToken = SVL("refresh-2");
  rotated.ExpiresAtMs = 1700000000000;
  Sleep_Ms(200);
  CHECK(!Atomic_LoadI32(&writer.Done));
  CHECK(AuthStore_WriteLocked(&a, &held, path, SVL("openai-codex"), &rotated));
  AuthStore_Unlock(&held);
  Thread_Join(&thread);

  Credential read = {};
  CHECK(writer.Saved);
  CHECK(AuthStore_Read(&a, path, SVL("openai-codex"), &read));
  CHECK(StrView_EqCStr(read.RefreshToken, "refresh-2"));
  CHECK(AuthStore_Read(&a, path, SVL("openrouter"), &read));
  CHECK(StrView_EqCStr(read.ApiKey, "sk-login"));
  CHECK(!AuthStore_WriteLocked(&a, &held, path, SVL("openai-codex"), &rotated));

  remove("clippi_auth_lock_test.json");
  ArenaReleaseSecure(&a);
#endif
}

static void TestSecurityAddCommand() {
  Arena a = ArenaCreate();
  CHECK(StrView_EqCStr(
      AuthStore_SecurityAddCommand(&a, SVL("my \"caf\xC3\xA9\"\\x"),
                                   SVL(" {\"k\":\"a\\nb\"} it's $HOME ")),
      "add-generic-password -U -s clippi -a \"my \\\"caf\xC3\xA9\\\"\\\\x\" "
      "-w \" {\\\"k\\\":\\\"a\\\\nb\\\"} it's $HOME \"\n"));

  const StrView unsafeSecrets[] = {SVL("a\nb"), SVL("a\rb"), SVL("a\tb"),
                                   SVL("a\0b"), SVL("a\x7F"), SVL("caf\xC3\xA9")};
  for (StrView secret : unsafeSecrets)
    CHECK(!AuthStore_SecurityAddCommand(&a, SVL("n"), secret).Length);
  CHECK(!AuthStore_SecurityAddCommand(&a, SVL("n\nhelp"), SVL("s")).Length);

  char token[4096];
  memset(token, 'x', sizeof(token));
  u32 longest = 4096 - AuthStore_SecurityAddCommand(&a, SVL("n"), SVL("s")).Length;
  CHECK(longest > 4000);
  CHECK(AuthStore_SecurityAddCommand(&a, SVL("n"), StrView{token, longest}).Length == 4095);
  CHECK(!AuthStore_SecurityAddCommand(&a, SVL("n"), StrView{token, longest + 1}).Length);
  token[0] = '"';
  CHECK(!AuthStore_SecurityAddCommand(&a, SVL("n"), StrView{token, longest}).Length);
  ArenaRelease(&a);
}

#if defined(__APPLE__) || defined(__linux__)
static void TestKeychainDoesNotLeakStdio() {
  Arena a = ArenaCreate();
  const char* prevOverride = getenv("CLIPPI_KEYCHAIN_FILE");
  StrView savedOverride =
      prevOverride ? StrView_Dup(&a, SV(prevOverride)) : StrView{};
  SetTestEnv("CLIPPI_KEYCHAIN_FILE", nullptr);

  fflush(stdout);
  fflush(stderr);
  int pipefd[2];
  bool pipeOk = pipe(pipefd) == 0;
  CHECK(pipeOk);
  int savedOut = pipeOk ? dup(STDOUT_FILENO) : -1;
  int savedErr = pipeOk ? dup(STDERR_FILENO) : -1;
  CHECK(savedOut >= 0);
  CHECK(savedErr >= 0);

  if (pipeOk && savedOut >= 0 && savedErr >= 0) {
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[1]);

    StrView secret = {};
    StrView missingName = SVL("clippi-test-missing-keychain-entry-9f8e7d6c");
    bool readOk = AuthStore_ReadKeychain(&a, StrView{}, missingName, &secret);
    bool deleteOk = AuthStore_DeleteKeychain(&a, StrView{}, missingName);

    dup2(savedOut, STDOUT_FILENO);
    dup2(savedErr, STDERR_FILENO);
    close(savedOut);
    close(savedErr);

    char buf[256];
    ssize_t leaked = 0;
    do {
      leaked = read(pipefd[0], buf, sizeof(buf));
    } while (leaked < 0 && errno == EINTR);
    close(pipefd[0]);

    CHECK(!readOk);
    CHECK(!deleteOk);
    CHECK(leaked == 0);
  } else {
    if (savedOut >= 0) close(savedOut);
    if (savedErr >= 0) close(savedErr);
    if (pipeOk) {
      close(pipefd[0]);
      close(pipefd[1]);
    }
  }

  if (savedOverride.Length) {
    SetTestEnv("CLIPPI_KEYCHAIN_FILE", StrView_DupCStr(&a, savedOverride));
  }
  ArenaRelease(&a);
}
#endif

void TestAuth() {
  TestStore();
  TestOAuthStore();
  TestStoreFailurePreservesContent();
  TestStoreLock();
  TestResolve();
  TestTokenCache();
  TestCodexOAuth();
  TestSecurityAddCommand();
#if defined(__APPLE__) || defined(__linux__)
  TestKeychainDoesNotLeakStdio();
#endif
}
