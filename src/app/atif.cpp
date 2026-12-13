#include "app/atif.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "base/file_io.h"
#include "base/sysinfo.h"
#include "crypto/random.h"
#include "json/json.h"
#include "tools/fs.h"

namespace {

constexpr usize ATIF_CONFIG_RESERVE = (usize)1 << 20;
constexpr usize ATIF_STEP_RESERVE = (usize)64 << 20;

StrView FormatFallbackSessionId(Arena* arena) {
  static constexpr char kHex[] = "0123456789abcdef";
  byte raw[8] = {};
  RandomBytes(raw, sizeof(raw));
  char* out = ArenaPushArray(arena, char, 16);
  for (u32 i = 0; i < 8; i++) {
    out[i * 2] = kHex[(raw[i] >> 4) & 0xF];
    out[i * 2 + 1] = kHex[raw[i] & 0xF];
  }
  return StrView{out, 16};
}

StrView FormatFallbackCallId(Arena* arena, u32 index) {
  char buf[32];
  int n = snprintf(buf, sizeof(buf), "call_%u", (unsigned)index);
  if (n <= 0) return SVL("call_1");
  return StrView_Dup(arena, StrView{buf, (u32)n});
}

StrView FormatIso8601Utc(Arena* arena, u64 epochMs) {
  time_t secs = (time_t)(epochMs / 1000);
  u32 ms = (u32)(epochMs % 1000);
  struct tm utc = {};
#if defined(_WIN32)
  if (gmtime_s(&utc, &secs) != 0) return {};
#else
  if (!gmtime_r(&secs, &utc)) return {};
#endif
  char buf[32];
  int n = snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ",
                   utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                   utc.tm_hour, utc.tm_min, utc.tm_sec, (unsigned)ms);
  if (n <= 0) return {};
  return StrView_Dup(arena, StrView{buf, (u32)n});
}

StrView StopReasonName(StopReason stop) {
  switch (stop) {
    case StopReason::Stop: return SVL("stop");
    case StopReason::Length: return SVL("length");
    case StopReason::ToolUse: return SVL("tool_use");
    case StopReason::Error: return SVL("error");
    case StopReason::Aborted: return SVL("aborted");
  }
  return SVL("unknown");
}

StrView SourceName(AtifStepSource source) {
  switch (source) {
    case AtifStepSource::System: return SVL("system");
    case AtifStepSource::User: return SVL("user");
    case AtifStepSource::Agent: return SVL("agent");
  }
  return SVL("user");
}

StrView FlattenContent(Arena* arena, const Array<Content>& content) {
  u32 estimate = 0;
  for (u32 i = 0; i < content.Count; i++) {
    const Content& c = content.Data[i];
    if (c.Kind == ContentKind::Text) estimate += c.Text.Length;
    else if (c.Kind == ContentKind::Image) estimate += c.ImageMimeType.Length + 16;
  }
  if (!estimate) return {};
  StrBuf buf = StrBuf_Make(arena, estimate);
  for (u32 i = 0; i < content.Count; i++) {
    const Content& c = content.Data[i];
    if (c.Kind == ContentKind::Text) {
      StrBuf_Append(&buf, c.Text);
    } else if (c.Kind == ContentKind::Image) {
      if (buf.Length && buf.Data[buf.Length - 1] != '\n')
        StrBuf_AppendChar(&buf, '\n');
      StrBuf_AppendCStr(&buf, "[image: ");
      StrBuf_Append(&buf, c.ImageMimeType.Length ? c.ImageMimeType : SVL("image"));
      StrBuf_AppendChar(&buf, ']');
    }
  }
  return StrBuf_View(&buf);
}

