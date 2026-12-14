#include <string.h>

#include "agent/permissions.h"
#include "base/arena.h"
#include "base/str.h"
#include "base/thread.h"
#include "tools/exec.h"
#include "tools/tools.h"
#include "tools/truncate.h"

static constexpr u32 PERSISTENT_SHELL_MAX_SESSIONS = 8;
static constexpr u32 PERSISTENT_SHELL_RING_BYTES = 256u << 10;
static constexpr u32 PERSISTENT_SHELL_READ_HIGH_WATER =
    (PERSISTENT_SHELL_RING_BYTES * 3u) / 4u;
static constexpr u32 PERSISTENT_SHELL_MAX_WAIT_MS = 3600000;
static constexpr u32 PERSISTENT_SHELL_DEFAULT_WAIT_MS = 1000;
static constexpr u32 PERSISTENT_SHELL_READ_DEFAULT_WAIT_MS = 30000;
static constexpr u32 PERSISTENT_SHELL_INTERACTIVE_START_WAIT_MS = 200;
static constexpr u32 PERSISTENT_SHELL_SETTLE_MS = 150;
static constexpr u32 PERSISTENT_SHELL_PREVIEW_BYTES = 120;
static constexpr u32 PERSISTENT_SHELL_MAX_PATTERNS = 16;

enum class WaitTrigger : u8 {
  None = 0,
  Matched,
  Exited,
  Killed,
  Output,
  HighWater,
  Timeout,
  Aborted,
};

struct UntilPatterns {
  StrView Items[PERSISTENT_SHELL_MAX_PATTERNS];
  u32 Count;
  u32 MaxLen;
};

struct WaitOutcome {
  WaitTrigger Trigger;
  StrView MatchedPattern;
};

struct PersistentShellSlot {
  PersistentShellManager* Manager;
  bool InUse;
  bool Reaping;
  char Id[16];
  u32 IdLen;
  char Preview[PERSISTENT_SHELL_PREVIEW_BYTES + 1];
  u32 PreviewLen;
  ExecProcess* Proc;
  Thread ReaderThread;
  bool ReaderStarted;
  u64 StartedAtMs;
  u64 LastDataMs;
  u64 TotalBytes;
  u64 DroppedBytes;
  bool Exited;
  bool Killed;
  bool StdinClosed;
  i32 ExitCode;
  u32 ActiveOps;
  Arena RingMem;
  byte* Ring;
  u32 RingHead;
  u32 RingCount;
};

struct PersistentShellManager {
  Arena Mem;
  Mutex Lock;
  CondVar Cond;
  PersistentShellSlot Slots[PERSISTENT_SHELL_MAX_SESSIONS];
  u32 NextId;
  bool ShuttingDown;
};

static void Ring_Append(PersistentShellSlot* slot, const char* data, u32 len) {
  if (!len || !slot->Ring) return;
  const u32 cap = PERSISTENT_SHELL_RING_BYTES;
  if (len >= cap) {
    slot->DroppedBytes += (u64)slot->RingCount + (u64)(len - cap);
    memcpy(slot->Ring, data + (len - cap), cap);
    slot->RingHead = 0;
    slot->RingCount = cap;
    return;
  }
  if (slot->RingCount + len > cap) {
    u32 drop = slot->RingCount + len - cap;
    slot->RingHead = (slot->RingHead + drop) % cap;
    slot->RingCount -= drop;
    slot->DroppedBytes += (u64)drop;
  }
  u32 tail = (slot->RingHead + slot->RingCount) % cap;
  u32 first = cap - tail;
  if (first > len) first = len;
  memcpy(slot->Ring + tail, data, first);
  if (len > first) memcpy(slot->Ring, data + first, len - first);
  slot->RingCount += len;
}

static StrView Ring_Drain(Arena* arena, PersistentShellSlot* slot,
                          u64* outDropped) {
  if (outDropped) *outDropped = slot->DroppedBytes;
  slot->DroppedBytes = 0;
  if (!slot->RingCount || !slot->Ring) return StrView{};
  u32 n = slot->RingCount;
  char* dst = (char*)ArenaAlloc(arena, n, 1);
  const u32 cap = PERSISTENT_SHELL_RING_BYTES;
  u32 first = cap - slot->RingHead;
  if (first > n) first = n;
  memcpy(dst, slot->Ring + slot->RingHead, first);
  if (n > first) memcpy(dst + first, slot->Ring, n - first);
  slot->RingHead = 0;
  slot->RingCount = 0;
  return StrView{dst, n};
}

static void PersistentShell_ReaderMain(void* arg) {
  PersistentShellSlot* slot = (PersistentShellSlot*)arg;
  PersistentShellManager* mgr = slot->Manager;
  char buf[4096];
  for (;;) {
    i32 n = Exec_ProcessRead(slot->Proc, buf, (u32)sizeof(buf));
    if (n > 0) {
      u32 got = (u32)n > (u32)sizeof(buf) ? (u32)sizeof(buf) : (u32)n;
      Mutex_Lock(&mgr->Lock);
      Ring_Append(slot, buf, got);
      slot->LastDataMs = MonotonicMillis();
      slot->TotalBytes += (u64)got;
      Cond_Broadcast(&mgr->Cond);
      Mutex_Unlock(&mgr->Lock);
    } else {
      break;
    }
  }
  i32 code = Exec_ProcessWait(slot->Proc);
  Mutex_Lock(&mgr->Lock);
  slot->ExitCode = code;
  slot->Exited = true;
  Cond_Broadcast(&mgr->Cond);
  Mutex_Unlock(&mgr->Lock);
}

static PersistentShellSlot* FindSlotLocked(PersistentShellManager* mgr,
                                           StrView id) {
  if (!id.Length) return nullptr;
  for (u32 i = 0; i < PERSISTENT_SHELL_MAX_SESSIONS; i++) {
    PersistentShellSlot* s = &mgr->Slots[i];
    if (s->InUse && !s->Reaping &&
        StrView_Eq(StrView{s->Id, s->IdLen}, id)) {
      return s;
    }
  }
  return nullptr;
}

