#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/application.h"
#include "auth/openai_codex_oauth.h"
#include "auth/resolve.h"
#include "auth/secrets.h"
#include "auth/store.h"
#include "base/arena.h"
#include "base/str.h"
#include "check.h"
#include "llm/catalog.h"
#include "llm/client.h"
#include "llm/wire/wire.h"
#include "tools/exec.h"
#include "tools/fs.h"

namespace {

void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
  _putenv_s(name, value ? value : "");
#else
  if (value)
    setenv(name, value, 1);
  else
    unsetenv(name);
#endif
}

struct FakeStreamState {
  Arena* Mem;
  u32 Calls;
  i32 Statuses[4];
  StrView Bodies[4];
  StrView Errors[4];
  StrView LastAuthHeader;
  StrView LastCustomHeader;
  bool SawRefreshedToken;
};

HttpResult FakeStream(void* user, Arena* arena, const HttpRequest* req,
                      HttpStreamSink sink, volatile i32*) {
  FakeStreamState* st = (FakeStreamState*)user;
  u32 idx = st->Calls < 4 ? st->Calls : 3;
  st->Calls++;

  for (u32 i = 0; i < req->HeaderCount; i++) {
    if (StrView_EqInsensitiveAscii(req->Headers[i].Name, SVL("Authorization"))) {
      st->LastAuthHeader = StrView_Dup(st->Mem, req->Headers[i].Value);
    }
    if (StrView_EqInsensitiveAscii(req->Headers[i].Name, SVL("X-Custom-Hdr"))) {
      st->LastCustomHeader = StrView_Dup(st->Mem, req->Headers[i].Value);
    }
  }

  HttpResult res = {};
  res.Status = st->Statuses[idx];
  if (st->Errors[idx].Length) res.Error = StrView_Dup(arena, st->Errors[idx]);
  if (res.Status >= 200 && res.Status < 300) {
    if (sink.OnData && st->Bodies[idx].Length)
      sink.OnData(sink.User, st->Bodies[idx]);
    res.BodyStarted = true;
  } else {
    res.Body = StrView_Dup(arena, st->Bodies[idx]);
  }
  return res;
}

bool FakeRefresh(void* user, Arena* arena, ProviderAuth* outAuth, StrView*) {
  u32* refreshCalls = (u32*)user;
  (*refreshCalls)++;
  outAuth->Token = StrView_Dup(arena, SVL("sk-refreshed-token"));
  return true;
}

HttpResponse FakeFetch(void*, Arena* arena, const HttpRequest*, volatile i32*) {
  HttpResponse resp = {};
  resp.Status = 200;
  resp.Body = StrView_Dup(arena, SVL("{\"data\":[{\"id\":\"model-a\"},{\"id\":\"model-b\"}]}"));
  return resp;
}

