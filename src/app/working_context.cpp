#include "app/working_context.h"

#include <stdio.h>
#include <string.h>

#include "agent/harness.h"
#include "base/config_file.h"
#include "base/file_io.h"
#include "crypto/base64.h"
#include "crypto/random.h"
#include "json/json.h"
#include "session/replay.h"
#include "term/cell.h"
#include "tools/exec.h"
#include "tools/fs.h"
#include "tools/imagemime.h"
#include "tools/shell_capture.h"

#if defined(_WIN32)
#include <windows.h>
#include "base/win32_utf8.h"
#else
#include <stdlib.h>
#endif

namespace {

constexpr u64 MAX_CONTEXT_FILE_BYTES = 64ull * 1024ull * 1024ull;
constexpr u64 MAX_IMAGE_FILE_BYTES = 20ull * 1024ull * 1024ull;
constexpr u64 MAX_TOTAL_IMAGE_B64_BYTES = 48ull * 1024ull * 1024ull;
constexpr usize CONTEXT_ARENA_RESERVE = (usize)256 << 20;
constexpr u32 RECENT_OUTPUT_TOKENS = 8000;
constexpr u32 MIN_MASK_BYTES = 1024;
constexpr StrView TRIM_NOTICE_PREFIX = SVL("[context trimmed: ");

void AppendHex16(StrBuf* out, u64 value) {
  static const char* hex = "0123456789abcdef";
  for (i32 i = 15; i >= 0; --i)
    StrBuf_AppendChar(out, hex[(value >> ((u32)i * 4u)) & 0xFu]);
}

void AppendCompactCount(StrBuf* out, u64 value) {
  char buf[32];
  if (value < 1000) {
    StrBuf_AppendU64(out, value);
  } else if (value < 10000) {
    u64 tenths = (value + 50) / 100;
    snprintf(buf, sizeof(buf), "%llu.%lluk",
             (unsigned long long)(tenths / 10),
             (unsigned long long)(tenths % 10));
    StrBuf_AppendCStr(out, buf);
  } else if (value < 1000000) {
    snprintf(buf, sizeof(buf), "%lluk",
             (unsigned long long)((value + 500) / 1000));
    StrBuf_AppendCStr(out, buf);
  } else {
    u64 tenths = (value + 50000) / 100000;
    snprintf(buf, sizeof(buf), "%llu.%lluM",
             (unsigned long long)(tenths / 10),
             (unsigned long long)(tenths % 10));
    StrBuf_AppendCStr(out, buf);
  }
}

void AppendElapsed(StrBuf* out, u64 elapsedMs) {
  u64 sec = elapsedMs / 1000;
  char buf[32];
  if (sec < 60) {
    snprintf(buf, sizeof(buf), "%llus", (unsigned long long)sec);
  } else if (sec < 3600) {
    snprintf(buf, sizeof(buf), "%llum%02llus",
             (unsigned long long)(sec / 60),
             (unsigned long long)(sec % 60));
  } else {
    snprintf(buf, sizeof(buf), "%lluh%02llum",
             (unsigned long long)(sec / 3600),
             (unsigned long long)((sec % 3600) / 60));
  }
  StrBuf_AppendCStr(out, buf);
}

Array<Message> CloneMessages(Arena* arena, const Array<Message>& messages, u32 extra = 0) {
  Array<Message> out = Array_Make<Message>(arena, messages.Count + extra);
  for (u32 i = 0; i < messages.Count; i++)
    Array_Push(&out, Message_Clone(arena, messages.Data[i]));
  return out;
}

bool HasOpaqueSignature(const Message* message) {
  if (!message || message->Kind != Role::Assistant) return false;
  for (u32 i = 0; i < message->Content.Count; i++) {
    const Content& c = message->Content.Data[i];
    if (c.Kind == ContentKind::Thinking || c.Signature.Length > 0) return true;
  }
  return false;
}

void WriteContentArray(Arena* scratch, StrBuf* out, const Array<Content>& content) {
  StrBuf_AppendChar(out, '[');
  bool first = true;
  for (u32 i = 0; i < content.Count; i++) {
    const Content& c = content.Data[i];
    if (c.Kind == ContentKind::Thinking) continue;
    if (!first) StrBuf_AppendChar(out, ',');
    first = false;
    JsonWriter w = {};
    JsonWrite_Begin(&w, out);
    switch (c.Kind) {
      case ContentKind::Text:
        JsonWrite_String(&w, "type", SVL("text"));
        JsonWrite_String(&w, "text", c.Text);
        break;
      case ContentKind::ToolCall: {
        JsonWrite_String(&w, "type", SVL("tool_call"));
        JsonWrite_String(&w, "id", c.ToolId);
        JsonWrite_String(&w, "name", c.ToolName);
        JsonWrite_Key(&w, "args");
        JsonValue* parsed = c.ToolArgsJson.Length
                                ? Json_ParseCopy(scratch, c.ToolArgsJson)
                                : nullptr;
        if (parsed) {
          Json_WriteValue(out, parsed);
        } else if (c.ToolArgsJson.Length) {
          Json_WriteString(out, c.ToolArgsJson);
        } else {
          StrBuf_AppendCStr(out, "{}");
        }
        break;
      }
      case ContentKind::Image:
        JsonWrite_String(&w, "type", SVL("image"));
        JsonWrite_String(&w, "mime", c.ImageMimeType);
        JsonWrite_String(&w, "data", c.ImageData);
        break;
      case ContentKind::Thinking:
        break;
    }
    JsonWrite_End(&w);
  }
  StrBuf_AppendChar(out, ']');
}

StrView RegisterOrFindSignature(WorkingContextExtension* state, const Message* message,
                                StrView fingerprint) {
  for (u32 i = 0; i < state->Signatures.Count; i++) {
    const ContextSigEntry& entry = state->Signatures.Data[i];
    if (entry.Wire == message->Wire &&
        StrView_Eq(entry.Provider, message->Provider) &&
        StrView_Eq(entry.Model, message->Model) &&
        StrView_Eq(entry.Fingerprint, fingerprint) &&
        entry.OriginalContent.Count == message->Content.Count) {
      bool same = true;
      for (u32 j = 0; j < entry.OriginalContent.Count; j++) {
        const Content& a = entry.OriginalContent.Data[j];
        const Content& b = message->Content.Data[j];
        if (a.Kind != b.Kind || !StrView_Eq(a.Signature, b.Signature) ||
            !StrView_Eq(a.Text, b.Text)) {
          same = false;
          break;
        }
      }
      if (same) return entry.Id;
    }
  }

  state->NextSigId++;
  char idBuf[24];
  int len = snprintf(idBuf, sizeof(idBuf), "s%u", state->NextSigId);
  StrView id = StrView_Dup(&state->SessionMem, StrView{idBuf, (u32)(len > 0 ? len : 0)});

  ContextSigEntry entry = {};
  entry.Id = id;
  entry.Provider = StrView_Dup(&state->SessionMem, message->Provider);
  entry.Model = StrView_Dup(&state->SessionMem, message->Model);
  entry.Wire = message->Wire;
  entry.Fingerprint = StrView_Dup(&state->SessionMem, fingerprint);
  entry.OriginalContent = Content_CloneArray(&state->SessionMem, message->Content);
  Array_Push(&state->Signatures, entry);
  return id;
}

const ContextSigEntry* FindSignature(const WorkingContextExtension* state,
                                      StrView id) {
  for (u32 i = 0; i < state->Signatures.Count; i++) {
    if (StrView_Eq(state->Signatures.Data[i].Id, id))
      return &state->Signatures.Data[i];
  }
  return nullptr;
}

bool ContentEqualForCache(const Content& a, const Content& b) {
  if (a.Kind != b.Kind) return false;
  switch (a.Kind) {
    case ContentKind::Text:
    case ContentKind::Thinking:
      return StrView_Eq(a.Text, b.Text) && StrView_Eq(a.Signature, b.Signature);
    case ContentKind::ToolCall:
      return StrView_Eq(a.ToolId, b.ToolId) &&
             StrView_Eq(a.ToolName, b.ToolName) &&
             StrView_Eq(a.ToolArgsJson, b.ToolArgsJson);
    case ContentKind::Image:
      return StrView_Eq(a.ImageMimeType, b.ImageMimeType) &&
             StrView_Eq(a.ImageData, b.ImageData);
  }
  return false;
}

bool MessagesEqualForCache(const Message& a, const Message& b) {
  if (a.Kind != b.Kind || a.IsError != b.IsError ||
      a.Content.Count != b.Content.Count)
    return false;
  if (!StrView_Eq(a.ToolCallId, b.ToolCallId) ||
      !StrView_Eq(a.ToolName, b.ToolName))
    return false;
  for (u32 i = 0; i < a.Content.Count; i++) {
    if (!ContentEqualForCache(a.Content.Data[i], b.Content.Data[i]))
      return false;
  }
  return true;
}

u32 UnchangedPrefixCount(const Array<Message>& before,
                         const Array<Message>& after) {
  u32 limit = before.Count < after.Count ? before.Count : after.Count;
  u32 count = 0;
  while (count < limit &&
         MessagesEqualForCache(before.Data[count], after.Data[count])) {
    count++;
  }
  return count;
}

void StripMessageSignatures(Message* msg) {
  if (!HasOpaqueSignature(msg)) return;
  u32 w = 0;
  for (u32 i = 0; i < msg->Content.Count; i++) {
    Content c = msg->Content.Data[i];
    if (c.Kind == ContentKind::Thinking) continue;
    c.Signature = {};
    msg->Content.Data[w++] = c;
  }
  msg->Content.Count = w;
}

void StripMismatchedSignatures(u32 unchanged, Array<Message>* edited) {
  if (unchanged >= edited->Count) return;

  u32 lastUser = 0;
  for (u32 i = edited->Count; i > 0; i--) {
    if (edited->Data[i - 1].Kind == Role::User) {
      lastUser = i - 1;
      break;
    }
  }
  for (u32 i = unchanged; i < lastUser; i++) {
    if (edited->Data[i].Kind == Role::Assistant)
      StripMessageSignatures(&edited->Data[i]);
  }
}

u32 EstimateSerializedBytes(const Message* messages, u32 count) {
  u64 total = 4096;
  for (u32 i = 0; i < count; i++) {
    const Message& m = messages[i];
    total += 160 + m.ToolCallId.Length + m.ToolName.Length;
    for (u32 j = 0; j < m.Content.Count; j++) {
      const Content& c = m.Content.Data[j];
      if (c.Kind == ContentKind::Thinking) continue;
      total += 96 + (u64)c.Text.Length * 2u + c.ToolId.Length +
               c.ToolName.Length + c.ToolArgsJson.Length +
               c.ImageMimeType.Length + c.ImageData.Length;
    }
  }
  return total > (u64)MAX_CONTEXT_FILE_BYTES ? (u32)MAX_CONTEXT_FILE_BYTES
                                             : (u32)total;
}

StrView SerializeMessages(WorkingContextExtension* state, Arena* outArena,
                          const Message* messages, u32 count,
                          u32 warmPrefixCount) {
  Arena scratch = ArenaCreate((usize)16 << 20);
  StrBuf out = StrBuf_Make(outArena, EstimateSerializedBytes(messages, count));
  StrBuf_AppendCStr(&out, "[\n");
  u64 prefixTokens = 0;
  for (u32 i = 0; i < count; i++) {
    const Message& m = messages[i];
    u32 msgTokens = AgentContext_EstimateMessageTokens(&m);
    prefixTokens += msgTokens;
    StrBuf_AppendCStr(&out, "  ");
    JsonWriter w = {};
    JsonWrite_Begin(&w, &out);
    JsonWrite_U64(&w, "idx", i);
    switch (m.Kind) {
      case Role::User:
        JsonWrite_String(&w, "role", SVL("user"));
        JsonWrite_U64(&w, "tokens", msgTokens);
        JsonWrite_U64(&w, "prefix_tokens", prefixTokens);
        JsonWrite_Bool(&w, "cached", i < warmPrefixCount);
        JsonWrite_Key(&w, "content");
        WriteContentArray(&scratch, &out, m.Content);
        break;
      case Role::Assistant: {
        StrBuf contentJson = StrBuf_Make(&scratch, 512);
        WriteContentArray(&scratch, &contentJson, m.Content);
        StrView fingerprint = StrBuf_View(&contentJson);
        JsonWrite_String(&w, "role", SVL("assistant"));
        if (HasOpaqueSignature(&m)) {
          StrView sig = RegisterOrFindSignature(state, &m, fingerprint);
          JsonWrite_String(&w, "sig", sig);
        }
        JsonWrite_U64(&w, "tokens", msgTokens);
        JsonWrite_U64(&w, "prefix_tokens", prefixTokens);
        JsonWrite_Bool(&w, "cached", i < warmPrefixCount);
        JsonWrite_Key(&w, "content");
        StrBuf_Append(&out, fingerprint);
        break;
      }
      case Role::ToolResult:
        JsonWrite_String(&w, "role", SVL("tool"));
        JsonWrite_String(&w, "tool_call_id", m.ToolCallId);
        if (m.ToolName.Length) JsonWrite_String(&w, "name", m.ToolName);
        if (m.IsError) JsonWrite_Bool(&w, "is_error", true);
        JsonWrite_U64(&w, "tokens", msgTokens);
        JsonWrite_U64(&w, "prefix_tokens", prefixTokens);
        JsonWrite_Bool(&w, "cached", i < warmPrefixCount);
        JsonWrite_Key(&w, "content");
        WriteContentArray(&scratch, &out, m.Content);
        break;
    }
    JsonWrite_End(&w);
    if (i + 1 < count) StrBuf_AppendChar(&out, ',');
    StrBuf_AppendChar(&out, '\n');
  }
  StrBuf_AppendCStr(&out, "]\n");
  ArenaRelease(&scratch);
  return StrBuf_View(&out);
}

bool WriteSnapshot(WorkingContextExtension* state, const Message* messages,
                   u32 count, u32 warmPrefixCount) {
  if (!state->ContextPath.Length) return false;
  Arena scratch = ArenaCreate(CONTEXT_ARENA_RESERVE);
  StrView json =
      SerializeMessages(state, &scratch, messages, count, warmPrefixCount);
  bool ok = ConfigFile_EnsureParentDir(&scratch, state->ContextPath) &&
            File_WriteAtomic(&scratch, state->ContextPath, json) ==
                FileIoResult::Success;
  if (ok) {
    Sha256((const byte*)json.Data, json.Length, state->LastWrittenHash);
    state->HasLastWrittenHash = true;
  }
  ArenaRelease(&scratch);
  return ok;
}

void ClearOverride(WorkingContextExtension* state) {
  state->HasOverride = false;
  state->RunHasActiveContext = false;
  state->OverrideDurableCount = 0;
  state->ActiveOverride = {};
  state->Trimmed = false;
  ArenaReset(&state->OverrideMem);
  ArenaTrim(&state->OverrideMem, 0);
}

Array<Message> StoreMessages(Arena* arena, const Array<Message>& messages) {
  if (!arena->Base) *arena = ArenaCreate(CONTEXT_ARENA_RESERVE);
  ArenaReset(arena);
  Array<Message> stored = CloneMessages(arena, messages);
  ArenaTrim(arena, arena->Used);
  return stored;
}

void StoreOverride(WorkingContextExtension* state, const Array<Message>& messages,
                   u32 durableCount) {
  state->ActiveOverride = StoreMessages(&state->OverrideMem, messages);
  state->HasOverride = true;
  state->OverrideDurableCount = durableCount;
}

StrView TrimmedPath(Arena* arena, const WorkingContextExtension* state) {
  return Fs_Join(arena, Fs_Parent(state->ContextPath), SVL("trimmed.jsonl"));
}

// Identifies the branch a trimmed view was cut from; navigation can move off it.
StrView DurableKey(Arena* arena, const Array<Message>& durable, u32 count) {
  StrBuf digests = StrBuf_Make(arena, count * 64);
  byte digest[SHA256_DIGEST_SIZE];
  for (u32 i = 0; i < count; i++) {
    const Message& msg = durable.Data[i];
    StrBuf_AppendU64(&digests, msg.Timestamp);
    StrBuf_Append(&digests, msg.ToolCallId);
    for (u32 c = 0; c < msg.Content.Count; c++) {
      StrView text = msg.Content.Data[c].Text;
      Sha256((const byte*)text.Data, text.Length, digest);
      StrBuf_Append(&digests, StrView{(const char*)digest, SHA256_DIGEST_SIZE});
    }
  }
  Sha256((const byte*)digests.Data, digests.Length, digest);
  return Base64Encode(arena, digest, SHA256_DIGEST_SIZE);
}

void SaveTrimmed(const WorkingContextExtension* state, const Array<Message>& durable) {
  if (state->OwnedTempPath || !state->ContextPath.Length) return;
  Arena scratch = ArenaCreate(CONTEXT_ARENA_RESERVE);
  StrBuf out = StrBuf_Make(&scratch, 1 << 16);
  JsonWriter header = {};
  JsonWrite_Begin(&header, &out);
  JsonWrite_U64(&header, "durableCount", state->OverrideDurableCount);
  JsonWrite_String(&header, "durableKey",
                   DurableKey(&scratch, durable, state->OverrideDurableCount));
  JsonWrite_End(&header);
  StrBuf_AppendChar(&out, '\n');

  SessionRecord record = {};
  record.SchemaVersion = SESSION_SCHEMA_VERSION;
  record.Seq = 1;
  record.SessionId = record.EntryId = DurableId_Generate();
  record.Kind = SessionRecordKind::Message;
  record.MessageEntry.ParentId = record.EntryId;
  bool ok = true;
  for (u32 i = 0; ok && i < state->ActiveOverride.Count; i++) {
    record.MessageEntry.Value = state->ActiveOverride.Data[i];
    ok = SessionResult_IsOk(SessionRecord_Encode(&out, &record));
    StrBuf_AppendChar(&out, '\n');
  }
  StrView path = TrimmedPath(&scratch, state);
  ok = ok && ConfigFile_EnsureParentDir(&scratch, path) &&
       File_WriteAtomic(&scratch, path, StrBuf_View(&out)) == FileIoResult::Success;
  if (!ok) fprintf(stderr, "warning: could not save the trimmed context for resume\n");
  ArenaRelease(&scratch);
}

bool TakeLine(StrView* text, StrView* line) {
  const char* end =
      text->Length ? (const char*)memchr(text->Data, '\n', text->Length) : nullptr;
  if (!end) return false;
  *line = {text->Data, (u32)(end - text->Data)};
  *text = {end + 1, text->Length - line->Length - 1};
  return true;
}

void RestoreTrimmed(WorkingContextExtension* state, const Array<Message>& durable) {
  Arena scratch = ArenaCreate(CONTEXT_ARENA_RESERVE);
  StrView text = {};
  StrView line = {};
  if (File_ReadAll(&scratch, TrimmedPath(&scratch, state), &text) ==
          FileIoResult::Success &&
      TakeLine(&text, &line)) {
    JsonValue* header = Json_ParseCopy(&scratch, line);
    i64 count = Json_GetInt(header, "durableCount", 0);
    bool ok = count > 0 && count <= durable.Count &&
              StrView_Eq(Json_GetStr(header, "durableKey"),
                         DurableKey(&scratch, durable, (u32)count));
    Array<Message> view = Array_Make<Message>(&scratch, 64);
    while (ok && TakeLine(&text, &line)) {
      SessionRecord record = {};
      ok = SessionResult_IsOk(SessionRecord_Decode(&scratch, line, &record)) &&
           record.Kind == SessionRecordKind::Message;
      if (ok) Array_Push(&view, record.MessageEntry.Value);
    }
    if (ok && view.Count) {
      StoreOverride(state, view, (u32)count);
      state->Trimmed = true;
    }
  }
  ArenaRelease(&scratch);
}

bool LoadImagePart(Arena* outArena, StrView workingDir, StrView path,
                   Content* outContent, StrBuf* error) {
  Arena scratch = ArenaCreate((usize)32 << 20);
  StrView resolved =
      workingDir.Length ? Fs_PermissionPath(&scratch, workingDir, path) : path;
  StrView raw = {};
  FileIoResult read =
      File_ReadAll(&scratch, resolved, &raw, MAX_IMAGE_FILE_BYTES);
  if (read == FileIoResult::TooLarge) {
    StrBuf_AppendCStr(error, "image exceeds 20 MiB limit");
    ArenaRelease(&scratch);
    return false;
  }
  if (read != FileIoResult::Success || raw.Length == 0) {
    StrBuf_AppendCStr(error, "cannot read image path: ");
    StrBuf_Append(error, path);
    ArenaRelease(&scratch);
    return false;
  }
  StrView mime = Img_SniffMime((const byte*)raw.Data, raw.Length);
  if (!mime.Length) mime = Img_MimeForExt(Fs_Ext(resolved));
  if (!mime.Length) {
    StrBuf_AppendCStr(error, "unsupported image format: ");
    StrBuf_Append(error, path);
    ArenaRelease(&scratch);
    return false;
  }
  StrView encoded = Base64Encode(outArena, (const byte*)raw.Data, raw.Length);
  *outContent = Content_Image(encoded, StrView_Dup(outArena, mime));
  ArenaRelease(&scratch);
  return true;
}

bool ParseContentPart(Arena* outArena, const JsonValue* item, Role role,
                      StrView workingDir, bool visionUnsupported,
                      Content* outPart, StrBuf* error) {
  if (!Json_IsObject(item)) {
    StrBuf_AppendCStr(error, "content part must be an object");
    return false;
  }
  StrView type = Json_GetStr(item, "type");
  if (StrView_EqCStr(type, "text")) {
    const JsonValue* textVal = Json_Get(item, "text");
    if (!Json_IsString(textVal)) {
      StrBuf_AppendCStr(error, "text part requires string field 'text'");
      return false;
    }
    *outPart = Content_Text(StrView_Dup(outArena, textVal->Str));
    return true;
  }
  if (StrView_EqCStr(type, "tool_call")) {
    if (role != Role::Assistant) {
      StrBuf_AppendCStr(error, "tool_call part only allowed in assistant messages");
      return false;
    }
    StrView id = Json_GetStr(item, "id");
    StrView name = Json_GetStr(item, "name");
    if (!id.Length || !name.Length) {
      StrBuf_AppendCStr(error, "tool_call requires non-empty 'id' and 'name'");
      return false;
    }
    StrView argsJson = SVL("{}");
    const JsonValue* argsVal = Json_Get(item, "args");
    if (argsVal) {
      if (Json_IsString(argsVal)) {
        argsJson = StrView_Dup(outArena, argsVal->Str);
      } else {
        StrBuf argsBuf = StrBuf_Make(outArena, 128);
        Json_WriteValue(&argsBuf, argsVal);
        argsJson = StrBuf_View(&argsBuf);
      }
    }
    *outPart = Content_ToolCall(StrView_Dup(outArena, id),
                                StrView_Dup(outArena, name), argsJson);
    return true;
  }
  if (StrView_EqCStr(type, "image")) {
    if (visionUnsupported) {
      StrBuf_AppendCStr(error, "current model does not support image inputs");
      return false;
    }
    if (role == Role::Assistant) {
      StrBuf_AppendCStr(error, "image part only allowed in user or tool messages");
      return false;
    }
    StrView path = Json_GetStr(item, "path");
    if (path.Length)
      return LoadImagePart(outArena, workingDir, path, outPart, error);
    StrView mime = Json_GetStr(item, "mime");
    StrView data = Json_GetStr(item, "data");
    if (!mime.Length || !data.Length) {
      StrBuf_AppendCStr(error, "image part requires 'path' or both 'mime' and 'data'");
      return false;
    }
    *outPart =
        Content_Image(StrView_Dup(outArena, data), StrView_Dup(outArena, mime));
    return true;
  }
  StrBuf_AppendCStr(error, "unknown content part type");
  return false;
}

struct PendingCall {
  StrView Id;
  StrView Name;
};

bool ParseAndValidateContext(const WorkingContextExtension* state,
                             Arena* outArena, StrView jsonText,
                             const Array<Message>* turnToolResults,
                             Array<Message>* outMessages, StrBuf* error) {
  Arena scratch = ArenaCreate(CONTEXT_ARENA_RESERVE);
  JsonValue* root = Json_ParseCopy(&scratch, jsonText);
  if (!Json_IsArray(root) || root->Count == 0) {
    StrBuf_AppendCStr(error, "context.json must be a non-empty JSON array");
    ArenaRelease(&scratch);
    return false;
  }

  u64 totalImageBytes = 0;
  Array<Message> parsed = Array_Make<Message>(outArena, root->Count + 4);
  for (u32 i = 0; i < root->Count; i++) {
    const JsonValue* elem = root->Items[i];
    if (!Json_IsObject(elem)) {
      StrBuf_AppendCStr(error, "each message must be a JSON object");
      ArenaRelease(&scratch);
      return false;
    }
    StrView roleStr = Json_GetStr(elem, "role");
    Role role = Role::User;
    if (StrView_EqCStr(roleStr, "user")) role = Role::User;
    else if (StrView_EqCStr(roleStr, "assistant")) role = Role::Assistant;
    else if (StrView_EqCStr(roleStr, "tool")) role = Role::ToolResult;
    else {
      StrBuf_AppendCStr(error, "invalid message role (expected user, assistant, or tool)");
      ArenaRelease(&scratch);
      return false;
    }

    Message msg = {};
    msg.Kind = role;
    msg.Timestamp = NowMillis();
    msg.Content = Array_Make<Content>(outArena, 2);

    const JsonValue* contentVal = Json_Get(elem, "content");
    if (Json_IsString(contentVal)) {
      Array_Push(&msg.Content, Content_Text(StrView_Dup(outArena, contentVal->Str)));
    } else if (Json_IsArray(contentVal)) {
      for (u32 j = 0; j < contentVal->Count; j++) {
        Content part = {};
        if (!ParseContentPart(outArena, contentVal->Items[j], role,
                              state->WorkingDirectory,
                              state->VisionUnsupported, &part, error)) {
          ArenaRelease(&scratch);
          return false;
        }
        if (part.Kind == ContentKind::Image) {
          totalImageBytes += part.ImageData.Length;
          if (totalImageBytes > MAX_TOTAL_IMAGE_B64_BYTES) {
            StrBuf_AppendCStr(error, "total image payload exceeds 48 MiB limit");
            ArenaRelease(&scratch);
            return false;
          }
        }
        Array_Push(&msg.Content, part);
      }
    } else {
      StrBuf_AppendCStr(error, "message requires 'content' array or string");
      ArenaRelease(&scratch);
      return false;
    }

    if (role == Role::ToolResult) {
      StrView callId = Json_GetStr(elem, "tool_call_id");
      if (!callId.Length) {
        StrBuf_AppendCStr(error, "tool message requires non-empty 'tool_call_id'");
        ArenaRelease(&scratch);
        return false;
      }
      msg.ToolCallId = StrView_Dup(outArena, callId);
      msg.ToolName = StrView_Dup(outArena, Json_GetStr(elem, "name"));
      msg.IsError = Json_GetBool(elem, "is_error", false);
    } else if (role == Role::Assistant) {
      bool hasToolCall = false;
      for (u32 j = 0; j < msg.Content.Count; j++) {
        if (msg.Content.Data[j].Kind == ContentKind::ToolCall) {
          hasToolCall = true;
          break;
        }
      }
      msg.Stop = hasToolCall ? StopReason::ToolUse : StopReason::Stop;

      StrView sig = Json_GetStr(elem, "sig");
      if (sig.Length) {
        const ContextSigEntry* entry = FindSignature(state, sig);
        if (entry) {
          StrBuf fp = StrBuf_Make(&scratch, 512);
          WriteContentArray(&scratch, &fp, msg.Content);
          if (StrView_Eq(StrBuf_View(&fp), entry->Fingerprint)) {
            msg.Content = Content_CloneArray(outArena, entry->OriginalContent);
            msg.Provider = StrView_Dup(outArena, entry->Provider);
            msg.Model = StrView_Dup(outArena, entry->Model);
            msg.Wire = entry->Wire;
          }
        }
      }
    }

    Array_Push(&parsed, msg);
  }

  if (turnToolResults && turnToolResults->Count > 0) {
    u32 lastAssistant = parsed.Count;
    for (u32 i = parsed.Count; i > 0; i--) {
      if (parsed.Data[i - 1].Kind == Role::ToolResult) continue;
      if (parsed.Data[i - 1].Kind == Role::Assistant) lastAssistant = i - 1;
      break;
    }
    if (lastAssistant < parsed.Count) {
      const Message& assistant = parsed.Data[lastAssistant];
      for (u32 t = 0; t < turnToolResults->Count; t++) {
        const Message& tr = turnToolResults->Data[t];
        bool hasCall = false;
        for (u32 c = 0; c < assistant.Content.Count; c++) {
          const Content& part = assistant.Content.Data[c];
          if (part.Kind == ContentKind::ToolCall &&
              StrView_Eq(part.ToolId, tr.ToolCallId)) {
            hasCall = true;
            break;
          }
        }
        if (!hasCall) continue;
        bool alreadyPresent = false;
        for (u32 k = lastAssistant + 1; k < parsed.Count; k++) {
          if (parsed.Data[k].Kind == Role::ToolResult &&
              StrView_Eq(parsed.Data[k].ToolCallId, tr.ToolCallId)) {
            alreadyPresent = true;
            break;
          }
        }
        if (!alreadyPresent) Array_Push(&parsed, Message_Clone(outArena, tr));
      }
    }
  }

  Array<PendingCall> pending = Array_Make<PendingCall>(&scratch, 8);
  for (u32 i = 0; i < parsed.Count; i++) {
    Message& m = parsed.Data[i];
    if (m.Kind == Role::User) {
      if (pending.Count > 0) {
        StrBuf_AppendCStr(error, "unpaired tool_call before user message");
        ArenaRelease(&scratch);
        return false;
      }
    } else if (m.Kind == Role::Assistant) {
      if (pending.Count > 0) {
        StrBuf_AppendCStr(error, "unpaired tool_call before assistant message");
        ArenaRelease(&scratch);
        return false;
      }
      for (u32 j = 0; j < m.Content.Count; j++) {
        const Content& c = m.Content.Data[j];
        if (c.Kind != ContentKind::ToolCall) continue;
        for (u32 p = 0; p < pending.Count; p++) {
          if (StrView_Eq(pending.Data[p].Id, c.ToolId)) {
            StrBuf_AppendCStr(error, "duplicate tool_call id in assistant message");
            ArenaRelease(&scratch);
            return false;
          }
        }
        Array_Push(&pending, PendingCall{c.ToolId, c.ToolName});
      }
    } else {
      u32 found = pending.Count;
      for (u32 p = 0; p < pending.Count; p++) {
        if (StrView_Eq(pending.Data[p].Id, m.ToolCallId)) {
          found = p;
          break;
        }
      }
      if (found == pending.Count) {
        StrBuf_AppendCStr(error, "orphaned or duplicate tool result");
        ArenaRelease(&scratch);
        return false;
      }
      if (!m.ToolName.Length)
        m.ToolName = StrView_Dup(outArena, pending.Data[found].Name);
      pending.Data[found] = pending.Data[pending.Count - 1];
      pending.Count--;
    }
  }
  if (pending.Count > 0) {
    StrBuf_AppendCStr(error, "dangling tool_call without matching tool result");
    ArenaRelease(&scratch);
    return false;
  }

  *outMessages = parsed;
  ArenaRelease(&scratch);
  return true;
}

// context.json omits process metadata, so edited results take it from the originals.
void ReattachProcesses(Arena* arena, const Array<Message>& originals,
                       Array<Message>* edited) {
  for (u32 i = 0; i < edited->Count; i++) {
    Message& msg = edited->Data[i];
    if (msg.Kind != Role::ToolResult || msg.Process.State != ProcessState::None) continue;
    StrView text = msg.Content.Count ? msg.Content.Data[0].Text : StrView{};
    const Message* match = nullptr;
    u32 matches = 0;
    bool headerKept = false;
    for (u32 o = 0; o < originals.Count && !headerKept; o++) {
      const Message& original = originals.Data[o];
      if (original.Kind != Role::ToolResult ||
          !StrView_Eq(original.ToolCallId, msg.ToolCallId) ||
          !StrView_Eq(original.ToolName, msg.ToolName))
        continue;
      match = &original;
      matches++;
      u32 header = original.Process.HeaderBytes;
      headerKept = header && original.Content.Count &&
                   header <= original.Content.Data[0].Text.Length &&
                   StrView_StartsWith(text, {original.Content.Data[0].Text.Data, header});
    }
    // Some providers reuse call ids; without its header a reused id is ambiguous.
    if (!headerKept && matches != 1) continue;
    msg.Process = match->Process;
    msg.Process.SessionId = StrView_Dup(arena, match->Process.SessionId);
    if (!headerKept) msg.Process.HeaderBytes = 0;
  }
}

StrView MakeTempContextPath(Arena* arena) {
  StrBuf path = StrBuf_Make(arena, 256);
#if defined(_WIN32)
  wchar_t temp[MAX_PATH + 1];
  DWORD n = GetTempPathW(MAX_PATH + 1, temp);
  StrView tempDir = {};
  if (n == 0 || n > MAX_PATH || !Win32_Utf8(arena, temp, n, &tempDir))
    return {};
  StrBuf_Append(&path, tempDir);
  if (path.Length && path.Data[path.Length - 1] != '\\' &&
      path.Data[path.Length - 1] != '/')
    StrBuf_AppendChar(&path, '\\');
#else
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !tmp[0]) tmp = "/tmp";
  StrBuf_AppendCStr(&path, tmp);
  if (path.Length && path.Data[path.Length - 1] != '/')
    StrBuf_AppendChar(&path, '/');
#endif
  StrBuf_AppendCStr(&path, "clippi-context-");
  u64 unique = 0;
  RandomBytes((byte*)&unique, sizeof(unique));
  AppendHex16(&path, unique);
  StrBuf_AppendCStr(&path, ".json");
  return StrBuf_View(&path);
}

