#include "llm/client.h"

#include "base/config_file.h"
#include "base/thread.h"
#include "json/json.h"
#include "llm/sse.h"
#include "llm/wire/wire.h"
#include "tools/fs.h"

namespace {

constexpr u64 CODEX_VERSION_CACHE_TTL_MS = 24ull * 60ull * 60ull * 1000ull;

bool ParseCodexSemver(StrView s, u32 out[3]) {
  if (!s.Length || s.Length > 32) return false;
  u32 part = 0;
  u32 value = 0;
  u32 digits = 0;
  for (u32 i = 0; i < s.Length; i++) {
    char c = s.Data[i];
    if (c >= '0' && c <= '9') {
      value = value * 10u + (u32)(c - '0');
      if (value > 999999u) return false;
      digits++;
    } else if (c == '.') {
      if (!digits || part >= 2) return false;
      out[part++] = value;
      value = 0;
      digits = 0;
    } else {
      return false;
    }
  }
  if (!digits || part != 2) return false;
  out[2] = value;
  return true;
}

bool IsNewerSemver(const u32 a[3], const u32 b[3]) {
  for (u32 i = 0; i < 3; i++) {
    if (a[i] != b[i]) return a[i] > b[i];
  }
  return false;
}

StrView CodexVersionCachePath(Arena* arena, StrView dataRoot) {
  StrBuf path = StrBuf_Make(arena, dataRoot.Length + 40);
  StrBuf_Append(&path, dataRoot);
  if (path.Length && path.Data[path.Length - 1] != '/' &&
      path.Data[path.Length - 1] != '\\')
    StrBuf_AppendChar(&path, '/');
  StrBuf_AppendCStr(&path, "models/codex-client-version.json");
  return StrBuf_View(&path);
}

u32 MergeHeaders(Arena* arena, const WireHeader* base, u32 baseCount,
                 const ProviderHeader* extra, u32 extraCount,
                 HttpHeader** out) {
  u32 maxCount = baseCount + extraCount;
  if (!maxCount) {
    *out = nullptr;
    return 0;
  }
  HttpHeader* merged = ArenaPushArray(arena, HttpHeader, maxCount);
  u32 count = 0;
  for (u32 i = 0; i < baseCount; i++) {
    merged[count++] = HttpHeader{base[i].Name, base[i].Value};
  }
  for (u32 i = 0; i < extraCount; i++) {
    if (!extra[i].Name.Length) continue;
    bool replaced = false;
    for (u32 j = 0; j < count; j++) {
      if (StrView_EqInsensitiveAscii(merged[j].Name, extra[i].Name)) {
        merged[j].Value = extra[i].Value;
        replaced = true;
        break;
      }
    }
    if (!replaced) merged[count++] = HttpHeader{extra[i].Name, extra[i].Value};
  }
  *out = merged;
  return count;
}

struct StreamPump {
  SseParser Sse;
  WireStreamParser Wire;
};

void OnSseEvent(void* user, StrView event, StrView data) {
  StreamPump* pump = (StreamPump*)user;
  if (pump->Wire.FeedEvent)
    pump->Wire.FeedEvent(pump->Wire.State, event, data);
}

bool OnHttpData(void* user, StrView chunk) {
  StreamPump* pump = (StreamPump*)user;
  SseParser_Feed(&pump->Sse, chunk);
  return true;
}

void EmitError(Arena* arena, StreamSink sink, Message* out, StrView err) {
  out->Stop = StopReason::Error;
  out->ErrorMessage =
      StrView_Dup(arena, err.Length ? err : SVL("request failed"));
  StreamEvent ev = {};
  ev.Kind = StreamEventKind::Error;
  ev.Delta = out->ErrorMessage;
  StreamSink_Emit(sink, ev);
}

bool MessageHasImage(const Message& msg) {
  for (u32 i = 0; i < msg.Content.Count; i++) {
    if (msg.Content.Data[i].Kind == ContentKind::Image) return true;
  }
  return false;
}

const LlmContext* SanitizeContextForModel(Arena* arena, const Model* model,
                                          const LlmContext* ctx) {
  if (!ctx || !ctx->MessageCount || Model_SupportsVision(model)) return ctx;
  bool hasImage = false;
  for (u32 i = 0; i < ctx->MessageCount; i++) {
    if (MessageHasImage(ctx->Messages[i])) {
      hasImage = true;
      break;
    }
  }
  if (!hasImage) return ctx;

  LlmContext* out = ArenaPushStruct(arena, LlmContext);
  *out = *ctx;
  Message* msgs = ArenaPushArray(arena, Message, ctx->MessageCount);
  for (u32 i = 0; i < ctx->MessageCount; i++) {
    Message msg = ctx->Messages[i];
    if (MessageHasImage(msg)) {
      Array<Content> parts = Array_Make<Content>(arena, msg.Content.Count);
      for (u32 j = 0; j < msg.Content.Count; j++) {
        Content part = msg.Content.Data[j];
        if (part.Kind == ContentKind::Image) {
          part = Content_Text(
              SVL("[image omitted: model does not support image input]"));
        }
        Array_Push(&parts, part);
      }
      msg.Content = parts;
    }
    msgs[i] = msg;
  }
  out->Messages = msgs;
  return out;
}

bool RunStreamAttempt(const LlmClient* client, const WireAdapter* adapter,
                      WireApi api, Arena* outArena, const Model* model,
                      const LlmContext* ctx, const StreamOptions* opts,
                      const ProviderAuth* auth, StreamSink sink, Message* out,
                      i32* outHttpStatus, bool* outBodyStarted,
                      StrView* outErr) {
  *outHttpStatus = 0;
  *outBodyStarted = false;
  *outErr = {};

  Arena scratch = ArenaCreate((usize)256 << 20);
  StrView baseUrl = model->BaseUrl.Length ? model->BaseUrl : client->BaseUrl;
  const LlmContext* effectiveCtx =
      SanitizeContextForModel(&scratch, model, ctx);
  WireRequest wireReq =
      adapter->BuildRequest(&scratch, model, effectiveCtx, opts, baseUrl, auth);
  if (wireReq.Error.Length || !wireReq.Url.Length) {
    *outErr = StrView_Dup(
        outArena, wireReq.Error.Length ? wireReq.Error
                                       : SVL("failed to build provider request"));
    ArenaRelease(&scratch);
    return false;
  }

  HttpHeader* headers = nullptr;
  u32 headerCount =
      MergeHeaders(&scratch, wireReq.Headers, wireReq.HeaderCount,
                   client->ExtraHeaders, client->ExtraHeaderCount, &headers);

  HttpRequest httpReq = {};
  httpReq.Method = wireReq.Method;
  httpReq.Url = wireReq.Url;
  httpReq.Headers = headers;
  httpReq.HeaderCount = headerCount;
  httpReq.Body = wireReq.Body;
  httpReq.BufferNonSuccessBody = true;

  *out = Message_AssistantEmpty(outArena);
  out->Wire = api;
  out->Provider = StrView_Dup(outArena, model->Provider);
  out->Model = StrView_Dup(outArena, model->Id);

  StreamPump pump = {};
  pump.Wire = adapter->BeginStream(outArena, model, out, sink);
  SseParser_Init(&pump.Sse, &scratch, &pump, OnSseEvent);

  HttpStreamSink httpSink = {&pump, OnHttpData};
  HttpRetryPolicy policy =
      (opts && opts->Retry) ? *opts->Retry : client->Retry;
  if (!policy.BaseDelayMs && !policy.MaxRetries)
    policy = HttpRetryPolicy_Default();

  HttpResult httpRes =
      client->RetryDeps
          ? Http_StreamWithRetryDeps(&scratch, &httpReq, httpSink,
                                     opts ? opts->Abort : nullptr, &policy,
                                     client->RetryDeps)
          : Http_StreamWithRetry(&scratch, &httpReq, httpSink,
                                 opts ? opts->Abort : nullptr, &policy);

  *outHttpStatus = httpRes.Status;
  *outBodyStarted = httpRes.BodyStarted;

  if (opts && opts->Abort && Atomic_LoadI32(opts->Abort)) {
    out->Stop = StopReason::Aborted;
    *outErr = SVL("request aborted");
    ArenaRelease(&scratch);
    return false;
  }

  if (httpRes.Status >= 200 && httpRes.Status < 300) {
    SseParser_Finish(&pump.Sse);
    WireParseResult parsed = {};
    if (pump.Wire.Finish) parsed = pump.Wire.Finish(pump.Wire.State);
    out->Stop = parsed.Stop;
    out->Use = parsed.Use;
    if (parsed.SawError || parsed.Stop == StopReason::Error) {
      StrView msg = parsed.Error.Length ? parsed.Error
                                        : SVL("stream ended with error");
      out->Stop = StopReason::Error;
      out->ErrorMessage = StrView_Dup(outArena, msg);
      *outErr = out->ErrorMessage;
      StreamEvent ev = {};
      ev.Kind = StreamEventKind::Error;
      ev.Delta = out->ErrorMessage;
      StreamSink_Emit(sink, ev);
      ArenaRelease(&scratch);
      return false;
    }
    if (httpRes.Error.Length) {
      *outErr = StrView_Dup(outArena, httpRes.Error);
      ArenaRelease(&scratch);
      return false;
    }
    StreamEvent doneEv = {};
    doneEv.Kind = StreamEventKind::Done;
    StreamSink_Emit(sink, doneEv);
    ArenaRelease(&scratch);
    return true;
  }

  StrView msg = httpRes.Error;
  if (httpRes.Status > 0) {
    StrView extracted = Wire_ExtractHttpError(&scratch, httpRes.Status, httpRes.Body,
                                              &out->ContextOverflow);
    if (extracted.Length) msg = extracted;
  }
  *outErr = StrView_Dup(outArena, msg.Length ? msg : SVL("HTTP request failed"));
  ArenaRelease(&scratch);
  return false;
}

bool ProviderStreamTrampoline(void* ctx, Arena* arena, const Model* model,
                              const LlmContext* context,
                              const StreamOptions* opts, StreamSink sink,
                              Message* out) {
  return LlmClient_Stream((LlmClient*)ctx, arena, model, context, opts, sink,
                          out);
}

HttpResponse ExecuteFetch(const LlmClient* client, Arena* arena,
                          const HttpRequest* req, volatile i32* abort) {
  if (client->FetchFn) return client->FetchFn(client->FetchUser, arena, req, abort);
  return Http_Fetch(arena, req, abort);
}

}