void TestClientStreamingAnd401Refresh() {
  Arena a = ArenaCreate();
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);
  const ProviderEntry* openai = Catalog_FindProvider(&catalog, SVL("openai"));
  CHECK(openai != nullptr);

  FakeStreamState st = {};
  st.Mem = &a;
  st.Statuses[0] = 401;
  st.Bodies[0] = SVL("{\"error\":{\"message\":\"Expired token\"}}");
  st.Statuses[1] = 200;
  st.Bodies[1] = SVL(
      "event: response.output_item.added\n"
      "data: {\"type\":\"response.output_item.added\",\"item\":{\"type\":\"message\",\"id\":\"m1\"}}\n\n"
      "event: response.output_text.delta\n"
      "data: {\"type\":\"response.output_text.delta\",\"delta\":\"Refreshed OK\"}\n\n"
      "event: response.completed\n"
      "data: {\"type\":\"response.completed\",\"response\":{\"status\":\"completed\",\"usage\":{\"input_tokens\":10,\"output_tokens\":5,\"total_tokens\":15}}}\n\n");

  HttpRetryDeps deps = {};
  deps.Transport = FakeStream;
  deps.TransportUser = &st;

  ProviderHeader extraHdr = {SVL("X-Custom-Hdr"), SVL("val-42")};
  u32 refreshCalls = 0;

  LlmClient client = {};
  LlmClient_Init(&client, openai, SVL("https://api.openai.com/v1"), {SVL("sk-stale"), {}});
  client.ExtraHeaders = &extraHdr;
  client.ExtraHeaderCount = 1;
  client.Retry.MaxRetries = 0;
  client.RetryDeps = &deps;
  client.OnUnauthorized = {&refreshCalls, FakeRefresh};
  client.FetchFn = FakeFetch;

  Model model = {};
  model.Id = SVL("gpt-5.4");
  model.Provider = SVL("openai");
  model.Api = WireApi::OpenAIResponses;

  Message userMsg = Message_User(&a, SVL("hello"));
  LlmContext ctx = {};
  ctx.Messages = &userMsg;
  ctx.MessageCount = 1;
  StreamOptions opts = {};
  opts.Auth = {SVL("sk-stale"), {}};
  Message out = {};

  CHECK(LlmClient_Stream(&client, &a, &model, &ctx, &opts, {}, &out));
  CHECK_ALL(st.Calls == 2, refreshCalls == 1,
            StrView_EqCStr(st.LastAuthHeader, "Bearer sk-refreshed-token"),
            StrView_EqCStr(st.LastCustomHeader, "val-42"),
            out.Wire == WireApi::OpenAIResponses,
            out.Content.Count == 1,
            StrView_EqCStr(out.Content.Data[0].Text, "Refreshed OK"));

  st.Calls = 0;
  st.Statuses[0] = 401;
  st.Statuses[1] = 401;
  refreshCalls = 0;
  Message failOut = {};
  CHECK(!LlmClient_Stream(&client, &a, &model, &ctx, &opts, {}, &failOut));
  CHECK_ALL(st.Calls == 2, refreshCalls == 1, failOut.Stop == StopReason::Error);

  st.Calls = 0;
  st.Statuses[0] = 200;
  st.Bodies[0] = st.Bodies[1];
  st.Errors[0] = SVL("Transferred a partial file");
  Message partialErrOut = {};
  CHECK(!LlmClient_Stream(&client, &a, &model, &ctx, &opts, {}, &partialErrOut));
  CHECK_ALL(partialErrOut.Stop == StopReason::Error,
            StrView_EqCStr(partialErrOut.ErrorMessage, "Transferred a partial file"));
  st.Errors[0] = {};

  ProviderModelList listed = LlmClient_ListModels(&a, &client, nullptr);
  CHECK_ALL(listed.Status == ProviderModelListStatus::Success, listed.Count == 2);

  ArenaRelease(&a);
}

