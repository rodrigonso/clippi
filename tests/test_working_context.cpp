#include "app/working_context.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent/harness.h"
#include "base/arena.h"
#include "base/file_io.h"
#include "crypto/base64.h"
#include "crypto/random.h"
#include "json/json.h"
#include "script_provider.h"
#include "session/jsonl_repository.h"
#include "tools/exec.h"
#include "tools/fs.h"
#include "check.h"

#if defined(_WIN32)
#include <windows.h>
#include "base/win32_utf8.h"
#endif

namespace {

StrView MakeTempDir(Arena* arena, const char* tag) {
  StrBuf path = StrBuf_Make(arena, 256);
#if defined(_WIN32)
  wchar_t temp[MAX_PATH + 1];
  DWORD n = GetTempPathW(MAX_PATH + 1, temp);
  StrView tempDir = {};
  CHECK(n > 0 && n <= MAX_PATH && Win32_Utf8(arena, temp, n, &tempDir));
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
  u64 rnd = 0;
  RandomBytes((byte*)&rnd, sizeof(rnd));
  char buf[64];
  snprintf(buf, sizeof(buf), "clippi_%s_%016llx", tag, (unsigned long long)rnd);
  StrBuf_AppendCStr(&path, buf);
  StrView out = StrBuf_View(&path);
  CHECK(Fs_MkdirP(arena, out));
  return out;
}

StrView JoinPath(Arena* arena, StrView dir, const char* child) {
  StrBuf path = StrBuf_Make(arena, dir.Length + (u32)strlen(child) + 2);
  StrBuf_Append(&path, dir);
  if (path.Length && path.Data[path.Length - 1] != '/' &&
      path.Data[path.Length - 1] != '\\')
    StrBuf_AppendChar(&path, '/');
  StrBuf_AppendCStr(&path, child);
  return StrBuf_View(&path);
}

bool Contains(StrView hay, const char* needle) {
  u32 n = (u32)strlen(needle);
  if (n == 0 || n > hay.Length) return false;
  for (u32 i = 0; i + n <= hay.Length; i++) {
    if (memcmp(hay.Data + i, needle, n) == 0) return true;
  }
  return false;
}

StrView ReadText(Arena* arena, StrView path) {
  StrView out = {};
  FileIoResult r = File_ReadAll(arena, path, &out);
  CHECK(r == FileIoResult::Success);
  return out;
}

void WriteText(Arena* arena, StrView path, StrView text) {
  CHECK(File_WriteAtomic(arena, path, text) == FileIoResult::Success);
}

void TestMeterAndBatchFooter(Arena* arena) {
  WorkingContextExtension ext = {};
  WorkingContext_Init(&ext);
  AppExtension app = WorkingContext_Make(&ext);

  ext.StartedMs = 1000;
  ext.TurnIndex = 7;
  ext.ContextTokens = 42300;
  ext.ContextWindow = 200000;
  ext.LastTurnInput = 2500;
  ext.LastTurnCacheRead = 39800;
  ext.TotalInput = 29000;
  ext.TotalCacheRead = 89000;
  ext.TotalOutput = 14000;

  StrView meter = WorkingContext_FormatMeter(arena, &ext, 1000 + 134000);
  CHECK(StrView_EqCStr(
      meter,
      "[meter] turn 7 | context 42k/200k (21%) | cache 94% | total in 118k (cached 89k) out 14k | 2m14s"));

  Message assistant = Message_AssistantEmpty(arena);
  Array_Push(&assistant.Content, Content_ToolCall(SVL("c1"), SVL("shell"), SVL("{\"command\":\"a\"}")));
  Array_Push(&assistant.Content, Content_ToolCall(SVL("c2"), SVL("shell"), SVL("{\"command\":\"b\"}")));
  assistant.Use.Input = 500;
  assistant.Use.CacheRead = 100;
  assistant.Use.Output = 50;
  CHECK(SessionResult_IsOk(
      app.Hooks.AfterProvider(app.Hooks.User, arena, AgentTurnKind::Run, 0, &assistant)));

  ToolOutcome first = {};
  first.Content = Array_Make<Content>(arena, 1);
  Array_Push(&first.Content, Content_Text(SVL("out1")));
  app.Hooks.AfterTool(app.Hooks.User, arena, SVL("shell"), SVL("c1"), nullptr, &first);
  CHECK(!Contains(first.Content.Data[0].Text, "[meter]"));

  ToolOutcome second = {};
  second.Content = Array_Make<Content>(arena, 1);
  Array_Push(&second.Content, Content_Text(SVL("out2")));
  app.Hooks.AfterTool(app.Hooks.User, arena, SVL("shell"), SVL("c2"), nullptr, &second);
  CHECK(Contains(second.Content.Data[0].Text, "out2\n[meter] turn 8"));
  CHECK(Contains(second.Content.Data[0].Text, "| cache 17% |"));

  app.Shutdown(app.User);
}

void TestSnapshotNoOpEditAndPersistence(Arena* arena) {
  StrView dir = MakeTempDir(arena, "working_ctx");
  StrView artifacts = JoinPath(arena, dir, "session_art");
  CHECK(Fs_MkdirP(arena, artifacts));

  WorkingContextExtension ext = {};
  WorkingContext_Init(&ext);
  AppExtension app = WorkingContext_Make(&ext);

  AppSessionContext session = {};
  session.ArtifactDirectory = artifacts;
  session.WorkingDirectory = dir;
  app.SessionChanged(app.User, &session);
  CHECK(Contains(ext.ContextPath, "context.json"));

  Array<Message> msgs = Array_Make<Message>(arena, 4);
  Array_Push(&msgs, Message_User(arena, SVL("original long user prompt")));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.Hooks.User, arena, &msgs.Data[0])));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.Hooks.User, arena, AgentTurnKind::Run, DurableId{}, &msgs)));

  AgentHarnessProviderInput providerIn = {};
  providerIn.ModelInfo.ContextWindow = 128000;
  CHECK(SessionResult_IsOk(app.Hooks.BeforeProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &providerIn)));

  Message assistant1 = Message_AssistantEmpty(arena);
  Content thinking = Content_Thinking(SVL("secret plan"));
  thinking.Signature = SVL("{\"id\":\"rs_1\",\"encrypted_content\":\"ENC\"}");
  Array_Push(&assistant1.Content, thinking);
  Array_Push(&assistant1.Content, Content_Text(SVL("checking files")));
  Array_Push(&assistant1.Content,
             Content_ToolCall(SVL("c1"), SVL("shell"), SVL("{\"command\":\"ls\"}")));
  assistant1.Provider = SVL("openai");
  assistant1.Model = SVL("gpt-5");
  assistant1.Use.Input = 1000;
  assistant1.Use.Output = 100;
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &assistant1)));

  StrView snap1 = ReadText(arena, ext.ContextPath);
  CHECK(Contains(snap1, "\"sig\":\"s1\""));
  CHECK(!Contains(snap1, "encrypted_content"));
  CHECK(Contains(snap1, "original long user prompt"));
  CHECK(Contains(snap1, "\"idx\":0,\"role\":\"user\",\"tokens\":"));
  CHECK(Contains(snap1, "\"prefix_tokens\":"));
  CHECK(Contains(snap1, "\"cached\":true,\"content\":"));
  CHECK(Contains(snap1, "\"idx\":1,\"role\":\"assistant\",\"sig\":\"s1\""));
  CHECK(Contains(snap1, "\"cached\":false,\"content\":"));

  Message tr1 = Message_ToolResult(arena, SVL("c1"), SVL("shell"), SVL("a.txt"), false);
  AgentTurnContext tc1 = {};
  tc1.Turn = AgentTurnKind::Run;
  tc1.Assistant = &assistant1;
  tc1.ToolResults = Array_Make<Message>(arena, 1);
  Array_Push(&tc1.ToolResults, tr1);
  tc1.Context = Array_Make<Message>(arena, 3);
  Array_Push(&tc1.Context, msgs.Data[0]);
  Array_Push(&tc1.Context, assistant1);
  Array_Push(&tc1.Context, tr1);

  AgentNextTurnUpdate upd1 = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc1, &upd1)));
  CHECK(!upd1.HasContext);
  CHECK(ext.OverrideMem.Base == nullptr);

  Array<Message> msgs2 = tc1.Context;
  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.Hooks.User, arena, AgentTurnKind::Run, DurableId{}, &msgs2)));
  Message assistant2 = Message_AssistantEmpty(arena);
  Array_Push(&assistant2.Content,
             Content_ToolCall(SVL("c2"), SVL("shell"), SVL("{\"command\":\"edit_ctx\"}")));
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &assistant2)));

  static const byte kPng[] = {
      0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
      0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',
      0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01};
  StrView imgPath = JoinPath(arena, dir, "shot.png");
  CHECK(File_WriteAtomic(arena, imgPath,
                         StrView{(const char*)kPng, sizeof(kPng)}) ==
        FileIoResult::Success);

  StrView editedJson = SVL(
      "[\n"
      "  {\"role\":\"user\",\"content\":["
      "{\"type\":\"text\",\"text\":\"short summary\"},"
      "{\"type\":\"image\",\"path\":\"shot.png\"}"
      "]},\n"
      "  {\"role\":\"assistant\",\"sig\":\"s1\",\"content\":["
      "{\"type\":\"text\",\"text\":\"checking files\"},"
      "{\"type\":\"tool_call\",\"id\":\"c1\",\"name\":\"shell\",\"args\":{\"command\":\"ls\"}}"
      "]},\n"
      "  {\"role\":\"tool\",\"tool_call_id\":\"c1\",\"name\":\"shell\",\"content\":["
      "{\"type\":\"text\",\"text\":\"a.txt\"},"
      "{\"type\":\"image\",\"mime\":\"image/png\",\"data\":\"AAAA\"}"
      "]},\n"
      "  {\"role\":\"assistant\",\"content\":["
      "{\"type\":\"tool_call\",\"id\":\"c2\",\"name\":\"shell\",\"args\":{\"command\":\"edit_ctx\"}}"
      "]}\n"
      "]\n");
  WriteText(arena, ext.ContextPath, editedJson);

  Message tr2 = Message_ToolResult(arena, SVL("c2"), SVL("shell"), SVL("done"), false);
  AgentTurnContext tc2 = {};
  tc2.Turn = AgentTurnKind::Run;
  tc2.Assistant = &assistant2;
  tc2.ToolResults = Array_Make<Message>(arena, 1);
  Array_Push(&tc2.ToolResults, tr2);
  tc2.Context = Array_Make<Message>(arena, 5);
  Array_Push(&tc2.Context, msgs.Data[0]);
  Array_Push(&tc2.Context, assistant1);
  Array_Push(&tc2.Context, tr1);
  Array_Push(&tc2.Context, assistant2);
  Array_Push(&tc2.Context, tr2);

  AgentNextTurnUpdate upd2 = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc2, &upd2)));
  CHECK(upd2.HasContext);
  CHECK(upd2.Context.Count == 5);
  CHECK(upd2.Context.Data[0].Content.Count == 2);
  CHECK(StrView_EqCStr(upd2.Context.Data[0].Content.Data[0].Text, "short summary"));
  CHECK(upd2.Context.Data[0].Content.Data[1].Kind == ContentKind::Image);
  CHECK(StrView_EqCStr(upd2.Context.Data[0].Content.Data[1].ImageMimeType, "image/png"));
  StrView expectedB64 = Base64Encode(arena, kPng, sizeof(kPng));
  CHECK(StrView_Eq(upd2.Context.Data[0].Content.Data[1].ImageData, expectedB64));
  CHECK(upd2.Context.Data[1].Content.Count == 3);
  CHECK(upd2.Context.Data[1].Content.Data[0].Kind == ContentKind::Thinking);
  CHECK(Contains(upd2.Context.Data[1].Content.Data[0].Signature, "encrypted_content"));
  CHECK(StrView_EqCStr(upd2.Context.Data[1].Provider, "openai"));
  CHECK(upd2.Context.Data[2].Content.Count == 2);
  CHECK(upd2.Context.Data[2].Content.Data[1].Kind == ContentKind::Image);
  CHECK(StrView_EqCStr(upd2.Context.Data[2].Content.Data[1].ImageData, "AAAA"));
  CHECK(upd2.Context.Data[4].Kind == Role::ToolResult);
  CHECK(StrView_EqCStr(upd2.Context.Data[4].ToolCallId, "c2"));
  CHECK(Contains(upd2.Context.Data[4].Content.Data[0].Text,
                 "[context.json applied: 5->5 msgs"));
  CHECK(Contains(upd2.Context.Data[4].Content.Data[0].Text,
                 "cached prefix kept 0/3"));

  Array<Message> msgs3 = upd2.Context;
  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.Hooks.User, arena, AgentTurnKind::Run, DurableId{}, &msgs3)));
  Message assistant3 = Message_AssistantEmpty(arena);
  Array_Push(&assistant3.Content,
             Content_ToolCall(SVL("c3"), SVL("shell"), SVL("{\"command\":\"prune_tail\"}")));
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &assistant3)));

  StrView tailEditJson = SVL(
      "[\n"
      "  {\"idx\":0,\"role\":\"user\",\"tokens\":999,\"cached\":true,\"content\":["
      "{\"type\":\"text\",\"text\":\"short summary\"},"
      "{\"type\":\"image\",\"path\":\"shot.png\"}"
      "]},\n"
      "  {\"idx\":1,\"role\":\"assistant\",\"sig\":\"s1\",\"content\":["
      "{\"type\":\"text\",\"text\":\"checking files\"},"
      "{\"type\":\"tool_call\",\"id\":\"c1\",\"name\":\"shell\",\"args\":{\"command\":\"ls\"}}"
      "]},\n"
      "  {\"idx\":2,\"role\":\"tool\",\"tool_call_id\":\"c1\",\"name\":\"shell\",\"content\":["
      "{\"type\":\"text\",\"text\":\"pruned tool output\"}"
      "]},\n"
      "  {\"role\":\"assistant\",\"content\":["
      "{\"type\":\"tool_call\",\"id\":\"c3\",\"name\":\"shell\",\"args\":{\"command\":\"prune_tail\"}}"
      "]}\n"
      "]\n");
  WriteText(arena, ext.ContextPath, tailEditJson);

  Message tr3 = Message_ToolResult(arena, SVL("c3"), SVL("shell"), SVL("ok"), false);
  AgentTurnContext tc3 = {};
  tc3.Turn = AgentTurnKind::Run;
  tc3.Assistant = &assistant3;
  tc3.ToolResults = Array_Make<Message>(arena, 1);
  Array_Push(&tc3.ToolResults, tr3);
  tc3.Context = Array_Make<Message>(arena, 7);
  for (u32 i = 0; i < tc2.Context.Count; i++) Array_Push(&tc3.Context, tc2.Context.Data[i]);
  Array_Push(&tc3.Context, assistant3);
  Array_Push(&tc3.Context, tr3);

  AgentNextTurnUpdate upd3 = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc3, &upd3)));
  CHECK(upd3.HasContext);
  CHECK(upd3.Context.Count == 5);
  CHECK(Contains(upd3.Context.Data[4].Content.Data[0].Text,
                 "[context.json applied: 7->5 msgs"));
  CHECK(Contains(upd3.Context.Data[4].Content.Data[0].Text,
                 "cached prefix kept 2/5"));
  StrView snap3 = ReadText(arena, ext.ContextPath);
  JsonValue* parsedSnap3 = Json_ParseCopy(arena, snap3);
  CHECK(Json_IsArray(parsedSnap3) && parsedSnap3->Count == 5);
  CHECK(Json_GetBool(parsedSnap3->Items[0], "cached", false));
  CHECK(Json_GetBool(parsedSnap3->Items[1], "cached", false));
  CHECK(!Json_GetBool(parsedSnap3->Items[2], "cached", true));
  CHECK(Json_GetInt(parsedSnap3->Items[0], "prefix_tokens", 0) > 0);
  CHECK(Json_GetInt(parsedSnap3->Items[1], "prefix_tokens", 0) >=
        Json_GetInt(parsedSnap3->Items[0], "prefix_tokens", 0));

  Message user2 = Message_User(arena, SVL("follow-up question"));
  Array<Message> run2Durable = Array_Make<Message>(arena, 8);
  for (u32 i = 0; i < tc3.Context.Count; i++) Array_Push(&run2Durable, tc3.Context.Data[i]);
  Array_Push(&run2Durable, user2);

  CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.Hooks.User, arena, &user2)));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.Hooks.User, arena, AgentTurnKind::Run, DurableId{}, &run2Durable)));
  CHECK(run2Durable.Count == 6);
  CHECK(StrView_EqCStr(run2Durable.Data[0].Content.Data[0].Text, "short summary"));
  CHECK(StrView_EqCStr(run2Durable.Data[5].Content.Data[0].Text, "follow-up question"));

  DurableId navTarget = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.BeforeNavigation(app.Hooks.User, arena, &navTarget)));
  CHECK_ALL(!ext.HasOverride, ext.OverrideMem.Committed == 0);

  app.SessionChanged(app.User, nullptr);
  CHECK_ALL(ext.SentMem.Committed == 0, ext.SessionMem.Committed == 0);

  app.Shutdown(app.User);
}