void LlmClient_Init(LlmClient* client, const ProviderEntry* provider,
                    StrView baseUrl, ProviderAuth auth) {
  if (!client) return;
  *client = {};
  client->Retry = HttpRetryPolicy_Default();
  client->Auth = auth;
  client->BaseUrl = baseUrl;
  if (provider) {
    client->Api = provider->Api;
    client->ProviderId = provider->Id;
    client->ExtraHeaders = provider->Headers.Data;
    client->ExtraHeaderCount = provider->Headers.Count;
  }
}

Provider LlmClient_MakeProvider(LlmClient* client) {
  return Provider{client, ProviderStreamTrampoline};
}

bool LlmClient_Stream(LlmClient* client, Arena* arena, const Model* model,
                      const LlmContext* ctx, const StreamOptions* opts,
                      StreamSink sink, Message* out) {
  if (!client || !arena || !model || !ctx || !out) return false;
  WireApi api = model->Api != WireApi::None ? model->Api : client->Api;
  const WireAdapter* adapter = Wire_GetAdapter(api);
  if (!adapter) {
    *out = Message_AssistantEmpty(arena);
    EmitError(arena, sink, out, SVL("unsupported wire protocol"));
    return false;
  }

  const ProviderAuth* effectiveAuth =
      (opts && (opts->Auth.Token.Length || opts->Auth.AccountId.Length))
          ? &opts->Auth
          : &client->Auth;

  i32 status = 0;
  bool bodyStarted = false;
  StrView err = {};
  if (RunStreamAttempt(client, adapter, api, arena, model, ctx, opts,
                       effectiveAuth, sink, out, &status, &bodyStarted, &err)) {
    return true;
  }

  if (out->Stop == StopReason::Aborted) {
    StreamEvent ev = {};
    ev.Kind = StreamEventKind::Error;
    ev.Delta = SVL("aborted");
    StreamSink_Emit(sink, ev);
    return false;
  }

  if (!bodyStarted && status == 401 && client->OnUnauthorized.Refresh) {
    Arena refreshArena = ArenaCreate((usize)1 << 20);
    ProviderAuth refreshed = {};
    StrView refreshErr = {};
    if (client->OnUnauthorized.Refresh(client->OnUnauthorized.User,
                                       &refreshArena, &refreshed,
                                       &refreshErr)) {
      if (RunStreamAttempt(client, adapter, api, arena, model, ctx, opts,
                           &refreshed, sink, out, &status, &bodyStarted,
                           &err)) {
        ArenaReleaseSecure(&refreshArena);
        return true;
      }
    } else if (refreshErr.Length) {
      err = StrView_Dup(arena, refreshErr);
    }
    ArenaReleaseSecure(&refreshArena);
  }

  if (out->Stop != StopReason::Error) EmitError(arena, sink, out, err);
  else if (!out->ErrorMessage.Length) out->ErrorMessage = StrView_Dup(arena, err);
  return false;
}