void TestAuthPrecedenceAndKeychain() {
  Arena a = ArenaCreate();
  SecretRegistry_ClearForTest();

  const char* authFile = "clippi_client_auth_test.json";
  const char* keychainFile = "clippi_client_keychain_test.json";
  remove(authFile);
  remove(keychainFile);
  SetEnvVar("CLIPPI_KEYCHAIN_FILE", keychainFile);

  CHECK(AuthStore_WriteKeychain(&a, SV(authFile), SVL("test-svc"), SVL("kc-secret-value-999")));
  StrView kcOut = {};
  CHECK(AuthStore_ReadKeychain(&a, SV(authFile), SVL("test-svc"), &kcOut));
  CHECK(StrView_EqCStr(kcOut, "kc-secret-value-999"));

  ProviderEntry p = {};
  p.Id = SVL("custom-p");
  p.Api = WireApi::OpenAICompletions;
  p.BaseUrl = SVL("https://api.example.com/v1");
  p.AuthKind = ProviderAuthKind::ApiKey;
  p.EnvVars[0] = SVL("CLIPPI_TEST_PREC_KEY");
  p.EnvVarCount = 1;

  Credential stored = {};
  stored.ApiKey = SVL("stored-secret-123456");
  CHECK(AuthStore_Write(&a, SV(authFile), p.Id, &stored));
  AuthResolveResult r = Auth_ResolveProvider(&a, &p, SV(authFile), false, nullptr);
  CHECK_ALL(r.Status == AuthResolveStatus::Success,
            StrView_EqCStr(r.Auth.Token, "stored-secret-123456"));

  Credential signedIn = {};
  signedIn.Kind = CredentialKind::OAuth;
  signedIn.AccessToken = SVL("oauth-access-123456");
  signedIn.RefreshToken = SVL("oauth-refresh-123456");
  signedIn.ExpiresAtMs = 9007199254740992ull;
  CHECK(AuthStore_Write(&a, SV(authFile), p.Id, &signedIn));
  r = Auth_ResolveProvider(&a, &p, SV(authFile), false, nullptr);
  CHECK(r.Status == AuthResolveStatus::Success);
  CHECK(StrView_EqCStr(
      SecretRegistry_Redact(&a, SVL("oauth-access-123456 oauth-refresh-123456")),
      "[REDACTED] [REDACTED]"));

  SetEnvVar("CLIPPI_TEST_PREC_KEY", "env-secret-123456");
  r = Auth_ResolveProvider(&a, &p, SV(authFile), false, nullptr);
  CHECK_ALL(r.Status == AuthResolveStatus::Success,
            StrView_EqCStr(r.Auth.Token, "env-secret-123456"),
            SecretRegistry_IsScrubbedEnvName(SVL("CLIPPI_TEST_PREC_KEY")));

  p.ApiKeyRef = {KeyRefKind::Keychain, SVL("test-svc")};
  r = Auth_ResolveProvider(&a, &p, SV(authFile), false, nullptr);
  CHECK_ALL(r.Status == AuthResolveStatus::Success,
            StrView_EqCStr(r.Auth.Token, "kc-secret-value-999"));

  ProviderEntry local = {};
  local.Id = SVL("local-llm");
  local.Api = WireApi::OpenAICompletions;
  local.BaseUrl = SVL("http://127.0.0.1:11434/v1");
  local.AuthKind = ProviderAuthKind::ApiKey;
  r = Auth_ResolveProvider(&a, &local, SV(authFile), false, nullptr);
  CHECK_ALL(r.Status == AuthResolveStatus::Success, r.Auth.Token.Length == 0);

  CHECK(AuthStore_DeleteKeychain(&a, SV(authFile), SVL("test-svc")));
  CHECK(!AuthStore_ReadKeychain(&a, SV(authFile), SVL("test-svc"), &kcOut));

  StrView defaultPath = AuthStore_DefaultPath(&a);
  Credential kcKey = {};
  kcKey.ApiKey = SVL("sk-provider-kc-123");
  CHECK(AuthStore_WriteProvider(&a, defaultPath, SVL("kc-prov"), &kcKey));
  Credential readBack = {};
  CHECK(AuthStore_ReadProvider(&a, defaultPath, SVL("kc-prov"), &readBack));
  CHECK_ALL(readBack.Kind == CredentialKind::ApiKey,
            StrView_EqCStr(readBack.ApiKey, "sk-provider-kc-123"));
  CHECK(AuthStore_DeleteProvider(&a, defaultPath, SVL("kc-prov")));

  Credential kcOAuth = {};
  kcOAuth.Kind = CredentialKind::OAuth;
  kcOAuth.AccessToken = SVL("acc-kc");
  kcOAuth.RefreshToken = SVL("ref-kc");
  kcOAuth.AccountId = SVL("acct-kc");
  kcOAuth.ExpiresAtMs = 2000000000000ull;
  CHECK(AuthStore_WriteProvider(&a, defaultPath, SVL("kc-oauth"), &kcOAuth));
  CHECK(AuthStore_ReadProvider(&a, defaultPath, SVL("kc-oauth"), &readBack));
  CHECK_ALL(readBack.Kind == CredentialKind::OAuth,
            StrView_EqCStr(readBack.AccessToken, "acc-kc"),
            StrView_EqCStr(readBack.RefreshToken, "ref-kc"),
            StrView_EqCStr(readBack.AccountId, "acct-kc"),
            readBack.ExpiresAtMs == 2000000000000ull);
  CHECK(AuthStore_DeleteProvider(&a, defaultPath, SVL("kc-oauth")));

  SetEnvVar("CLIPPI_TEST_PREC_KEY", nullptr);
  SetEnvVar("CLIPPI_KEYCHAIN_FILE", nullptr);
  remove(authFile);
  remove(keychainFile);
  SecretRegistry_ClearForTest();
  ArenaRelease(&a);
}

