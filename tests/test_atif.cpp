#include "app/atif.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/cli.h"
#include "app/freehand_context.h"
#include "base/arena.h"
#include "base/file_io.h"
#include "crypto/random.h"
#include "json/json.h"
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

JsonValue* ReadJson(Arena* arena, StrView path) {
  StrView raw = {};
  CHECK(File_ReadAll(arena, path, &raw) == FileIoResult::Success);
  JsonValue* parsed = Json_ParseCopy(arena, raw);
  CHECK(Json_IsObject(parsed));
  return parsed;
}

void TestIncrementalMultiTurnAndMetrics(Arena* arena) {
  StrView dir = MakeTempDir(arena, "atif_multiturn");
  StrView outPath = JoinPath(arena, dir, "nested/logs/trajectory.json");

  AtifExtension ext = {};
  AtifExtension_Init(&ext, outPath, SVL("0.7.0"), SVL("test/model-a"));
  AppExtension app = AtifExtension_Make(&ext);

  AppSessionContext session = {};
  session.SessionId = SVL("sess-abc123");
  app.SessionChanged(app.User, &session);

  Message prompt = Message_User(arena, SVL("Fix the failing test."));
  prompt.Timestamp = 1700000000123ull;
  CHECK(SessionResult_IsOk(app.Hooks.BeforeRun(app.Hooks.User, arena, &prompt)));

  JsonValue* afterPrompt = ReadJson(arena, outPath);
  CHECK(StrView_EqCStr(Json_GetStr(afterPrompt, "schema_version"), "ATIF-v1.6"));
  CHECK(StrView_EqCStr(Json_GetStr(afterPrompt, "session_id"), "sess-abc123"));
  JsonValue* agent = Json_Get(afterPrompt, "agent");
  CHECK(Json_IsObject(agent));
  CHECK(StrView_EqCStr(Json_GetStr(agent, "name"), "clippi"));
  CHECK(StrView_EqCStr(Json_GetStr(agent, "version"), "0.7.0"));
  CHECK(StrView_EqCStr(Json_GetStr(agent, "model_name"), "test/model-a"));
  JsonValue* steps1 = Json_Get(afterPrompt, "steps");
  CHECK(Json_IsArray(steps1) && steps1->Count == 1);
  CHECK(Json_GetInt(steps1->Items[0], "step_id", 0) == 1);
  CHECK(StrView_EqCStr(Json_GetStr(steps1->Items[0], "source"), "user"));
  CHECK(StrView_EqCStr(Json_GetStr(steps1->Items[0], "timestamp"),
                       "2023-11-14T22:13:20.123Z"));
  CHECK(StrView_EqCStr(Json_GetStr(steps1->Items[0], "message"),
                       "Fix the failing test."));
  CHECK(Json_Get(steps1->Items[0], "model_name") == nullptr);
  CHECK(Json_Get(steps1->Items[0], "metrics") == nullptr);

  AgentHarnessProviderInput provIn = {};
  provIn.ModelInfo.Id = SVL("test/model-a");
  provIn.Options.Profile.Effort = ModelEffort::High;
  CHECK(SessionResult_IsOk(app.Hooks.BeforeProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &provIn)));

  Message turn1 = Message_AssistantEmpty(arena);
  turn1.Timestamp = 1700000001000ull;
  turn1.Model = SVL("test/model-a");
  turn1.Stop = StopReason::ToolUse;
  Array_Push(&turn1.Content, Content_Thinking(SVL("Need to inspect tests.")));
  Array_Push(&turn1.Content,
             Content_ToolCall(SVL("call_1"), SVL("shell"),
                              SVL("{\"command\":\"pytest\"}")));
  Array_Push(&turn1.Content,
             Content_ToolCall(SVL(""), SVL("shell"), SVL("{not json")));
  turn1.Use.Input = 100;
  turn1.Use.CacheRead = 400;
  turn1.Use.CacheWrite = 50;
  turn1.Use.Output = 80;
  turn1.Use.Reasoning = 30;
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &turn1)));

  // Before tools finish, assistant reasoning and tool calls must already be flushed.
  JsonValue* midTurn = ReadJson(arena, outPath);
  JsonValue* stepsMid = Json_Get(midTurn, "steps");
  CHECK(Json_IsArray(stepsMid) && stepsMid->Count == 2);
  JsonValue* s2 = stepsMid->Items[1];
  CHECK(Json_GetInt(s2, "step_id", 0) == 2);
  CHECK(StrView_EqCStr(Json_GetStr(s2, "source"), "agent"));
  CHECK(StrView_EqCStr(Json_GetStr(s2, "reasoning_effort"), "high"));
  CHECK(StrView_EqCStr(Json_GetStr(s2, "message"), ""));
  CHECK(StrView_EqCStr(Json_GetStr(s2, "reasoning_content"),
                       "Need to inspect tests."));
  JsonValue* calls = Json_Get(s2, "tool_calls");
  CHECK(Json_IsArray(calls) && calls->Count == 2);
  CHECK(StrView_EqCStr(Json_GetStr(calls->Items[0], "tool_call_id"), "call_1"));
  CHECK(StrView_EqCStr(Json_GetStr(Json_Get(calls->Items[0], "arguments"), "command"),
                       "pytest"));
  CHECK(StrView_EqCStr(Json_GetStr(calls->Items[1], "tool_call_id"), "call_2"));
  CHECK(StrView_EqCStr(Json_GetStr(Json_Get(calls->Items[1], "arguments"), "raw"),
                       "{not json"));
  CHECK(Json_Get(s2, "observation") == nullptr);

  JsonValue* m2 = Json_Get(s2, "metrics");
  CHECK(Json_IsObject(m2));
  CHECK(Json_GetInt(m2, "prompt_tokens", 0) == 550);
  CHECK(Json_GetInt(m2, "completion_tokens", 0) == 80);
  CHECK(Json_GetInt(m2, "cached_tokens", 0) == 400);
  JsonValue* m2Extra = Json_Get(m2, "extra");
  CHECK(Json_GetInt(m2Extra, "reasoning_tokens", 0) == 30);
  CHECK(Json_GetInt(m2Extra, "cache_creation_tokens", 0) == 50);

  ToolOutcome out1 = {};
  out1.Content = Array_Make<Content>(arena, 1);
  Array_Push(&out1.Content, Content_Text(SVL("1 failed")));
  out1.IsError = true;
  app.Hooks.AfterTool(app.Hooks.User, arena, SVL("shell"), SVL("call_1"), nullptr,
                      &out1);

  ToolOutcome out2 = {};
  out2.Content = Array_Make<Content>(arena, 1);
  Array_Push(&out2.Content, Content_Text(SVL("ok")));
  app.Hooks.AfterTool(app.Hooks.User, arena, SVL("shell"), SVL(""), nullptr, &out2);

  AgentTurnContext tc = {};
  AgentNextTurnUpdate upd = {};
  CHECK(SessionResult_IsOk(
      app.Hooks.PrepareNextTurn(app.Hooks.User, arena, &tc, &upd)));

  // Second turn: first attempt fails and is retried; only the final attempt should remain.
  CHECK(SessionResult_IsOk(app.Hooks.BeforeProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &provIn)));
  Message failed = Message_AssistantEmpty(arena);
  failed.Stop = StopReason::Error;
  failed.ErrorMessage = SVL("rate limited");
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 0, &failed)));

  CHECK(SessionResult_IsOk(app.Hooks.BeforeProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 1, &provIn)));
  Message finalMsg = Message_AssistantEmpty(arena);
  finalMsg.Timestamp = 1700000005000ull;
  finalMsg.Model = SVL("test/model-a");
  finalMsg.Stop = StopReason::Stop;
  Array_Push(&finalMsg.Content, Content_Text(SVL("Fixed and verified.")));
  finalMsg.Use.Input = 200;
  finalMsg.Use.CacheRead = 500;
  finalMsg.Use.Output = 20;
  CHECK(SessionResult_IsOk(app.Hooks.AfterProvider(
      app.Hooks.User, arena, AgentTurnKind::Run, 1, &finalMsg)));
  CHECK(SessionResult_IsOk(app.Hooks.AfterTurn(
      app.Hooks.User, arena, AgentTurnKind::Run, AgentTurnOutcome::Succeeded, {})));

  JsonValue* done = ReadJson(arena, outPath);
  JsonValue* stepsDone = Json_Get(done, "steps");
  CHECK(Json_IsArray(stepsDone) && stepsDone->Count == 3);

  JsonValue* obs = Json_Get(stepsDone->Items[1], "observation");
  JsonValue* obsResults = Json_Get(obs, "results");
  CHECK(Json_IsArray(obsResults) && obsResults->Count == 2);
  CHECK(StrView_EqCStr(Json_GetStr(obsResults->Items[0], "source_call_id"), "call_1"));
  CHECK(StrView_EqCStr(Json_GetStr(obsResults->Items[0], "content"), "1 failed"));
  CHECK(Json_Get(obsResults->Items[0], "extra") == nullptr);
  CHECK(StrView_EqCStr(Json_GetStr(obsResults->Items[1], "source_call_id"), "call_2"));
  CHECK(StrView_EqCStr(Json_GetStr(obsResults->Items[1], "content"), "ok"));
  CHECK(Json_Get(obsResults->Items[1], "extra") == nullptr);

  JsonValue* s3 = stepsDone->Items[2];
  CHECK(Json_GetInt(s3, "step_id", 0) == 3);
  CHECK(StrView_EqCStr(Json_GetStr(s3, "message"), "Fixed and verified."));
  CHECK(StrView_EqCStr(Json_GetStr(Json_Get(s3, "extra"), "stop_reason"), "stop"));
  CHECK(Json_Get(Json_Get(s3, "extra"), "error") == nullptr);

  JsonValue* fm = Json_Get(done, "final_metrics");
  CHECK(Json_GetInt(fm, "total_prompt_tokens", 0) == 1250);
  CHECK(Json_GetInt(fm, "total_completion_tokens", 0) == 100);
  CHECK(Json_GetInt(fm, "total_cached_tokens", 0) == 900);
  CHECK(Json_GetInt(fm, "total_steps", 0) == 3);
  JsonValue* fmExtra = Json_Get(fm, "extra");
  CHECK(Json_GetInt(fmExtra, "total_reasoning_tokens", 0) == 30);
  CHECK(Json_GetInt(fmExtra, "total_cache_creation_tokens", 0) == 50);

  app.Shutdown(app.User);
}

