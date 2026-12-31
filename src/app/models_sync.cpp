#include "app/models_sync.h"

namespace {

const u32 MODELS_SYNC_TIMEOUT_MS = 120000;
const u32 MODELS_SYNC_MAX_BYTES = 32u << 20;

bool Failed(StrBuf* message, StrView reason) {
  StrBuf_AppendCStr(message, "error: models sync failed: ");
  StrBuf_Append(message, reason);
  return false;
}

}

bool ModelsSync_Run(Arena* arena, StrView dataRoot, LlmFetchFn fetch,
                    void* fetchUser, volatile i32* abort, StrBuf* message) {
  HttpHeader headers[] = {{SVL("accept"), SVL("application/json")}};
  HttpRequest request = {};
  request.Method = SVL("GET");
  request.Url = SVL("https://models.dev/api.json");
  request.Headers = headers;
  request.HeaderCount = 1;
  request.TimeoutMs = MODELS_SYNC_TIMEOUT_MS;
  request.MaxResponseBytes = MODELS_SYNC_MAX_BYTES;
  request.Isolated = true;
  HttpResponse response = fetch ? fetch(fetchUser, arena, &request, abort)
                                : Http_Fetch(arena, &request, abort);
  if (response.Error.Length) return Failed(message, response.Error);
  if (response.Status < 200 || response.Status >= 300) {
    StrBuf reason = StrBuf_Make(arena, 48);
    StrBuf_AppendCStr(&reason, "models.dev returned HTTP ");
    StrBuf_AppendI64(&reason, response.Status);
    return Failed(message, StrBuf_View(&reason));
  }

  ModelsDevSaveResult saved = {};
  if (!Catalog_SaveModelsDev(arena, dataRoot, response.Body, &saved))
    return Failed(message, saved.Error);
  StrBuf_AppendCStr(message, "Synced ");
  StrBuf_AppendU64(message, saved.ModelCount);
  StrBuf_AppendCStr(message, " models from ");
  StrBuf_AppendU64(message, saved.ProviderCount);
  StrBuf_AppendCStr(message, " providers to ");
  StrBuf_Append(message, saved.Path);
  return true;
}