void TestSecretsRedactionAndEnvScrub() {
  Arena a = ArenaCreate();
  SecretRegistry_ClearForTest();

  SecretRegistry_RegisterValue(SVL("sk-super-secret-value-42"));
  SecretRegistry_RegisterValue(SVL("tiny"));
  StrView redacted = SecretRegistry_Redact(
      &a, SVL("token=sk-super-secret-value-42 tiny ok sk-super-secret-value-42"));
  CHECK_ALL(!StrView_Contains(redacted, "sk-super-secret-value-42"),
            StrView_Contains(redacted, "[REDACTED]"),
            StrView_Contains(redacted, "tiny ok"));

  char longSecret[2001];
  memset(longSecret, 'q', sizeof(longSecret) - 1);
  longSecret[sizeof(longSecret) - 1] = '\0';
  SecretRegistry_RegisterValue(SV(longSecret));
  CHECK(StrView_EqCStr(SecretRegistry_Redact(&a, SV(longSecret)), "[REDACTED]"));

  SecretRegistry_RegisterValue(SVL("12345678"));
  CHECK(StrView_EqCStr(SecretRegistry_Redact(&a, SVL("123456781234567812345678")),
                       "[REDACTED][REDACTED][REDACTED]"));

  u32 unfinished = 0;
  CHECK(StrView_EqCStr(
      SecretRegistry_Redact(&a, SVL("ok sk-super-sec"), &unfinished), "ok "));
  CHECK(unfinished == 12);
  char longRun[4001];
  memset(longRun, 'r', sizeof(longRun) - 1);
  memcpy(longRun, "ghp_", 4);
  longRun[sizeof(longRun) - 1] = '\0';
  SecretRegistry_Redact(&a, SV(longRun), &unfinished);
  CHECK(unfinished == 0);

  SetEnvVar("CLIPPI_SCRUB_TEST_SECRET", "top-secret-env-9999");
  SecretRegistry_RegisterEnvName(SVL("CLIPPI_SCRUB_TEST_SECRET"));

  StrView cmd = StrView_Contains(Exec_ShellLabel(), "PowerShell")
                    ? SVL("Write-Output \"val=$env:CLIPPI_SCRUB_TEST_SECRET\"")
                    : SVL("echo \"val=$CLIPPI_SCRUB_TEST_SECRET\"");
  StrBuf execOut = StrBuf_Make(&a, 256);
  ExecResult execRes = Exec_RunStreaming(
      &a, {}, cmd, 15000, nullptr,
      [](void* user, StrView chunk) {
        StrBuf_Append((StrBuf*)user, chunk);
        return true;
      },
      &execOut);
  StrView outView = StrBuf_View(&execOut);
  CHECK_ALL(execRes.Spawned, execRes.ExitCode == 0,
            !StrView_Contains(outView, "top-secret-env-9999"),
            StrView_Contains(outView, "val="));

  SetEnvVar("CLIPPI_SCRUB_TEST_SECRET", nullptr);
  SecretRegistry_ClearForTest();

  Catalog catalog = {};
  AppCatalog_Init(&catalog, &a, {});
  const char* keys[] = {"OPENAI_API_KEY",    "GOOGLE_API_KEY",
                        "TOGETHER_API_KEY",  "FIREWORKS_API_KEY",
                        "DEEPINFRA_API_KEY", "CEREBRAS_API_KEY",
                        "PERPLEXITY_API_KEY"};
  for (const char* key : keys) CHECK(SecretRegistry_IsScrubbedEnvName(SV(key)));
  SecretRegistry_ClearForTest();
  ArenaRelease(&a);
}