void CleanupTempFiles(WorkingContextExtension* state) {
  if (state->OwnedTempPath && state->ContextPath.Length) {
    Arena scratch = ArenaCreate((usize)1 << 16);
    File_Remove(&scratch, state->ContextPath);
    for (u32 i = 0; i < state->TempOutputs.Count; i++)
      File_Remove(&scratch, state->TempOutputs.Data[i]);
    ArenaRelease(&scratch);
  }
  state->TempOutputs = {nullptr, 0, 0, &state->SessionMem};
  state->OwnedTempPath = false;
  state->ContextPath = {};
}

bool IsShell(StrView name) {
  return StrView_EqCStr(name, "shell") || StrView_EqCStr(name, "persistent_shell");
}

bool ShouldHandoff(const WorkingContextExtension* state, const Array<Message>& messages) {
  if (!state->HandoffModel || !state->ContextPath.Length) return false;
  if (state->HandoffEnabled && !*state->HandoffEnabled) return false;
  const Model& model = *state->HandoffModel;
  for (u32 i = messages.Count; i > 0; i--) {
    const Message& last = messages.Data[i - 1];
    if (last.Kind != Role::Assistant) continue;
    return last.Provider.Length && last.Model.Length &&
           (!StrView_Eq(last.Provider, model.Provider) || !StrView_Eq(last.Model, model.Id));
  }
  return false;
}