static void ReapSlotLocked(PersistentShellManager* mgr,
                           PersistentShellSlot* slot, bool killFirst) {
  slot->Reaping = true;
  if (killFirst) slot->Killed = true;
  ExecProcess* proc = slot->Proc;
  Cond_Broadcast(&mgr->Cond);

  if (killFirst && proc) {
    Mutex_Unlock(&mgr->Lock);
    Exec_ProcessKill(proc);
    Mutex_Lock(&mgr->Lock);
  }

  while (slot->ActiveOps > 0) Cond_Wait(&mgr->Cond, &mgr->Lock);

  Mutex_Unlock(&mgr->Lock);
  if (slot->ReaderStarted) Thread_Join(&slot->ReaderThread);
  if (slot->Proc) Exec_ProcessDestroy(slot->Proc);
  if (slot->RingMem.Base) ArenaRelease(&slot->RingMem);
  Mutex_Lock(&mgr->Lock);

  *slot = {};
  Cond_Broadcast(&mgr->Cond);
}

static bool Ring_ContainsFrom(const PersistentShellSlot* slot, u32 startOff,
                              StrView needle) {
  if (!needle.Length || !slot->Ring || needle.Length > slot->RingCount)
    return false;
  if (startOff + needle.Length > slot->RingCount) return false;
  const u32 cap = PERSISTENT_SHELL_RING_BYTES;
  const u32 lastStart = slot->RingCount - needle.Length;
  const byte first = (byte)needle.Data[0];
  for (u32 pos = startOff; pos <= lastStart; pos++) {
    u32 idx = (slot->RingHead + pos) % cap;
    if (slot->Ring[idx] != first) continue;
    if (idx + needle.Length <= cap) {
      if (memcmp(slot->Ring + idx, needle.Data, needle.Length) == 0)
        return true;
    } else {
      u32 part1 = cap - idx;
      if (memcmp(slot->Ring + idx, needle.Data, part1) == 0 &&
          memcmp(slot->Ring, needle.Data + part1, needle.Length - part1) == 0)
        return true;
    }
  }
  return false;
}

static bool Ring_MatchPatterns(const PersistentShellSlot* slot,
                               u64* scannedTotal,
                               const UntilPatterns* patterns,
                               StrView* matchedOut) {
  if (!patterns || patterns->Count == 0 || !slot->RingCount) return false;
  u64 ringStart = slot->TotalBytes >= (u64)slot->RingCount
                      ? slot->TotalBytes - (u64)slot->RingCount
                      : 0;
  u64 overlap = patterns->MaxLen > 1 ? (u64)(patterns->MaxLen - 1) : 0;
  u64 fromTotal = *scannedTotal > overlap ? *scannedTotal - overlap : 0;
  if (fromTotal < ringStart) fromTotal = ringStart;
  u32 startOff = fromTotal >= slot->TotalBytes
                     ? slot->RingCount
                     : (u32)(fromTotal - ringStart);
  for (u32 i = 0; i < patterns->Count; i++) {
    if (Ring_ContainsFrom(slot, startOff, patterns->Items[i])) {
      if (matchedOut) *matchedOut = patterns->Items[i];
      *scannedTotal = slot->TotalBytes;
      return true;
    }
  }
  *scannedTotal = slot->TotalBytes;
  return false;
}

static bool ParseUntilPatterns(const ToolArgs* args, UntilPatterns* out,
                               StrBuf* err) {
  *out = {};
  const JsonValue* val = ToolArgs_Get(args, "until");
  if (!val || val->Kind == JsonKind::Null) return true;
  if (val->Kind == JsonKind::String) {
    if (!val->Str.Length) {
      StrBuf_AppendCStr(err, "until pattern must be non-empty");
      return false;
    }
    out->Items[0] = val->Str;
    out->Count = 1;
    out->MaxLen = val->Str.Length;
    return true;
  }
  if (val->Kind == JsonKind::Array) {
    if (val->Count == 0 || val->Count > PERSISTENT_SHELL_MAX_PATTERNS) {
      StrBuf_AppendCStr(
          err, "until array must contain between 1 and 16 non-empty strings");
      return false;
    }
    for (u32 i = 0; i < val->Count; i++) {
      const JsonValue* item = val->Items[i];
      if (!item || item->Kind != JsonKind::String || !item->Str.Length) {
        StrBuf_AppendCStr(err, "each until pattern must be a non-empty string");
        return false;
      }
      out->Items[out->Count++] = item->Str;
      if (item->Str.Length > out->MaxLen) out->MaxLen = item->Str.Length;
    }
    return true;
  }
  StrBuf_AppendCStr(
      err, "until must be a non-empty string or an array of non-empty strings");
  return false;
}

static WaitOutcome WaitForOutputLocked(PersistentShellManager* mgr,
                                       PersistentShellSlot* slot, u32 waitMs,
                                       bool settleOnData,
                                       const UntilPatterns* patterns,
                                       volatile i32* abort) {
  bool hasPatterns = patterns && patterns->Count > 0;
  u64 scannedTotal = 0;
  u64 deadline = MonotonicMillis() + (u64)waitMs;
  u64 initialTotal = slot->TotalBytes;
  u64 initialDropped = slot->DroppedBytes;
  for (;;) {
    StrView matched = {};
    if (hasPatterns &&
        Ring_MatchPatterns(slot, &scannedTotal, patterns, &matched)) {
      return WaitOutcome{WaitTrigger::Matched, matched};
    }
    if (slot->Killed) return WaitOutcome{WaitTrigger::Killed, {}};
    if (slot->Exited || slot->Reaping)
      return WaitOutcome{WaitTrigger::Exited, {}};
    if (abort && Atomic_LoadI32(abort))
      return WaitOutcome{WaitTrigger::Aborted, {}};
    if (waitMs == 0) return WaitOutcome{WaitTrigger::Timeout, {}};
    if ((!settleOnData || hasPatterns) &&
        (slot->RingCount >= PERSISTENT_SHELL_READ_HIGH_WATER ||
         slot->DroppedBytes > initialDropped)) {
      return WaitOutcome{WaitTrigger::HighWater, {}};
    }
    u64 now = MonotonicMillis();
    if (now >= deadline) return WaitOutcome{WaitTrigger::Timeout, {}};
    u64 remain = deadline - now;
    if (settleOnData && !hasPatterns && slot->TotalBytes > initialTotal) {
      u64 settleAt = slot->LastDataMs + PERSISTENT_SHELL_SETTLE_MS;
      if (now >= settleAt) return WaitOutcome{WaitTrigger::Output, {}};
      u64 toSettle = settleAt - now;
      if (toSettle < remain) remain = toSettle;
    }
    u32 nap = remain > 50u ? 50u : (u32)remain;
    if (nap == 0) nap = 1;
    Cond_WaitTimeout(&mgr->Cond, &mgr->Lock, nap);
  }
}