void TestCodexDeviceCodeParsers() {
  Arena a = ArenaCreate();
  OpenAICodexDeviceCode start = OpenAICodexOAuth_ParseDeviceCode(
      &a, 200,
      SVL("{\"device_auth_id\":\"da_123\",\"user_code\":\"ABCD-1234\",\"interval\":\"7\"}"),
      {});
  CHECK_ALL(start.Ok, StrView_EqCStr(start.DeviceAuthId, "da_123"),
            StrView_EqCStr(start.UserCode, "ABCD-1234"),
            start.IntervalSeconds == 7,
            StrView_EqCStr(start.VerificationUrl, OPENAI_CODEX_OAUTH_DEVICE_VERIFY_URL));

  OpenAICodexDevicePoll pending =
      OpenAICodexOAuth_ParseDevicePoll(&a, 403, SVL("{}"), {});
  CHECK(pending.Status == OpenAICodexDevicePollStatus::Pending);

  OpenAICodexDevicePoll ready = OpenAICodexOAuth_ParseDevicePoll(
      &a, 200,
      SVL("{\"authorization_code\":\"ac_99\",\"code_verifier\":\"ver_88\"}"), {});
  CHECK_ALL(ready.Status == OpenAICodexDevicePollStatus::Ready,
            StrView_EqCStr(ready.AuthorizationCode, "ac_99"),
            StrView_EqCStr(ready.CodeVerifier, "ver_88"));

  OpenAICodexDevicePoll failed =
      OpenAICodexOAuth_ParseDevicePoll(&a, 500, SVL("{\"error\":\"server_error\"}"), {});
  CHECK(failed.Status == OpenAICodexDevicePollStatus::Failed);
  ArenaRelease(&a);
}

void TestLargeImageRequest() {
  Arena a = ArenaCreate((usize)64 << 20);
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);
  const ProviderEntry* openai = Catalog_FindProvider(&catalog, SVL("openai"));
  CHECK(openai != nullptr);

  struct CaptureState {
    Arena* Mem;
    bool CaptureBody;
    u64 RequestBodyBytes;
    StrView Body;
  } st = {&a, false, 0, {}};

  HttpRetryDeps deps = {};
  deps.TransportUser = &st;
  deps.Transport = [](void* user, Arena*, const HttpRequest* req,
                      HttpStreamSink sink, volatile i32*) -> HttpResult {
    CaptureState* cap = (CaptureState*)user;
    cap->RequestBodyBytes = req->Body.Length;
    if (cap->CaptureBody) cap->Body = StrView_Dup(cap->Mem, req->Body);
    HttpResult res = {};
    res.Status = 200;
    res.BodyStarted = true;
    StrView sse = SVL(
        "data: {\"choices\":[{\"delta\":{\"content\":\"seen\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n");
    if (sink.OnData) sink.OnData(sink.User, sse);
    return res;
  };

  LlmClient client = {};
  LlmClient_Init(&client, openai, SVL("https://router.huggingface.co/v1"),
                 {SVL("sk-test"), {}});
  client.Retry.MaxRetries = 0;
  client.RetryDeps = &deps;

  Model model = {};
  model.Id = SVL("test-vision");
  model.Provider = SVL("custom");
  model.Api = WireApi::OpenAICompletions;

  const u32 imgB64Len = 4u << 20;
  char* b64 = ArenaPushArray(&a, char, imgB64Len);
  memset(b64, 'A', imgB64Len);
  StrView imgData = {b64, imgB64Len};

  Message userMsg = {};
  userMsg.Kind = Role::User;
  userMsg.Content = Array_Make<Content>(&a, 4);
  Array_Push(&userMsg.Content, Content_Text(SVL("inspect three montages")));
  Array_Push(&userMsg.Content, Content_Image(imgData, SVL("image/png")));
  Array_Push(&userMsg.Content, Content_Image(imgData, SVL("image/png")));
  Array_Push(&userMsg.Content, Content_Image(imgData, SVL("image/png")));

  LlmContext ctx = {};
  ctx.Messages = &userMsg;
  ctx.MessageCount = 1;

  Message out = {};
  bool ok = LlmClient_Stream(&client, &a, &model, &ctx, nullptr, {}, &out);
  CHECK_ALL(ok, st.RequestBodyBytes > (12u << 20),
            out.Content.Count == 1,
            StrView_EqCStr(out.Content.Data[0].Text, "seen"));

  st.CaptureBody = true;
  model.Vision = ModelVision::Unsupported;
  Message out2 = {};
  CHECK(LlmClient_Stream(&client, &a, &model, &ctx, nullptr, {}, &out2));
  CHECK_ALL(StrView_Contains(st.Body,
                             "[image omitted: model does not support image input]"),
            !StrView_Contains(st.Body, "image_url"),
            !StrView_Contains(st.Body, "data:image/png"));
  ArenaRelease(&a);
}