// Bytes a shortened persistent_shell result keeps; 0 when it is not known to be healthy.
u32 KeptHeaderBytes(const ToolProcess& process, StrView text) {
  bool healthy = process.State == ProcessState::Running ||
                 (process.State == ProcessState::Exited && process.HasExitCode &&
                  process.ExitCode == 0);
  return healthy && process.HeaderBytes <= text.Length ? process.HeaderBytes : 0;
}

struct Observation {
  u32 MessageIndex;
  u32 HeaderBytes;
  u64 Offset;
};

StrView SaveObservations(Arena* arena, StrView dir, const Array<Message>& messages,
                         Array<Observation> outputs) {
  StrView* chunks = ArenaPushArray(arena, StrView, outputs.Count + 1);
  StrBuf index = StrBuf_Make(arena, 64 * outputs.Count);
  // A final JSON line keeps offsets absolute and lets the shell read just the index.
  StrBuf_AppendCStr(&index, "\n[");
  u64 offset = 0;
  for (u32 i = 0; i < outputs.Count; i++) {
    Observation& output = outputs.Data[outputs.Count - i - 1];
    const Message& msg = messages.Data[output.MessageIndex];
    chunks[i] = msg.Content.Data[0].Text;
    output.Offset = offset;
    if (i) StrBuf_AppendChar(&index, ',');
    JsonWriter entry = {};
    JsonWrite_Begin(&entry, &index);
    JsonWrite_String(&entry, "tool_call_id", msg.ToolCallId);
    JsonWrite_U64(&entry, "offset", offset);
    JsonWrite_U64(&entry, "bytes", chunks[i].Length);
    JsonWrite_End(&entry);
    offset += chunks[i].Length;
  }
  StrBuf_AppendCStr(&index, "]\n");
  chunks[outputs.Count] = StrBuf_View(&index);
  return ShellCapture_SaveOutput(arena, dir, chunks, outputs.Count + 1);
}