void CheckObservationIndex(Arena* arena, StrView saved, const Message& first,
                           const Message& second) {
  u32 payload = first.Content.Data[0].Text.Length + second.Content.Data[0].Text.Length;
  CHECK(saved.Length > payload && saved.Data[payload] == '\n');
  if (saved.Length <= payload) return;
  JsonValue* index = Json_ParseCopy(arena, {saved.Data + payload, saved.Length - payload});
  CHECK(Json_IsArray(index) && index->Count == 2);
  if (!Json_IsArray(index) || index->Count != 2) return;

  const Message* originals[] = {&first, &second};
  for (u32 i = 0; i < index->Count; i++) {
    const JsonValue* entry = index->Items[i];
    CHECK(StrView_Eq(Json_GetStr(entry, "tool_call_id"), originals[i]->ToolCallId));
    u32 offset = (u32)Json_GetInt(entry, "offset", -1);
    u32 length = (u32)Json_GetInt(entry, "bytes", -1);
    CHECK(offset <= payload && length <= payload - offset &&
          StrView_Eq(StrView{saved.Data + offset, length}, originals[i]->Content.Data[0].Text));
  }
}

void CheckRetrieval(Arena* arena, StrView notice, StrView expected) {
  constexpr StrView prefix = SVL("[Earlier output. Retrieve: ");
  bool valid = StrView_StartsWith(notice, prefix) && StrView_EndsWith(notice, SVL("]"));
  CHECK(valid);
  if (!valid) return;
  StrView command = {notice.Data + prefix.Length, notice.Length - prefix.Length - 1};
  StrBuf output = StrBuf_Make(arena, expected.Length + 1);
  ExecResult result = Exec_RunStreaming(
      arena, {}, command, 15000, nullptr,
      [](void* user, StrView chunk) {
        StrBuf_Append((StrBuf*)user, chunk);
        return true;
      }, &output);
  CHECK_ALL(result.Spawned, !result.TimedOut, result.ExitCode == 0,
            StrView_Eq(StrBuf_View(&output), expected));
}