void TestCodexClientVersionResolutionAndListModels401() {
  Arena a = ArenaCreate();
  const char* root = "clippi_codex_version_cache_test";
  Fs_RemoveTree(&a, SV(root));

  struct NpmFetchState {
    u32 Calls;
    i32 Status;
    StrView Body;
  } npm = {0, 200, SVL("{\"version\":\"0.199.2\"}")};

  auto fakeNpm = [](void* user, Arena* arena, const HttpRequest* req,
                    volatile i32*) -> HttpResponse {
    NpmFetchState* st = (NpmFetchState*)user;
    st->Calls++;
    HttpResponse resp = {};
    if (StrView_EqCStr(req->Url, "https://registry.npmjs.org/@openai/codex/latest")) {
      resp.Status = st->Status;
      resp.Body = StrView_Dup(arena, st->Body);
    }
    return resp;
  };

  StrView v1 = LlmClient_ResolveCodexClientVersion(&a, SV(root), fakeNpm, &npm, nullptr);
  CHECK_ALL(StrView_EqCStr(v1, "0.199.2"), npm.Calls == 1);

  npm.Body = SVL("{\"version\":\"0.250.0\"}");
  StrView v2 = LlmClient_ResolveCodexClientVersion(&a, SV(root), fakeNpm, &npm, nullptr);
  CHECK_ALL(StrView_EqCStr(v2, "0.199.2"), npm.Calls == 1);

  Fs_RemoveTree(&a, SV(root));
  npm.Calls = 0;
  npm.Status = 500;
  npm.Body = {};
  StrView fallback =
      LlmClient_ResolveCodexClientVersion(&a, SV(root), fakeNpm, &npm, nullptr);
  CHECK_ALL(StrView_EqCStr(fallback, WIRE_CODEX_CLIENT_VERSION), npm.Calls == 1);

  npm.Calls = 0;
  npm.Status = 200;
  npm.Body = SVL("{\"version\":\"0.100.0\"}");
  StrView floorWins =
      LlmClient_ResolveCodexClientVersion(&a, SV(root), fakeNpm, &npm, nullptr);
  CHECK_ALL(StrView_EqCStr(floorWins, WIRE_CODEX_CLIENT_VERSION), npm.Calls == 1);

  struct CodexModelsState {
    Arena* Mem;
    u32 Calls;
    StrView LastUrl;
    StrView LastAuth;
  } codexSt = {&a, 0, {}, {}};

  auto fakeCodexModels = [](void* user, Arena* arena, const HttpRequest* req,
                            volatile i32*) -> HttpResponse {
    CodexModelsState* st = (CodexModelsState*)user;
    st->Calls++;
    st->LastUrl = StrView_Dup(st->Mem, req->Url);
    for (u32 i = 0; i < req->HeaderCount; i++) {
      if (StrView_EqInsensitiveAscii(req->Headers[i].Name, SVL("authorization")))
        st->LastAuth = StrView_Dup(st->Mem, req->Headers[i].Value);
    }
    HttpResponse resp = {};
    if (st->Calls == 1) {
      resp.Status = 401;
      resp.Body = StrView_Dup(arena, SVL("{\"error\":{\"message\":\"expired\"}}"));
    } else {
      resp.Status = 200;
      resp.Body = StrView_Dup(
          arena, SVL("{\"models\":[{\"slug\":\"gpt-6.1\",\"display_name\":\"GPT-6.1\","
                     "\"visibility\":\"list\",\"priority\":1}]}"));
    }
    return resp;
  };

  u32 refreshCalls = 0;
  auto refreshWithAccount = [](void* user, Arena* arena, ProviderAuth* outAuth,
                               StrView*) -> bool {
    u32* calls = (u32*)user;
    (*calls)++;
    outAuth->Token = StrView_Dup(arena, SVL("fresh-codex-token"));
    outAuth->AccountId = StrView_Dup(arena, SVL("acct-9"));
    return true;
  };

  Catalog catalog = {};
  Catalog_Init(&catalog, &a);
  const ProviderEntry* codex = Catalog_FindProvider(&catalog, SVL("openai-codex"));
  CHECK(codex != nullptr);

  LlmClient client = {};
  LlmClient_Init(&client, codex, SVL("https://chatgpt.com/backend-api"),
                 {SVL("stale-token"), SVL("acct-9")});
  client.CodexClientVersion = SVL("0.199.2");
  client.FetchFn = fakeCodexModels;
  client.FetchUser = &codexSt;
  client.OnUnauthorized = {&refreshCalls, refreshWithAccount};

  ProviderModelList listed = LlmClient_ListModels(&a, &client, nullptr);
  CHECK_ALL(listed.Status == ProviderModelListStatus::Success,
            listed.Count == 1,
            codexSt.Calls == 2,
            refreshCalls == 1,
            StrView_EqCStr(
                codexSt.LastUrl,
                "https://chatgpt.com/backend-api/codex/models?client_version=0.199.2"),
            StrView_EqCStr(codexSt.LastAuth, "Bearer fresh-codex-token"));

  Fs_RemoveTree(&a, SV(root));
  ArenaRelease(&a);
}