StrView LlmClient_ResolveCodexClientVersion(Arena* arena, StrView dataRoot,
                                            LlmFetchFn fetchFn,
                                            void* fetchUser,
                                            volatile i32* abort) {
  StrView floor = SV(WIRE_CODEX_CLIENT_VERSION);
  if (!arena) return floor;

  Arena scratch = ArenaCreate((usize)1 << 20);
  StrView bestVer = floor;
  u32 bestParts[3] = {};
  ParseCodexSemver(floor, bestParts);

  u64 nowMs = NowMillis();
  StrView cachePath = {};
  if (dataRoot.Length) {
    cachePath = CodexVersionCachePath(&scratch, dataRoot);
    StrView text = {};
    if (ConfigFile_ReadAll(&scratch, cachePath, &text) ==
        ConfigFileReadResult::Success) {
      JsonValue* root = Json_ParseCopy(&scratch, text);
      StrView cachedVer = Json_GetStr(root, "version");
      u32 cachedParts[3] = {};
      if (ParseCodexSemver(cachedVer, cachedParts)) {
        if (IsNewerSemver(cachedParts, bestParts)) {
          bestVer = cachedVer;
          bestParts[0] = cachedParts[0];
          bestParts[1] = cachedParts[1];
          bestParts[2] = cachedParts[2];
        }
        JsonValue* checked = Json_Get(root, "checkedAtMs");
        if (checked && checked->Kind == JsonKind::Number &&
            checked->Number >= 0.0) {
          u64 checkedAtMs = (u64)checked->Number;
          if (nowMs >= checkedAtMs &&
              (nowMs - checkedAtMs) < CODEX_VERSION_CACHE_TTL_MS) {
            StrView result = StrView_Dup(arena, bestVer);
            ArenaRelease(&scratch);
            return result;
          }
        }
      }
    }
  }

  if (!(abort && Atomic_LoadI32(abort))) {
    HttpHeader hdr = {SVL("accept"), SVL("application/json")};
    HttpRequest req = {};
    req.Method = SVL("GET");
    req.Url = SVL("https://registry.npmjs.org/@openai/codex/latest");
    req.Headers = &hdr;
    req.HeaderCount = 1;
    req.TimeoutMs = 3000;
    req.MaxResponseBytes = 256 * 1024;
    req.Isolated = true;

    HttpResponse resp = fetchFn ? fetchFn(fetchUser, &scratch, &req, abort)
                                : Http_Fetch(&scratch, &req, abort);
    if (resp.Status >= 200 && resp.Status < 300 && resp.Body.Length) {
      JsonValue* root = Json_ParseCopy(&scratch, resp.Body);
      StrView fetchedVer = Json_GetStr(root, "version");
      u32 fetchedParts[3] = {};
      if (ParseCodexSemver(fetchedVer, fetchedParts)) {
        if (IsNewerSemver(fetchedParts, bestParts)) {
          bestVer = fetchedVer;
        }
        if (cachePath.Length) {
          StrBuf json = StrBuf_Make(&scratch, 96);
          StrBuf_AppendCStr(&json, "{\"version\":");
          Json_WriteString(&json, bestVer);
          StrBuf_AppendCStr(&json, ",\"checkedAtMs\":");
          StrBuf_AppendU64(&json, nowMs);
          StrBuf_AppendCStr(&json, "}\n");
          Fs_MkdirP(&scratch, Fs_Parent(cachePath));
          ConfigFile_WriteAtomic(&scratch, cachePath, StrBuf_View(&json));
        }
      }
    }
  }

  StrView result = StrView_Dup(arena, bestVer);
  ArenaRelease(&scratch);
  return result;
}