void TestSwitchMasksOnlyOldShellOutput(Arena* arena) {
  Tool shell = {};
  shell.Name = SVL("shell");
  AgentHarnessConfig config = {};
  config.Tools = &shell;
  config.ToolCount = 1;
  config.ModelInfo.Provider = SVL("a");
  config.ModelInfo.Id = SVL("model");
  WorkingContextExtension ext = {};
  bool enabled = true;
  WorkingContext_Init(&ext, &config, &enabled);
  AppExtension app = WorkingContext_Make(&ext);
  AppSessionContext session = {};
  session.ArtifactDirectory = MakeTempDir(arena, "context switch's $id \xe2\x80\x99");
  app.SessionChanged(app.User, &session);

  constexpr u32 resultBytes = 15979;
  char* bytes = ArenaPushArray(arena, char, resultBytes);
  memset(bytes, 'x', resultBytes);
  StrView firstLine = SVL("line one\r\n\xc3\xa9\n");
  memcpy(bytes, firstLine.Data, firstLine.Length);
  StrView large = {bytes, resultBytes};
  StrView old = {bytes, 1024};
  Array<Message> history = Array_Make<Message>(arena, 20);
  Array_Push(&history, Message_User(arena, SVL("keep the original request")));
  auto assistant = [&]() {
    Message msg = Message_AssistantEmpty(arena);
    msg.Provider = config.ModelInfo.Provider;
    msg.Model = config.ModelInfo.Id;
    return msg;
  };
  u32 batch = history.Count;
  Array_Push(&history, assistant());
  auto result = [&](StrView id, StrView name, StrView text, bool error = false) {
    Array_Push(&history.Data[batch].Content, Content_ToolCall(id, name, SVL("{}")));
    Array_Push(&history, Message_ToolResult(arena, id, name, text, error));
  };
  result(SVL("old\"1"), shell.Name, old);
  result(SVL("failed"), shell.Name, large, true);
  result(SVL("answer"), SVL("ask_user"), large);
  result(SVL("small"), shell.Name, StrView{bytes, 1023});
  StrBuf persistent = StrBuf_Make(arena, 16100);
  constexpr StrView header = SVL("session_id: build\nstatus: running\n");
  StrBuf_Append(&persistent, header);
  StrBuf_Append(&persistent, large);
  result(SVL("running"), SVL("persistent_shell"), StrBuf_View(&persistent));
  history.Data[history.Count - 1].Process = {SVL("build"), 0, header.Length, ProcessState::Running, false};
  result(SVL("recent1"), shell.Name, large);
  result(SVL("recent2"), shell.Name, large);
  CHECK(AgentContext_EstimateContextTokens(history.Data + 7, 2) == 8000);
  Message answer = assistant();
  Array_Push(&answer.Content, Content_Thinking(SVL("prior reasoning")));
  Array_Push(&answer.Content, Content_Text(SVL("continue here")));
  Array_Push(&history, answer);
  Array_Push(&history, Message_User(arena, SVL("next")));

  auto request = [&]() {
    Array<Message> messages = Array_Make<Message>(arena, history.Count);
    for (u32 i = 0; i < history.Count; i++)
      Array_Push(&messages, Message_Clone(arena, history.Data[i]));
    CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.User, arena, Array_Last(&messages))));
    CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
        app.User, arena, AgentTurnKind::Run, DurableId{}, &messages)));
    return messages;
  };
  Array<Message> same = request();
  CHECK(!ext.HasOverride && StrView_Eq(same.Data[2].Content.Data[0].Text, old));
  config.ModelInfo.Provider = SVL("b");
  enabled = false;
  Array<Message> inlineOnly = request();
  CHECK_ALL(!ext.HasOverride, StrView_Eq(inlineOnly.Data[2].Content.Data[0].Text, old),
            inlineOnly.Data[9].Content.Count == 2);
  enabled = true;
  Array<Message> switched = request();
  CHECK_ALL(ext.HasOverride, switched.Count == history.Count,
            StrView_EqCStr(switched.Data[2].ToolCallId, "old\"1"),
            switched.Data[1].Content.Count == 7,
            switched.Data[9].Content.Count == 1,
            StrView_EqCStr(switched.Data[9].Content.Data[0].Text, "continue here"));
  const u32 unchanged[] = {0, 3, 4, 5, 7, 8, 10};
  for (u32 i : unchanged)
    CHECK(StrView_Eq(switched.Data[i].Content.Data[0].Text,
                     history.Data[i].Content.Data[0].Text));
  StrView notice = switched.Data[2].Content.Data[0].Text;
  bool listed = false;
  Array<FsEntry> files = Fs_ListDir(arena, session.ArtifactDirectory, &listed);
  CHECK(listed && files.Count == 1);
  if (!listed || files.Count != 1) {
    app.Shutdown(app.User);
    return;
  }
  StrView path = Fs_Join(arena, session.ArtifactDirectory, files.Data[0].Name);
  StrView running = switched.Data[6].Content.Data[0].Text;
  CheckRetrieval(arena, notice, old);
  CHECK(StrView_StartsWith(running, header));
  if (running.Length >= header.Length)
    CheckRetrieval(arena, {running.Data + header.Length, running.Length - header.Length},
                   StrBuf_View(&persistent));
  StrView saved = ReadText(arena, path);
  CheckObservationIndex(arena, saved, history.Data[2], history.Data[6]);
  CHECK(AgentContext_EstimateContextTokens(switched.Data, switched.Count) + 4000 <
        AgentContext_EstimateContextTokens(history.Data, history.Count));

  Message reply = assistant();
  Array_Push(&reply.Content, Content_Text(SVL("resumed")));
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(app.User, arena, AgentTurnKind::Run, 0, &reply)));
  Array_Push(&history, reply);
  AgentTurnContext turn = {};
  turn.Turn = AgentTurnKind::Run;
  turn.Assistant = &reply;
  turn.Context = history;
  AgentNextTurnUpdate update = {};
  CHECK(SessionResult_IsOk(app.Hooks.PrepareNextTurn(app.User, arena, &turn, &update)));
  CHECK(!update.HasContext);
  Array_Push(&history, Message_User(arena, SVL("follow up")));
  Array<Message> next = request();
  CHECK(next.Count == history.Count);
  CHECK(next.Count > 2 && StrView_Eq(next.Data[2].Content.Data[0].Text, notice));
  CHECK(next.Count >= 2 && StrView_EqCStr(next.Data[next.Count - 2].Content.Data[0].Text, "resumed"));
  const Message* followUp = Array_Last(&next);
  CHECK(followUp && StrView_EqCStr(followUp->Content.Data[0].Text, "follow up"));
  CHECK(StrView_Eq(history.Data[2].Content.Data[0].Text, old));

  batch = history.Count;
  Array_Push(&history, assistant());
  result(SVL("new1"), shell.Name, large);
  result(SVL("new2"), shell.Name, large);
  Array_Push(&history, Message_User(arena, SVL("switch again")));
  config.ModelInfo.Id = SVL("other");
  enabled = false;
  Array<Message> disabled = request();
  CHECK_ALL(StrView_Eq(disabled.Data[2].Content.Data[0].Text, notice),
            StrView_Eq(disabled.Data[7].Content.Data[0].Text, large));
  enabled = true;
  Array<Message> again = request();
  CHECK(StrView_Eq(again.Data[2].Content.Data[0].Text, notice));
  CHECK(StrView_Eq(again.Data[6].Content.Data[0].Text, running));
  CheckRetrieval(arena, again.Data[7].Content.Data[0].Text, large);
  CHECK(!Contains(again.Data[7].Content.Data[0].Text, StrView_DupCStr(arena, files.Data[0].Name)));
  CHECK(Fs_ListDir(arena, session.ArtifactDirectory, &listed).Count == 3 && listed);
  CHECK(StrView_Eq(ReadText(arena, path), saved));

  AppSessionContext ephemeral = {};
  app.SessionChanged(app.User, &ephemeral);
  Array<Message> changedModel = request();
  CheckRetrieval(arena, changedModel.Data[2].Content.Data[0].Text, old);
  CHECK(ext.TempOutputs.Count == 1);
  StrView temp = ext.TempOutputs.Count ? StrView_Dup(arena, ext.TempOutputs.Data[0]) : StrView{};
  CHECK(Fs_Exists(temp));
  app.Shutdown(app.User);
  CHECK(!Fs_Exists(temp) && Fs_Exists(path));
  CHECK(Fs_RemoveTree(arena, session.ArtifactDirectory));
}