StrView FlattenKind(Arena* arena, const Array<Content>& content, ContentKind kind) {
  u32 estimate = 0;
  for (u32 i = 0; i < content.Count; i++) {
    if (content.Data[i].Kind == kind) estimate += content.Data[i].Text.Length;
  }
  if (!estimate) return {};
  StrBuf buf = StrBuf_Make(arena, estimate);
  for (u32 i = 0; i < content.Count; i++) {
    if (content.Data[i].Kind == kind) StrBuf_Append(&buf, content.Data[i].Text);
  }
  return StrBuf_View(&buf);
}

bool IsBlank(StrView s) {
  for (u32 i = 0; i < s.Length; i++) {
    char c = s.Data[i];
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
  }
  return true;
}

void WriteArgumentsObject(Arena* scratch, StrBuf* out, StrView rawJson) {
  if (IsBlank(rawJson)) {
    StrBuf_AppendCStr(out, "{}");
    return;
  }
  JsonValue* parsed = Json_ParseCopy(scratch, rawJson);
  if (Json_IsObject(parsed)) {
    Json_WriteValue(out, parsed);
  } else if (parsed) {
    JsonWriter wrap = {};
    JsonWrite_Begin(&wrap, out);
    JsonWrite_Key(&wrap, "value");
    Json_WriteValue(out, parsed);
    JsonWrite_End(&wrap);
  } else {
    JsonWriter wrap = {};
    JsonWrite_Begin(&wrap, out);
    JsonWrite_String(&wrap, "raw", rawJson);
    JsonWrite_End(&wrap);
  }
}

void ResetSteps(AtifExtension* state, StrView sessionId) {
  ArenaReset(&state->StepMem);
  state->SessionId = sessionId.Length
                         ? StrView_Dup(&state->StepMem, sessionId)
                         : FormatFallbackSessionId(&state->StepMem);
  state->ActiveModel = state->ModelName;
  state->ActiveEffort = ModelEffort::None;
  state->Steps = Array_Make<AtifStep>(&state->StepMem, 32);
  state->HasPendingAttempt = false;
  state->PendingStepIndex = 0;
  state->WriteFailed = false;
}

void FlushTrajectory(AtifExtension* state) {
  if (!state || !state->OutputPath.Length || state->Steps.Count == 0) return;
  usize reserve = state->StepMem.Used * 2 + ((usize)4 << 20);
  if (reserve < ATIF_STEP_RESERVE) reserve = ATIF_STEP_RESERVE;
  Arena scratch = ArenaCreate(reserve);
  StrBuf out = StrBuf_Make(&scratch, 4096);
  bool ok = AtifExtension_WriteJson(&scratch, state, &out);
  if (ok) {
    StrBuf_AppendChar(&out, '\n');
    StrView parent = Fs_Parent(state->OutputPath);
    if (parent.Length && !Fs_MkdirP(&scratch, parent)) ok = false;
  }
  if (ok) {
    ok = File_WriteAtomic(&scratch, state->OutputPath, StrBuf_View(&out)) ==
         FileIoResult::Success;
  }
  if (!ok && !state->WriteFailed) {
    state->WriteFailed = true;
    fprintf(stderr, "warning: failed to write ATIF trajectory to '%.*s'\n",
            (int)state->OutputPath.Length, state->OutputPath.Data);
  } else if (ok) {
    state->WriteFailed = false;
  }
  ArenaRelease(&scratch);
}

SessionResult HookBeforeRun(void* user, Arena*, Message* ioPrompt) {
  AtifExtension* state = (AtifExtension*)user;
  if (!state || !ioPrompt) return SessionResult_Ok();
  AtifStep step = {};
  step.Source = AtifStepSource::User;
  step.TimestampMs = ioPrompt->Timestamp ? ioPrompt->Timestamp : NowMillis();
  step.Message = FlattenContent(&state->StepMem, ioPrompt->Content);
  Array_Push(&state->Steps, step);
  state->HasPendingAttempt = false;
  FlushTrajectory(state);
  return SessionResult_Ok();
}