struct WatchedSummary {
  StrView Id;
  bool Exited;
  bool Killed;
  i32 ExitCode;
  u32 Unread;
};

static void AppendWatchedSummaries(StrBuf* text, const char* header,
                                   const WatchedSummary* summaries, u32 count) {
  StrBuf_AppendCStr(text, header);
  for (u32 i = 0; i < count; i++) {
    StrBuf_AppendChar(text, '\n');
    StrBuf_Append(text, summaries[i].Id);
    StrBuf_AppendCStr(text, " | ");
    if (summaries[i].Killed) {
      StrBuf_AppendCStr(text, "killed");
    } else if (summaries[i].Exited) {
      StrBuf_AppendCStr(text, "exited (code ");
      StrBuf_AppendI64(text, summaries[i].ExitCode);
      StrBuf_AppendChar(text, ')');
    } else {
      StrBuf_AppendCStr(text, "running");
    }
    StrBuf_AppendCStr(text, " | unread=");
    StrBuf_AppendU64(text, summaries[i].Unread);
    StrBuf_AppendChar(text, 'B');
  }
}

static void AppendTriggerLine(StrBuf* text, const WaitOutcome* outcome) {
  if (!outcome || outcome->Trigger == WaitTrigger::None) return;
  StrBuf_AppendCStr(text, "trigger: ");
  switch (outcome->Trigger) {
    case WaitTrigger::Matched: {
      StrBuf_AppendCStr(text, "matched \"");
      u32 maxShow = 80;
      for (u32 i = 0; i < outcome->MatchedPattern.Length && i < maxShow; i++) {
        char c = outcome->MatchedPattern.Data[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        StrBuf_AppendChar(text, c);
      }
      if (outcome->MatchedPattern.Length > maxShow)
        StrBuf_AppendCStr(text, "...");
      StrBuf_AppendChar(text, '"');
      break;
    }
    case WaitTrigger::Exited:
      StrBuf_AppendCStr(text, "exited");
      break;
    case WaitTrigger::Killed:
      StrBuf_AppendCStr(text, "killed");
      break;
    case WaitTrigger::Output:
      StrBuf_AppendCStr(text, "output");
      break;
    case WaitTrigger::HighWater:
      StrBuf_AppendCStr(text, "high_water");
      break;
    case WaitTrigger::Timeout:
      StrBuf_AppendCStr(text, "timeout");
      break;
    case WaitTrigger::Aborted:
      StrBuf_AppendCStr(text, "aborted");
      break;
    case WaitTrigger::None:
      break;
  }
  StrBuf_AppendChar(text, '\n');
}

static void AppendFormattedOutput(Arena* arena, StrBuf* text, StrView id,
                                  bool exited, bool killed, i32 exitCode,
                                  const WaitOutcome* trigger, StrView raw,
                                  u64 dropped) {
  StrBuf_AppendCStr(text, "session_id: ");
  StrBuf_Append(text, id);
  StrBuf_AppendCStr(text, "\nstatus: ");
  if (killed) {
    StrBuf_AppendCStr(text, "killed");
  } else if (exited) {
    StrBuf_AppendCStr(text, "exited (code ");
    StrBuf_AppendI64(text, exitCode);
    StrBuf_AppendChar(text, ')');
  } else {
    StrBuf_AppendCStr(text, "running");
  }
  StrBuf_AppendChar(text, '\n');
  AppendTriggerLine(text, trigger);

  if (dropped > 0) {
    StrBuf_AppendCStr(text, "[dropped ");
    StrBuf_AppendU64(text, dropped);
    StrBuf_AppendCStr(text, " earlier bytes]\n");
  }
  if (!raw.Length) {
    StrBuf_AppendCStr(text, "(no output)");
    return;
  }
  TruncResult tr = Trunc_Tail(arena, raw, TRUNC_MAX_LINES, TRUNC_MAX_BYTES);
  StrBuf_Append(text, tr.Content);
  if (tr.Truncated) {
    StrBuf_AppendCStr(text, "\n\n[Showing last ");
    StrBuf_AppendU64(text, tr.OutputLines);
    StrBuf_AppendCStr(text, " of ");
    StrBuf_AppendU64(text, tr.TotalLines);
    StrBuf_AppendCStr(text, " lines (");
    Trunc_AppendKb(text, raw.Length);
    StrBuf_AppendCStr(text, " total)]");
  }
}

static bool ParseWaitMs(const ToolArgs* args, u32 defaultMs, u32* outMs,
                        StrBuf* err) {
  const JsonValue* val = ToolArgs_Get(args, "wait_ms");
  if (!val) {
    *outMs = defaultMs;
    return true;
  }
  f64 raw = Json_GetNum(args->Root, "wait_ms", (f64)defaultMs);
  if (!(raw >= 0.0) || raw > (f64)PERSISTENT_SHELL_MAX_WAIT_MS) {
    StrBuf_AppendCStr(err, "wait_ms must be between 0 and 3600000 ms");
    return false;
  }
  *outMs = (u32)raw;
  return true;
}

static void SetPreview(PersistentShellSlot* slot, StrView command) {
  StrView src = command.Length ? command : SVL("(interactive shell)");
  u32 n = 0;
  for (u32 i = 0; i < src.Length && n < PERSISTENT_SHELL_PREVIEW_BYTES; i++) {
    char c = src.Data[i];
    if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    slot->Preview[n++] = c;
  }
  slot->Preview[n] = '\0';
  slot->PreviewLen = n;
}

PersistentShellManager* PersistentShellManager_Create() {
  Arena mem = ArenaCreate((usize)16 << 10);
  PersistentShellManager* mgr = ArenaPushStruct(&mem, PersistentShellManager);
  *mgr = {};
  mgr->Mem = mem;
  Mutex_Init(&mgr->Lock);
  Cond_Init(&mgr->Cond);
  mgr->NextId = 1;
  return mgr;
}

void PersistentShellManager_KillAll(PersistentShellManager* mgr) {
  if (!mgr) return;
  Mutex_Lock(&mgr->Lock);
  for (;;) {
    PersistentShellSlot* target = nullptr;
    for (u32 i = 0; i < PERSISTENT_SHELL_MAX_SESSIONS; i++) {
      if (mgr->Slots[i].InUse && !mgr->Slots[i].Reaping) {
        target = &mgr->Slots[i];
        break;
      }
    }
    if (!target) {
      bool anyReaping = false;
      for (u32 i = 0; i < PERSISTENT_SHELL_MAX_SESSIONS; i++)
        if (mgr->Slots[i].InUse) anyReaping = true;
      if (!anyReaping) break;
      Cond_Wait(&mgr->Cond, &mgr->Lock);
      continue;
    }
    ReapSlotLocked(mgr, target, true);
  }
  Mutex_Unlock(&mgr->Lock);
}

void PersistentShellManager_Destroy(PersistentShellManager* mgr) {
  if (!mgr) return;
  Mutex_Lock(&mgr->Lock);
  mgr->ShuttingDown = true;
  Cond_Broadcast(&mgr->Cond);
  Mutex_Unlock(&mgr->Lock);
  PersistentShellManager_KillAll(mgr);
  Cond_Destroy(&mgr->Cond);
  Mutex_Destroy(&mgr->Lock);
  Arena mem = mgr->Mem;
  ArenaRelease(&mem);
}

static bool PersistentShellDescribePermission(void* ctx, Arena* arena,
                                              const ToolArgs* args,
                                              const ToolPermissionScope* scope,
                                              ToolPermissionInfo* out,
                                              StrBuf* err) {
  (void)scope;
  const PersistentShellToolContext* pctx =
      (const PersistentShellToolContext*)ctx;
  const ShellToolContext* shell = pctx ? pctx->Shell : nullptr;
  StrView action = ToolArgs_GetStr(args, "action");
  if (!action.Length) {
    StrBuf_AppendCStr(err, "missing 'action' argument");
    return false;
  }

  if (StrView_EqCStr(action, "read") || StrView_EqCStr(action, "list") ||
      StrView_EqCStr(action, "kill") || StrView_EqCStr(action, "wait_any")) {
    StrView sid = ToolArgs_GetStr(args, "session_id");
    StrBuf desc = StrBuf_Make(arena, action.Length + sid.Length + 32);
    StrBuf_AppendCStr(&desc, "Persistent shell ");
    StrBuf_Append(&desc, action);
    if (sid.Length) {
      StrBuf_AppendChar(&desc, ' ');
      StrBuf_Append(&desc, sid);
    }
    out->Action = StrBuf_View(&desc);
    out->AutoAllow = true;
    return true;
  }

  bool autoAllow = false;
#if defined(__APPLE__)
  if (shell && shell->SandboxEnabled) autoAllow = true;
#else
  (void)shell;
#endif

  if (StrView_EqCStr(action, "start")) {
    StrView command = ToolArgs_GetStr(args, "command");
    StrView label = command.Length ? command : SVL("(interactive shell)");
    StrBuf desc = StrBuf_Make(arena, label.Length + 32);
    StrBuf_AppendCStr(&desc, "Start persistent shell: ");
    StrBuf_Append(&desc, label);
    out->Action = StrBuf_View(&desc);
    out->AutoAllow = autoAllow;
    return true;
  }

  if (StrView_EqCStr(action, "write")) {
    StrView sid = ToolArgs_GetStr(args, "session_id");
    StrView input = ToolArgs_GetStr(args, "input");
    StrBuf desc = StrBuf_Make(arena, sid.Length + input.Length + 40);
    StrBuf_AppendCStr(&desc, "Write to persistent shell ");
    StrBuf_Append(&desc, sid);
    if (input.Length) {
      StrBuf_AppendCStr(&desc, ": ");
      StrBuf_Append(&desc, input);
    }
    out->Action = StrBuf_View(&desc);
    out->AutoAllow = autoAllow;
    return true;
  }

  StrBuf_AppendCStr(err, "invalid 'action' argument");
  return false;
}

static bool PersistentShellExec(void* ctx, Arena* arena, StrView id,
                                const ToolArgs* args, volatile i32* abort,
                                const ToolUpdateSink* updates, ToolResult* out,
                                StrBuf* err) {
  (void)id;
  (void)updates;
  const PersistentShellToolContext* pctx =
      (const PersistentShellToolContext*)ctx;
  PersistentShellManager* mgr = pctx ? pctx->Manager : nullptr;
  if (!mgr) {
    StrBuf_AppendCStr(err, "persistent_shell manager is not configured");
    return false;
  }

  StrView action = ToolArgs_GetStr(args, "action");
  if (!action.Length) {
    StrBuf_AppendCStr(err, "missing 'action' argument");
    return false;
  }

  if (StrView_EqCStr(action, "list")) {
    StrBuf text = StrBuf_Make(arena, 512);
    u64 now = MonotonicMillis();
    Mutex_Lock(&mgr->Lock);
    u32 count = 0;
    for (u32 i = 0; i < PERSISTENT_SHELL_MAX_SESSIONS; i++) {
      PersistentShellSlot* s = &mgr->Slots[i];
      if (!s->InUse || s->Reaping) continue;
      if (count++) StrBuf_AppendChar(&text, '\n');
      StrBuf_Append(&text, StrView{s->Id, s->IdLen});
      StrBuf_AppendCStr(&text, " | ");
      if (s->Exited) {
        StrBuf_AppendCStr(&text, "exited (code ");
        StrBuf_AppendI64(&text, s->ExitCode);
        StrBuf_AppendChar(&text, ')');
      } else {
        StrBuf_AppendCStr(&text, "running");
      }
      StrBuf_AppendCStr(&text, " | elapsed=");
      StrBuf_AppendU64(&text, now >= s->StartedAtMs ? now - s->StartedAtMs : 0);
      StrBuf_AppendCStr(&text, "ms | unread=");
      StrBuf_AppendU64(&text, s->RingCount);
      StrBuf_AppendCStr(&text, "B | ");
      StrBuf_Append(&text, StrView{s->Preview, s->PreviewLen});
    }
    Mutex_Unlock(&mgr->Lock);
    if (count == 0) StrBuf_AppendCStr(&text, "(no active sessions)");
    out->Content = Array_Make<Content>(arena, 1);
    Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
    return true;
  }

  if (StrView_EqCStr(action, "start")) {
    StrView command = ToolArgs_GetStr(args, "command");
    UntilPatterns until = {};
    if (!ParseUntilPatterns(args, &until, err)) return false;
    u32 defaultWait =
        until.Count > 0 ? PERSISTENT_SHELL_READ_DEFAULT_WAIT_MS
                        : (command.Length
                               ? PERSISTENT_SHELL_DEFAULT_WAIT_MS
                               : PERSISTENT_SHELL_INTERACTIVE_START_WAIT_MS);
    u32 waitMs = defaultWait;
    if (!ParseWaitMs(args, defaultWait, &waitMs, err)) return false;

    const ShellToolContext* shell = pctx->Shell;
    bool sandboxActive =
        shell && shell->SandboxEnabled &&
        (!shell->Permissions ||
         AgentPermissionEngine_GetMode(shell->Permissions) !=
             AgentPermissionMode::Yolo);
    Arena work = ArenaCreate((usize)8 << 10);
    ExecSandbox sandbox = {};
    if (sandboxActive) {
      sandbox.Enabled = true;
      sandbox.AllowNetwork = shell->SandboxAllowNetwork;
      u32 maxRoots =
          shell->WritableRootCount + (shell->Directory.Length ? 1u : 0u);
      StrView* roots =
          maxRoots ? ArenaPushArray(&work, StrView, maxRoots) : nullptr;
      u32 rootCount = 0;
      for (u32 i = 0; i < shell->WritableRootCount; i++)
        if (shell->WritableRoots[i].Length)
          roots[rootCount++] = shell->WritableRoots[i];
      if (shell->Directory.Length) {
        bool present = false;
        for (u32 i = 0; i < rootCount && !present; i++)
          present = StrView_Eq(roots[i], shell->Directory);
        if (!present) roots[rootCount++] = shell->Directory;
      }
      sandbox.WritableRoots = roots;
      sandbox.WritableRootCount = rootCount;
      sandbox.DeniedReadPaths = shell->DeniedReadPaths;
      sandbox.DeniedReadPathCount = shell->DeniedReadPathCount;
    }

    Mutex_Lock(&mgr->Lock);
    if (mgr->ShuttingDown) {
      Mutex_Unlock(&mgr->Lock);
      ArenaRelease(&work);
      StrBuf_AppendCStr(err, "persistent_shell is shutting down");
      return false;
    }

    PersistentShellSlot* slot = nullptr;
    for (;;) {
      for (u32 i = 0; i < PERSISTENT_SHELL_MAX_SESSIONS; i++) {
        if (!mgr->Slots[i].InUse) {
          slot = &mgr->Slots[i];
          break;
        }
      }
      if (slot) break;
      PersistentShellSlot* oldestExited = nullptr;
      for (u32 i = 0; i < PERSISTENT_SHELL_MAX_SESSIONS; i++) {
        PersistentShellSlot* s = &mgr->Slots[i];
        if (s->InUse && !s->Reaping && s->Exited && s->ActiveOps == 0) {
          if (!oldestExited || s->StartedAtMs < oldestExited->StartedAtMs)
            oldestExited = s;
        }
      }
      if (!oldestExited) {
        Mutex_Unlock(&mgr->Lock);
        ArenaRelease(&work);
        StrBuf_AppendCStr(err,
                          "maximum concurrent persistent_shell sessions (8) "
                          "reached; kill an existing session first");
        return false;
      }
      ReapSlotLocked(mgr, oldestExited, false);
    }

    *slot = {};
    slot->Manager = mgr;
    slot->InUse = true;
    slot->ActiveOps = 1;
    u32 num = mgr->NextId++;
    StrBuf idBuf = StrBuf_Make(&work, 16);
    StrBuf_AppendCStr(&idBuf, "ps-");
    StrBuf_AppendU64(&idBuf, num);
    slot->IdLen = idBuf.Length < sizeof(slot->Id) - 1 ? idBuf.Length
                                                      : (u32)sizeof(slot->Id) - 1;
    memcpy(slot->Id, idBuf.Data, slot->IdLen);
    slot->Id[slot->IdLen] = '\0';
    SetPreview(slot, command);
    slot->StartedAtMs = MonotonicMillis();
    slot->RingMem = ArenaCreate(PERSISTENT_SHELL_RING_BYTES + 4096u);
    slot->Ring = (byte*)ArenaAlloc(&slot->RingMem, PERSISTENT_SHELL_RING_BYTES, 16);
    Mutex_Unlock(&mgr->Lock);

    StrBuf spawnErr = StrBuf_Make(&work, 128);
    ExecProcess* proc = Exec_ProcessStart(shell ? shell->WorkingDirectory : StrView{},
                                          command, sandboxActive ? &sandbox : nullptr, &spawnErr);
    if (!proc) {
      Mutex_Lock(&mgr->Lock);
      Arena ringMem = slot->RingMem;
      *slot = {};
      Cond_Broadcast(&mgr->Cond);
      Mutex_Unlock(&mgr->Lock);
      ArenaRelease(&ringMem);
      StrBuf_AppendCStr(err, "failed to start persistent shell: ");
      StrBuf_Append(err, StrBuf_View(&spawnErr));
      ArenaRelease(&work);
      return false;
    }

    Mutex_Lock(&mgr->Lock);
    slot->Proc = proc;
    bool started = Thread_Start(&slot->ReaderThread, PersistentShell_ReaderMain, slot);
    if (!started) {
      slot->ActiveOps--;
      ReapSlotLocked(mgr, slot, true);
      Mutex_Unlock(&mgr->Lock);
      StrBuf_AppendCStr(err, "failed to start output reader thread");
      ArenaRelease(&work);
      return false;
    }
    slot->ReaderStarted = true;

    WaitOutcome outcome =
        WaitForOutputLocked(mgr, slot, waitMs, true, &until, abort);

    u64 dropped = 0;
    StrView raw = Ring_Drain(&work, slot, &dropped);
    bool exited = slot->Exited;
    bool killed = slot->Killed;
    i32 exitCode = slot->ExitCode;
    StrView sidCopy = StrView_Dup(&work, StrView{slot->Id, slot->IdLen});

    slot->ActiveOps--;
    if (exited && slot->RingCount == 0 && !slot->Reaping && slot->ActiveOps == 0) {
      ReapSlotLocked(mgr, slot, false);
    } else {
      Cond_Broadcast(&mgr->Cond);
    }
    Mutex_Unlock(&mgr->Lock);

    StrBuf text = StrBuf_Make(arena, raw.Length + 160);
    AppendFormattedOutput(arena, &text, sidCopy, exited, killed, exitCode,
                          until.Count > 0 ? &outcome : nullptr, raw, dropped);
    ArenaRelease(&work);
    out->Content = Array_Make<Content>(arena, 1);
    Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
    return true;
  }

  if (StrView_EqCStr(action, "wait_any")) {
    UntilPatterns until = {};
    if (!ParseUntilPatterns(args, &until, err)) return false;
    u32 waitMs = PERSISTENT_SHELL_READ_DEFAULT_WAIT_MS;
    if (!ParseWaitMs(args, PERSISTENT_SHELL_READ_DEFAULT_WAIT_MS, &waitMs, err))
      return false;
    bool onOutput =
        args ? Json_GetBool(args->Root, "on_output", false) : false;

    const JsonValue* sidsVal = ToolArgs_Get(args, "session_ids");
    StrView requestedIds[PERSISTENT_SHELL_MAX_SESSIONS] = {};
    u32 requestedCount = 0;
    bool filterIds = false;
    if (sidsVal && sidsVal->Kind != JsonKind::Null) {
      if (sidsVal->Kind != JsonKind::Array || sidsVal->Count == 0) {
        StrBuf_AppendCStr(
            err, "session_ids must be a non-empty array of session IDs");
        return false;
      }
      filterIds = true;
      for (u32 i = 0; i < sidsVal->Count; i++) {
        const JsonValue* item = sidsVal->Items[i];
        if (!item || item->Kind != JsonKind::String || !item->Str.Length) {
          StrBuf_AppendCStr(err, "each entry in session_ids must be a string");
          return false;
        }
        bool dup = false;
        for (u32 j = 0; j < requestedCount && !dup; j++)
          dup = StrView_Eq(requestedIds[j], item->Str);
        if (dup) continue;
        if (requestedCount >= PERSISTENT_SHELL_MAX_SESSIONS) {
          StrBuf_AppendCStr(err, "too many session_ids");
          return false;
        }
        requestedIds[requestedCount++] = item->Str;
      }
    }

    Arena work = ArenaCreate((usize)8 << 10);
    Mutex_Lock(&mgr->Lock);
    PersistentShellSlot* watched[PERSISTENT_SHELL_MAX_SESSIONS] = {};
    u32 watchCount = 0;
    if (filterIds) {
      for (u32 i = 0; i < requestedCount; i++) {
        PersistentShellSlot* s = FindSlotLocked(mgr, requestedIds[i]);
        if (!s) {
          Mutex_Unlock(&mgr->Lock);
          ArenaRelease(&work);
          StrBuf_AppendCStr(err, "unknown persistent_shell session '");
          StrBuf_Append(err, requestedIds[i]);
          StrBuf_AppendChar(err, '\'');
          return false;
        }
        watched[watchCount++] = s;
      }
    } else {
      for (u32 i = 0; i < PERSISTENT_SHELL_MAX_SESSIONS; i++) {
        PersistentShellSlot* s = &mgr->Slots[i];
        if (s->InUse && !s->Reaping) watched[watchCount++] = s;
      }
      if (watchCount == 0) {
        Mutex_Unlock(&mgr->Lock);
        ArenaRelease(&work);
        StrBuf_AppendCStr(err, "no active persistent_shell sessions to wait on");
        return false;
      }
    }

    u64 initialDropped[PERSISTENT_SHELL_MAX_SESSIONS] = {};
    u64 scannedTotal[PERSISTENT_SHELL_MAX_SESSIONS] = {};
    for (u32 i = 0; i < watchCount; i++) {
      watched[i]->ActiveOps++;
      initialDropped[i] = watched[i]->DroppedBytes;
    }

    u64 deadline = MonotonicMillis() + (u64)waitMs;
    i32 winnerIdx = -1;
    WaitOutcome outcome = {WaitTrigger::Timeout, {}};
    for (;;) {
      if (until.Count > 0) {
        for (u32 i = 0; i < watchCount; i++) {
          StrView matched = {};
          if (Ring_MatchPatterns(watched[i], &scannedTotal[i], &until,
                                 &matched)) {
            winnerIdx = (i32)i;
            outcome = WaitOutcome{WaitTrigger::Matched, matched};
            break;
          }
        }
        if (winnerIdx >= 0) break;
      }
      for (u32 i = 0; i < watchCount; i++) {
        if (watched[i]->Killed) {
          winnerIdx = (i32)i;
          outcome = WaitOutcome{WaitTrigger::Killed, {}};
          break;
        }
        if (watched[i]->Exited || watched[i]->Reaping) {
          winnerIdx = (i32)i;
          outcome = WaitOutcome{WaitTrigger::Exited, {}};
          break;
        }
      }
      if (winnerIdx >= 0) break;
      for (u32 i = 0; i < watchCount; i++) {
        if (watched[i]->RingCount >= PERSISTENT_SHELL_READ_HIGH_WATER ||
            watched[i]->DroppedBytes > initialDropped[i]) {
          winnerIdx = (i32)i;
          outcome = WaitOutcome{WaitTrigger::HighWater, {}};
          break;
        }
      }
      if (winnerIdx >= 0) break;
      if (onOutput) {
        for (u32 i = 0; i < watchCount; i++) {
          if (watched[i]->RingCount > 0) {
            winnerIdx = (i32)i;
            outcome = WaitOutcome{WaitTrigger::Output, {}};
            break;
          }
        }
        if (winnerIdx >= 0) break;
      }
      if (abort && Atomic_LoadI32(abort)) {
        outcome = WaitOutcome{WaitTrigger::Aborted, {}};
        break;
      }
      if (waitMs == 0) {
        outcome = WaitOutcome{WaitTrigger::Timeout, {}};
        break;
      }
      u64 now = MonotonicMillis();
      if (now >= deadline) {
        outcome = WaitOutcome{WaitTrigger::Timeout, {}};
        break;
      }
      u64 remain = deadline - now;
      u32 nap = remain > 50u ? 50u : (u32)remain;
      if (nap == 0) nap = 1;
      Cond_WaitTimeout(&mgr->Cond, &mgr->Lock, nap);
    }

    WatchedSummary summaries[PERSISTENT_SHELL_MAX_SESSIONS] = {};
    u32 summaryCount = 0;
    for (u32 i = 0; i < watchCount; i++) {
      if ((i32)i == winnerIdx) continue;
      PersistentShellSlot* s = watched[i];
      summaries[summaryCount++] = WatchedSummary{
          StrView_Dup(&work, StrView{s->Id, s->IdLen}), s->Exited, s->Killed,
          s->ExitCode, s->RingCount};
    }

    StrView winnerSid = {};
    StrView raw = {};
    u64 dropped = 0;
    bool winnerExited = false;
    bool winnerKilled = false;
    i32 winnerExitCode = 0;
    if (winnerIdx >= 0) {
      PersistentShellSlot* w = watched[winnerIdx];
      raw = Ring_Drain(&work, w, &dropped);
      winnerExited = w->Exited;
      winnerKilled = w->Killed;
      winnerExitCode = w->ExitCode;
      winnerSid = StrView_Dup(&work, StrView{w->Id, w->IdLen});
    }

    for (u32 i = 0; i < watchCount; i++) watched[i]->ActiveOps--;
    if (winnerIdx >= 0) {
      PersistentShellSlot* w = watched[winnerIdx];
      if (winnerExited && w->RingCount == 0 && !w->Reaping &&
          w->ActiveOps == 0) {
        ReapSlotLocked(mgr, w, false);
      }
    }
    Cond_Broadcast(&mgr->Cond);
    Mutex_Unlock(&mgr->Lock);

    StrBuf text = StrBuf_Make(arena, raw.Length + 256);
    if (winnerIdx >= 0) {
      AppendFormattedOutput(arena, &text, winnerSid, winnerExited, winnerKilled,
                            winnerExitCode, &outcome, raw, dropped);
      if (summaryCount > 0) {
        AppendWatchedSummaries(&text, "\nother watched sessions:", summaries,
                               summaryCount);
      }
    } else {
      StrBuf_AppendCStr(&text,
                        outcome.Trigger == WaitTrigger::Aborted
                            ? "status: aborted\n"
                            : "status: timeout\n");
      AppendTriggerLine(&text, &outcome);
      AppendWatchedSummaries(&text, "watched sessions:", summaries,
                             summaryCount);
    }
    ArenaRelease(&work);
    out->Content = Array_Make<Content>(arena, 1);
    Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
    return true;
  }

  StrView sid = ToolArgs_GetStr(args, "session_id");
  if (!sid.Length) {
    StrBuf_AppendCStr(err, "missing 'session_id' argument");
    return false;
  }

  if (StrView_EqCStr(action, "kill")) {
    Arena work = ArenaCreate((usize)8 << 10);
    Mutex_Lock(&mgr->Lock);
    PersistentShellSlot* slot = FindSlotLocked(mgr, sid);
    if (!slot) {
      Mutex_Unlock(&mgr->Lock);
      ArenaRelease(&work);
      StrBuf_AppendCStr(err, "unknown persistent_shell session '");
      StrBuf_Append(err, sid);
      StrBuf_AppendChar(err, '\'');
      return false;
    }
    bool wasExited = slot->Exited;
    i32 exitCode = slot->ExitCode;
    u64 dropped = 0;
    StrView raw = Ring_Drain(&work, slot, &dropped);
    StrView sidCopy = StrView_Dup(&work, StrView{slot->Id, slot->IdLen});
    ReapSlotLocked(mgr, slot, !wasExited);
    Mutex_Unlock(&mgr->Lock);

    StrBuf text = StrBuf_Make(arena, raw.Length + 128);
    AppendFormattedOutput(arena, &text, sidCopy, wasExited, !wasExited, exitCode,
                          nullptr, raw, dropped);
    ArenaRelease(&work);
    out->Content = Array_Make<Content>(arena, 1);
    Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
    return true;
  }

  if (StrView_EqCStr(action, "read")) {
    UntilPatterns until = {};
    if (!ParseUntilPatterns(args, &until, err)) return false;
    u32 waitMs = PERSISTENT_SHELL_READ_DEFAULT_WAIT_MS;
    if (!ParseWaitMs(args, PERSISTENT_SHELL_READ_DEFAULT_WAIT_MS, &waitMs, err))
      return false;

    Arena work = ArenaCreate((usize)8 << 10);
    Mutex_Lock(&mgr->Lock);
    PersistentShellSlot* slot = FindSlotLocked(mgr, sid);
    if (!slot) {
      Mutex_Unlock(&mgr->Lock);
      ArenaRelease(&work);
      StrBuf_AppendCStr(err, "unknown persistent_shell session '");
      StrBuf_Append(err, sid);
      StrBuf_AppendChar(err, '\'');
      return false;
    }
    slot->ActiveOps++;
    WaitOutcome outcome =
        WaitForOutputLocked(mgr, slot, waitMs, false, &until, abort);

    u64 dropped = 0;
    StrView raw = Ring_Drain(&work, slot, &dropped);
    bool exited = slot->Exited;
    bool killed = slot->Killed;
    i32 exitCode = slot->ExitCode;
    StrView sidCopy = StrView_Dup(&work, StrView{slot->Id, slot->IdLen});

    slot->ActiveOps--;
    if (exited && slot->RingCount == 0 && !slot->Reaping && slot->ActiveOps == 0) {
      ReapSlotLocked(mgr, slot, false);
    } else {
      Cond_Broadcast(&mgr->Cond);
    }
    Mutex_Unlock(&mgr->Lock);

    StrBuf text = StrBuf_Make(arena, raw.Length + 160);
    AppendFormattedOutput(arena, &text, sidCopy, exited, killed, exitCode,
                          until.Count > 0 ? &outcome : nullptr, raw, dropped);
    ArenaRelease(&work);
    out->Content = Array_Make<Content>(arena, 1);
    Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
    return true;
  }

  if (StrView_EqCStr(action, "write")) {
    StrView input = ToolArgs_GetStr(args, "input");
    bool closeStdin = args ? Json_GetBool(args->Root, "close_stdin", false) : false;
    if (!input.Length && !closeStdin) {
      StrBuf_AppendCStr(err, "write requires 'input' or 'close_stdin': true");
      return false;
    }
    UntilPatterns until = {};
    if (!ParseUntilPatterns(args, &until, err)) return false;
    u32 defaultWait = until.Count > 0 ? PERSISTENT_SHELL_READ_DEFAULT_WAIT_MS
                                      : PERSISTENT_SHELL_DEFAULT_WAIT_MS;
    u32 waitMs = defaultWait;
    if (!ParseWaitMs(args, defaultWait, &waitMs, err)) return false;

    Arena work = ArenaCreate((usize)8 << 10);
    Mutex_Lock(&mgr->Lock);
    PersistentShellSlot* slot = FindSlotLocked(mgr, sid);
    if (!slot) {
      Mutex_Unlock(&mgr->Lock);
      ArenaRelease(&work);
      StrBuf_AppendCStr(err, "unknown persistent_shell session '");
      StrBuf_Append(err, sid);
      StrBuf_AppendChar(err, '\'');
      return false;
    }
    if (slot->Exited || slot->Killed) {
      i32 code = slot->ExitCode;
      Mutex_Unlock(&mgr->Lock);
      ArenaRelease(&work);
      StrBuf_AppendCStr(err, "session '");
      StrBuf_Append(err, sid);
      StrBuf_AppendCStr(err, "' has already exited (code ");
      StrBuf_AppendI64(err, code);
      StrBuf_AppendChar(err, ')');
      return false;
    }
    if (slot->StdinClosed) {
      Mutex_Unlock(&mgr->Lock);
      ArenaRelease(&work);
      StrBuf_AppendCStr(err, "stdin is already closed for session '");
      StrBuf_Append(err, sid);
      StrBuf_AppendChar(err, '\'');
      return false;
    }
    slot->ActiveOps++;
    ExecProcess* proc = slot->Proc;
    Mutex_Unlock(&mgr->Lock);

    bool wroteOk = true;
    if (input.Length) wroteOk = Exec_ProcessWrite(proc, input, abort);
    if (wroteOk && closeStdin) Exec_ProcessCloseStdin(proc);

    Mutex_Lock(&mgr->Lock);
    if (wroteOk && closeStdin) slot->StdinClosed = true;
    if (!wroteOk) {
      slot->ActiveOps--;
      Cond_Broadcast(&mgr->Cond);
      Mutex_Unlock(&mgr->Lock);
      ArenaRelease(&work);
      StrBuf_AppendCStr(err, "failed to write to session '");
      StrBuf_Append(err, sid);
      StrBuf_AppendCStr(err, "' stdin");
      return false;
    }

    WaitOutcome outcome =
        WaitForOutputLocked(mgr, slot, waitMs, true, &until, abort);

    u64 dropped = 0;
    StrView raw = Ring_Drain(&work, slot, &dropped);
    bool exited = slot->Exited;
    bool killed = slot->Killed;
    i32 exitCode = slot->ExitCode;
    StrView sidCopy = StrView_Dup(&work, StrView{slot->Id, slot->IdLen});

    slot->ActiveOps--;
    if (exited && slot->RingCount == 0 && !slot->Reaping && slot->ActiveOps == 0) {
      ReapSlotLocked(mgr, slot, false);
    } else {
      Cond_Broadcast(&mgr->Cond);
    }
    Mutex_Unlock(&mgr->Lock);

    StrBuf text = StrBuf_Make(arena, raw.Length + 160);
    AppendFormattedOutput(arena, &text, sidCopy, exited, killed, exitCode,
                          until.Count > 0 ? &outcome : nullptr, raw, dropped);
    ArenaRelease(&work);
    out->Content = Array_Make<Content>(arena, 1);
    Array_Push(&out->Content, Content_Text(StrBuf_View(&text)));
    return true;
  }

  StrBuf_AppendCStr(
      err, "invalid 'action' (expected start, write, read, wait_any, kill, or list)");
  return false;
}

Tool PersistentShellTool(PersistentShellToolContext* context) {
  Tool t = {};
  t.Name = SVL("persistent_shell");
  t.Label = SVL("Persistent Shell");
  t.Description = SVL(
      "Manage persistent piped shell sessions across turns (start, write, read, wait_any, kill, list). "
      "Use for stateful shells, REPLs, or long-running commands overlapped with other turns; "
      "prefer shell for standalone blocking commands. Use 'until' to wake immediately on an output "
      "substring (e.g., server ready or REPL prompt) and 'wait_any' to multiplex multiple sessions "
      "without polling. Sessions are terminated when Clippi exits; for services/daemons that must "
      "outlive Clippi, launch them detached via shell with redirected stdio (e.g., nohup/setsid).");
  t.PromptSnippet = SVL("Manage persistent background or stateful shell sessions");
  t.ParamsJsonSchema = SVL(
      "{\"type\":\"object\",\"properties\":{"
      "\"action\":{\"type\":\"string\",\"enum\":[\"start\",\"write\",\"read\",\"wait_any\",\"kill\",\"list\"],"
      "\"description\":\"Operation to perform\"},"
      "\"command\":{\"type\":\"string\","
      "\"description\":\"For start: shell command to run (omit for a stateful shell reading commands from stdin)\"},"
      "\"session_id\":{\"type\":\"string\","
      "\"description\":\"Target session ID returned by start (required for write, read, kill)\"},"
      "\"session_ids\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},"
      "\"description\":\"For wait_any: optional list of session IDs to watch (defaults to all active sessions)\"},"
      "\"input\":{\"type\":\"string\","
      "\"description\":\"For write: text sent to stdin (include trailing \\n to submit a line)\"},"
      "\"close_stdin\":{\"type\":\"boolean\","
      "\"description\":\"For write: close stdin (EOF) after writing input\"},"
      "\"until\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"array\",\"items\":{\"type\":\"string\"}}],"
      "\"description\":\"For start, write, read, wait_any: literal substring (or up to 16 substrings) that wakes the wait immediately on match\"},"
      "\"on_output\":{\"type\":\"boolean\","
      "\"description\":\"For wait_any: also wake immediately when any watched session has unread output (default false, wakes on exit or until match)\"},"
      "\"wait_ms\":{\"type\":\"number\",\"minimum\":0,\"maximum\":3600000,"
      "\"description\":\"Wait window in ms (max 3600000). Defaults to 30000 on read, wait_any, or when until is set; "
      "prefer large waits with until/wait_any over tight polling loops (use 0 only for an instant peek).\"}"
      "},\"required\":[\"action\"]}");
  t.Ctx = context;
  t.PermissionEffect = ToolPermissionEffect::Sensitive;
  t.DescribePermission = PersistentShellDescribePermission;
  t.Execute = PersistentShellExec;
  return t;
}