bool SameProcess(const ToolProcess& a, const ToolProcess& b) {
  return StrView_Eq(a.SessionId, b.SessionId) && a.State == b.State &&
         a.HasExitCode == b.HasExitCode && a.ExitCode == b.ExitCode &&
         a.HeaderBytes == b.HeaderBytes;
}

void TestMaskingUsesProcessMetadata(Arena* arena) {
  Tool shell = {};
  shell.Name = SVL("shell");
  AgentHarnessConfig config = {};
  config.Tools = &shell;
  config.ToolCount = 1;
  config.ModelInfo.Provider = SVL("a");
  config.ModelInfo.Id = SVL("model");
  WorkingContextExtension ext = {};
  WorkingContext_Init(&ext, &config);
  AppExtension app = WorkingContext_Make(&ext);
  AppSessionContext session = {};
  session.ArtifactDirectory = MakeTempDir(arena, "mask_metadata");
  app.SessionChanged(app.User, &session);

  constexpr StrView notice = SVL("[Earlier output. Retrieve: ");
  struct Case {
    const char* Header;
    ToolProcess Process;
    bool Healthy;
  } cases[] = {
      {"session_id: ps-1\nstatus: exited (code 0)\n", {{}, 0, 0, ProcessState::Exited, true}, true},
      {"[ps-1 has not finished yet]\n", {{}, 0, 0, ProcessState::Running, false}, true},
      {"session_id: ps-1\nstatus: exited (code 3)\n", {{}, 3, 0, ProcessState::Exited, true}, false},
      {"session_id: ps-1\nstatus: killed\n", {{}, 0, 0, ProcessState::Killed, false}, false},
      {"session_id: ps-1\nstatus: exited (code -1)\n", {{}, -1, 0, ProcessState::Exited, false}, false},
      {"session_id: ps-1\nstatus: running\n", {}, false},
  };
  constexpr u32 count = sizeof(cases) / sizeof(cases[0]);
  char* body = ArenaPushArray(arena, char, 32000);
  memset(body, 'x', 32000);
  Array<Message> history = Array_Make<Message>(arena, count + 4);
  Array_Push(&history, Message_User(arena, SVL("request")));
  Message calls = Message_AssistantEmpty(arena);
  calls.Provider = config.ModelInfo.Provider;
  calls.Model = config.ModelInfo.Id;
  Array_Push(&history, calls);
  auto result = [&](StrView name, StrView text, ToolProcess process) {
    StrBuf id = StrBuf_Make(arena, 8);
    StrBuf_AppendU64(&id, history.Count);
    Array_Push(&history.Data[1].Content, Content_ToolCall(StrBuf_View(&id), name, SVL("{}")));
    Message msg = Message_ToolResult(arena, StrBuf_View(&id), name, text, false);
    msg.Process = process;
    Array_Push(&history, msg);
  };
  for (Case& test : cases) {
    StrBuf text = StrBuf_Make(arena, 4100);
    StrBuf_AppendCStr(&text, test.Header);
    if (test.Process.State != ProcessState::None) {
      test.Process.SessionId = SVL("ps-1");
      test.Process.HeaderBytes = text.Length;
    }
    StrBuf_Append(&text, {body, 4000});
    result(SVL("persistent_shell"), StrBuf_View(&text), test.Process);
  }
  result(SVL("shell"), {body, 32000}, {{}, 0, 0, ProcessState::Exited, true});
  Array_Push(&history, Message_User(arena, SVL("next")));

  auto request = [&]() {
    Array<Message> messages = Array_Make<Message>(arena, history.Count);
    for (u32 i = 0; i < history.Count; i++)
      Array_Push(&messages, Message_Clone(arena, history.Data[i]));
    CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.User, arena, Array_Last(&messages))));
    CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
        app.User, arena, AgentTurnKind::Run, DurableId{}, &messages)));
    return messages;
  };
  auto check = [&](const Message& actual, u32 index, bool masked) {
    const Case& test = cases[index];
    const Message& original = history.Data[index + 2];
    StrView text = actual.Content.Data[0].Text;
    ToolProcess expected = test.Process;
    if (masked) {
      if (!test.Healthy) expected.HeaderBytes = 0;
      CHECK(expected.HeaderBytes < text.Length &&
            StrView_StartsWith(text, {test.Header, expected.HeaderBytes}) &&
            StrView_StartsWith({text.Data + expected.HeaderBytes,
                                text.Length - expected.HeaderBytes}, notice));
    } else {
      CHECK(StrView_Eq(text, original.Content.Data[0].Text));
    }
    CHECK(SameProcess(actual.Process, expected));
  };

  config.ModelInfo.Provider = SVL("b");
  Array<Message> switched = request();
  CHECK_ALL(ext.HasOverride, switched.Count == history.Count);
  if (switched.Count == history.Count)
    for (u32 i = 0; i < count; i++) check(switched.Data[i + 2], i, cases[i].Healthy);

  app.SessionChanged(app.User, &session);
  config.ModelInfo.Provider = SVL("a");
  request();
  AgentTurnContext turn = {};
  turn.Turn = AgentTurnKind::Run;
  turn.Context = history;
  Message rejected = Message_AssistantEmpty(arena);
  AgentNextTurnUpdate update = {};
  CHECK(SessionResult_IsOk(app.Hooks.OnContextOverflow(app.User, arena, &turn, 0, &rejected, &update)));
  CHECK(update.HasContext && update.Context.Count == history.Count + 1);
  if (update.HasContext && update.Context.Count == history.Count + 1)
    for (u32 i = 0; i < count; i++) check(update.Context.Data[i + 3], i, true);

  app.Shutdown(app.User);
  CHECK(Fs_RemoveTree(arena, session.ArtifactDirectory));
}

void TestContextEditKeepsProcess(Arena* arena) {
  WorkingContextExtension ext = {};
  WorkingContext_Init(&ext);
  AppExtension app = WorkingContext_Make(&ext);
  AppSessionContext session = {};
  session.ArtifactDirectory = MakeTempDir(arena, "edit_metadata");
  app.SessionChanged(app.User, &session);

  constexpr StrView name = SVL("persistent_shell");
  Array<Message> context = Array_Make<Message>(arena, 9);
  Array_Push(&context, Message_User(arena, SVL("request")));
  auto step = [&](StrView id, StrView text, ToolProcess process) {
    Message call = Message_AssistantEmpty(arena);
    Array_Push(&call.Content, Content_ToolCall(id, name, SVL("{}")));
    Array_Push(&context, call);
    Message msg = Message_ToolResult(arena, id, name, text, false);
    msg.Process = process;
    Array_Push(&context, msg);
  };
  const ToolProcess running = {SVL("ps-1"), 0, 6, ProcessState::Running, false};
  const ToolProcess exited = {SVL("ps-2"), 0, 6, ProcessState::Exited, true};
  step(SVL("c1"), SVL("ps-1:\nlong output"), running);
  step(SVL("c2"), SVL("ps-2:\nlong output"), exited);
  step(SVL("same"), SVL("ps-1:\nfirst"), running);
  step(SVL("same"), SVL("ps-2:\nsecond"), exited);
  Array<Message> sent = context;
  CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.User, arena, &context.Data[0])));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.User, arena, AgentTurnKind::Run, DurableId{}, &sent)));
  step(SVL("edit"), SVL("ps-1:\ndone"), running);
  AgentTurnContext turn = {};
  turn.Turn = AgentTurnKind::Run;
  turn.Assistant = &context.Data[9];
  turn.ToolResults = Array_Make<Message>(arena, 1);
  Array_Push(&turn.ToolResults, context.Data[10]);
  turn.Context = context;
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.User, arena, AgentTurnKind::Run, 0, &context.Data[9])));
  CHECK(!StrView_Contains(ReadText(arena, ext.ContextPath), "\"process\""));

  StrBuf edited = StrBuf_Make(arena, 2048);
  StrBuf_AppendCStr(&edited, "[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"request\"}]}");
  const char* results[][2] = {{"c1", "ps-1:\\nshort"},
                              {"c2", "summary"},
                              {"same", "ps-2:\\nshort"},
                              {"same", "summary"},
                              {"edit", nullptr}};
  for (auto& entry : results) {
    StrBuf_AppendCStr(&edited, ",{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_call\",\"id\":\"");
    StrBuf_AppendCStr(&edited, entry[0]);
    StrBuf_AppendCStr(&edited, "\",\"name\":\"persistent_shell\",\"args\":{}}]}");
    if (!entry[1]) continue;
    StrBuf_AppendCStr(&edited, ",{\"role\":\"tool\",\"tool_call_id\":\"");
    StrBuf_AppendCStr(&edited, entry[0]);
    StrBuf_AppendCStr(&edited, "\",\"name\":\"persistent_shell\",\"content\":[{\"type\":\"text\",\"text\":\"");
    StrBuf_AppendCStr(&edited, entry[1]);
    StrBuf_AppendCStr(&edited, "\"}]}");
  }
  StrBuf_AppendChar(&edited, ']');
  WriteText(arena, ext.ContextPath, StrBuf_View(&edited));

  AgentNextTurnUpdate update = {};
  CHECK(SessionResult_IsOk(app.Hooks.PrepareNextTurn(app.User, arena, &turn, &update)));
  CHECK(update.HasContext && update.Context.Count == 11);
  if (update.HasContext && update.Context.Count == 11) {
    ToolProcess rewritten = exited;
    rewritten.HeaderBytes = 0;
    CHECK_ALL(SameProcess(update.Context.Data[2].Process, running),
              SameProcess(update.Context.Data[4].Process, rewritten),
              SameProcess(update.Context.Data[6].Process, exited),
              SameProcess(update.Context.Data[8].Process, {}),
              SameProcess(update.Context.Data[10].Process, running));
  }
  app.Shutdown(app.User);
  CHECK(Fs_RemoveTree(arena, session.ArtifactDirectory));
}