void TestFreehandMeterOrderAndCliFlag(Arena* arena) {
  StrView dir = MakeTempDir(arena, "atif_meter");
  StrView outPath = JoinPath(arena, dir, "trajectory.json");

  AppExtensions extensions = {};
  FreehandContextExtension fh = {};
  FreehandContext_Init(&fh);
  AppExtension fhExt = FreehandContext_Make(&fh);
  CHECK(AppExtensions_Add(&extensions, &fhExt));

  AtifExtension atif = {};
  AtifExtension_Init(&atif, outPath, SVL("0.7.0"), SVL("m1"));
  AppExtension atifExt = AtifExtension_Make(&atif);
  CHECK(AppExtensions_Add(&extensions, &atifExt));

  AgentHarnessHooks hooks = AppExtensions_Hooks(&extensions);
  AppSessionContext session = {};
  session.SessionId = SVL("sess-order");
  session.WorkingDirectory = dir;
  AppExtensions_SessionChanged(&extensions, &session);

  Message prompt = Message_User(arena, SVL("run"));
  CHECK(SessionResult_IsOk(hooks.BeforeRun(hooks.User, arena, &prompt)));
  Message asst = Message_AssistantEmpty(arena);
  Array_Push(&asst.Content,
             Content_ToolCall(SVL("t1"), SVL("shell"), SVL("[1,2,3]")));
  CHECK(SessionResult_IsOk(
      hooks.AfterProvider(hooks.User, arena, AgentTurnKind::Run, 0, &asst)));

  ToolOutcome outcome = {};
  outcome.Content = Array_Make<Content>(arena, 1);
  Array_Push(&outcome.Content, Content_Text(SVL("done")));
  hooks.AfterTool(hooks.User, arena, SVL("shell"), SVL("t1"), nullptr, &outcome);

  JsonValue* root = ReadJson(arena, outPath);
  JsonValue* step2 = Json_Get(root, "steps")->Items[1];
  JsonValue* args = Json_Get(Json_Get(step2, "tool_calls")->Items[0], "arguments");
  CHECK(Json_IsArray(Json_Get(args, "value")));
  StrView content =
      Json_GetStr(Json_Get(Json_Get(step2, "observation"), "results")->Items[0],
                  "content");
  CHECK(StrView_StartsWith(content, SVL("done\n[meter] turn 1")));

  AppExtensions_Shutdown(&extensions);

  char* okArgv[] = {(char*)"clippi", (char*)"--trajectory",
                    (char*)"/logs/agent/trajectory.json", (char*)"-p",
                    (char*)"hi"};
  CliOptions opts = {};
  StrBuf err = StrBuf_Make(arena, 128);
  CHECK(Cli_ParseArgs(arena, 5, okArgv, &opts, &err) == CliParseStatus::Ok);
  CHECK(opts.TrajectoryPath &&
        strcmp(opts.TrajectoryPath, "/logs/agent/trajectory.json") == 0);

  char* missingArgv[] = {(char*)"clippi", (char*)"--trajectory"};
  opts = {};
  err = StrBuf_Make(arena, 128);
  CHECK(Cli_ParseArgs(arena, 2, missingArgv, &opts, &err) ==
        CliParseStatus::Error);

  char* emptyArgv[] = {(char*)"clippi", (char*)"--trajectory", (char*)""};
  opts = {};
  err = StrBuf_Make(arena, 128);
  CHECK(Cli_ParseArgs(arena, 3, emptyArgv, &opts, &err) ==
        CliParseStatus::Error);
}

}

void TestAtif() {
  Arena arena = ArenaCreate((usize)32 << 20);
  TestIncrementalMultiTurnAndMetrics(&arena);
  TestFreehandMeterOrderAndCliFlag(&arena);
  ArenaRelease(&arena);
}