SessionResult HookBeforeProvider(void* user, Arena*, AgentTurnKind turn,
                                 u32 attemptIndex,
                                 AgentHarnessProviderInput* io) {
  AtifExtension* state = (AtifExtension*)user;
  if (!state || turn != AgentTurnKind::Run || !io) return SessionResult_Ok();
  // Discard a failed attempt before a retry replaces it so retries do not duplicate steps.
  if (attemptIndex > 0 && state->HasPendingAttempt &&
      state->PendingStepIndex < state->Steps.Count) {
    state->Steps.Count = state->PendingStepIndex;
    state->HasPendingAttempt = false;
  }
  if (io->ModelInfo.Id.Length) {
    if (!state->ModelName.Length)
      state->ModelName = StrView_Dup(&state->ConfigMem, io->ModelInfo.Id);
    if (!StrView_Eq(state->ActiveModel, io->ModelInfo.Id))
      state->ActiveModel = StrView_Dup(&state->StepMem, io->ModelInfo.Id);
  }
  state->ActiveEffort = io->Options.Profile.Effort;
  return SessionResult_Ok();
}

SessionResult HookAfterProvider(void* user, Arena*, AgentTurnKind turn, u32,
                                Message* ioAssistant) {
  AtifExtension* state = (AtifExtension*)user;
  if (!state || turn != AgentTurnKind::Run || !ioAssistant)
    return SessionResult_Ok();

  AtifStep step = {};
  step.Source = AtifStepSource::Agent;
  step.TimestampMs = ioAssistant->Timestamp ? ioAssistant->Timestamp : NowMillis();
  if (ioAssistant->Model.Length) {
    step.ModelName = StrView_Dup(&state->StepMem, ioAssistant->Model);
    if (!state->ModelName.Length)
      state->ModelName = StrView_Dup(&state->ConfigMem, ioAssistant->Model);
  } else {
    step.ModelName = state->ActiveModel;
  }
  step.Effort = state->ActiveEffort;
  step.Message = FlattenKind(&state->StepMem, ioAssistant->Content, ContentKind::Text);
  step.ReasoningContent =
      FlattenKind(&state->StepMem, ioAssistant->Content, ContentKind::Thinking);

  u32 callCount = 0;
  for (u32 i = 0; i < ioAssistant->Content.Count; i++) {
    if (ioAssistant->Content.Data[i].Kind == ContentKind::ToolCall) callCount++;
  }
  if (callCount) {
    step.ToolCalls = Array_Make<AtifToolCall>(&state->StepMem, callCount);
    step.Results = Array_Make<AtifObservationResult>(&state->StepMem, callCount);
    u32 idx = 0;
    for (u32 i = 0; i < ioAssistant->Content.Count; i++) {
      const Content& c = ioAssistant->Content.Data[i];
      if (c.Kind != ContentKind::ToolCall) continue;
      idx++;
      AtifToolCall tc = {};
      tc.RawId = StrView_Dup(&state->StepMem, c.ToolId);
      tc.Id = tc.RawId.Length ? tc.RawId : FormatFallbackCallId(&state->StepMem, idx);
      tc.Name = c.ToolName.Length ? StrView_Dup(&state->StepMem, c.ToolName)
                                  : SVL("unknown");
      tc.ArgumentsJson = StrView_Dup(&state->StepMem, c.ToolArgsJson);
      Array_Push(&step.ToolCalls, tc);
    }
  }

  const Usage& use = ioAssistant->Use;
  u64 promptTokens = (u64)use.Input + (u64)use.CacheRead + (u64)use.CacheWrite;
  u64 completionTokens = (u64)use.Output;
  u64 cachedTokens = (u64)use.CacheRead;
  u64 reasoningTokens = (u64)use.Reasoning;
  u64 cacheCreationTokens = (u64)use.CacheWrite;
  if (promptTokens || completionTokens || cachedTokens || reasoningTokens ||
      cacheCreationTokens) {
    step.HasMetrics = true;
    step.PromptTokens = promptTokens;
    step.CompletionTokens = completionTokens;
    step.CachedTokens = cachedTokens;
    step.ReasoningTokens = reasoningTokens;
    step.CacheCreationTokens = cacheCreationTokens;
  }

  step.HasStop = true;
  step.Stop = ioAssistant->Stop;
  if (ioAssistant->ErrorMessage.Length)
    step.ErrorMessage = StrView_Dup(&state->StepMem, ioAssistant->ErrorMessage);

  state->PendingStepIndex = state->Steps.Count;
  Array_Push(&state->Steps, step);
  state->HasPendingAttempt = true;
  FlushTrajectory(state);
  return SessionResult_Ok();
}