void TestValidationRollback(Arena* arena) {
  StrView dir = MakeTempDir(arena, "working_invalid");
  StrView artifacts = JoinPath(arena, dir, "art");
  CHECK(Fs_MkdirP(arena, artifacts));

  WorkingContextExtension ext = {};
  WorkingContext_Init(&ext);
  AppExtension app = WorkingContext_Make(&ext);

  AppSessionContext session = {};
  session.ArtifactDirectory = artifacts;
  session.WorkingDirectory = dir;
  app.SessionChanged(app.User, &session);

  Array<Message> msgs = Array_Make<Message>(arena, 2);
  Array_Push(&msgs, Message_User(arena, SVL("hello")));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.Hooks.User, arena, &msgs.Data[0])));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.Hooks.User, arena, AgentTurnKind::Run, DurableId{}, &msgs)));
  Message assistant = Message_AssistantEmpty(arena);
  Array_Push(&assistant.Content,
             Content_ToolCall(SVL("c1"), SVL("shell"), SVL("{\"command\":\"bad\"}")));
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &assistant)));

  Message tr = Message_ToolResult(arena, SVL("c1"), SVL("shell"), SVL("ok"), false);
  AgentTurnContext tc = {};
  tc.Turn = AgentTurnKind::Run;
  tc.Assistant = &assistant;
  tc.ToolResults = Array_Make<Message>(arena, 1);
  Array_Push(&tc.ToolResults, tr);
  tc.Context = Array_Make<Message>(arena, 3);
  Array_Push(&tc.Context, msgs.Data[0]);
  Array_Push(&tc.Context, assistant);
  Array_Push(&tc.Context, tr);

  WriteText(arena, ext.ContextPath, SVL("{not json"));
  AgentNextTurnUpdate upd = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &upd)));
  CHECK(upd.HasContext);
  CHECK(upd.Context.Count == 3);
  CHECK(Contains(upd.Context.Data[2].Content.Data[0].Text, "[context.json error:"));
  CHECK(Contains(ReadText(arena, ext.ContextPath), "\"role\":\"user\""));

  WriteText(arena, ext.ContextPath,
            SVL("[{\"role\":\"user\",\"content\":\"hi\"},"
                "{\"role\":\"tool\",\"tool_call_id\":\"ghost\",\"content\":\"x\"}]"));
  upd = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &upd)));
  CHECK(upd.HasContext);
  CHECK(Contains(upd.Context.Data[2].Content.Data[0].Text, "orphaned"));

  WriteText(arena, ext.ContextPath,
            SVL("[{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_call\",\"id\":\"x1\",\"name\":\"shell\",\"args\":{}}]},"
                "{\"role\":\"user\",\"content\":\"next\"}]"));
  upd = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &upd)));
  CHECK(upd.HasContext);
  CHECK(Contains(upd.Context.Data[2].Content.Data[0].Text, "unpaired tool_call"));

  WriteText(arena, ext.ContextPath,
            SVL("[{\"role\":\"user\",\"content\":[{\"type\":\"image\",\"path\":\"does_not_exist.png\"}]}]"));
  upd = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &upd)));
  CHECK(upd.HasContext);
  CHECK(Contains(upd.Context.Data[2].Content.Data[0].Text, "cannot read image path"));

  AppSessionContext ephemeral = {};
  ephemeral.WorkingDirectory = dir;
  app.SessionChanged(app.User, &ephemeral);
  CHECK(ext.OwnedTempPath && ext.ContextPath.Length > 0);
  StrView tempPath = StrView_Dup(arena, ext.ContextPath);
  WriteText(arena, tempPath, SVL("[]"));
  app.Shutdown(app.User);
  StrView unused = {};
  CHECK(File_ReadAll(arena, tempPath, &unused) == FileIoResult::Missing);
}

void TestLargeMultiImagePayload(Arena* arena) {
  StrView dir = MakeTempDir(arena, "working_bigimg");
  StrView artifacts = JoinPath(arena, dir, "art");
  CHECK(Fs_MkdirP(arena, artifacts));

  const u32 imgSize = 5u << 20;
  byte* raw = ArenaPushArray(arena, byte, imgSize);
  static const byte kPngHdr[] = {
      0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
      0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R'};
  memcpy(raw, kPngHdr, sizeof(kPngHdr));
  memset(raw + sizeof(kPngHdr), 0x5A, imgSize - sizeof(kPngHdr));

  const char* names[3] = {"m1.png", "m2.png", "m3.png"};
  for (u32 i = 0; i < 3; i++) {
    StrView p = JoinPath(arena, dir, names[i]);
    CHECK(File_WriteAtomic(arena, p, StrView{(const char*)raw, imgSize}) ==
          FileIoResult::Success);
  }

  WorkingContextExtension ext = {};
  WorkingContext_Init(&ext);
  AppExtension app = WorkingContext_Make(&ext);

  AppSessionContext session = {};
  session.ArtifactDirectory = artifacts;
  session.WorkingDirectory = dir;
  app.SessionChanged(app.User, &session);

  Array<Message> msgs = Array_Make<Message>(arena, 2);
  Array_Push(&msgs, Message_User(arena, SVL("analyze frames")));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.Hooks.User, arena, &msgs.Data[0])));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.Hooks.User, arena, AgentTurnKind::Run, DurableId{}, &msgs)));

  Message assistant = Message_AssistantEmpty(arena);
  Array_Push(&assistant.Content,
             Content_ToolCall(SVL("c1"), SVL("shell"), SVL("{\"command\":\"attach\"}")));
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &assistant)));

  WriteText(arena, ext.ContextPath,
            SVL("["
                "{\"role\":\"user\",\"content\":["
                "{\"type\":\"text\",\"text\":\"frames\"},"
                "{\"type\":\"image\",\"path\":\"m1.png\"},"
                "{\"type\":\"image\",\"path\":\"m2.png\"},"
                "{\"type\":\"image\",\"path\":\"m3.png\"}"
                "]},"
                "{\"role\":\"assistant\",\"content\":["
                "{\"type\":\"tool_call\",\"id\":\"c1\",\"name\":\"shell\",\"args\":{\"command\":\"attach\"}}"
                "]}"
                "]"));

  Message tr = Message_ToolResult(arena, SVL("c1"), SVL("shell"), SVL("ok"), false);
  AgentTurnContext tc = {};
  tc.Turn = AgentTurnKind::Run;
  tc.Assistant = &assistant;
  tc.ToolResults = Array_Make<Message>(arena, 1);
  Array_Push(&tc.ToolResults, tr);
  tc.Context = Array_Make<Message>(arena, 3);
  Array_Push(&tc.Context, msgs.Data[0]);
  Array_Push(&tc.Context, assistant);
  Array_Push(&tc.Context, tr);

  AgentNextTurnUpdate upd = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &upd)));
  CHECK_ALL(upd.HasContext, upd.Context.Count == 3,
            upd.Context.Data[0].Content.Count == 4,
            upd.Context.Data[0].Content.Data[3].Kind == ContentKind::Image,
            upd.Context.Data[0].Content.Data[3].ImageData.Length > (6u << 20));

  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.Hooks.User, arena, AgentTurnKind::Run, DurableId{}, &upd.Context)));
  CHECK(ext.LastSentMessages.Count == 3);

  WriteText(arena, ext.ContextPath,
            SVL("["
                "{\"role\":\"user\",\"content\":["
                "{\"type\":\"image\",\"path\":\"m1.png\"},"
                "{\"type\":\"image\",\"path\":\"m2.png\"},"
                "{\"type\":\"image\",\"path\":\"m3.png\"},"
                "{\"type\":\"image\",\"path\":\"m1.png\"},"
                "{\"type\":\"image\",\"path\":\"m2.png\"},"
                "{\"type\":\"image\",\"path\":\"m3.png\"},"
                "{\"type\":\"image\",\"path\":\"m1.png\"},"
                "{\"type\":\"image\",\"path\":\"m2.png\"}"
                "]},"
                "{\"role\":\"assistant\",\"content\":["
                "{\"type\":\"tool_call\",\"id\":\"c1\",\"name\":\"shell\",\"args\":{\"command\":\"attach\"}}"
                "]}"
                "]"));

  AgentNextTurnUpdate over = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &over)));
  CHECK(over.HasContext);
  CHECK(Contains(over.Context.Data[over.Context.Count - 1].Content.Data[0].Text,
                 "total image payload exceeds 48 MiB limit"));

  AgentHarnessProviderInput provIn = {};
  provIn.ModelInfo.Vision = ModelVision::Unsupported;
  CHECK(SessionResult_IsOk(app.Hooks.BeforeProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &provIn)));
  CHECK(ext.VisionUnsupported);

  WriteText(arena, ext.ContextPath,
            SVL("["
                "{\"role\":\"user\",\"content\":["
                "{\"type\":\"text\",\"text\":\"check\"},"
                "{\"type\":\"image\",\"mime\":\"image/png\",\"data\":\"AAAA\"}"
                "]},"
                "{\"role\":\"assistant\",\"content\":["
                "{\"type\":\"tool_call\",\"id\":\"c1\",\"name\":\"shell\",\"args\":{\"command\":\"attach\"}}"
                "]}"
                "]"));
  AgentNextTurnUpdate noVision = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &noVision)));
  CHECK(noVision.HasContext);
  CHECK(Contains(noVision.Context.Data[noVision.Context.Count - 1].Content.Data[0].Text,
                 "current model does not support image inputs"));

  app.Shutdown(app.User);
}