StrView RetrievalPrefix(Arena* arena, StrView path, bool powerShell) {
#if defined(_WIN32)
  if (!powerShell) path = Fs_ToPosix(arena, path);
#endif
  StrBuf prefix = StrBuf_Make(arena, path.Length + 112);
  StrBuf_AppendCStr(&prefix, "[Earlier output. Retrieve: ");
  StrBuf_AppendCStr(&prefix, powerShell ? "$r=[IO.BinaryReader]::new([IO.File]::OpenRead('" : "dd if='");
  u32 start = 0;
  for (u32 i = 0; i < path.Length;) {
    u32 cp = Utf8Decode(path, &i);
    // PowerShell also treats typographic single quotes as string delimiters.
    if (cp != '\'' && !(powerShell && cp >= 0x2018 && cp <= 0x201b)) continue;
    StrBuf_Append(&prefix, {path.Data + start, i - start});
    if (powerShell) StrBuf_AppendUtf8(&prefix, cp);
    else StrBuf_AppendCStr(&prefix, "\\''");
    start = i;
  }
  StrBuf_Append(&prefix, {path.Data + start, path.Length - start});
  StrBuf_AppendCStr(&prefix, powerShell ? "'));try{$r.BaseStream.Position=" : "' bs=1 skip=");
  return StrBuf_View(&prefix);
}