void HookAfterTool(void* user, Arena*, StrView, StrView toolCallId,
                   const ToolArgs*, ToolOutcome* io) {
  AtifExtension* state = (AtifExtension*)user;
  if (!state || !io || !state->HasPendingAttempt ||
      state->PendingStepIndex >= state->Steps.Count)
    return;

  AtifStep* step = &state->Steps.Data[state->PendingStepIndex];
  StrView matchedId = {};
  for (u32 i = 0; i < step->ToolCalls.Count; i++) {
    AtifToolCall& tc = step->ToolCalls.Data[i];
    if (!tc.HasResult && StrView_Eq(tc.RawId, toolCallId)) {
      tc.HasResult = true;
      matchedId = tc.Id;
      break;
    }
  }
  if (!matchedId.Length) {
    for (u32 i = 0; i < step->ToolCalls.Count; i++) {
      AtifToolCall& tc = step->ToolCalls.Data[i];
      if (StrView_Eq(tc.RawId, toolCallId)) {
        tc.HasResult = true;
        matchedId = tc.Id;
        break;
      }
    }
  }

  if (!step->Results.Data)
    step->Results = Array_Make<AtifObservationResult>(&state->StepMem, 4);
  AtifObservationResult obs = {};
  obs.SourceCallId = matchedId;
  obs.Content = FlattenContent(&state->StepMem, io->Content);
  Array_Push(&step->Results, obs);
  FlushTrajectory(state);
}

SessionResult HookPrepareNextTurn(void* user, Arena*, const AgentTurnContext*,
                                  AgentNextTurnUpdate*) {
  AtifExtension* state = (AtifExtension*)user;
  if (state) state->HasPendingAttempt = false;
  return SessionResult_Ok();
}

SessionResult HookAfterTurn(void* user, Arena*, AgentTurnKind, AgentTurnOutcome,
                            StrView) {
  AtifExtension* state = (AtifExtension*)user;
  if (!state) return SessionResult_Ok();
  state->HasPendingAttempt = false;
  FlushTrajectory(state);
  return SessionResult_Ok();
}

void OnSessionChanged(void* user, const AppSessionContext* session) {
  AtifExtension* state = (AtifExtension*)user;
  if (!state || !session) return;
  ResetSteps(state, session->SessionId);
}

void OnShutdown(void* user) {
  AtifExtension* state = (AtifExtension*)user;
  if (!state) return;
  if (state->Steps.Count > 0) FlushTrajectory(state);
  ArenaRelease(&state->StepMem);
  ArenaRelease(&state->ConfigMem);
  *state = {};
}

}

void AtifExtension_Init(AtifExtension* state, StrView outputPath,
                        StrView agentVersion, StrView initialModel) {
  if (!state) return;
  *state = {};
  state->ConfigMem = ArenaCreate(ATIF_CONFIG_RESERVE);
  state->StepMem = ArenaCreate(ATIF_STEP_RESERVE);
  state->OutputPath = StrView_Dup(&state->ConfigMem, outputPath);
  state->AgentName = SVL("clippi");
  state->AgentVersion = agentVersion.Length
                            ? StrView_Dup(&state->ConfigMem, agentVersion)
                            : SVL("unknown");
  state->ModelName = initialModel.Length
                         ? StrView_Dup(&state->ConfigMem, initialModel)
                         : StrView{};
  ResetSteps(state, {});
}