void TestPrefixEditStripsCompletedSignatures(Arena* arena) {
  StrView dir = MakeTempDir(arena, "working_sigprefix");
  StrView artifacts = JoinPath(arena, dir, "art");
  CHECK(Fs_MkdirP(arena, artifacts));

  WorkingContextExtension ext = {};
  WorkingContext_Init(&ext);
  AppExtension app = WorkingContext_Make(&ext);

  AppSessionContext session = {};
  session.ArtifactDirectory = artifacts;
  session.WorkingDirectory = dir;
  app.SessionChanged(app.User, &session);

  auto makeSignedAssistant = [&](StrView thought, StrView sig, Content body) {
    Message m = Message_AssistantEmpty(arena);
    Content t = Content_Thinking(thought);
    t.Signature = sig;
    Array_Push(&m.Content, t);
    Array_Push(&m.Content, body);
    m.Provider = SVL("anthropic");
    m.Model = SVL("claude-sonnet-4-6");
    m.Wire = WireApi::AnthropicMessages;
    return m;
  };

  Message user0 = Message_User(arena, SVL("first question"));
  Message assistant1 = makeSignedAssistant(
      SVL("thought 1"), SVL("sig-anth-1"), Content_Text(SVL("answer 1")));
  Message user2 = Message_User(arena, SVL("second question to prune"));
  Message assistant3 = makeSignedAssistant(
      SVL("thought 2"), SVL("sig-anth-2"), Content_Text(SVL("answer 2")));
  Message user4 = Message_User(arena, SVL("prune old turn"));
  Array<Message> before = Array_Make<Message>(arena, 8);
  Array_Push(&before, user0);
  Array_Push(&before, assistant1);
  Array_Push(&before, user2);
  Array_Push(&before, assistant3);
  Array_Push(&before, user4);

  CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.Hooks.User, arena, &user4)));
  CHECK(SessionResult_IsOk(app.Hooks.BeforeContext(
      app.Hooks.User, arena, AgentTurnKind::Run, DurableId{}, &before)));

  Message assistant5 = makeSignedAssistant(
      SVL("thought 3"), SVL("sig-anth-3"),
      Content_ToolCall(SVL("c5"), SVL("shell"), SVL("{\"command\":\"edit\"}")));
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &assistant5)));

  StrView snap = ReadText(arena, ext.ContextPath);
  CHECK_ALL(Contains(snap, "\"sig\":\"s1\""),
            Contains(snap, "\"sig\":\"s2\""),
            Contains(snap, "\"sig\":\"s3\""));

  StrView editedJson = SVL(
      "[\n"
      "  {\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"first question\"}]},\n"
      "  {\"role\":\"assistant\",\"sig\":\"s1\",\"content\":[{\"type\":\"text\",\"text\":\"answer 1\"}]},\n"
      "  {\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"shortened\"}]},\n"
      "  {\"role\":\"assistant\",\"sig\":\"s2\",\"content\":[{\"type\":\"text\",\"text\":\"answer 2\"}]},\n"
      "  {\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"prune old turn\"}]},\n"
      "  {\"role\":\"assistant\",\"sig\":\"s3\",\"content\":["
      "{\"type\":\"tool_call\",\"id\":\"c5\",\"name\":\"shell\",\"args\":{\"command\":\"edit\"}}]}\n"
      "]\n");
  WriteText(arena, ext.ContextPath, editedJson);

  Message tr5 = Message_ToolResult(arena, SVL("c5"), SVL("shell"), SVL("ok"), false);
  AgentTurnContext tc = {};
  tc.Turn = AgentTurnKind::Run;
  tc.Assistant = &assistant5;
  tc.ToolResults = Array_Make<Message>(arena, 1);
  Array_Push(&tc.ToolResults, tr5);
  tc.Context = Array_Make<Message>(arena, 7);
  for (u32 i = 0; i < before.Count; i++) Array_Push(&tc.Context, before.Data[i]);
  Array_Push(&tc.Context, assistant5);
  Array_Push(&tc.Context, tr5);

  AgentNextTurnUpdate upd = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &upd)));
  CHECK_ALL(upd.HasContext, upd.Context.Count == 7);

  CHECK_ALL(upd.Context.Data[1].Content.Count == 2,
            upd.Context.Data[1].Content.Data[0].Kind == ContentKind::Thinking,
            StrView_EqCStr(upd.Context.Data[1].Content.Data[0].Signature, "sig-anth-1"),
            upd.Context.Data[1].Wire == WireApi::AnthropicMessages);

  CHECK_ALL(upd.Context.Data[3].Content.Count == 1,
            upd.Context.Data[3].Content.Data[0].Kind == ContentKind::Text,
            StrView_EqCStr(upd.Context.Data[3].Content.Data[0].Text, "answer 2"),
            upd.Context.Data[3].Content.Data[0].Signature.Length == 0);

  CHECK_ALL(upd.Context.Data[5].Content.Count == 2,
            upd.Context.Data[5].Content.Data[0].Kind == ContentKind::Thinking,
            StrView_EqCStr(upd.Context.Data[5].Content.Data[0].Signature, "sig-anth-3"));

  StrView afterSnap = ReadText(arena, ext.ContextPath);
  CHECK_ALL(Contains(afterSnap, "\"sig\":\"s1\""),
            !Contains(afterSnap, "\"sig\":\"s2\""),
            Contains(afterSnap, "\"sig\":\"s3\""));

  app.Shutdown(app.User);
}

struct WindowProvider {
  ScriptProvider Script;
  u32 LimitTokens;
  u32 Rejections;
  bool RequestsPaired;
  Arena* Mem;
  Array<Message> LastSent;
};

bool ToolCallsPaired(const LlmContext* context) {
  u32 pending = 0;
  for (u32 i = 0; i < context->MessageCount; i++) {
    const Message& msg = context->Messages[i];
    if (msg.Kind == Role::ToolResult) {
      const Message* call = &msg;
      while (call > context->Messages && call->Kind == Role::ToolResult) call--;
      bool found = false;
      for (u32 c = 0; c < call->Content.Count; c++)
        found |= call->Content.Data[c].Kind == ContentKind::ToolCall &&
                 StrView_Eq(call->Content.Data[c].ToolId, msg.ToolCallId);
      if (!found || !pending) return false;
      pending--;
      continue;
    }
    if (pending) return false;
    for (u32 c = 0; c < msg.Content.Count; c++)
      if (msg.Content.Data[c].Kind == ContentKind::ToolCall) pending++;
  }
  return pending == 0;
}