// With no output kept, results a handoff would leave alone are shortened too.
bool MaskOldOutputs(WorkingContextExtension* state, Arena* arena,
                    Array<Message>* messages, u32 keepTokens) {
  Array<Observation> outputs = {nullptr, 0, 0, arena};
  bool powerShell = Exec_UsesPowerShell();
  u32 overhead = powerShell ? 256 : 112;
  u32 recent = 0;
  for (u32 i = messages->Count; i > 0; i--) {
    const Message& msg = messages->Data[i - 1];
    if (msg.Kind != Role::ToolResult || (msg.IsError && keepTokens) ||
        !IsShell(msg.ToolName) || msg.Content.Count != 1 ||
        msg.Content.Data[0].Kind != ContentKind::Text)
      continue;
    StrView text = msg.Content.Data[0].Text;
    u32 headerBytes = 0;
    if (StrView_EqCStr(msg.ToolName, "persistent_shell")) {
      headerBytes = KeptHeaderBytes(msg.Process, text);
      if (!headerBytes && keepTokens) continue;
    }
    if (recent < keepTokens) {
      recent += AgentContext_EstimateMessageTokens(&msg);
      continue;
    }
    u32 bodyBytes = text.Length - headerBytes;
    if (bodyBytes >= MIN_MASK_BYTES && bodyBytes > state->ContextPath.Length + overhead)
      Array_Push(&outputs, Observation{i - 1, headerBytes, 0});
  }
  if (!outputs.Count) return false;
  StrView dir = state->OwnedTempPath ? StrView{} : Fs_Parent(state->ContextPath);
  StrView path = SaveObservations(arena, dir, *messages, outputs);
  if (!path.Length) {
    fprintf(stderr, "warning: could not save tool outputs; keeping them in context\n");
    return false;
  }
  if (state->OwnedTempPath)
    Array_Push(&state->TempOutputs, StrView_Dup(&state->SessionMem, path));
  StrView prefix = RetrievalPrefix(arena, path, powerShell);
  for (u32 i = 0; i < outputs.Count; i++) {
    const Observation& output = outputs.Data[i];
    Message& msg = messages->Data[output.MessageIndex];
    Content& content = msg.Content.Data[0];
    StrBuf notice = StrBuf_Make(arena, output.HeaderBytes + path.Length + overhead);
    StrBuf_Append(&notice, StrView{content.Text.Data, output.HeaderBytes});
    StrBuf_Append(&notice, prefix);
    StrBuf_AppendU64(&notice, output.Offset);
    StrBuf_AppendCStr(&notice, powerShell ? ";$n=" : " count=");
    StrBuf_AppendU64(&notice, content.Text.Length);
    StrBuf_AppendCStr(&notice, powerShell
        ? ";[Console]::OpenStandardOutput().Write($r.ReadBytes($n),0,$n)}finally{$r.Dispose()}]"
        : " 2>/dev/null]");
    content = Content_Text(StrBuf_View(&notice));
    msg.Process.HeaderBytes = output.HeaderBytes;
  }
  StripMismatchedSignatures(Array_Last(&outputs)->MessageIndex, messages);
  return true;
}