AppExtension AtifExtension_Make(AtifExtension* state) {
  AppExtension ext = {};
  ext.User = state;
  ext.Hooks.User = state;
  ext.Hooks.BeforeRun = HookBeforeRun;
  ext.Hooks.BeforeProvider = HookBeforeProvider;
  ext.Hooks.AfterProvider = HookAfterProvider;
  ext.Hooks.AfterTool = HookAfterTool;
  ext.Hooks.PrepareNextTurn = HookPrepareNextTurn;
  ext.Hooks.AfterTurn = HookAfterTurn;
  ext.SessionChanged = OnSessionChanged;
  ext.Shutdown = OnShutdown;
  return ext;
}

bool AtifExtension_WriteJson(Arena* arena, const AtifExtension* state,
                             StrBuf* out) {
  if (!arena || !state || !out || state->Steps.Count == 0) return false;

  JsonWriter root = {};
  JsonWrite_Begin(&root, out);
  JsonWrite_String(&root, "schema_version", SVL("ATIF-v1.6"));
  JsonWrite_String(&root, "session_id",
                   state->SessionId.Length ? state->SessionId : SVL("clippi"));

  JsonWrite_Key(&root, "agent");
  JsonWriter agent = {};
  JsonWrite_Begin(&agent, out);
  JsonWrite_String(&agent, "name",
                   state->AgentName.Length ? state->AgentName : SVL("clippi"));
  JsonWrite_String(&agent, "version",
                   state->AgentVersion.Length ? state->AgentVersion : SVL("unknown"));
  if (state->ModelName.Length)
    JsonWrite_String(&agent, "model_name", state->ModelName);
  JsonWrite_End(&agent);

  u64 totalPrompt = 0;
  u64 totalCompletion = 0;
  u64 totalCached = 0;
  u64 totalReasoning = 0;
  u64 totalCacheCreation = 0;
  bool anyMetrics = false;

  JsonWrite_Key(&root, "steps");
  StrBuf_AppendChar(out, '[');
  for (u32 i = 0; i < state->Steps.Count; i++) {
    if (i) StrBuf_AppendChar(out, ',');
    const AtifStep& s = state->Steps.Data[i];

    JsonWriter step = {};
    JsonWrite_Begin(&step, out);
    JsonWrite_U64(&step, "step_id", (u64)i + 1);
    if (s.TimestampMs) {
      StrView iso = FormatIso8601Utc(arena, s.TimestampMs);
      if (iso.Length) JsonWrite_String(&step, "timestamp", iso);
    }
    JsonWrite_String(&step, "source", SourceName(s.Source));

    if (s.Source == AtifStepSource::Agent) {
      if (s.ModelName.Length)
        JsonWrite_String(&step, "model_name", s.ModelName);
      if (s.Effort != ModelEffort::None) {
        StrView effortName = ModelEffort_Name(s.Effort);
        if (effortName.Length)
          JsonWrite_String(&step, "reasoning_effort", effortName);
      }
      JsonWrite_String(&step, "message", s.Message);
      if (s.ReasoningContent.Length)
        JsonWrite_String(&step, "reasoning_content", s.ReasoningContent);

      if (s.ToolCalls.Count) {
        JsonWrite_Key(&step, "tool_calls");
        StrBuf_AppendChar(out, '[');
        for (u32 t = 0; t < s.ToolCalls.Count; t++) {
          if (t) StrBuf_AppendChar(out, ',');
          const AtifToolCall& tc = s.ToolCalls.Data[t];
          JsonWriter call = {};
          JsonWrite_Begin(&call, out);
          JsonWrite_String(&call, "tool_call_id", tc.Id);
          JsonWrite_String(&call, "function_name", tc.Name);
          JsonWrite_Key(&call, "arguments");
          WriteArgumentsObject(arena, out, tc.ArgumentsJson);
          JsonWrite_End(&call);
        }
        StrBuf_AppendChar(out, ']');
      }

      if (s.Results.Count) {
        JsonWrite_Key(&step, "observation");
        JsonWriter obs = {};
        JsonWrite_Begin(&obs, out);
        JsonWrite_Key(&obs, "results");
        StrBuf_AppendChar(out, '[');
        for (u32 r = 0; r < s.Results.Count; r++) {
          if (r) StrBuf_AppendChar(out, ',');
          const AtifObservationResult& res = s.Results.Data[r];
          JsonWriter item = {};
          JsonWrite_Begin(&item, out);
          if (res.SourceCallId.Length)
            JsonWrite_String(&item, "source_call_id", res.SourceCallId);
          JsonWrite_String(&item, "content", res.Content);
          JsonWrite_End(&item);
        }
        StrBuf_AppendChar(out, ']');
        JsonWrite_End(&obs);
      }

      if (s.HasMetrics) {
        anyMetrics = true;
        totalPrompt += s.PromptTokens;
        totalCompletion += s.CompletionTokens;
        totalCached += s.CachedTokens;
        totalReasoning += s.ReasoningTokens;
        totalCacheCreation += s.CacheCreationTokens;

        JsonWrite_Key(&step, "metrics");
        JsonWriter m = {};
        JsonWrite_Begin(&m, out);
        JsonWrite_U64(&m, "prompt_tokens", s.PromptTokens);
        JsonWrite_U64(&m, "completion_tokens", s.CompletionTokens);
        if (s.CachedTokens) JsonWrite_U64(&m, "cached_tokens", s.CachedTokens);
        if (s.ReasoningTokens || s.CacheCreationTokens) {
          JsonWrite_Key(&m, "extra");
          JsonWriter me = {};
          JsonWrite_Begin(&me, out);
          if (s.ReasoningTokens)
            JsonWrite_U64(&me, "reasoning_tokens", s.ReasoningTokens);
          if (s.CacheCreationTokens)
            JsonWrite_U64(&me, "cache_creation_tokens", s.CacheCreationTokens);
          JsonWrite_End(&me);
        }
        JsonWrite_End(&m);
      }

      if (s.HasStop || s.ErrorMessage.Length) {
        JsonWrite_Key(&step, "extra");
        JsonWriter se = {};
        JsonWrite_Begin(&se, out);
        if (s.HasStop) JsonWrite_String(&se, "stop_reason", StopReasonName(s.Stop));
        if (s.ErrorMessage.Length)
          JsonWrite_String(&se, "error", s.ErrorMessage);
        JsonWrite_End(&se);
      }
    } else {
      JsonWrite_String(&step, "message", s.Message);
    }

    JsonWrite_End(&step);
  }
  StrBuf_AppendChar(out, ']');

  JsonWrite_Key(&root, "final_metrics");
  JsonWriter fm = {};
  JsonWrite_Begin(&fm, out);
  if (anyMetrics) {
    JsonWrite_U64(&fm, "total_prompt_tokens", totalPrompt);
    JsonWrite_U64(&fm, "total_completion_tokens", totalCompletion);
  }
  if (totalCached) JsonWrite_U64(&fm, "total_cached_tokens", totalCached);
  JsonWrite_U64(&fm, "total_steps", state->Steps.Count);
  if (totalReasoning || totalCacheCreation) {
    JsonWrite_Key(&fm, "extra");
    JsonWriter fe = {};
    JsonWrite_Begin(&fe, out);
    if (totalReasoning)
      JsonWrite_U64(&fe, "total_reasoning_tokens", totalReasoning);
    if (totalCacheCreation)
      JsonWrite_U64(&fe, "total_cache_creation_tokens", totalCacheCreation);
    JsonWrite_End(&fe);
  }
  JsonWrite_End(&fm);

  JsonWrite_End(&root);
  return true;
}
