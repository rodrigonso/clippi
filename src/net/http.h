#pragma once
#include "base/arena.h"
#include "base/str.h"
#include "llm/retry.h"

struct HttpHeader {
  StrView Name;
  StrView Value;
};

struct HttpRequest {
  StrView Method;
  StrView Url;
  const HttpHeader* Headers;
  u32 HeaderCount;
  StrView Body;
  bool FollowRedirects;
  bool BufferNonSuccessBody;
  u32 TimeoutMs;
  u32 MaxResponseBytes;
  bool Isolated;
};

struct HttpStreamSink {
  void* User;
  bool (*OnData)(void* user, StrView chunk);
};

struct HttpRetryMeta {
  bool HasShouldRetry;
  bool ShouldRetry;
  i64 RetryAfterMs;
};

i32 HttpRetryMeta_ParseStatusLine(StrView line);

void HttpRetryMeta_ParseHeaderLine(HttpRetryMeta* meta, StrView line);

struct HttpResult {
  i32 Status;
  StrView Error;
  HttpRetryMeta Meta;
  StrView Body;
  bool BodyStarted;
  bool BodyLimitExceeded;
};

struct HttpResponse {
  i32 Status;
  StrView Body;
  StrView Error;
};

void Http_GlobalInit();
void Http_GlobalShutdown();

HttpResult Http_Stream(Arena* arena, const HttpRequest* req, HttpStreamSink sink, volatile i32* abort);

HttpResponse Http_Fetch(Arena* arena, const HttpRequest* req, volatile i32* abort);

bool HttpStatus_IsRetryable(i32 status);

bool HttpRetry_ShouldRetry(const HttpRetryPolicy* policy, i32 status, bool transportFailure,
                           const HttpRetryMeta* meta, u32 attemptsMade);

u32 HttpRetry_DelayMs(const HttpRetryPolicy* policy, const HttpRetryMeta* meta, u32 attemptIndex,
                     double jitterRandom01);

typedef HttpResult (*HttpTransportFn)(void* user, Arena* arena, const HttpRequest* req,
                                      HttpStreamSink sink, volatile i32* abort);
typedef void (*HttpRetrySleepFn)(void* user, u32 ms);
typedef double (*HttpRetryRandFn)(void* user);

struct HttpRetryDeps {
  HttpTransportFn Transport;
  void* TransportUser;
  HttpRetrySleepFn Sleep;
  void* SleepUser;
  HttpRetryRandFn Rand;
  void* RandUser;
};

HttpResult Http_StreamWithRetryDeps(Arena* arena, const HttpRequest* req, HttpStreamSink sink,
                                   volatile i32* abort, const HttpRetryPolicy* policy,
                                   const HttpRetryDeps* deps);

HttpResult Http_StreamWithRetry(Arena* arena, const HttpRequest* req, HttpStreamSink sink,
                                volatile i32* abort, const HttpRetryPolicy* policy);