ProviderModelList LlmClient_ListModels(Arena* arena, const LlmClient* client,
                                       volatile i32* abort) {
  ProviderModelList list = {};
  list.Status = ProviderModelListStatus::Failed;
  if (!arena || !client) {
    list.Error = SVL("invalid client");
    return list;
  }

  const WireAdapter* adapter = Wire_GetAdapter(client->Api);
  if (!adapter || !adapter->BuildModelsRequest || !adapter->ParseModels) {
    list.Status = ProviderModelListStatus::Unavailable;
    list.Error = SVL("provider does not support remote model listing");
    return list;
  }

  ProviderAuth auth = client->Auth;
  for (u32 attempt = 0; attempt < 2; attempt++) {
    Arena scratch = ArenaCreate((usize)4 << 20);
    WireModelsRequest wireReq = adapter->BuildModelsRequest(
        &scratch, client->ProviderId, client->BaseUrl, &auth,
        client->CodexClientVersion);
    if (!wireReq.Supported || !wireReq.Url.Length) {
      ArenaRelease(&scratch);
      list.Status = ProviderModelListStatus::Unavailable;
      list.Error = wireReq.Error.Length
                       ? StrView_Dup(arena, wireReq.Error)
                       : SVL("provider does not support remote model listing");
      return list;
    }

    HttpHeader* headers = nullptr;
    u32 headerCount =
        MergeHeaders(&scratch, wireReq.Headers, wireReq.HeaderCount,
                     client->ExtraHeaders, client->ExtraHeaderCount, &headers);

    HttpRequest req = {};
    req.Method = SVL("GET");
    req.Url = wireReq.Url;
    req.Headers = headers;
    req.HeaderCount = headerCount;
    req.TimeoutMs = 15000;
    req.MaxResponseBytes = 8 * 1024 * 1024;
    req.Isolated = true;

    HttpResponse resp = ExecuteFetch(client, &scratch, &req, abort);
    if (abort && Atomic_LoadI32(abort)) {
      ArenaRelease(&scratch);
      list.Status = ProviderModelListStatus::Failed;
      list.Error = SVL("aborted");
      return list;
    }

    if (resp.Status == 401 && attempt == 0 && client->OnUnauthorized.Refresh) {
      ProviderAuth refreshed = {};
      StrView refreshErr = {};
      if (client->OnUnauthorized.Refresh(client->OnUnauthorized.User, arena,
                                         &refreshed, &refreshErr)) {
        auth = refreshed;
        ArenaRelease(&scratch);
        continue;
      }
      if (refreshErr.Length) {
        list.Error = StrView_Dup(arena, refreshErr);
        ArenaRelease(&scratch);
        return list;
      }
    }

    if (resp.Status < 200 || resp.Status >= 300) {
      StrView err = resp.Status > 0
                        ? Wire_ExtractHttpError(&scratch, resp.Status, resp.Body)
                        : resp.Error;
      list.Error = StrView_Dup(
          arena, err.Length ? err : SVL("failed to fetch provider models"));
      ArenaRelease(&scratch);
      return list;
    }

    if (!adapter->ParseModels(arena, client->ProviderId, client->BaseUrl,
                              resp.Body, &list)) {
      list.Status = ProviderModelListStatus::Failed;
      if (!list.Error.Length) list.Error = SVL("failed to parse provider models");
    }
    ArenaRelease(&scratch);
    return list;
  }
  return list;
}