bool IsTrimNotice(const Message& msg) {
  return msg.Kind == Role::User && msg.Content.Count &&
         StrView_StartsWith(msg.Content.Data[0].Text, TRIM_NOTICE_PREFIX);
}

u32 LastStep(const Array<Message>& messages) {
  for (u32 i = messages.Count; i > 0; i--)
    if (messages.Data[i - 1].Kind == Role::Assistant &&
        SessionReplay_ShouldReplayAssistant(messages.Data[i - 1]))
      return i - 1;
  return messages.Count;
}

// Drops from the oldest end: a step is an assistant message and its tool results.
void DropOldest(Array<Message>* messages, bool users, u32 target) {
  u32 tokens = AgentContext_EstimateContextTokens(messages->Data, messages->Count);
  u32 keepFrom = LastStep(*messages);
  if (users) {
    keepFrom = messages->Count;
    while (keepFrom && messages->Data[keepFrom - 1].Kind != Role::User) keepFrom--;
    if (keepFrom) keepFrom--;
  }
  bool drop = false;
  u32 kept = 0;
  for (u32 i = 0; i < messages->Count; i++) {
    const Message msg = messages->Data[i];
    if (i >= keepFrom)
      drop = false;
    else if (msg.Kind == Role::User)
      drop = users && tokens > target && !IsTrimNotice(msg);
    else if (msg.Kind == Role::Assistant)
      drop = !users && tokens > target;
    if (drop)
      tokens -= AgentContext_EstimateMessageTokens(&msg);
    else
      messages->Data[kept++] = msg;
  }
  messages->Count = kept;
}

bool TrimContext(WorkingContextExtension* state, Arena* arena, Array<Message>* messages) {
  u32 before = AgentContext_EstimateContextTokens(messages->Data, messages->Count);
  u32 target = (state->ContextWindow ? ClippiMin(before, state->ContextWindow) : before) / 2;
  if (state->ContextPath.Length) {
    MaskOldOutputs(state, arena, messages, ClippiMin(RECENT_OUTPUT_TOKENS, target / 2));
    u32 lastStep = LastStep(*messages);
    u32 fixed = 0;
    for (u32 i = 0; i < messages->Count; i++)
      if (i >= lastStep || messages->Data[i].Kind == Role::User)
        fixed += AgentContext_EstimateMessageTokens(&messages->Data[i]);
    if (fixed > target) MaskOldOutputs(state, arena, messages, 0);
  }
  DropOldest(messages, false, target);
  DropOldest(messages, true, target);
  if (AgentContext_EstimateContextTokens(messages->Data, messages->Count) >= before)
    return false;

  if (!IsTrimNotice(messages->Data[0])) {
    StrBuf notice = StrBuf_Make(arena, 320);
    StrBuf_Append(&notice, TRIM_NOTICE_PREFIX);
    StrBuf_AppendCStr(&notice,
                      "this conversation outgrew the context window, so older messages were "
                      "dropped or shortened. Shortened outputs say how to retrieve them.");
    if (state->TranscriptPath.Length) {
      StrBuf_AppendCStr(&notice, " Full transcript: ");
      StrBuf_Append(&notice, state->TranscriptPath);
    }
    StrBuf_AppendChar(&notice, ']');
    Array_Push(messages, Message{});
    memmove(messages->Data + 1, messages->Data, (messages->Count - 1) * sizeof(Message));
    messages->Data[0] = Message_User(arena, StrBuf_View(&notice));
  }
  StripMismatchedSignatures(UnchangedPrefixCount(state->LastSentMessages, *messages),
                            messages);
  return true;
}

SessionResult HookBeforeRun(void* user, Arena*, Message*) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  state->RunHasActiveContext = false;
  return SessionResult_Ok();
}

SessionResult HookBeforeContext(void* user, Arena* arena, AgentTurnKind turn,
                                DurableId, Array<Message>* ioMessages) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  if (turn != AgentTurnKind::Run || !ioMessages) return SessionResult_Ok();

  if (!state->RunHasActiveContext) {
    if (state->RestorePending) {
      state->RestorePending = false;
      RestoreTrimmed(state, *ioMessages);
    }
    // Identify the previous model before splicing edits that may omit its metadata.
    u32 durableCount = ioMessages->Count;
    bool switching = ShouldHandoff(state, *ioMessages);
    if (durableCount < state->OverrideDurableCount) ClearOverride(state);
    if (state->HasOverride) {
      u32 tailCount = durableCount - state->OverrideDurableCount;
      Array<Message> spliced = CloneMessages(arena, state->ActiveOverride, tailCount);
      for (u32 i = state->OverrideDurableCount; i < durableCount; i++)
        Array_Push(&spliced, ioMessages->Data[i]);
      *ioMessages = spliced;
    }
    if (switching && MaskOldOutputs(state, arena, ioMessages, RECENT_OUTPUT_TOKENS))
      StoreOverride(state, *ioMessages, durableCount);
  }

  state->LastSentMessages = StoreMessages(&state->SentMem, *ioMessages);
  return SessionResult_Ok();
}