bool WindowProvider_Stream(void* ctx, Arena* arena, const Model* model, const LlmContext* context,
                           const StreamOptions* options, StreamSink sink, Message* out) {
  WindowProvider* window = (WindowProvider*)ctx;
  window->RequestsPaired = window->RequestsPaired && ToolCallsPaired(context);
  if (AgentContext_EstimateContextTokens(context->Messages, context->MessageCount) >
      window->LimitTokens) {
    window->Rejections++;
    *out = Message_AssistantEmpty(arena);
    out->Stop = StopReason::Error;
    out->Model = SVL("script");
    out->ErrorMessage = SVL("HTTP 400: prompt is too long: 500 tokens > 429 maximum");
    out->ContextOverflow = true;
    return false;
  }
  window->LastSent = Array_Make<Message>(window->Mem, context->MessageCount);
  for (u32 i = 0; i < context->MessageCount; i++)
    Array_Push(&window->LastSent, Message_Clone(window->Mem, context->Messages[i]));
  bool ok = ScriptProvider_Stream(&window->Script, arena, model, context, options, sink, out);
  Array<Content> content = Array_Make<Content>(arena, out->Content.Count + 1);
  Array_Push(&content, Content_Thinking(SVL("thought")));
  content.Data[0].Signature = SVL("opaque");
  for (u32 i = 0; i < out->Content.Count; i++) Array_Push(&content, out->Content.Data[i]);
  out->Content = content;
  return ok;
}

bool BulkyShell(void* ctx, Arena* arena, StrView, const ToolArgs* args, volatile i32*,
                const ToolUpdateSink*, ToolResult* out, StrBuf*) {
  StrView marker = ToolArgs_GetStr(args, "marker");
  if (StrView_EqCStr(marker, "edit")) {
    StrView path = ((WorkingContextExtension*)ctx)->ContextPath;
    StrBuf edited = StrBuf_Make(arena, 1024);
    StrView disk = ReadText(arena, path);
    constexpr StrView from = SVL("begin the work");
    for (u32 i = 0; i < disk.Length; i++) {
      if (StrView_StartsWith({disk.Data + i, disk.Length - i}, from)) {
        StrBuf_AppendCStr(&edited, "begin the edited work");
        i += from.Length - 1;
      } else {
        StrBuf_AppendChar(&edited, disk.Data[i]);
      }
    }
    WriteText(arena, path, StrBuf_View(&edited));
  }
  StrBuf text = StrBuf_Make(arena, 24000);
  u32 bytes = StrView_EqCStr(marker, "edit") ? 64 : 20000;
  while (text.Length < bytes) {
    StrBuf_Append(&text, marker);
    StrBuf_AppendChar(&text, ' ');
  }
  out->Content = Array_Make<Content>(arena, 1);
  Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
  out->Process = {SVL("ps-1"), 0, marker.Length, ProcessState::Exited, true};
  return true;
}

struct OverflowSession {
  JsonlRepository Store;
  SessionInfo Info;
  Tool Shell;
  WorkingContextExtension Context;
  AgentHarness* Harness;
  AppExtension App;
};

void OpenOverflowSession(Arena* arena, OverflowSession* session, StrView root,
                         WindowProvider* provider, DurableId resume = {}) {
  JsonlRepository_Init(&session->Store, root);
  SessionRepository repository = JsonlRepository_AsRepository(&session->Store);
  SessionLog log = {};
  if (DurableId_IsSet(resume)) {
    SessionOpenOptions open = {resume, SVL("project"), true};
    CHECK(SessionResult_IsOk(repository.Open(repository.Ctx, arena, &open, &log, &session->Info)));
  } else {
    SessionCreateOptions create = {};
    create.ProjectKey = SVL("project");
    create.WorkingDirectory = root;
    CHECK(SessionResult_IsOk(
        repository.Create(repository.Ctx, arena, &create, &log, &session->Info)));
  }
  session->Shell.Name = SVL("shell");
  session->Shell.Description = SVL("bulky output");
  session->Shell.ParamsJsonSchema = SVL("{\"type\":\"object\"}");
  session->Shell.Ctx = &session->Context;
  session->Shell.Execute = BulkyShell;

  AgentHarnessConfig config = {};
  config.SystemPrompt = SVL("system");
  config.ModelInfo.Id = SVL("script");
  config.ModelInfo.Provider = SVL("script");
  config.Tools = &session->Shell;
  config.ToolCount = 1;
  config.ProviderImpl = {provider, WindowProvider_Stream};
  config.PermissionMode = AgentPermissionMode::Yolo;
  config.Retry.Enabled = true;
  config.Retry.MaxRetries = 3;
  config.Retry.BaseDelayMs = 1;
  session->Harness = ArenaPushStruct(arena, AgentHarness);
  *session->Harness = {};
  CHECK(SessionResult_IsOk(AgentHarness_Init(session->Harness, log, &config)));
  WorkingContext_Init(&session->Context, &session->Harness->Config);
  session->App = WorkingContext_Make(&session->Context);
  session->Harness->Config.Hooks = session->App.Hooks;

  AppSessionContext context = {};
  context.WorkingDirectory = root;
  context.TranscriptPath = JsonlRepository_SessionPath(arena, &session->Store, SVL("project"),
                                                       session->Info.SessionId);
  context.ArtifactDirectory = JsonlRepository_SessionDir(arena, &session->Store, SVL("project"),
                                                         session->Info.SessionId);
  session->App.SessionChanged(session->App.User, &context);
}

void CloseOverflowSession(OverflowSession* session) {
  CHECK(SessionResult_IsOk(AgentHarness_Close(session->Harness)));
  session->App.Shutdown(session->App.User);
  JsonlRepository_Destroy(&session->Store);
}

StrView MessageText(const Message& msg) {
  for (u32 i = 0; i < msg.Content.Count; i++)
    if (msg.Content.Data[i].Kind == ContentKind::Text) return msg.Content.Data[i].Text;
  return {};
}

void CheckSentPrefix(const Array<Message>& before, const Array<Message>& after) {
  CHECK(before.Count && after.Count >= before.Count);
  for (u32 i = 0; i < before.Count && i < after.Count; i++) {
    const Message& a = before.Data[i];
    const Message& b = after.Data[i];
    CHECK_ALL(a.Kind == b.Kind, a.Content.Count == b.Content.Count,
              StrView_Eq(a.ToolCallId, b.ToolCallId), SameProcess(a.Process, b.Process));
    for (u32 c = 0; c < a.Content.Count && c < b.Content.Count; c++)
      CHECK_ALL(StrView_Eq(a.Content.Data[c].Text, b.Content.Data[c].Text),
                StrView_Eq(a.Content.Data[c].Signature, b.Content.Data[c].Signature));
  }
}

