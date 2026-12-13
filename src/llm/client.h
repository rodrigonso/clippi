#pragma once
#include "base/arena.h"
#include "base/str.h"
#include "llm/catalog.h"
#include "llm/retry.h"
#include "llm/types.h"
#include "net/http.h"

struct LlmClientRefresh {
  void* User;
  bool (*Refresh)(void* user, Arena* arena, ProviderAuth* outAuth,
                  StrView* outError);
};

typedef HttpResponse (*LlmFetchFn)(void* user, Arena* arena,
                                   const HttpRequest* req,
                                   volatile i32* abort);

struct LlmClient {
  WireApi Api;
  StrView ProviderId;
  StrView BaseUrl;
  ProviderAuth Auth;
  const ProviderHeader* ExtraHeaders;
  u32 ExtraHeaderCount;
  HttpRetryPolicy Retry;
  LlmClientRefresh OnUnauthorized;
  const HttpRetryDeps* RetryDeps;
  LlmFetchFn FetchFn;
  void* FetchUser;
  StrView CodexClientVersion;
};

void LlmClient_Init(LlmClient* client, const ProviderEntry* provider,
                    StrView baseUrl, ProviderAuth auth);
Provider LlmClient_MakeProvider(LlmClient* client);

bool LlmClient_Stream(LlmClient* client, Arena* arena, const Model* model,
                      const LlmContext* ctx, const StreamOptions* opts,
                      StreamSink sink, Message* out);

StrView LlmClient_ResolveCodexClientVersion(Arena* arena, StrView dataRoot,
                                            LlmFetchFn fetchFn,
                                            void* fetchUser,
                                            volatile i32* abort);

ProviderModelList LlmClient_ListModels(Arena* arena, const LlmClient* client,
                                       volatile i32* abort);