SessionResult HookBeforeProvider(void* user, Arena*, AgentTurnKind turn,
                                 u32 attemptIndex,
                                 AgentHarnessProviderInput* io) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  if (turn != AgentTurnKind::Run || attemptIndex != 0 || !io)
    return SessionResult_Ok();
  u32 window = io->Options.Profile.ContextWindow ? io->Options.Profile.ContextWindow
                                                 : io->ModelInfo.ContextWindow;
  if (window) state->ContextWindow = window;
  state->VisionUnsupported = !Model_SupportsVision(&io->ModelInfo);
  return SessionResult_Ok();
}

// Borrow the payloads until the snapshot is written or the override is copied.
Array<Message> WithTurn(Arena* arena, const Array<Message>& sent, const Message* assistant,
                        const Array<Message>& results) {
  Array<Message> live = Array_Make<Message>(arena, sent.Count + 1 + results.Count);
  for (u32 i = 0; i < sent.Count; i++) Array_Push(&live, sent.Data[i]);
  if (assistant) Array_Push(&live, *assistant);
  for (u32 i = 0; i < results.Count; i++) Array_Push(&live, results.Data[i]);
  return live;
}

SessionResult HookAfterProvider(void* user, Arena* arena, AgentTurnKind turn,
                                u32, Message* ioAssistant) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  if (turn != AgentTurnKind::Run || !ioAssistant || ioAssistant->ContextOverflow)
    return SessionResult_Ok();

  state->TurnIndex++;
  const Usage& use = ioAssistant->Use;
  state->LastTurnInput = use.Input;
  state->LastTurnCacheRead = use.CacheRead;
  state->TotalInput += use.Input;
  state->TotalCacheRead += use.CacheRead;
  state->TotalOutput += use.Output;
  u32 reported = AgentContext_UsageTokens(&use);
  if (reported) state->ContextTokens = reported;

  u32 calls = 0;
  for (u32 i = 0; i < ioAssistant->Content.Count; i++) {
    if (ioAssistant->Content.Data[i].Kind == ContentKind::ToolCall) calls++;
  }
  state->TurnToolCallCount = calls;
  state->TurnToolsCompleted = 0;

  if (state->ContextPath.Length) {
    Array<Message> live = WithTurn(arena, state->LastSentMessages, ioAssistant, {});
    if (!reported) {
      state->ContextTokens =
          AgentContext_EstimateContextTokens(live.Data, live.Count);
    }
    WriteSnapshot(state, live.Data, live.Count, state->LastSentMessages.Count);
  }
  return SessionResult_Ok();
}

SessionResult HookContextOverflow(void* user, Arena* arena, const AgentTurnContext* context,
                                  u32 retryIndex, Message* ioAssistant,
                                  AgentNextTurnUpdate* out) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  Array<Message> trimmed = CloneMessages(arena, state->LastSentMessages, 1);
  if (retryIndex >= AGENT_CONTEXT_OVERFLOW_RETRIES || !TrimContext(state, arena, &trimmed)) {
    StrBuf error = StrBuf_Make(arena, 320);
    StrBuf_AppendCStr(&error, "the conversation does not fit the context window of ");
    StrBuf_Append(&error, ioAssistant->Model.Length ? ioAssistant->Model : SVL("this model"));
    StrBuf_AppendCStr(&error,
                      ", even with older context trimmed. Start a new session (/clear), switch "
                      "to a model with a larger window (/model), or send a shorter message. "
                      "Provider error: ");
    StrBuf_Append(&error, ioAssistant->ErrorMessage);
    ioAssistant->ErrorMessage = StrBuf_View(&error);
    return SessionResult_Ok();
  }
  StoreOverride(state, trimmed, context->Context.Count);
  state->RunHasActiveContext = true;
  state->Trimmed = true;
  SaveTrimmed(state, context->Context);
  out->HasContext = true;
  out->Context = trimmed;
  return SessionResult_Ok();
}

void AppendFooter(Arena* arena, ContentArray* content, StrView footer) {
  for (u32 i = content->Count; i > 0; i--) {
    Content& c = content->Data[i - 1];
    if (c.Kind != ContentKind::Text) continue;
    StrBuf joined = StrBuf_Make(arena, c.Text.Length + footer.Length + 2);
    StrBuf_Append(&joined, c.Text);
    if (joined.Length && joined.Data[joined.Length - 1] != '\n')
      StrBuf_AppendChar(&joined, '\n');
    StrBuf_Append(&joined, footer);
    c.Text = StrBuf_View(&joined);
    return;
  }
  if (!content->Data) *content = Array_Make<Content>(arena, 1);
  Array_Push(content, Content_Text(footer));
}

void HookAfterTool(void* user, Arena* arena, StrView, StrView, const ToolArgs*,
                   ToolOutcome* io) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  if (!io) return;
  state->TurnToolsCompleted++;
  if (state->TurnToolsCompleted < state->TurnToolCallCount) return;
  AppendFooter(arena, &io->Content, WorkingContext_FormatMeter(arena, state, NowMillis()));
}

void AppendNoticeToMessages(Arena* arena, Array<Message>* messages,
                            StrView notice) {
  Message* last = Array_Last(messages);
  if (last && last->Kind == Role::ToolResult)
    AppendFooter(arena, &last->Content, notice);
  else
    Array_Push(messages, Message_User(arena, notice));
}

SessionResult HookPrepareNextTurn(void* user, Arena* arena,
                                  const AgentTurnContext* context,
                                  AgentNextTurnUpdate* out) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  if (!context || !out || context->Turn != AgentTurnKind::Run)
    return SessionResult_Ok();

  const Array<Message> current = state->HasOverride
      ? WithTurn(arena, state->LastSentMessages, context->Assistant, context->ToolResults)
      : context->Context;

  if (!state->ContextPath.Length || !state->HasLastWrittenHash) {
    if (state->HasOverride) StoreOverride(state, current, context->Context.Count);
    return SessionResult_Ok();
  }

  StrView diskText = {};
  FileIoResult read = File_ReadAll(arena, state->ContextPath, &diskText,
                                   MAX_CONTEXT_FILE_BYTES);
  bool changed = true;
  if (read == FileIoResult::Success) {
    byte diskHash[SHA256_DIGEST_SIZE];
    Sha256((const byte*)diskText.Data, diskText.Length, diskHash);
    changed = memcmp(diskHash, state->LastWrittenHash, SHA256_DIGEST_SIZE) != 0;
  }

  StrBuf error = {};
  Array<Message> edited = {};
  if (changed) error = StrBuf_Make(arena, 256);
  if (changed && read == FileIoResult::Success &&
      ParseAndValidateContext(state, arena, diskText, &context->ToolResults, &edited, &error)) {
    ReattachProcesses(arena, current, &edited);
    StripMismatchedSignatures(UnchangedPrefixCount(current, edited), &edited);
    u32 beforeTokens =
        AgentContext_EstimateContextTokens(current.Data, current.Count);
    u32 afterTokens =
        AgentContext_EstimateContextTokens(edited.Data, edited.Count);
    u32 warmCount = state->LastSentMessages.Count;
    u32 preservedCount = UnchangedPrefixCount(state->LastSentMessages, edited);
    u32 warmTokens = AgentContext_EstimateContextTokens(
        state->LastSentMessages.Data, warmCount);
    u32 preservedTokens =
        AgentContext_EstimateContextTokens(edited.Data, preservedCount);

    StrBuf notice = StrBuf_Make(arena, 192);
    StrBuf_AppendCStr(&notice, "[context.json applied: ");
    StrBuf_AppendU64(&notice, current.Count);
    StrBuf_AppendCStr(&notice, "->");
    StrBuf_AppendU64(&notice, edited.Count);
    StrBuf_AppendCStr(&notice, " msgs, ~");
    AppendCompactCount(&notice, beforeTokens);
    StrBuf_AppendCStr(&notice, "->~");
    AppendCompactCount(&notice, afterTokens);
    StrBuf_AppendCStr(&notice, " tok");
    if (warmCount > 0) {
      StrBuf_AppendCStr(&notice, " | cached prefix kept ");
      StrBuf_AppendU64(&notice, preservedCount);
      StrBuf_AppendChar(&notice, '/');
      StrBuf_AppendU64(&notice, warmCount);
      StrBuf_AppendCStr(&notice, " (~");
      AppendCompactCount(&notice, preservedTokens);
      StrBuf_AppendCStr(&notice, "/~");
      AppendCompactCount(&notice, warmTokens);
      StrBuf_AppendCStr(&notice, " tok)");
    }
    StrBuf_AppendChar(&notice, ']');
    AppendNoticeToMessages(arena, &edited, StrBuf_View(&notice));

    StoreOverride(state, edited, context->Context.Count);
    if (state->Trimmed) SaveTrimmed(state, context->Context);
    state->ContextTokens =
        AgentContext_EstimateContextTokens(edited.Data, edited.Count);
    WriteSnapshot(state, edited.Data, edited.Count, preservedCount);
    out->HasContext = true;
    out->Context = edited;
    state->RunHasActiveContext = true;
    return SessionResult_Ok();
  }

  if (state->HasOverride) StoreOverride(state, current, context->Context.Count);
  u32 warm = ClippiMin(state->LastSentMessages.Count, current.Count);
  WriteSnapshot(state, current.Data, current.Count, warm);
  if (!changed) return SessionResult_Ok();

  if (read != FileIoResult::Success)
    StrBuf_AppendCStr(&error, read == FileIoResult::TooLarge
                                  ? "context.json exceeds size limit"
                                  : "context.json was removed or unreadable");
  StrBuf notice = StrBuf_Make(arena, error.Length + 48);
  StrBuf_AppendCStr(&notice, "[context.json error: ");
  StrBuf_Append(&notice, StrBuf_View(&error));
  StrBuf_AppendCStr(&notice, "; reverted]");
  out->HasContext = true;
  out->Context = CloneMessages(arena, current, 1);
  AppendNoticeToMessages(arena, &out->Context, StrBuf_View(&notice));
  state->RunHasActiveContext = true;
  return SessionResult_Ok();
}