void TestContextOverflowReachesTheMessage() {
  Arena a = ArenaCreate((usize)4 << 20);
  FakeStreamState st = {};
  st.Mem = &a;
  st.Statuses[0] = 400;
  st.Bodies[0] = SVL(
      "{\"error\":{\"message\":\"prompt is too long: 500 tokens > 429 maximum\"}}");
  st.Statuses[1] = 200;
  st.Bodies[1] = SVL(
      "data: {\"error\":{\"code\":400,\"message\":\"maximum context length is 8 tokens\"}}\n\n");
  st.Statuses[2] = 400;
  st.Bodies[2] = SVL("{\"error\":{\"message\":\"bad request\"}}");
  HttpRetryDeps deps = {};
  deps.Transport = FakeStream;
  deps.TransportUser = &st;
  LlmClient client = {};
  LlmClient_Init(&client, nullptr, SVL("http://localhost/v1"), {});
  client.Api = WireApi::OpenAICompletions;
  client.Retry.MaxRetries = 0;
  client.RetryDeps = &deps;
  Model model = {};
  model.Id = SVL("m");
  Message prompt = Message_User(&a, SVL("hi"));
  LlmContext context = {};
  context.Messages = &prompt;
  context.MessageCount = 1;
  static const bool kExpected[] = {true, true, false};
  for (bool expected : kExpected) {
    Message out = {};
    CHECK(!LlmClient_Stream(&client, &a, &model, &context, nullptr, {}, &out));
    CHECK_ALL(out.Stop == StopReason::Error, out.ContextOverflow == expected);
  }
  CHECK(st.Calls == 3);
  ArenaRelease(&a);
}

}

void TestLlmClient() {
  TestClientStreamingAnd401Refresh();
  TestAuthPrecedenceAndKeychain();
  TestSecretsRedactionAndEnvScrub();
  TestCodexDeviceCodeParsers();
  TestLargeImageRequest();
  TestContextOverflowReachesTheMessage();
  TestCodexClientVersionResolutionAndListModels401();
}