void TestOverflowTrimsRetriesAndResumes(Arena* arena) {
  StrView root = MakeTempDir(arena, "overflow");
  static const char* const kMarkers[] = {"one", "two", "three", "four", "five", "six", "edit"};
  constexpr u32 kSteps = sizeof(kMarkers) / sizeof(kMarkers[0]);
  ScriptToolCall calls[kSteps] = {};
  ScriptStep steps[kSteps + 2] = {};
  for (u32 i = 0; i < kSteps; i++) {
    StrBuf args = StrBuf_Make(arena, 32);
    StrBuf_AppendCStr(&args, "{\"marker\":\"");
    StrBuf_AppendCStr(&args, kMarkers[i]);
    StrBuf_AppendCStr(&args, "\"}");
    calls[i] = {SVL("shell"), SV(kMarkers[i]), StrBuf_View(&args)};
    steps[i].Tools = &calls[i];
    steps[i].ToolCount = 1;
  }
  steps[kSteps].Text = SVL("all done");
  steps[kSteps + 1].Text = SVL("still here");
  // Five outputs of about 5000 tokens fit; the sixth does not.
  WindowProvider provider = {{steps, kSteps + 2, 0}, 28000, 0, true, arena, {}};

  OverflowSession live = {};
  OpenOverflowSession(arena, &live, root, &provider);
  AgentHarnessWatch* watch = ArenaPushStruct(arena, AgentHarnessWatch);
  *watch = {};
  CHECK(SessionResult_IsOk(AgentHarness_Watch(live.Harness, 128, watch)));
  CHECK(SessionResult_IsOk(AgentHarness_Run(live.Harness, SVL("begin the work"))));
  CHECK_ALL(provider.Rejections == 1, provider.RequestsPaired,
            provider.Script.Index == kSteps + 1);

  u32 announced = 0, ended = 0;
  for (;;) {
    AgentHarnessEvent event = {};
    if (!SessionResult_IsOk(AgentHarness_WatchNext(arena, watch, &event)) ||
        event.Kind == AgentHarnessEventKind::TransientAgentEnd)
      break;
    if (event.Kind == AgentHarnessEventKind::TransientRetryStart &&
        event.Retry.Layer == RetryLayer::ContextOverflow)
      announced++;
    if (event.Kind == AgentHarnessEventKind::TransientToolEnd &&
        StrView_EqCStr(event.Tool.Result.Process.SessionId, "ps-1"))
      ended++;
  }
  CHECK_ALL(announced == 1, ended == kSteps);
  CHECK(SessionResult_IsOk(AgentHarness_WatchClose(watch)));

  Array<Message> sent = provider.LastSent;
  CHECK(sent.Count > 4);
  CHECK_ALL(StrView_StartsWith(MessageText(sent.Data[0]), SVL("[context trimmed: ")),
            StrView_Contains(MessageText(sent.Data[0]), ".jsonl"),
            StrView_EqCStr(MessageText(sent.Data[1]), "begin the edited work"));
  bool masked = false, newestIntact = false;
  for (u32 i = 0; i < sent.Count; i++) {
    StrView text = MessageText(sent.Data[i]);
    masked |= StrView_StartsWith(text, SVL("[Earlier output. Retrieve: "));
    newestIntact |= StrView_StartsWith(text, SVL("six six")) && text.Length >= 20000;
    if (sent.Data[i].Kind == Role::ToolResult)
      CHECK(sent.Data[i].Process.State == ProcessState::Exited);
  }
  CHECK_ALL(masked, newestIntact);

  SessionReduction snapshot = {};
  CHECK(SessionResult_IsOk(AgentHarness_Snapshot(arena, live.Harness, &snapshot)));
  u32 originals = 0;
  for (u32 i = 0; i < snapshot.RecordCount; i++) {
    const SessionRecord& record = snapshot.Records[i];
    if (record.Kind != SessionRecordKind::Message) continue;
    StrView text = MessageText(record.MessageEntry.Value);
    CHECK(!StrView_Contains(text, "[context trimmed: "));
    if (record.MessageEntry.Value.Kind == Role::ToolResult && text.Length >= 20000) originals++;
    if (record.MessageEntry.Value.Kind == Role::User)
      CHECK(StrView_EqCStr(text, "begin the work"));
  }
  CHECK(originals == 6);
  DurableId id = live.Info.SessionId;
  SessionForkOptions fork = {};
  fork.SourceSessionId = id;
  fork.SourceHeadId = snapshot.HeadId;
  fork.ProjectKey = SVL("project");
  fork.WorkingDirectory = root;
  CloseOverflowSession(&live);

  JsonlRepository store = {};
  JsonlRepository_Init(&store, root);
  SessionRepository repository = JsonlRepository_AsRepository(&store);
  SessionLog forked = {};
  SessionInfo forkInfo = {};
  Array<SessionRecord> copies = {};
  CHECK(SessionResult_IsOk(repository.Fork(repository.Ctx, arena, &fork, &forked, &forkInfo)));
  CHECK(SessionResult_IsOk(SessionLog_ReadAll(&forked, arena, &copies)));
  u32 copied = 0;
  for (u32 i = 0; i < copies.Count; i++) {
    const Message& msg = copies.Data[i].MessageEntry.Value;
    if (copies.Data[i].Kind == SessionRecordKind::Message && msg.Kind == Role::ToolResult)
      copied += StrView_EqCStr(msg.Process.SessionId, "ps-1") && msg.Process.HasExitCode &&
                msg.Process.HeaderBytes != 0;
  }
  CHECK(copied == kSteps);
  SessionLog_Close(&forked);
  JsonlRepository_Destroy(&store);

  OverflowSession resumed = {};
  OpenOverflowSession(arena, &resumed, root, &provider, id);
  CHECK(SessionResult_IsOk(AgentHarness_Run(resumed.Harness, SVL("carry on"))));
  CHECK_ALL(provider.Rejections == 1, provider.RequestsPaired,
            provider.LastSent.Count == sent.Count + 2);
  CheckSentPrefix(sent, provider.LastSent);

  // Navigating before the trim must not resurrect a view of messages that are gone.
  CHECK(SessionResult_IsOk(AgentHarness_Snapshot(arena, resumed.Harness, &snapshot)));
  DurableId first = {};
  for (u32 i = 0; i < snapshot.RecordCount && !DurableId_IsSet(first); i++)
    if (snapshot.Records[i].Kind == SessionRecordKind::Message)
      first = snapshot.Records[i].EntryId;
  CHECK(SessionResult_IsOk(AgentHarness_Navigate(resumed.Harness, first)));
  CHECK(SessionResult_IsOk(AgentHarness_Run(resumed.Harness, SVL("other branch"))));
  CHECK(provider.LastSent.Count == 2);
  CHECK(StrView_EqCStr(MessageText(provider.LastSent.Data[0]), "begin the work"));
  CloseOverflowSession(&resumed);
  Fs_RemoveTree(arena, root);
}

void TestOverflowGivesUpAndRecovers(Arena* arena) {
  StrView root = MakeTempDir(arena, "overflow_limit");
  WindowProvider provider = {{nullptr, 0, 0}, 1000000, 0, true, arena, {}};
  OverflowSession session = {};
  OpenOverflowSession(arena, &session, root, &provider);

  StrBuf large = StrBuf_Make(arena, 40000);
  while (large.Length < 40000) StrBuf_AppendCStr(&large, "words ");
  CHECK(SessionResult_IsOk(AgentHarness_Run(session.Harness, StrBuf_View(&large))));
  CHECK(SessionResult_IsOk(AgentHarness_Run(session.Harness, StrBuf_View(&large))));

  // Only old user messages are left to drop, and the newest one must survive.
  provider.LimitTokens = 9000;
  CHECK(SessionResult_IsOk(AgentHarness_Run(session.Harness, SVL("short question"))));
  CHECK_ALL(provider.Rejections == 1, provider.RequestsPaired);
  Array<Message> sent = provider.LastSent;
  CHECK(sent.Count >= 2);
  CHECK_ALL(StrView_StartsWith(MessageText(sent.Data[0]), SVL("[context trimmed: ")),
            StrView_EqCStr(MessageText(sent.Data[sent.Count - 1]), "short question"));

  provider.LimitTokens = 0;
  provider.Rejections = 0;
  SessionResult failed = AgentHarness_Run(session.Harness, StrBuf_View(&large));
  CHECK_ALL(failed.Status == SessionStatus::ProviderError,
            provider.Rejections >= 1,
            provider.Rejections <= AGENT_CONTEXT_OVERFLOW_RETRIES + 1,
            StrView_Contains(failed.Message, "does not fit the context window of script"),
            StrView_Contains(failed.Message, "/clear"),
            StrView_Contains(failed.Message, "prompt is too long"));

  provider.LimitTokens = 9000;
  provider.Rejections = 0;
  CHECK(SessionResult_IsOk(AgentHarness_Run(session.Harness, SVL("shorter"))));
  CHECK_ALL(provider.Rejections == 1, provider.RequestsPaired);
  CloseOverflowSession(&session);
  Fs_RemoveTree(arena, root);
}

void TestOverflowRetriesAreBounded(Arena* arena) {
  StrView root = MakeTempDir(arena, "overflow_bound");
  WindowProvider provider = {{nullptr, 0, 0}, 1000000, 0, true, arena, {}};
  OverflowSession session = {};
  OpenOverflowSession(arena, &session, root, &provider);
  StrBuf prompt = StrBuf_Make(arena, 2048);
  while (prompt.Length < 2000) StrBuf_AppendCStr(&prompt, "words ");
  for (u32 i = 0; i < 16; i++)
    CHECK(SessionResult_IsOk(AgentHarness_Run(session.Harness, StrBuf_View(&prompt))));

  // Every trim still finds something to drop, so only the retry limit ends this.
  provider.LimitTokens = 0;
  SessionResult failed = AgentHarness_Run(session.Harness, SVL("last"));
  CHECK_ALL(failed.Status == SessionStatus::ProviderError,
            provider.Rejections == AGENT_CONTEXT_OVERFLOW_RETRIES + 1,
            provider.RequestsPaired, StrView_Contains(failed.Message, "/clear"));
  CloseOverflowSession(&session);
  Fs_RemoveTree(arena, root);
}

}

void TestWorkingContext() {
  Arena arena = ArenaCreate((usize)128 << 20);
  TestMeterAndBatchFooter(&arena);
  TestSnapshotNoOpEditAndPersistence(&arena);
  TestSwitchMasksOnlyOldShellOutput(&arena);
  TestMaskingUsesProcessMetadata(&arena);
  TestContextEditKeepsProcess(&arena);
  TestValidationRollback(&arena);
  TestLargeMultiImagePayload(&arena);
  TestPrefixEditStripsCompletedSignatures(&arena);
  TestOverflowTrimsRetriesAndResumes(&arena);
  TestOverflowGivesUpAndRecovers(&arena);
  TestOverflowRetriesAreBounded(&arena);
  ArenaRelease(&arena);
}