SessionResult HookBeforeNavigation(void* user, Arena*, DurableId*) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  ClearOverride(state);
  state->RestorePending = !state->OwnedTempPath && state->ContextPath.Length;
  state->HasLastWrittenHash = false;
  return SessionResult_Ok();
}

void ExtensionSessionChanged(void* user, const AppSessionContext* session) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  CleanupTempFiles(state);
  ClearOverride(state);
  ArenaReset(&state->SentMem);
  ArenaTrim(&state->SentMem, 0);
  ArenaReset(&state->SessionMem);
  ArenaTrim(&state->SessionMem, 0);

  state->HasLastWrittenHash = false;
  state->LastSentMessages = {};
  state->Signatures = Array<ContextSigEntry>{nullptr, 0, 0, &state->SessionMem};
  state->NextSigId = 0;
  state->TurnIndex = 0;
  state->ContextTokens = 0;
  state->LastTurnInput = 0;
  state->LastTurnCacheRead = 0;
  state->TotalInput = 0;
  state->TotalCacheRead = 0;
  state->TotalOutput = 0;
  state->StartedMs = NowMillis();
  state->TurnToolCallCount = 0;
  state->TurnToolsCompleted = 0;
  state->TranscriptPath = {};
  state->RestorePending = false;

  if (!session) return;
  state->WorkingDirectory =
      StrView_Dup(&state->SessionMem, session->WorkingDirectory);
  if (session->ArtifactDirectory.Length) {
    state->ContextPath = Fs_Join(&state->SessionMem, session->ArtifactDirectory,
                                 SVL("context.json"));
    state->TranscriptPath = StrView_Dup(&state->SessionMem, session->TranscriptPath);
    state->RestorePending = true;
  } else {
    state->ContextPath = MakeTempContextPath(&state->SessionMem);
    state->OwnedTempPath = state->ContextPath.Length > 0;
  }
}

void ExtensionShutdown(void* user) {
  WorkingContextExtension* state = (WorkingContextExtension*)user;
  CleanupTempFiles(state);
  ArenaRelease(&state->SentMem);
  ArenaRelease(&state->OverrideMem);
  ArenaRelease(&state->SessionMem);
}

}

void WorkingContext_Init(WorkingContextExtension* state, const AgentHarnessConfig* config,
                         const bool* handoffEnabled) {
  *state = {};
  for (u32 i = 0; config && i < config->ToolCount; i++) {
    if (!IsShell(config->Tools[i].Name)) continue;
    state->HandoffModel = &config->ModelInfo;
    state->HandoffEnabled = handoffEnabled;
    break;
  }
  state->SessionMem = ArenaCreate((usize)64 << 20);
  state->Signatures = Array<ContextSigEntry>{nullptr, 0, 0, &state->SessionMem};
  state->StartedMs = NowMillis();
}

AppExtension WorkingContext_Make(WorkingContextExtension* state) {
  AppExtension ext = {};
  ext.User = state;
  ext.Hooks.User = state;
  ext.Hooks.BeforeRun = HookBeforeRun;
  ext.Hooks.BeforeContext = HookBeforeContext;
  ext.Hooks.BeforeProvider = HookBeforeProvider;
  ext.Hooks.AfterProvider = HookAfterProvider;
  ext.Hooks.OnContextOverflow = HookContextOverflow;
  ext.Hooks.AfterTool = HookAfterTool;
  ext.Hooks.PrepareNextTurn = HookPrepareNextTurn;
  ext.Hooks.BeforeNavigation = HookBeforeNavigation;
  ext.SessionChanged = ExtensionSessionChanged;
  ext.Shutdown = ExtensionShutdown;
  return ext;
}

StrView WorkingContext_FormatMeter(Arena* arena,
                                   const WorkingContextExtension* state,
                                   u64 nowMs) {
  StrBuf out = StrBuf_Make(arena, 160);
  StrBuf_AppendCStr(&out, "[meter] turn ");
  StrBuf_AppendU64(&out, state->TurnIndex);
  StrBuf_AppendCStr(&out, " | context ");
  AppendCompactCount(&out, state->ContextTokens);
  if (state->ContextWindow) {
    StrBuf_AppendChar(&out, '/');
    AppendCompactCount(&out, state->ContextWindow);
    u64 ctxPct =
        ((u64)state->ContextTokens * 100ULL + state->ContextWindow / 2) /
        state->ContextWindow;
    StrBuf_AppendCStr(&out, " (");
    StrBuf_AppendU64(&out, ctxPct);
    StrBuf_AppendCStr(&out, "%)");
  }
  u64 lastPrompt = (u64)state->LastTurnInput + state->LastTurnCacheRead;
  if (lastPrompt > 0) {
    u64 hitPct =
        ((u64)state->LastTurnCacheRead * 100ULL + lastPrompt / 2) / lastPrompt;
    StrBuf_AppendCStr(&out, " | cache ");
    StrBuf_AppendU64(&out, hitPct);
    StrBuf_AppendChar(&out, '%');
  }
  StrBuf_AppendCStr(&out, " | total in ");
  AppendCompactCount(&out, state->TotalInput + state->TotalCacheRead);
  StrBuf_AppendCStr(&out, " (cached ");
  AppendCompactCount(&out, state->TotalCacheRead);
  StrBuf_AppendCStr(&out, ") out ");
  AppendCompactCount(&out, state->TotalOutput);
  StrBuf_AppendCStr(&out, " | ");
  u64 elapsed = nowMs >= state->StartedMs ? nowMs - state->StartedMs : 0;
  AppendElapsed(&out, elapsed);
  return StrBuf_View(&out);
}
