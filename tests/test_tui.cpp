#include "agent/harness.h"
#include <string.h>
#include "base/arena.h"
#include "base/array.h"
#include "check.h"
#include "script_provider.h"
#include "session/memory_repository.h"
#include "app/tui_bridge.h"
#include "tui/tui.h"

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#define TEST_ASAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define TEST_ASAN_ENABLED 1
#endif
#endif

namespace {

bool g_displayDrainsOk;

AgentHarnessEvent AssistantRecordEvent(SessionRecord* record, const Message* message) {
  *record = SessionRecord{};
  record->Kind = SessionRecordKind::Message;
  record->MessageEntry.Value = *message;
  AgentHarnessEvent ev = {};
  ev.Kind = AgentHarnessEventKind::DurableRecord;
  ev.Record = record;
  return ev;
}

bool AnyRow(Arena* a, Tui* t, const char* needle) {
  for (u32 i = 0; i < LineModel_Count(&t->Model); i++) {
    const SpanLine* sl = LineModel_At(&t->Model, i);
    StrBuf b = StrBuf_Make(a, 64);
    for (u32 j = 0; j < sl->Spans.Count; j++) StrBuf_Append(&b, sl->Spans.Data[j].Text);
    if (StrView_Contains(StrBuf_View(&b), needle)) return true;
  }
  return false;
}

void Feed(Tui* t, const char* s) {
  u32 n = 0;
  while (s[n]) n++;
  Tui_FeedInput(t, s, n);
}

StrView DragAndCopy(Tui* t, u32 x1, u32 y1, u32 x2, u32 y2) {
  char seq[64];
  snprintf(seq, sizeof(seq), "\x1b[<0;%u;%uM\x1b[<32;%u;%uM\x1b[<0;%u;%um\x03",
           x1, y1, x2, y2, x2, y2);
  Feed(t, seq);
  return StrBuf_View(&t->ClipboardRaw);
}

bool MemoryContains(const void* memory, usize size, StrView needle) {
  if (!needle.Length || size < needle.Length) return false;
  const byte* bytes = (const byte*)memory;
  for (usize i = 0; i <= size - needle.Length; i++) {
#if defined(TEST_ASAN_ENABLED)
    if (__asan_region_is_poisoned((void*)(bytes + i), needle.Length)) continue;
#endif
    if (memcmp(bytes + i, needle.Data, needle.Length) == 0) return true;
  }
  return false;
}

bool ArenaClearedContains(const Arena* a, StrView needle) {
  if (!a->Base || !a->Committed) return false;
#if defined(TEST_ASAN_ENABLED)
  usize tail = a->Committed > a->Used ? a->Committed - a->Used : 0;
  if (tail) ASAN_UNPOISON_MEMORY_REGION(a->Base + a->Used, tail);
#endif
  bool found = MemoryContains(a->Base, a->Committed, needle);
#if defined(TEST_ASAN_ENABLED)
  if (tail) ASAN_POISON_MEMORY_REGION(a->Base + a->Used, tail);
#endif
  return found;
}

void DrainDisplay(Tui* t, u64 startMs = 1000) {
  u32 frames = 0;
  while (Tui_HasPendingDisplay(t) && frames < 10000) {
    Tui_AdvanceStream(t, startMs);
    startMs += 16;
    frames++;
  }
  g_displayDrainsOk = !Tui_HasPendingDisplay(t) && g_displayDrainsOk;
}

u32 QueuedDisplayCount(const Tui* t) {
  u32 count = 0;
  for (const TuiDisplayBatch* batch = t->DisplayFirst; batch; batch = batch->Next)
    count += batch->Count - batch->Head;
  return count;
}

bool DisplayStorageIdle(const Tui* t) {
  return !Tui_HasPendingDisplay(t) && !t->DisplayFirst && !t->DisplayLast &&
         !t->RevealBatch && t->Reveal.Pending.Backing == &t->RevealMem &&
         t->RevealMem.Used <= (64u << 10) &&
         t->RevealMem.Committed <= (64u << 10) &&
         (!t->DisplaySpare ||
          (!t->DisplaySpare->Next && !t->DisplaySpare->Count &&
           t->DisplaySpare->Mem.Used <= (64u << 10) &&
           t->DisplaySpare->Mem.Committed <= (64u << 10)));
}

struct BlockingSelect {
  Tui* Controller;
  const StrView* Options;
  u32 OptionCount;
  u32 Selected;
  bool Confirmed;
};

void RunBlockingSelect(void* user) {
  BlockingSelect* select = (BlockingSelect*)user;
  select->Confirmed =
      Tui_Select(select->Controller, SVL("Blocking"), select->Options, select->OptionCount,
                 &select->Selected) == TuiModalResult::Confirmed;
}

void InitHeadlessTui(Tui* t, Arena* a, bool color) {
  TuiOpts opts = {};
  opts.ModelName = SVL("m");
  opts.Color = color;
  Tui_InitModel(t, a, opts);
}

void StopTuiSoon(void* user) {
  Tui* t = (Tui*)user;
  Sleep_Ms(50);
  Mutex_Lock(&t->Lock);
  t->Stop = true;
  Cond_Broadcast(&t->SubmitCv);
  Mutex_Unlock(&t->Lock);
}

void TestSubmitDeadline() {
  Arena a = ArenaCreate();
  Tui t;
  InitHeadlessTui(&t, &a, false);
  TuiSubmission submission = {};
  CHECK(Tui_WaitForSubmitUntil(&t, &submission, 1) == TuiWaitResult::Deadline);
  Feed(&t, "go\r");
  CHECK(Tui_WaitForSubmitUntil(&t, &submission, 1) == TuiWaitResult::Submitted);
  CHECK(StrView_EqCStr(submission.Text, "go"));

  Feed(&t, "draft");
  Thread stopper = {};
  CHECK(Thread_Start(&stopper, StopTuiSoon, &t));
  CHECK(Tui_WaitForSubmitUntil(&t, &submission, 1) == TuiWaitResult::Stopped);
  Thread_Join(&stopper);
  Tui_Stop(&t);
  ArenaRelease(&a);
}

const UiNode* ComposerNode(const Tui* t) {
  for (u32 i = 0; i < t->Ui.Nodes.Count; i++) {
    const UiNode* node = Ui_GetNode(&t->Ui, i);
    if (node && node->Persistent == &t->InputUi) return node;
  }
  return nullptr;
}

u16 ComposerTop(const Tui* t) {
  const UiNode* node = ComposerNode(t);
  return node ? (u16)node->Rect.Y : 0;
}

u64 FrameHash(const Tui* t) {
  u64 hash = 1469598103934665603ull;
  auto add = [&hash](u64 value) {
    for (u32 i = 0; i < 8; i++) {
      hash ^= (u8)(value >> (i * 8));
      hash *= 1099511628211ull;
    }
  };

  add(t->Scr.Cols);
  add(t->Scr.Rows);
  for (u16 y = 0; y < t->Scr.Rows; y++) {
    for (u16 x = 0; x < t->Scr.Cols; x++) {
      Cell cell = Screen_BackAt(&t->Scr, x, y);
      add(cell.Ch);
      add(cell.St.Fg.Raw);
      add(cell.St.Bg.Raw);
      add(cell.St.Attr);
    }
  }
  add(t->Scr.CursorVisible);
  add(t->Scr.CursorX);
  add(t->Scr.CursorY);
  return hash;
}

bool ScreenRowContains(const Tui* t, u16 row, const char* needle) {
  u32 length = (u32)strlen(needle);
  if (!length || row >= t->Scr.Rows || length > t->Scr.Cols) return false;
  for (u16 x = 0; x + length <= t->Scr.Cols; x++) {
    bool match = true;
    for (u32 i = 0; i < length; i++) {
      if (Screen_BackAt(&t->Scr, (u16)(x + i), row).Ch !=
          (u8)needle[i]) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}

u16 ScrollbarColumn(const Tui* t) { return (u16)(t->Scr.Cols - 1); }

constexpr u16 kBarCells = 8;

struct ContextBarCells {
  char Shape[kBarCells + 1];
  Color FillFg;
  Color TrackFg;
};

bool ReadContextBar(const Tui* t, u16 row, ContextBarCells* out) {
  *out = {};
  if (row >= t->Scr.Rows) return false;
  const char* label = "ctx ";
  for (u16 x = 0; x + 4 + kBarCells <= t->Scr.Cols; x++) {
    bool match = true;
    for (u16 i = 0; i < 4 && match; i++)
      match = Screen_BackAt(&t->Scr, (u16)(x + i), row).Ch == (u8)label[i];
    if (!match) continue;
    for (u16 i = 0; i < kBarCells; i++) {
      Cell cell = Screen_BackAt(&t->Scr, (u16)(x + 4 + i), row);
      char shape = cell.Ch == 0x2501   ? '='
                   : cell.Ch == 0x2578 ? '>'
                   : cell.Ch == 0x2500 ? '-'
                                       : '?';
      out->Shape[i] = shape;
      Color* fg = shape == '-' ? &out->TrackFg : &out->FillFg;
      if (Color_IsDefault(*fg)) *fg = cell.St.Fg;
    }
    return true;
  }
  return false;
}

bool ScreenContains(const Tui* t, const char* needle) {
  for (u16 y = 0; y < t->Scr.Rows; y++)
    if (ScreenRowContains(t, y, needle)) return true;
  return false;
}

void SeedPerf(Tui* t) {
  TuiPerf* p = &t->Perf;
  TuiPerf_FrameRendered(p, 1000000);
  TuiPerf_FrameRendered(p, 1016000);
  TuiPerf_FrameRendered(p, 1033000);
  TuiPerf_FrameRendered(p, 1051000);
  p->RssBytes = 5ull << 30;
  p->LastRssSampleMs = 1000;
  p->LastTtftUs = 612000;
  p->LastTurnUs = 8400000;
  p->LastTokens = {1500, 362, 900};
  TuiPerf_ToolStarted(p, SVL("grep"), 1000);
  TuiPerf_ToolEnded(p, 215000);
  p->DroppedEvents = 2;
}

void TestPerfSampling() {
  TuiPerf p = {};
  CHECK(p.Count == 0);

  u64 nowUs = 1000000;
  TuiPerf_FrameRendered(&p, nowUs);
  CHECK(p.Count == 0);
  nowUs += 20000;
  TuiPerf_FrameRendered(&p, nowUs);
  nowUs += 20000;
  TuiPerf_FrameRendered(&p, nowUs);
  CHECK_ALL(p.Count == 2, p.Window[0] == 20000, p.Window[1] == 20000);

  nowUs += 900000;
  TuiPerf_FrameRendered(&p, nowUs);
  CHECK(p.Window[2] == 900000);
  for (u32 i = 0; i < TUI_PERF_WINDOW; i++) {
    nowUs += 16000;
    TuiPerf_FrameRendered(&p, nowUs);
  }
  CHECK(p.Count == TUI_PERF_WINDOW);
  bool recentOnly = true;
  for (u32 i = 0; i < TUI_PERF_WINDOW; i++)
    recentOnly = recentOnly && p.Window[i] == 16000;
  CHECK(recentOnly);

  TuiPerf turn = {};
  TuiPerf_AssistantDelta(&turn, 5000);
  CHECK(turn.LastTtftUs == 0);
  TuiPerf_TurnStarted(&turn, 1000000);
  TuiPerf_AssistantDelta(&turn, 1300000);
  TuiPerf_AssistantDelta(&turn, 1900000);
  CHECK(turn.LastTtftUs == 300000);
  Usage use = {};
  use.Output = 200;
  TuiPerf_TurnMessageEnded(&turn, use, 3000000);
  CHECK_ALL(turn.LastTurnUs == 2000000, turn.LastTokens.Output == 200,
            turn.TurnStartUs == 0);
  TuiPerf_TurnStarted(&turn, 4000000);
  CHECK_ALL(turn.LastTtftUs == 0, turn.LastTurnUs == 0,
            turn.LastTokens.Output == 0);
  TuiPerf_AssistantDelta(&turn, 4000000);
  CHECK(turn.LastTtftUs == 1);

  TuiPerf tool = {};
  char longName[TUI_PERF_TOOL_CAP + 32];
  for (u32 i = 0; i < sizeof(longName); i++) longName[i] = 'x';
  TuiPerf_ToolStarted(&tool, StrView{longName, (u32)sizeof(longName)}, 100);
  CHECK_ALL(tool.LastToolLength == TUI_PERF_TOOL_CAP,
            tool.LastTool[0] == 'x',
            tool.LastTool[TUI_PERF_TOOL_CAP - 1] == 'x');
  TuiPerf_ToolEnded(&tool, 700);
  CHECK_ALL(tool.LastToolUs == 600, tool.ToolStartUs == 0);
  TuiPerf_ToolEnded(&tool, 900);
  CHECK(tool.LastToolUs == 600);

  const u64 base = 1000000;
  const u64 twoHours = base + 7200ull * 1000000ull;
  TuiPerf long_ = {};
  TuiPerf_ToolStarted(&long_, SVL("shell"), base);
  TuiPerf_ToolEnded(&long_, twoHours);
  CHECK(long_.LastToolUs == 0xffffffffu);
  TuiPerf_TurnStarted(&long_, base);
  TuiPerf_TurnMessageEnded(&long_, use, twoHours);
  CHECK(long_.LastTurnUs == 0xffffffffu);
}

u32 ScrollMaxTop(const Tui* t) {
  u32 count = LineModel_Count(&t->Model);
  return count > t->LastPaneH ? count - t->LastPaneH : 0;
}

bool ScrollbarRendered(const Tui* t, u16 x) {
  u16 trackY = t->LastScrollbarThumbTop == 0 ? t->LastScrollbarThumbH : (u16)0;
  return t->ScrollbarVisible && t->Model.Width == 19 && t->LastPaneH == 5 && x == 19 &&
         t->LastScrollbarThumbH > 0 && t->LastScrollbarThumbH < t->LastPaneH &&
         t->LastScrollbarThumbTop + t->LastScrollbarThumbH == t->LastPaneH &&
         Screen_BackAt(&t->Scr, x, t->LastScrollbarThumbTop).Ch == 0x2595 &&
         (Screen_BackAt(&t->Scr, x, t->LastScrollbarThumbTop).St.Attr & ATTR_BOLD) != 0 &&
         Screen_BackAt(&t->Scr, x, trackY).Ch == 0x2595 &&
         (Screen_BackAt(&t->Scr, x, trackY).St.Attr & ATTR_DIM) != 0;
}

bool SessionUiCleared(const Tui* t, usize usedBefore) {
  return t->SessionMem.Base != nullptr && t->SessionMem.Used > 0 &&
         t->SessionMem.Used < usedBefore && t->Model.Entries.Count == 0 &&
         LineModel_Count(&t->Model) == 0 && LineEdit_Empty(&t->Edit) &&
         t->Edit.History.Count == 0 && LineEdit_Empty(&t->ModalEdit) &&
         t->ModalEdit.History.Count == 0 && !Tui_HasPendingDisplay(t) &&
         DisplayStorageIdle(t) && t->Use.Input == 0 && t->Use.Output == 0 &&
         t->ContextTokens == 0 &&
         t->State == TuiState::Idle && t->StateTool.Text.Length == 0 &&
         t->RunStartMs == 0 && t->RunResponses == 0 && t->RunStats.Tools == 0 &&
         t->ThinkingSinceMs == 0 && !t->OperationYields && !t->Hydrated.Open &&
         t->Follow && t->Top == 0 && t->LastTop == 0 &&
         t->LastPaneH == 0 && t->HoveredEntryId == 0 && t->PressedEntryId == 0 &&
         !t->HasMouse && !t->InputUi.Dragging && t->Ui.Captured == 0 &&
         t->Ui.Active == 0 && !t->OperationActive &&
         t->ModalKind == TuiModalKind::None &&
         t->ModalResult == TuiModalResult::None;
}

bool SessionContextPreserved(const Tui* t, const AgentHarness* harness) {
  return StrView_Eq(t->ModelName, SVL("kept-model")) &&
         t->Profile.Effort == ModelEffort::Medium &&
         t->Profile.ContextWindow == 1000000 &&
         StrView_Eq(t->Cwd, SVL("kept-cwd")) &&
         StrView_Eq(t->Branch, SVL("kept-branch")) &&
         t->Agent.User == harness;
}

bool InitTestHarness(Arena* arena, MemoryRepository* memory,
                     AgentHarness* harness, ScriptProvider* script) {
  MemoryRepository_Init(memory);
  SessionRepository repository = MemoryRepository_AsRepository(memory);
  SessionCreateOptions create = {};
  create.ProjectKey = SVL("tui-test");
  create.WorkingDirectory = SVL("C:\\tui-test");
  SessionLog log = {};
  SessionInfo info = {};
  if (!SessionResult_IsOk(
          repository.Create(repository.Ctx, arena, &create, &log, &info)))
    return false;
  AgentHarnessConfig config = {};
  config.SystemPrompt = SVL("sys");
  config.ModelInfo.Provider = SVL("script");
  config.ModelInfo.Id = SVL("script-model");
  config.ProviderImpl = ScriptProvider_Make(script);
  config.ToolExec = ToolExecution::Parallel;
  return SessionResult_IsOk(AgentHarness_Init(harness, log, &config));
}

StrView RepeatText(Arena* arena, StrView part, u32 count) {
  u32 length = part.Length * count;
  char* data = ArenaPushArray(arena, char, length);
  for (u32 i = 0; i < count; i++)
    memcpy(data + i * part.Length, part.Data, part.Length);
  return StrView{data, length};
}

StrView LargeShellArgs(Arena* arena) {
  StrView padding = RepeatText(arena, SVL("x"), 320u << 10);
  StrBuf args = StrBuf_Make(arena, padding.Length + 64);
  StrBuf_AppendCStr(&args, "{\"command\":\"owned.txt\",\"padding\":\"");
  StrBuf_Append(&args, padding);
  StrBuf_AppendCStr(&args, "\"}");
  return StrBuf_View(&args);
}

void TestToolPayloadOwnership(Arena* outer) {
  Arena input = ArenaCreate();
  StrView args = LargeShellArgs(&input);
  StrView result = RepeatText(&input, SVL("line\n"), 65536);
  Tui t;
  InitHeadlessTui(&t, outer, false);
  usize baseline = t.SessionMem.Used;
  usize committed = t.SessionMem.Committed;
  for (u32 i = 0; i < 16; i++) {
    StrBuf id = StrBuf_Make(&input, 32);
    StrBuf_AppendCStr(&id, "large-shell-");
    StrBuf_AppendU64(&id, i);
    usize beforeQueue = t.SessionMem.Used;
    Tui_ToolStarted(&t, StrBuf_View(&id), SVL("shell"), args);
    Tui_ToolEnded(&t, StrBuf_View(&id), result, false);
    CHECK(t.SessionMem.Used == beforeQueue);
    CHECK_ALL(t.DisplayFirst != nullptr, t.DisplayLast != t.DisplayFirst);
    DrainDisplay(&t, 1000 + i * 1000ull);
    CHECK_ALL(t.Model.Entries.Count == i + 1, DisplayStorageIdle(&t),
              t.StateTool.Mem.Used == 0, t.StateTool.Mem.Committed == 0);
    ToolEntry& tool = t.Model.Entries.Data[i].Tool;
    CHECK_ALL(tool.Done, !tool.Error,
              StrView_Eq(StrBuf_View(&tool.View.Detail), SVL("owned.txt")),
              StrView_Eq(StrBuf_View(&tool.View.Outcome), SVL("exit 0 \xc2\xb7 65536 lines")),
              StrView_Eq(StrBuf_View(&tool.Preview), StrView{result.Data, 1500}));
  }
  CHECK_ALL(t.SessionMem.Used <= baseline + (128u << 10),
            t.SessionMem.Committed <= committed + (192u << 10));
  Tui_Stop(&t);
  ArenaRelease(&input);
}

void TestDisplayBatchOwnership(Arena* outer) {
  Arena input = ArenaCreate();
  Tui t;
  InitHeadlessTui(&t, outer, false);
  for (u32 i = 0; i < 65; i++) Tui_CommandNotice(&t, SVL("batch boundary"));
  CHECK(QueuedDisplayCount(&t) == 65);
  u32 batches = 0;
  for (const TuiDisplayBatch* batch = t.DisplayFirst; batch; batch = batch->Next) {
    CHECK(batch->Count == (batches < 2 ? 32u : 1u));
    for (u32 i = batch->Head; i < batch->Count; i++)
      CHECK(batch->Events[i].Mem == &batch->Mem);
    batches++;
  }
  CHECK(batches == 3);
  DrainDisplay(&t);
  CHECK(DisplayStorageIdle(&t));
  CHECK(Tui_ClearSession(&t));

  StrView args = LargeShellArgs(&input);
  StrView body = RepeatText(&input, SVL("stream \xc3\xa9 "), 128);
  auto enqueue = [&](u32 number) {
    StrBuf id = StrBuf_Make(&input, 32);
    StrBuf_AppendCStr(&id, "continuous-");
    StrBuf_AppendU64(&id, number);
    Tui_ToolStarted(&t, StrBuf_View(&id), SVL("shell"), args);
    Tui_ToolEnded(&t, StrBuf_View(&id), SVL("one line"), false);
    Tui_AppendAssistantText(&t, body);
    Tui_AssistantMessageEnded(&t, StopReason::Stop, Usage{}, {});
  };
  enqueue(0);
  enqueue(1);
  u64 now = 1000;
  u32 retiredWhileBusy = 0;
  for (u32 turn = 0; turn < 16; turn++) {
    u32 targetEntries = turn * 2 + 1;
    for (u32 frame = 0; t.Model.Entries.Count < targetEntries && frame < 64; frame++) {
      Tui_AdvanceStream(&t, now);
      now += 16;
      CHECK_ALL(Tui_HasPendingDisplay(&t), t.DisplayFirst != nullptr);
    }
    CHECK_ALL(t.Model.Entries.Count == targetEntries,
              t.State == TuiState::Tool,
              StrView_Eq(t.StateTool.Text, SVL("shell")));
    usize used = 0;
    usize committed = 0;
    for (const TuiDisplayBatch* batch = t.DisplayFirst; batch; batch = batch->Next) {
      CHECK(batch->Head < batch->Count);
      used += batch->Mem.Used;
      committed += batch->Mem.Committed;
    }
    CHECK_ALL(used <= (2u << 20), committed <= (2u << 20));
    if (t.DisplaySpare) {
      retiredWhileBusy++;
      Arena* spare = &t.DisplaySpare->Mem;
      CHECK_ALL(spare->Used <= (64u << 10), spare->Committed <= (64u << 10),
                !t.DisplaySpare->Next, !t.DisplaySpare->Count);
      usize tail = spare->Committed - spare->Used;
#if defined(TEST_ASAN_ENABLED)
      if (tail) ASAN_UNPOISON_MEMORY_REGION(spare->Base + spare->Used, tail);
#endif
      memset(spare->Base + spare->Used, 0xa5, tail);
#if defined(TEST_ASAN_ENABLED)
      if (tail) ASAN_POISON_MEMORY_REGION(spare->Base + spare->Used, tail);
#endif
      CHECK(StrView_Eq(t.StateTool.Text, SVL("shell")));
    }
    enqueue(turn + 2);
  }
  CHECK(retiredWhileBusy != 0);
  DrainDisplay(&t, now);
  CHECK_ALL(DisplayStorageIdle(&t), t.Model.Entries.Count == 36);
  for (u32 i = 0; i + 1 < t.Model.Entries.Count; i += 2) {
    CHECK_ALL(t.Model.Entries.Data[i].Kind == EntryKind::Tool,
              t.Model.Entries.Data[i].Tool.Done,
              t.Model.Entries.Data[i + 1].Kind == EntryKind::Assistant,
              StrView_Eq(StrBuf_View(&t.Model.Entries.Data[i + 1].Text.Content), body));
  }
  Tui_Stop(&t);
  ArenaRelease(&input);
}

void TestRevealOwnership(Arena* outer) {
  Arena input = ArenaCreate();
  for (u32 mode = 0; mode < 4; mode++) {
    Tui t;
    InitHeadlessTui(&t, outer, false);
    StrView body = RepeatText(&input, SVL("a\xc3\xa9"), mode == 0 ? 1024 : 110000);
    StrBuf supplied = StrBuf_Make(&input, body.Length + 1);
    StrBuf_Append(&supplied, body);
    bool adopted = mode != 2;
    if (adopted) Tui_CommandNotice(&t, SVL("before reveal"));
    usize baseline = t.SessionMem.Used;
    Tui_AppendAssistantText(&t, StrBuf_View(&supplied));
    if (mode != 3) {
      Tui_AssistantMessageEnded(&t, StopReason::Stop, Usage{}, {});
      Tui_CommandNotice(&t, SVL("after reveal"));
    }
    CHECK(t.SessionMem.Used == baseline);
    memset(supplied.Data, '!', supplied.Length);

    CHECK(Tui_AdvanceStream(&t, 1000));
    CHECK_ALL(StreamReveal_HasPending(&t.Reveal),
              (t.DisplayFirst == nullptr) == (mode == 3),
              t.Model.Entries.Count == (adopted ? 2u : 1u));
    if (adopted) {
      CHECK(t.RevealBatch != nullptr);
      CHECK((t.RevealBatch == t.DisplayFirst) == (mode == 0));
      if (t.RevealBatch)
        CHECK(t.Reveal.Pending.Backing == &t.RevealBatch->Mem);
      if ((mode == 1 || mode == 3) && t.RevealBatch)
        CHECK(t.RevealBatch->Head == t.RevealBatch->Count);
    } else {
      CHECK_ALL(!t.RevealBatch, t.Reveal.Pending.Backing == &t.RevealMem,
                t.RevealMem.Used >= body.Length,
                t.RevealMem.Committed >= body.Length);
    }
    u32 assistant = adopted ? 1u : 0u;
    CHECK(StrView_Eq(StrBuf_View(&t.Model.Entries.Data[assistant].Text.Content),
                     StrView{body.Data, 1}));
    if (mode == 3) {
      StrView tail = SVL(" \xf0\x9f\x98\x80");
      Tui_AppendAssistantText(&t, tail);
      StrBuf expected = StrBuf_Make(&input, body.Length + tail.Length + 1);
      StrBuf_Append(&expected, body);
      StrBuf_Append(&expected, tail);
      body = StrBuf_View(&expected);
      Tui_AssistantMessageEnded(&t, StopReason::Stop, Usage{}, {});
      Tui_CommandNotice(&t, SVL("after reveal"));
    }
    Tui_AdvanceStream(&t, 1032);
    CHECK_ALL(StreamReveal_HasPending(&t.Reveal),
              t.Model.Entries.Count == assistant + 1);
    Tui_AdvanceStream(&t, (mode == 3 ? 1032 : 1000) + kRevealDeadlineMs);
    CHECK_ALL(DisplayStorageIdle(&t), t.Model.Entries.Count == assistant + 2,
              StrView_Eq(StrBuf_View(&t.Model.Entries.Data[assistant].Text.Content), body),
              StrView_Eq(StrBuf_View(&t.Model.Entries.Data[assistant + 1].Text.Content),
                         SVL("after reveal")));
    Tui_AppendAssistantText(&t, SVL("next reply"));
    Tui_AssistantMessageEnded(&t, StopReason::Stop, Usage{}, {});
    DrainDisplay(&t, 2000);
    CHECK_ALL(DisplayStorageIdle(&t),
              StrView_Eq(StrBuf_View(&t.Model.Entries.Data[assistant + 2].Text.Content),
                         SVL("next reply")));
    Tui_Stop(&t);
  }
  ArenaRelease(&input);
}

void TestPendingStorageReset(Arena* outer) {
  Arena input = ArenaCreate();
  StrView body = RepeatText(&input, SVL("pending "), 50000);
  for (u32 action = 0; action < 3; action++) {
    for (u32 adopted = 0; adopted < 2; adopted++) {
      Tui t;
      InitHeadlessTui(&t, outer, false);
      if (adopted) Tui_CommandNotice(&t, SVL("before"));
      Tui_AppendAssistantText(&t, body);
      Tui_AssistantMessageEnded(&t, StopReason::Stop, Usage{}, {});
      Tui_ToolProgress(&t, SVL("pending-slot"), body);
      CHECK(Tui_AdvanceStream(&t, 1000));
      CHECK_ALL(Tui_HasPendingDisplay(&t), t.ToolUpdateMem.Used != 0);
      if (adopted) CHECK(t.RevealBatch != nullptr);
      else CHECK(t.RevealMem.Committed >= body.Length);
      Tui_PermissionReviewStarted(&t, body);
      if (action == 0) CHECK(Tui_ClearSession(&t));
      else if (action == 1) Tui_ReplaceTranscript(&t, nullptr, 0);
      else Tui_Stop(&t);
      CHECK_ALL(!t.DisplayFirst, !t.DisplayLast, !t.DisplaySpare, !t.RevealBatch,
                !Tui_HasPendingDisplay(&t),
                t.ToolUpdateMem.Used == 0, t.ToolUpdateMem.Committed == 0,
                t.StateTool.Mem.Used == 0, t.StateTool.Mem.Committed == 0,
                t.RevealMem.Used <= (64u << 10),
                t.RevealMem.Committed <= (64u << 10));
      if (action != 2) {
        CHECK_ALL(DisplayStorageIdle(&t), t.Model.Entries.Count == 0);
        Tui_CommandNotice(&t, SVL("fresh display"));
        DrainDisplay(&t, 2000);
        CHECK_ALL(t.Model.Entries.Count == 1,
                  StrView_Eq(StrBuf_View(&t.Model.Entries.Data[0].Text.Content),
                             SVL("fresh display")));
      } else {
        CHECK_ALL(!t.RevealMem.Base, !t.ToolUpdateMem.Base, !t.StateTool.Mem.Base);
      }
      Tui_Stop(&t);
    }
  }
  ArenaRelease(&input);
}

void TestToolUpdateOwnership(Arena* outer) {
  Arena input = ArenaCreate();
  StrView largeId = RepeatText(&input, SVL("long-id-"), 32768);
  StrView largePreview = RepeatText(&input, SVL("x"), 1500);
  Tui t;
  InitHeadlessTui(&t, outer, false);
  CHECK_ALL(t.ToolUpdateMem.Used == 0, t.ToolUpdateMem.Committed == 0);
  Tui_ToolStarted(&t, SVL("keeper"), SVL("shell"), SVL("{\"command\":\"wait\"}"));
  DrainDisplay(&t);
  Tui_ToolProgress(&t, SVL("keeper"), SVL("initial"));
  DrainDisplay(&t);
  usize baseline = t.SessionMem.Used;
  for (u32 i = 0; i < 24; i++) {
    Tui_ToolProgress(&t, largeId, largePreview);
    Tui_ToolProgress(&t, largeId, SVL("small"));
    Tui_ToolEnded(&t, largeId, SVL("done"), false);
    StrBuf latest = StrBuf_Make(&input, 32);
    StrBuf_AppendCStr(&latest, "still running ");
    StrBuf_AppendU64(&latest, i);
    Tui_ToolProgress(&t, SVL("keeper"), largePreview);
    Tui_ToolProgress(&t, SVL("keeper"), StrBuf_View(&latest));
    CHECK(QueuedDisplayCount(&t) == 3);
    CHECK(t.ToolUpdateMem.Used >= largeId.Length);
    DrainDisplay(&t, 2000 + i * 1000ull);
    CHECK_ALL(t.ToolUpdateMem.Used <= (64u << 10),
              t.ToolUpdateMem.Committed <= (64u << 10),
              !t.Model.Entries.Data[0].Tool.Done,
              StrView_Eq(StrBuf_View(&t.Model.Entries.Data[0].Tool.Preview),
                         StrBuf_View(&latest)));
    Tui_ToolProgress(&t, SVL("small-reused"), largePreview);
    Tui_ToolProgress(&t, SVL("small-reused"), SVL("small"));
    Tui_ToolEnded(&t, SVL("small-reused"), SVL("done"), false);
    Tui_ToolProgress(&t, SVL("keeper"), SVL("after small"));
    DrainDisplay(&t, 2500 + i * 1000ull);
    CHECK_ALL(t.ToolUpdateMem.Used <= (64u << 10),
              t.ToolUpdateMem.Committed <= (64u << 10),
              StrView_Eq(StrBuf_View(&t.Model.Entries.Data[0].Tool.Preview),
                         SVL("after small")));
  }
  CHECK_ALL(t.SessionMem.Used <= baseline + (128u << 10),
            t.SessionMem.Committed <= baseline + (192u << 10));
  StrBuf longOutput = StrBuf_Make(&input, 2100);
  StrBuf_Append(&longOutput, RepeatText(&input, SVL("line\n"), 400));
  StrBuf_AppendCStr(&longOutput, "tail-line");
  Tui_ToolProgress(&t, SVL("keeper"), StrBuf_View(&longOutput));
  DrainDisplay(&t, 29000);
  StrView tail = StrBuf_View(&t.Model.Entries.Data[0].Tool.Preview);
  CHECK_ALL(t.Model.Entries.Data[0].Tool.Live, t.Model.Entries.Data[0].Tool.StartMs != 0,
            tail.Length <= 1500, StrView_StartsWith(tail, SVL("line\n")),
            StrView_EndsWith(tail, SVL("tail-line")));
  Tui_ToolEnded(&t, SVL("keeper"), SVL("finished"), false);
  DrainDisplay(&t, 30000);
  CHECK_ALL(t.ToolUpdateMem.Used == 0, t.ToolUpdateMem.Committed == 0,
            t.Model.Entries.Data[0].Tool.Done,
            StrView_Eq(StrBuf_View(&t.Model.Entries.Data[0].Tool.Preview), SVL("finished")));
  for (const TuiToolUpdateSlot& slot : t.ToolUpdates)
    CHECK_ALL(!slot.Active, !slot.Queued, !slot.ToolCallId.Length, !slot.Payload.Data);
  Tui_Stop(&t);
  ArenaRelease(&input);
}

void TestTransientStatusOwnership(Arena* outer) {
  Arena input = ArenaCreate();
  StrView huge = RepeatText(&input, SVL("status-"), 50000);
  Tui t;
  InitHeadlessTui(&t, outer, false);
  usize baseline = t.SessionMem.Used;
  usize committed = t.SessionMem.Committed;
  for (u32 i = 0; i < 16; i++) {
    Tui_PermissionReviewStarted(&t, huge);
    Tui_BeginOperation(&t, huge);
    Tui_SetOperationStatus(&t, huge);
    CHECK_ALL(t.StateTool.Mem.Used >= huge.Length,
              t.OperationLabel.Mem.Used >= huge.Length,
              t.OperationStatus.Mem.Used >= huge.Length,
              t.StateTool.Mem.Committed >= huge.Length,
              t.OperationLabel.Mem.Committed >= huge.Length,
              t.OperationStatus.Mem.Committed >= huge.Length);
    Tui_PermissionReviewStarted(&t, StrView{t.StateTool.Text.Data + huge.Length - 7, 6});
    Tui_BeginOperation(&t, StrView{t.OperationLabel.Text.Data + huge.Length - 7, 6});
    Tui_SetOperationStatus(&t, huge);
    Tui_SetOperationStatus(&t, StrView{t.OperationStatus.Text.Data + huge.Length - 7, 6});
    CHECK_ALL(StrView_Eq(t.StateTool.Text, SVL("status")),
              StrView_Eq(t.OperationLabel.Text, SVL("status")),
              StrView_Eq(t.OperationStatus.Text, SVL("status")),
              t.StateTool.Mem.Used <= 64, t.StateTool.Mem.Committed <= (64u << 10),
              t.OperationLabel.Mem.Used <= 64,
              t.OperationLabel.Mem.Committed <= (64u << 10),
              t.OperationStatus.Mem.Used <= 64,
              t.OperationStatus.Mem.Committed <= (64u << 10));
    Tui_RetryStarted(&t, true, i + 1, 1, 3);
    CHECK_ALL(StrView_Contains(t.RetryStatus.Text, "provider request"),
              t.RetryStatus.Mem.Used <= 96, t.RetryStatus.Mem.Committed <= (64u << 10));
    Tui_RetryEnded(&t);
    Tui_PermissionReviewEnded(&t);
    CHECK(!Tui_EndOperation(&t));
    CHECK_ALL(t.StateTool.Mem.Used == 0, t.StateTool.Mem.Committed == 0,
              t.RetryStatus.Mem.Used == 0, t.RetryStatus.Mem.Committed == 0,
              t.OperationLabel.Mem.Used == 0, t.OperationLabel.Mem.Committed == 0,
              t.OperationStatus.Mem.Used == 0, t.OperationStatus.Mem.Committed == 0);
  }
  CHECK_ALL(t.SessionMem.Used == baseline, t.SessionMem.Committed == committed);
  Tui_Stop(&t);
  CHECK_ALL(!t.StateTool.Mem.Base, !t.RetryStatus.Mem.Base,
            !t.OperationLabel.Mem.Base, !t.OperationStatus.Mem.Base);
  ArenaRelease(&input);
}

void TestHydrationPayloadOwnership(Arena* outer) {
  Arena input = ArenaCreate();
  StrView args = LargeShellArgs(&input);
  StrView resultPart = RepeatText(&input, SVL("line\n"), 40000);
  StrView userPart = RepeatText(&input, SVL("user "), 14000);
  for (u32 multipart = 0; multipart < 2; multipart++) {
    Tui t;
    InitHeadlessTui(&t, outer, false);
    usize baseline = t.SessionMem.Used;
    usize committed = t.SessionMem.Committed;
    Array<Message> messages = Array_Make<Message>(&input, 17);
    Message user = Message_User(&input, userPart);
    StrBuf expected = StrBuf_Make(&input, userPart.Length * 2 + 2);
    StrBuf_Append(&expected, userPart);
    if (multipart) {
      Array_Push(&user.Content, Content_Image(SVL("ignored"), SVL("image/png")));
      Array_Push(&user.Content, Content_Text(userPart));
      StrBuf_AppendChar(&expected, '\n');
      StrBuf_Append(&expected, userPart);
    }
    Array_Push(&messages, user);
    for (u32 i = 0; i < 8; i++) {
      StrBuf id = StrBuf_Make(&input, 32);
      StrBuf_AppendCStr(&id, "hydrated-");
      StrBuf_AppendU64(&id, i);
      Message call = Message_AssistantEmpty(&input);
      Array_Push(&call.Content, Content_ToolCall(StrBuf_View(&id), SVL("shell"), args));
      Array_Push(&messages, call);
      Message result = Message_ToolResult(&input, StrBuf_View(&id), SVL("shell"),
                                         resultPart, false);
      Array_Push(&result.Content, Content_Text(resultPart));
      Array_Push(&messages, result);
    }
    Tui_ReplaceTranscript(&t, messages.Data, messages.Count);
    CHECK_ALL(DisplayStorageIdle(&t), t.Model.Entries.Count == 10,
              t.Model.Entries.Data[0].Kind == EntryKind::User,
              StrView_Eq(StrBuf_View(&t.Model.Entries.Data[0].Text.Content),
                         StrBuf_View(&expected)),
              t.Model.Entries.Data[9].Kind == EntryKind::Footer,
              t.Model.Entries.Data[9].Footer.Tools == 8);
    for (u32 i = 1; i < 9; i++) {
      ToolEntry& tool = t.Model.Entries.Data[i].Tool;
      CHECK_ALL(t.Model.Entries.Data[i].Kind == EntryKind::Tool, tool.Done, !tool.Error,
                StrView_Eq(StrBuf_View(&tool.View.Detail), SVL("owned.txt")),
                StrView_Eq(StrBuf_View(&tool.View.Outcome), SVL("exit 0 \xc2\xb7 80001 lines")),
                StrView_Eq(StrBuf_View(&tool.Preview), StrView{resultPart.Data, 1500}));
    }
    usize rowStorage = (usize)2 * t.Model.Lines.Capacity * sizeof(SpanLine);
    CHECK_ALL(t.SessionMem.Used <= baseline + expected.Length + rowStorage + (64u << 10),
              t.SessionMem.Committed <=
                  committed + expected.Length + rowStorage + (128u << 10));
    Tui_Stop(&t);
  }
  ArenaRelease(&input);
}

void TestTranscriptAppend(Arena* outer) {
  Arena input = ArenaCreate();
  Array<Message> messages = Array_Make<Message>(&input, 6);
  Array_Push(&messages, Message_User(&input, SVL("look at the wiki")));
  Message call = Message_AssistantEmpty(&input);
  Array_Push(&call.Content, Content_Text(SVL("Reading it.")));
  Array_Push(&call.Content,
             Content_ToolCall(SVL("call-1"), SVL("read"), SVL("{\"path\":\"a.md\"}")));
  Array_Push(&messages, call);
  Array_Push(&messages, Message_ToolResult(&input, SVL("call-1"), SVL("read"),
                                           SVL("page body"), false));
  Message done = Message_AssistantEmpty(&input);
  Array_Push(&done.Content, Content_Text(SVL("Done.")));
  Array_Push(&messages, done);
  Array_Push(&messages, Message_User(&input, SVL("thanks")));
  Message reply = Message_AssistantEmpty(&input);
  Array_Push(&reply.Content, Content_Text(SVL("Sure.")));
  Array_Push(&messages, reply);
  for (u32 i = 0; i < messages.Count; i++) messages.Data[i].Timestamp = 1000 * (i + 1);

  u64 hashes[2] = {};
  for (u32 split = 0; split < 2; split++) {
    Tui t;
    InitHeadlessTui(&t, outer, true);
    Tui_ReplaceTranscript(&t, nullptr, 0);
    if (split) {
      Tui_AppendTranscript(&t, messages.Data, 2);
      Tui_AppendTranscript(&t, messages.Data + 2, 2);
      Tui_AppendTranscript(&t, messages.Data + 4, messages.Count - 4);
    } else {
      Tui_AppendTranscript(&t, messages.Data, messages.Count);
    }
    CHECK_ALL(t.Model.Entries.Count == 7, t.Model.Entries.Data[2].Kind == EntryKind::Tool,
              t.Model.Entries.Data[2].Tool.Done,
              t.Model.Entries.Data[4].Kind == EntryKind::Footer,
              t.Model.Entries.Data[4].Footer.DurationMs == 3000,
              t.Model.Entries.Data[4].Footer.Tools == 1,
              t.Model.Entries.Data[6].Kind == EntryKind::Assistant);
    Tui_ComposeFrame(&t, 40, 20);
    hashes[split] = FrameHash(&t);
    Tui_Stop(&t);
  }
  CHECK(hashes[0] == hashes[1]);

  Tui* whole = ArenaPushStruct(&input, Tui);
  InitHeadlessTui(whole, outer, true);
  Tui_ReplaceTranscript(whole, messages.Data, messages.Count);
  CHECK_ALL(whole->Model.Entries.Count == 8,
            whole->Model.Entries.Data[7].Kind == EntryKind::Footer,
            whole->Model.Entries.Data[7].Footer.DurationMs == 1000);
  Tui_Stop(whole);
  ArenaRelease(&input);
}

void TestHydratedRuns(Arena* outer) {
  Arena input = ArenaCreate();
  Array<Message> messages = Array_Make<Message>(&input, 5);
  Message prompt = Message_User(&input, SVL("fix it"));
  prompt.Timestamp = 10000;
  Array_Push(&messages, prompt);
  Message call = Message_AssistantEmpty(&input);
  Array_Push(&call.Content,
             Content_ToolCall(SVL("call-1"), SVL("read"), SVL("{\"path\":\"a.md\"}")));
  call.Timestamp = 12000;
  call.Use.Input = 1200;
  call.Use.Output = 40;
  Array_Push(&messages, call);
  Message result =
      Message_ToolResult(&input, SVL("call-1"), SVL("read"), SVL("body"), false);
  result.Timestamp = 14000;
  Array_Push(&messages, result);
  Message steer = Message_User(&input, SVL("use b.md instead"));
  steer.Timestamp = 13000;
  Array_Push(&messages, steer);
  Message done = Message_AssistantEmpty(&input);
  Array_Push(&done.Content, Content_Text(SVL("Done.")));
  done.Timestamp = 15500;
  done.Use.Input = 300;
  done.Use.Output = 802;
  Array_Push(&messages, done);

  Tui* t = ArenaPushStruct(&input, Tui);
  InitHeadlessTui(t, outer, true);
  Tui_ReplaceTranscript(t, messages.Data, messages.Count);
  const Entry* entries = t->Model.Entries.Data;
  StrView steerLabel = entries[2].Text.Timestamp;
  CHECK_ALL(t->Model.Entries.Count == 5, entries[2].Kind == EntryKind::User,
            StrView_StartsWith(steerLabel, SVL("\xe2\x86\xb3 steer \xc2\xb7 ")),
            !StrView_StartsWith(entries[0].Text.Timestamp, SVL("\xe2\x86\xb3")),
            entries[4].Kind == EntryKind::Footer, entries[4].Footer.DurationMs == 5500,
            entries[4].Footer.Tools == 1, entries[4].Footer.InputTokens == 1500,
            entries[4].Footer.OutputTokens == 842);
  CHECK(AnyRow(&input, t, "5.5s \xc2\xb7 1 tool \xc2\xb7 \xe2\x86\x91" "1.5k \xe2\x86\x93" "842"));

  t->AgentRunning = true;
  Tui_ReplaceTranscript(t, messages.Data, messages.Count);
  CHECK_ALL(t->Model.Entries.Count == 4, t->RunStartMs == 10000, t->RunResponses == 2,
            t->RunStats.Tools == 1, t->RunStats.OutputTokens == 842);
  t->AgentRunning = false;
  Tui_Stop(t);
  ArenaRelease(&input);
}

}

void TestSessionMemoryCompaction(Arena* outer) {
  TuiOpts opts;
  opts.ModelName = SVL("mem");
  opts.Color = false;
  Tui t;
  Tui_InitModel(&t, outer, opts);

  static char body[2048];
  for (u32 i = 0; i < sizeof(body); i++) body[i] = 'a' + (char)(i % 26);
  StrView text = StrView{body, (u32)sizeof(body)};

  Message assistant = {};
  assistant.Kind = Role::Assistant;
  SessionRecord record = {};

  auto runTurn = [&](u32 turn) {
    Tui_AcceptPrompt(&t, SVL("prompt"));
    AgentHarnessEvent delta = {};
    delta.Kind = AgentHarnessEventKind::TransientStream;
    delta.Stream.Kind = StreamEventKind::TextDelta;
    delta.Stream.Delta = text;
    TuiBridge_HarnessEvent(&t, &delta);
    AgentHarnessEvent done = AssistantRecordEvent(&record, &assistant);
    TuiBridge_HarnessEvent(&t, &done);
    AgentHarnessEvent end = {};
    end.Kind = AgentHarnessEventKind::TransientAgentEnd;
    TuiBridge_HarnessEvent(&t, &end);
    DrainDisplay(&t, 1000 + turn * 32ull);
  };

  for (u32 turn = 0; turn < 200; turn++) runTurn(turn);
  u32 settledEntries = t.Model.Entries.Count;
  usize before = t.SessionMem.Used;

  Tui_FeedInput(&t, "draft prompt", 12);
  StrView typed = LineEdit_Text(&t.Edit);
  CHECK(StrView_EqCStr(typed, "draft prompt"));

  for (u32 turn = 200; turn < 320; turn++) runTurn(turn);

  CHECK(t.Model.Entries.Count == settledEntries);
  usize after = t.SessionMem.Used;
  CHECK(after > before);

  Arena scratch = ArenaCreate();
  Array<Message> transcript = Array_Make<Message>(&scratch, 8);
  for (u32 i = 0; i < 40; i++) {
    Message user = Message_User(&scratch, SVL("prompt"));
    Array_Push(&transcript, user);
    Message reply = Message_AssistantEmpty(&scratch);
    Array_Push(&reply.Content, Content_Text(text));
    Array_Push(&transcript, reply);
  }
  CHECK(Tui_CompactSessionMemory(&t, transcript.Data, transcript.Count));

  u32 rebuiltEntries = transcript.Count + transcript.Count / 2;
  CHECK(t.SessionMem.Used < after / 2);
  CHECK(t.Model.Entries.Count == rebuiltEntries);
  CHECK(StrView_EqCStr(LineEdit_Text(&t.Edit), "draft prompt"));

  const TuiSessionStrings zero = {};
  CHECK(memcmp(&t.Sess, &zero, sizeof(zero)) == 0);

  runTurn(320);
  CHECK(t.Model.Entries.Count > rebuiltEntries);

  StrView options[2] = {SVL("one"), SVL("two")};
  CHECK(Tui_BeginSelection(&t, SVL("pick"), options, 2));
  CHECK(!Tui_SessionMemoryWantsCompaction(&t));
  CHECK(!Tui_CompactSessionMemory(&t, transcript.Data, transcript.Count));

  Feed(&t, "\r");
  u32 picked = 0;
  CHECK(Tui_GetModalResult(&t, &picked, nullptr) == TuiModalResult::Confirmed);
  CHECK(t.ModalKind == TuiModalKind::None);
  for (u32 turn = 321; turn < 400; turn++) runTurn(turn);
  CHECK(Tui_CompactSessionMemory(&t, transcript.Data, transcript.Count));

  for (u32 turn = 400; turn < 480; turn++) runTurn(turn);
  usize beforeReplace = t.SessionMem.Used;
  Tui_ReplaceTranscript(&t, transcript.Data, transcript.Count);
  CHECK(t.SessionMem.Used >= beforeReplace);
  CHECK(t.Model.Entries.Count == rebuiltEntries);

  ArenaRelease(&scratch);
  Tui_Stop(&t);
}

static void TestEditorAndQueueMigration(Arena* outer) {
  for (u32 clear = 0; clear < 2; clear++) {
    Tui t;
    InitHeadlessTui(&t, outer, false);
    LineEdit_InsertText(&t.Edit, SVL("first history"));
    LineEdit_Submit(&t.Edit);
    LineEdit_InsertText(&t.Edit, SVL("second history"));
    LineEdit_Submit(&t.Edit);
    LineEdit_InsertText(&t.Edit, SVL("saved draft"));
    LineEdit_HistoryPrev(&t.Edit);
    LineEdit_HistoryPrev(&t.Edit);
    LineEdit_SetCursor(&t.Edit, 2);
    LineEdit_SetCursor(&t.Edit, 7, true);
    t.Edit.DesiredCol = 19;
    t.InputUi.FirstRow = 3;
    t.InputUi.Dragging = true;
    const char* oldText = t.Edit.Text.Data;
    const char* oldStash = t.Edit.Stash.Data;
    const StrView* oldHistory = t.Edit.History.Data;

    const TuiSubmission expected[] = {
        {TuiSubmissionKind::CyclePermission, StrView{}},
        {TuiSubmissionKind::Prompt, SVL("hello")},
        {TuiSubmissionKind::PermissionAcknowledged, StrView{}},
        {TuiSubmissionKind::Command, SVL("/status")}};
    t.QHead = 62;
    t.QTail = 2;
    t.QCount = 4;
    for (u32 i = 0; i < 4; i++) {
      TuiSubmission queued = expected[i];
      queued.Text = StrView_Dup(&t.SessionMem, queued.Text);
      t.Queue[(62 + i) % 64] = queued;
    }
    if (clear) {
      CHECK(Tui_ClearSession(&t));
      CHECK_ALL(LineEdit_Empty(&t.Edit), t.Edit.History.Count == 0,
                t.Edit.Stash.Length == 0, t.Edit.HistPos == -1,
                !LineEdit_HasSelection(&t.Edit), t.InputUi.FirstRow == 0,
                !t.InputUi.Dragging);
    } else {
      CHECK(Tui_CompactSessionMemory(&t, nullptr, 0));
      CHECK_ALL(t.Edit.Text.Data != oldText, t.Edit.Stash.Data != oldStash,
                t.Edit.History.Data != oldHistory, t.Edit.HistPos == 0,
                t.Edit.Cursor == 7, t.Edit.Anchor == 2, t.Edit.DesiredCol == 19,
                StrView_Eq(LineEdit_SelectedText(&t.Edit), SVL("rst h")),
                t.InputUi.FirstRow == 3, t.InputUi.Dragging);
      LineEdit_HistoryNext(&t.Edit);
      CHECK(StrView_Eq(LineEdit_Text(&t.Edit), SVL("second history")));
      LineEdit_HistoryNext(&t.Edit);
      CHECK_ALL(t.Edit.HistPos == -1,
                StrView_Eq(LineEdit_Text(&t.Edit), SVL("saved draft")));
      for (u32 i = 0; i < 256; i++) LineEdit_InsertChar(&t.Edit, 'x');
      CHECK(t.Edit.Text.Length == 267);
      for (u32 i = 0; i < 32; i++) {
        LineEdit_Submit(&t.Edit);
        LineEdit_InsertText(&t.Edit, SVL("new history"));
      }
      CHECK(t.Edit.History.Count == 34);
    }
    CHECK_ALL(t.InputUi.Edit == &t.Edit, t.Edit.Mem == &t.SessionMem,
              t.Edit.Text.Backing == &t.SessionMem, t.Edit.Stash.Backing == &t.SessionMem,
              t.Edit.History.Backing == &t.SessionMem, t.QCount == 4);
    for (u32 i = 0; i < 4 && t.QCount; i++) {
      TuiSubmission actual = {};
      CHECK(Tui_WaitForSubmit(&t, &actual));
      CHECK_ALL(actual.Kind == expected[i].Kind,
                StrView_Eq(actual.Text, expected[i].Text));
    }
    CHECK(t.QCount == 0);
    Tui_Stop(&t);
  }
}

static void TestSecretText() {
  Arena arena = ArenaCreate();
  Arena resultArena = ArenaCreate();
  Tui t;
  InitHeadlessTui(&t, &arena, false);
  const StrView secret = SVL("SYNTHETIC_SECRET_ONLY");
  Feed(&t, "draft");
  CHECK(Tui_BeginTextEntry(&t, SVL("API key"), SVL("Paste API key"), {},
                           SVL("Permissions"), TextInputMode::Secret));
  Feed(&t, "\x1b[200~SYNTHETIC_SECRET_ONLY\x1b[201~");
  const u16 widths[] = {80, 20};
  for (u16 width : widths) {
    Tui_ComposeFrame(&t, width, 24);
    CHECK_ALL(ScreenContains(&t, "****"),
              !ScreenContains(&t, secret.Data), t.Scr.CursorVisible);
  }
  CHECK_ALL(t.QCount == 0, t.Edit.History.Count == 0,
            t.ModalEdit.History.Count == 0,
            StrView_Eq(LineEdit_Text(&t.Edit), SVL("draft")),
            !MemoryContains(t.SessionMem.Base, t.SessionMem.Used, secret),
            !MemoryContains(t.Dec.Buf, sizeof(t.Dec.Buf), secret),
            !MemoryContains(t.ClipboardRaw.Data, t.ClipboardRaw.Length, secret));
  Feed(&t, "\rTRAILING_INPUT_MUST_NOT_SUBMIT\r");
  StrView entered = {};
  CHECK(Tui_GetModalResult(&t, nullptr, &entered, &resultArena) ==
        TuiModalResult::Confirmed);
  CHECK_ALL(StrView_Eq(entered, secret), t.QCount == 0,
            t.ModalResult == TuiModalResult::None,
            LineEdit_Empty(&t.ModalEdit),
            !ArenaClearedContains(&t.ModalMem, secret),
            !MemoryContains(t.SessionMem.Base, t.SessionMem.Used, secret),
            StrView_Eq(LineEdit_Text(&t.Edit), SVL("draft")));
  ArenaResetSecure(&resultArena);

  const char* cancellations[] = {"\x1b", "\x03"};
  for (const char* key : cancellations) {
    CHECK(Tui_BeginTextEntry(&t, SVL("Key"), SVL("Paste"), {},
                             SVL("Commands"), TextInputMode::Secret));
    Feed(&t, secret.Data);
    Feed(&t, key);
    CHECK_ALL(t.ModalResult == TuiModalResult::Cancelled,
              LineEdit_Empty(&t.ModalEdit),
              !ArenaClearedContains(&t.ModalMem, secret),
              t.QCount == 0, t.ClipboardRaw.Length == 0);
  }

  CHECK(Tui_BeginTextEntry(&t, SVL("Key"), SVL("Paste"), {},
                           SVL("Commands"), TextInputMode::Secret));
  char chunk[1024];
  memset(chunk, 'x', sizeof(chunk));
  for (u32 i = 0; i < 8; i++) Tui_FeedInput(&t, chunk, sizeof(chunk));
  CHECK(LineEdit_Text(&t.ModalEdit).Length == 8192);
  Feed(&t, "x\r");
  CHECK_ALL(t.ModalInputTooLong, t.ModalResult == TuiModalResult::Pending,
            LineEdit_Empty(&t.ModalEdit), t.QCount == 0);
  Tui_ComposeFrame(&t, 80, 24);
  CHECK(ScreenContains(&t, "Input too long"));
  Feed(&t, "\x15");
  Feed(&t, secret.Data);
  Feed(&t, "\r");
  CHECK(Tui_GetModalResult(&t, nullptr, &entered, &resultArena) ==
        TuiModalResult::Confirmed);
  CHECK(StrView_Eq(entered, secret));
  ArenaResetSecure(&resultArena);

  CHECK(Tui_BeginTextEntry(&t, SVL("Key"), SVL("Paste"), {},
                           SVL("Commands"), TextInputMode::Secret));
  Feed(&t, secret.Data);
  CHECK(Tui_ClearSession(&t));
  CHECK_ALL(LineEdit_Empty(&t.ModalEdit),
            !ArenaClearedContains(&t.ModalMem, secret));
  CHECK(Tui_BeginTextEntry(&t, SVL("Key"), SVL("Paste"), {},
                           SVL("Commands"), TextInputMode::Secret));
  Feed(&t, secret.Data);
  Feed(&t, "\x04");
  CHECK_ALL(t.Quit, t.ModalResult == TuiModalResult::Cancelled,
            !ArenaClearedContains(&t.ModalMem, secret));
  Tui_Stop(&t);
  ArenaReleaseSecure(&resultArena);
  ArenaRelease(&arena);
}

static void TestPrivateCommandArguments() {
  Arena arena = ArenaCreate();
  TuiCommandSpec commands[] = {
      {SVL("auth"), {}, SVL("Authentication"), TuiCommandConcurrency::IdleOnly, true},
      {SVL("permissions"), {}, SVL("Permissions"), TuiCommandConcurrency::IdleOnly, true}};
  TuiOpts opts = {};
  opts.Commands = commands;
  opts.CommandCount = 2;
  Tui t;
  Tui_InitModel(&t, &arena, opts);
  t.AgentRunning = true;
  Feed(&t, "/auth SYNTHETIC_INLINE_SECRET\r");
  DrainDisplay(&t);
  CHECK_ALL(t.QCount == 0, t.Edit.History.Count == 0,
            StrView_Eq(LineEdit_Text(&t.Edit), SVL("/auth SYNTHETIC_INLINE_SECRET")),
            !AnyRow(&arena, &t, "SYNTHETIC_INLINE_SECRET"),
            AnyRow(&arena, &t, "/auth can't run during a turn."));
  t.AgentRunning = false;
  Feed(&t, "\r");
  Feed(&t, "/permissions key SYNTHETIC_INLINE_SECRET\r");
  DrainDisplay(&t);
  CHECK_ALL(t.QCount == 1, t.Edit.History.Count == 1,
            StrView_Eq(t.Edit.History.Data[0], SVL("/auth")),
            StrView_Eq(LineEdit_Text(&t.Edit),
                       SVL("/permissions key SYNTHETIC_INLINE_SECRET")),
            !AnyRow(&arena, &t, "SYNTHETIC_INLINE_SECRET"),
            AnyRow(&arena, &t, "Clippi is busy; send it again when it finishes."));
  TuiSubmission submission = {};
  CHECK(Tui_WaitForSubmit(&t, &submission));
  CHECK(StrView_Eq(submission.Text, SVL("/auth SYNTHETIC_INLINE_SECRET")));
  Feed(&t, "\r");
  CHECK_ALL(t.Edit.History.Count == 2,
            StrView_Eq(t.Edit.History.Data[1], SVL("/permissions")));
  CHECK(Tui_WaitForSubmit(&t, &submission));
  CHECK(StrView_Eq(submission.Text, SVL("/permissions key SYNTHETIC_INLINE_SECRET")));
  Tui_Stop(&t);
  ArenaRelease(&arena);
}

static void TestCommandPaletteUpgrades() {
  Arena ap2 = ArenaCreate();
  static const TuiSubcommandSpec kThemeSubs[] = {
      {SVL("auto"), TuiCommandConcurrency::Immediate},
      {SVL("dark"), TuiCommandConcurrency::Immediate},
      {SVL("light"), TuiCommandConcurrency::Immediate},
  };
  static const TuiSubcommandSpec kPermSubs[] = {
      {SVL("ask"), TuiCommandConcurrency::Immediate},
      {SVL("auto"), TuiCommandConcurrency::Immediate},
      {SVL("yolo"), TuiCommandConcurrency::Immediate},
      {SVL("reset"), TuiCommandConcurrency::Immediate},
      {SVL("model"), TuiCommandConcurrency::IdleOnly},
  };
  static const TuiSubcommandSpec kNameSubs[] = {
      {SVL("clear"), TuiCommandConcurrency::QueueAfterTurn},
  };
  TuiCommandSpec rich[] = {
      {SVL("clear"), {}, SVL("Start a new session"), TuiCommandConcurrency::CancelThenRun},
      {SVL("session"), {}, SVL("Show current session")},
      {SVL("resume"), {}, SVL("Choose a session to resume")},
      {SVL("checkout"), {}, SVL("Move to a tree entry"), TuiCommandConcurrency::IdleOnly,
       false, true, TuiCommandSource::Builtin, SVL("<entry-id>")},
      {SVL("theme"), {}, SVL("Switch TUI color theme"), TuiCommandConcurrency::Immediate,
       false, false, TuiCommandSource::Builtin, SVL("[auto|dark|light]"),
       kThemeSubs, 3},
      {SVL("debug"), {}, SVL("Toggle overlay"), TuiCommandConcurrency::Immediate},
      {SVL("exit"), SVL("quit"), SVL("Exit Clippi"), TuiCommandConcurrency::Stop},
      {SVL("skill:pdf"), {}, SVL("Extract PDF text"), TuiCommandConcurrency::QueueAfterTurn,
       false, false, TuiCommandSource::Skill, SVL("[instructions]")},
      {SVL("review"), {}, SVL("Code review prompt"), TuiCommandConcurrency::QueueAfterTurn,
       false, false, TuiCommandSource::Template, SVL("<path>")},
      {SVL("memory"), {}, SVL("Memory wiki"), TuiCommandConcurrency::Immediate},
      {SVL("permissions"), {}, SVL("Configure permissions"),
       TuiCommandConcurrency::Immediate, true, false, TuiCommandSource::Builtin,
       SVL("[ask|auto|yolo|reset|model]"), kPermSubs, 5, true},
      {SVL("name"), {}, SVL("Name the session"), TuiCommandConcurrency::QueueAfterTurn,
       false, false, TuiCommandSource::Builtin, SVL("[<title>|clear]"),
       kNameSubs, 1, true, true},
  };
  TuiOpts op2;
  op2.ModelName = SVL("m");
  op2.Color = true;
  op2.Commands = rich;
  op2.CommandCount = 12;
  Tui tp2;
  Tui_InitModel(&tp2, &ap2, op2);

  TuiSubmission sub = {};
  Feed(&tp2, "/e\r");
  CHECK_ALL(tp2.Quit, tp2.Stop);
  tp2.Quit = false;
  tp2.Stop = false;

  Feed(&tp2, "/rsm\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/resume")));

  Feed(&tp2, "/pdf\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/skill:pdf")));

  Feed(&tp2, "/check\r");
  CHECK_ALL(StrView_Eq(LineEdit_Text(&tp2.Edit), SVL("/checkout ")),
            tp2.QCount == 0);
  Feed(&tp2, "abc\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/checkout abc")));

  Feed(&tp2, "/theme ");
  Tui_ComposeFrame(&tp2, 80, 24);
  CHECK_ALL(ScreenContains(&tp2, "/theme"), ScreenContains(&tp2, "dark"),
            ScreenContains(&tp2, "1/3"));
  Feed(&tp2, "\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/theme ")));

  Feed(&tp2, "/theme \x1b[B\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/theme dark")));

  Feed(&tp2, "/theme l\t");
  CHECK(StrView_Eq(LineEdit_Text(&tp2.Edit), SVL("/theme light")));
  Feed(&tp2, "\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/theme light")));

  Feed(&tp2, "/");
  CHECK(tp2.CommandPaletteSelected == 0);
  Feed(&tp2, "\x1b[A");
  CHECK(tp2.CommandPaletteSelected == 11);
  Feed(&tp2, "\x1b[B");
  CHECK(tp2.CommandPaletteSelected == 0);
  Feed(&tp2, "\x0e");
  CHECK(tp2.CommandPaletteSelected == 1);
  Feed(&tp2, "\x10");
  CHECK(tp2.CommandPaletteSelected == 0);
  Feed(&tp2, "\x1b[6~");
  CHECK(tp2.CommandPaletteSelected == 8);
  Feed(&tp2, "\x1b[5~");
  CHECK(tp2.CommandPaletteSelected == 0);

  Tui_ComposeFrame(&tp2, 80, 24);
  CHECK_ALL(ScreenContains(&tp2, "1/12"), ScreenContains(&tp2, "<entry-id>"),
            ScreenContains(&tp2, "skill"));

  tp2.AgentRunning = true;
  Tui_ComposeFrame(&tp2, 80, 24);
  CHECK_ALL(ScreenContains(&tp2, "cancels"), ScreenContains(&tp2, "queued"));
  Feed(&tp2, "\x1b[B\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK_ALL(sub.Kind == TuiSubmissionKind::Command,
            StrView_Eq(sub.Text, SVL("/theme")));

  Feed(&tp2, "/sess");
  Tui_ComposeFrame(&tp2, 80, 24);
  CHECK(ScreenContains(&tp2, "busy"));
  Feed(&tp2, "\x15");

  Feed(&tp2, "/perm");
  Tui_ComposeFrame(&tp2, 80, 24);
  CHECK(ScreenContains(&tp2, "complete"));
  Feed(&tp2, "\r");
  CHECK_ALL(StrView_Eq(LineEdit_Text(&tp2.Edit), SVL("/permissions ")),
            tp2.QCount == 0);
  Tui_ComposeFrame(&tp2, 80, 24);
  CHECK_ALL(ScreenContains(&tp2, "/permissions"), ScreenContains(&tp2, "auto"),
            ScreenContains(&tp2, "model"), ScreenContains(&tp2, "busy"));
  Feed(&tp2, "mod\r");
  CHECK(tp2.QCount == 0);
  DrainDisplay(&tp2);
  CHECK(AnyRow(&ap2, &tp2, "/permissions can't run during a turn."));
  Feed(&tp2, "\x15/perm\r\x1b[B\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK_ALL(sub.Kind == TuiSubmissionKind::Command,
            StrView_Eq(sub.Text, SVL("/permissions auto")));
  tp2.AgentRunning = false;

  Feed(&tp2, "/perm\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/permissions")));

  Feed(&tp2, "/name clean up\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/name clean up")));
  Feed(&tp2, "/name cl\t");
  CHECK(StrView_Eq(LineEdit_Text(&tp2.Edit), SVL("/name clear")));
  Feed(&tp2, "\r");
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/name clear")));

  Tui_ComposeFrame(&tp2, 12, 24);

  {
    Tui interleaved;
    InitHeadlessTui(&interleaved, &ap2, false);
    Tui_ComposeFrame(&interleaved, 80, 30);
    CHECK_ALL(ScreenContains(&interleaved, "/theme"),
              !ScreenContains(&interleaved, "/effort"));
    Tui_AcceptPrompt(&interleaved, SVL("check"));
    AgentHarnessEvent e = {};
    e.Kind = AgentHarnessEventKind::TransientStream;
    e.Stream.Kind = StreamEventKind::ThinkingDelta;
    e.Stream.Delta = SVL("plan one");
    TuiBridge_HarnessEvent(&interleaved, &e);
    e.Stream.Kind = StreamEventKind::TextDelta;
    e.Stream.Delta = SVL("middle text");
    TuiBridge_HarnessEvent(&interleaved, &e);
    e.Stream.Kind = StreamEventKind::ThinkingDelta;
    e.Stream.Delta = SVL("plan two");
    TuiBridge_HarnessEvent(&interleaved, &e);
    e.Stream.Kind = StreamEventKind::TextDelta;
    e.Stream.Delta = SVL("final text");
    TuiBridge_HarnessEvent(&interleaved, &e);
    AgentHarnessEvent end = {};
    end.Kind = AgentHarnessEventKind::TransientAgentEnd;
    TuiBridge_HarnessEvent(&interleaved, &end);
    DrainDisplay(&interleaved, 1000);
    CHECK_ALL(interleaved.Model.Entries.Count >= 5,
              interleaved.Model.Entries.Data[1].Kind == EntryKind::Thinking,
              interleaved.Model.Entries.Data[2].Kind == EntryKind::Assistant,
              interleaved.Model.Entries.Data[3].Kind == EntryKind::Thinking,
              interleaved.Model.Entries.Data[4].Kind == EntryKind::Assistant);

    Message msgs[2];
    msgs[0] = Message_User(&ap2, SVL("check"));
    msgs[1] = Message_AssistantEmpty(&ap2);
    Array_Push(&msgs[1].Content, Content_Thinking(SVL("first thought")));
    Array_Push(&msgs[1].Content, Content_Text(SVL("between text")));
    Array_Push(&msgs[1].Content, Content_Thinking(SVL("second thought")));
    Array_Push(&msgs[1].Content, Content_ToolCall(SVL("c1"), SVL("shell"), SVL("{\"command\":\"pwd\"}")));
    Tui_ReplaceTranscript(&interleaved, msgs, 2);
    CHECK_ALL(interleaved.Model.Entries.Count >= 5,
              interleaved.Model.Entries.Data[1].Kind == EntryKind::Thinking,
              interleaved.Model.Entries.Data[2].Kind == EntryKind::Assistant,
              interleaved.Model.Entries.Data[3].Kind == EntryKind::Thinking,
              interleaved.Model.Entries.Data[4].Kind == EntryKind::Tool);
    Tui_Stop(&interleaved);
  }

  Feed(&tp2, "/qui");
  Tui_ComposeFrame(&tp2, 80, 24);
  CHECK(ScreenContains(&tp2, "(/quit)"));
  Feed(&tp2, "\x15");

  for (u32 i = 0; i < 30; i++)
    LineModel_AddNotice(&tp2.Model, EntryKind::Info, SVL("transcript line"));
  Feed(&tp2, "/");
  Tui_ComposeFrame(&tp2, 80, 24);
  u32 topBefore = tp2.LastTop;
  u16 paletteTop = (u16)(ComposerTop(&tp2) - 1 - 10);
  u16 row2Y = (u16)(paletteTop + 2 + 2);
  char mouseMove[32];
  snprintf(mouseMove, sizeof(mouseMove), "\x1b[<35;6;%uM", (unsigned)(row2Y + 1));
  Feed(&tp2, mouseMove);
  CHECK_ALL(tp2.CommandPaletteSelected == 2, tp2.HoveredEntryId == 0);
  char wheelDown[32];
  snprintf(wheelDown, sizeof(wheelDown), "\x1b[<65;6;%uM", (unsigned)(row2Y + 1));
  Feed(&tp2, wheelDown);
  CHECK_ALL(tp2.CommandPaletteSelected == 3, tp2.Follow, tp2.LastTop == topBefore);
  char mouseClick[32];
  snprintf(mouseClick, sizeof(mouseClick), "\x1b[<0;6;%uM\x1b[<0;6;%um",
           (unsigned)(row2Y + 1), (unsigned)(row2Y + 1));
  Feed(&tp2, mouseClick);
  CHECK(Tui_WaitForSubmit(&tp2, &sub));
  CHECK(StrView_Eq(sub.Text, SVL("/resume")));

  Tui_Stop(&tp2);
  ArenaRelease(&ap2);
}

static void TestTerminalTitleAndProgress() {
  Arena a = ArenaCreate();
  Tui* t = ArenaPushStruct(&a, Tui);
  InitHeadlessTui(t, &a, false);
  Tui_SetStartupContext(t, SVL("C:\\Users\\dev\\my-repo\\"), SVL("main"));

  StrBuf out = StrBuf_Make(&a, 256);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_Eq(StrBuf_View(&out),
                   SVL("\x1b]0;clippi \xc2\xb7 my-repo\x07\x1b]9;4;0\x07")));

  StrBuf_Clear(&out);
  CHECK(!Tui_TestPrepareTerminalStatus(t, &out));

  CHECK(Tui_AcceptPrompt(t, SVL("\n  \tfix\n\ttitle\x07 bug  ")));
  StrBuf_Clear(&out);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_Eq(
      StrBuf_View(&out),
      SVL("\x1b]0;\xe2\x97\x8f clippi \xc2\xb7 fix title bug\x07\x1b]9;4;3\x07")));

  StrView options[] = {SVL("Allow"), SVL("Deny")};
  CHECK(Tui_BeginSelection(t, SVL("Approve tool?"), options, 2));
  StrBuf_Clear(&out);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_Eq(
      StrBuf_View(&out),
      SVL("\x1b]0;! clippi \xc2\xb7 fix title bug\x07\x1b]9;4;4;100\x07")));

  Feed(t, "\r");
  StrBuf_Clear(&out);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_Eq(
      StrBuf_View(&out),
      SVL("\x1b]0;\xe2\x97\x8f clippi \xc2\xb7 fix title bug\x07\x1b]9;4;3\x07")));

  Tui_SetSessionTitle(t, SVL("custom name"));
  StrBuf_Clear(&out);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_Eq(
      StrBuf_View(&out),
      SVL("\x1b]0;\xe2\x97\x8f clippi \xc2\xb7 custom name\x07")));

  Tui_TurnEnded(t);
  DrainDisplay(t);
  StrBuf_Clear(&out);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_Eq(StrBuf_View(&out),
                   SVL("\x1b]0;clippi \xc2\xb7 custom name\x07\x1b]9;4;0\x07")));

  CHECK(Tui_BeginSelection(t, SVL("Choose model"), options, 2));
  StrBuf_Clear(&out);
  CHECK(!Tui_TestPrepareTerminalStatus(t, &out));
  Feed(t, "\x1b");

  Tui_SetSessionTitle(t, SVL("   \t\n  "));
  StrBuf_Clear(&out);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_Eq(StrBuf_View(&out), SVL("\x1b]0;clippi \xc2\xb7 my-repo\x07")));

  Tui_SetSessionTitle(
      t,
      SVL("this is a deliberately long session title that should truncate cleanly"));
  StrBuf_Clear(&out);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_StartsWith(StrBuf_View(&out), SVL("\x1b]0;clippi \xc2\xb7 this is a ")));
  CHECK(StrView_EndsWith(StrBuf_View(&out), SVL("\xe2\x80\xa6\x07")));

  CHECK(Tui_ClearSession(t));
  StrBuf_Clear(&out);
  CHECK(Tui_TestPrepareTerminalStatus(t, &out));
  CHECK(StrView_Eq(StrBuf_View(&out), SVL("\x1b]0;clippi \xc2\xb7 my-repo\x07")));

  Tui_Stop(t);
  ArenaRelease(&a);
}

void TestTui() {
  g_displayDrainsOk = true;
  Arena a = ArenaCreate();
  TestPerfSampling();
  TestSecretText();
  TestPrivateCommandArguments();
  TestSessionMemoryCompaction(&a);
  TestEditorAndQueueMigration(&a);
  TestToolPayloadOwnership(&a);
  TestDisplayBatchOwnership(&a);
  TestRevealOwnership(&a);
  TestPendingStorageReset(&a);
  TestToolUpdateOwnership(&a);
  TestTransientStatusOwnership(&a);
  TestHydrationPayloadOwnership(&a);
  TestTranscriptAppend(&a);
  TestHydratedRuns(&a);
  TestSubmitDeadline();
  TestTerminalTitleAndProgress();
  TuiOpts o;
  o.ModelName = SVL("test-model");
  o.Color = true;
  ToolLabel labels[] = {{SVL("shell"), SVL("Shell")}};
  o.ToolLabels = labels;
  o.ToolLabelCount = 1;

  Tui t;
  Tui_InitModel(&t, &a, o);

  {
    Arena af = ArenaCreate();
    TuiCommandSpec commands[] = {
        {SVL("help"), SVL("h"), SVL("Show help")},
        {SVL("model"), SVL("m"), SVL("Choose model")},
    };
    TuiOpts of;
    of.ModelName = SVL("fixture-model");
    of.Color = true;
    of.Commands = commands;
    of.CommandCount = 2;
    Tui tf;
    Tui_InitModel(&tf, &af, of);
    Tui_SetStartupContext(&tf, SVL("C:\\repo"), SVL("main"));
    LineModel_AddNotice(&tf.Model, EntryKind::Info, SVL("fixture transcript"));
    Feed(&tf, "hello");
    Tui_ComposeFrame(&tf, 20, 12);
    u64 h1 = FrameHash(&tf);
    Tui_ComposeFrame(&tf, 20, 12);
    CHECK_ALL(FrameHash(&tf) == h1, ScreenContains(&tf, "hello"),
              Screen_BackAt(&tf.Scr, 0, (u16)(ComposerTop(&tf) - 1)).Ch == 0x2500,
              Screen_BackAt(&tf.Scr, 1, ComposerTop(&tf)).Ch == 0x203A);

    LineEdit_Clear(&tf.Edit);
    Feed(&tf, "/");
    Tui_ComposeFrame(&tf, 20, 12);
    u64 h2 = FrameHash(&tf);
    CHECK_ALL(h2 != h1, ScreenContains(&tf, "Commands"), ScreenContains(&tf, "/help"));

    StrView options[] = {SVL("first"), SVL("second"), SVL("third")};
    CHECK(Tui_BeginSelection(&tf, SVL("Choose"), options, 3, 1));
    Tui_ComposeFrame(&tf, 20, 12);
    u64 h3 = FrameHash(&tf);
    CHECK_ALL(h3 != h2, ScreenContains(&tf, "Choose"), ScreenContains(&tf, "second"));

    Tui_ComposeFrame(&tf, 28, 15);
    CHECK_ALL(FrameHash(&tf) != h3, ScreenContains(&tf, "Choose"));
    Tui_Stop(&tf);
    ArenaRelease(&af);
  }

  {
    Arena af = ArenaCreate();
    Tui tf;
    InitHeadlessTui(&tf, &af, false);
    LineModel_AddNotice(&tf.Model, EntryKind::Info, SVL("fixture transcript"));
    Feed(&tf, "hello");
    Tui_ComposeFrame(&tf, 20, 12);
    u64 h = FrameHash(&tf);
    Tui_ComposeFrame(&tf, 20, 12);
    CHECK_ALL(FrameHash(&tf) == h, ScreenContains(&tf, "hello"));
    Tui_Stop(&tf);
    ArenaRelease(&af);
  }

  {
    Arena ea = ArenaCreate();
    Tui* et = ArenaPushStruct(&ea, Tui);
    InitHeadlessTui(et, &ea, true);
    const char* hint = "/model";
    Tui_ComposeFrame(et, 70, 30);
    bool fresh = ScreenContains(et, hint) && ScreenContains(et, "Clippi");
    Tui_ComposeFrame(et, 70, 10);
    bool tooShort = ScreenContains(et, hint);
    LineModel_AddNotice(&et->Model, EntryKind::Info, SVL("startup notice"));
    Tui_ComposeFrame(et, 70, 30);
    bool withNotice = ScreenContains(et, hint) && ScreenContains(et, "startup notice");
    et->AgentRunning = true;
    Tui_ComposeFrame(et, 70, 30);
    bool running = ScreenContains(et, hint);
    et->AgentRunning = false;
    LineModel_AddUser(&et->Model, SVL("first prompt"), 0);
    Tui_ComposeFrame(et, 70, 30);
    bool conversation = ScreenContains(et, hint);
    CHECK_ALL(fresh, !tooShort, withNotice, !running, !conversation);
    Tui_Stop(et);
    ArenaRelease(&ea);
  }

  {
    Arena ma = ArenaCreate();
    Tui* mt = ArenaPushStruct(&ma, Tui);
    InitHeadlessTui(mt, &ma, true);
    Tui_ComposeFrame(mt, 60, 30, 10000);
    u64 base = FrameHash(mt);
    u32 firstWake = mt->MascotWakeMs;
    Tui_ComposeFrame(mt, 60, 30, 12600);
    u64 blink = FrameHash(mt);
    u32 blinkWake = mt->MascotWakeMs;
    Tui_ComposeFrame(mt, 60, 30, 14600);
    u64 brows = FrameHash(mt);
    Tui_ComposeFrame(mt, 60, 30, 16050);
    u64 secondBlink = FrameHash(mt);
    Tui_ComposeFrame(mt, 60, 30, 17000);
    u64 looped = FrameHash(mt);
    LineModel_AddUser(&mt->Model, SVL("go"), 0);
    Tui_ComposeFrame(mt, 60, 30, 17100);
    CHECK_ALL(firstWake == 2500, blink != base, blinkWake == 60, brows != base,
              brows != blink, secondBlink == blink, looped == base,
              mt->MascotWakeMs == 0);
    Tui_Stop(mt);
    ArenaRelease(&ma);
  }

  {
    Arena spinnerArena = ArenaCreate();
    Tui spinnerTui;
    InitHeadlessTui(&spinnerTui, &spinnerArena, false);
    spinnerTui.State = TuiState::Thinking;
    Tui_ComposeFrame(&spinnerTui, 20, 12, 1000);
    CHECK(spinnerTui.Spinner == 0);
    Tui_ComposeFrame(&spinnerTui, 20, 12, 1016);
    Tui_ComposeFrame(&spinnerTui, 20, 12, 1059);
    CHECK(spinnerTui.Spinner == 0);
    Tui_ComposeFrame(&spinnerTui, 20, 12, 1060);
    CHECK(spinnerTui.Spinner == 1);
    for (u32 i = 0; i < 20; i++)
      Tui_ComposeFrame(&spinnerTui, 20, 12, 1120);
    CHECK(spinnerTui.Spinner == 2);
    spinnerTui.State = TuiState::Idle;
    Tui_ComposeFrame(&spinnerTui, 20, 12, 1180);
    CHECK_ALL(spinnerTui.Spinner == 0, spinnerTui.SpinnerStartMs == 0);
    Tui_Stop(&spinnerTui);
    ArenaRelease(&spinnerArena);
  }

  {
    Arena overlayArena = ArenaCreate();
    Tui ot;
    InitHeadlessTui(&ot, &overlayArena, false);
    LineModel_AddNotice(&ot.Model, EntryKind::Info, SVL("fixture transcript"));
    Feed(&ot, "hello");

    CHECK(!ot.Perf.Visible);
    Tui_ComposeFrame(&ot, 60, 24, 1000);
    u64 hidden = FrameHash(&ot);
    u32 nodesHidden = ot.Ui.Nodes.Count;
    u32 regionsHidden = Ui_GetMetrics(&ot.Ui).HitRegionCount;
    CHECK(!ScreenContains(&ot, "debug"));

    CHECK(Tui_UpdateDebugOverlay(&ot, TuiToggleAction::Toggle));
    SeedPerf(&ot);
    Tui_ComposeFrame(&ot, 60, 24, 1000);
    CHECK(FrameHash(&ot) != hidden);

    CHECK_ALL(ScreenContains(&ot, "debug"),
              ScreenContains(&ot, "58.8"),
              ScreenContains(&ot, "17.0ms"),
              ScreenContains(&ot, "18.0ms"),
              ScreenContains(&ot, "5.0GiB"),
              ScreenContains(&ot, "612.0ms"),
              ScreenContains(&ot, "43.0"),
              ScreenContains(&ot, "grep"),
              ScreenContains(&ot, "214.0ms"));

    const UiNode* overlayNode = Ui_GetNode(&ot.Ui, nodesHidden);
    CHECK_ALL(ot.Ui.Nodes.Count == nodesHidden + 1,
              Ui_GetMetrics(&ot.Ui).HitRegionCount == regionsHidden,
              overlayNode && !(overlayNode->Flags & UI_NODE_FOCUSABLE));

    Tui_ComposeFrame(&ot, 60, 24, 1999);
    CHECK_ALL(ot.Perf.RssBytes == (5ull << 30),
              ot.Perf.LastRssSampleMs == 1000);
    Tui_ComposeFrame(&ot, 60, 24, 2000);
    CHECK_ALL(ot.Perf.RssBytes > 0, ot.Perf.LastRssSampleMs == 2000);

    Tui_UpdateDebugOverlay(&ot, TuiToggleAction::Disable);
    Tui_ComposeFrame(&ot, 60, 24, 4000);
    CHECK_ALL(FrameHash(&ot) == hidden,
              ot.Ui.Nodes.Count == nodesHidden,
              ot.Perf.LastRssSampleMs == 2000);

    Tui_UpdateDebugOverlay(&ot, TuiToggleAction::Enable);
    CHECK(ot.Perf.LastRssSampleMs == 0);
    Tui_ComposeFrame(&ot, 30, 24, 4001);
    CHECK_ALL(!ScreenContains(&ot, "debug"),
              ot.Perf.LastRssSampleMs == 0);
    Tui_ComposeFrame(&ot, 60, 10, 4001);
    CHECK_ALL(!ScreenContains(&ot, "debug"),
              ot.Perf.LastRssSampleMs == 0);
    Tui_ComposeFrame(&ot, 4, 4, 4001);
    CHECK(ot.Perf.LastRssSampleMs == 0);
    Tui_ComposeFrame(&ot, 60, 24, 4001);
    CHECK_ALL(ot.Perf.RssBytes > 0, ot.Perf.LastRssSampleMs == 4001);

    Tui_Stop(&ot);
    ArenaRelease(&overlayArena);
  }

  Message m = {};
  m.Kind = Role::Assistant;

  AgentHarnessEvent ev = {};
  ev.Kind = AgentHarnessEventKind::TransientAgentStart;
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK(t.State == TuiState::Thinking);

  {
    Arena as = ArenaCreate();
    Tui ts;
    InitHeadlessTui(&ts, &as, false);

    CHECK(Tui_AcceptPrompt(&ts, SVL("do a thing")));
    CHECK_ALL(ts.AgentRunning, Tui_HasPendingDisplay(&ts),
              ts.State == TuiState::Idle);

    AgentHarnessEvent started = {};
    started.Kind = AgentHarnessEventKind::TransientAgentStart;
    TuiBridge_HarnessEvent(&ts, &started);
    CHECK(ts.State == TuiState::Idle);

    DrainDisplay(&ts);
    CHECK(ts.State == TuiState::Thinking);
    Tui_ComposeFrame(&ts, 60, 12, 5000);
    u16 statusRow = (u16)(ts.Scr.Rows - 1);
    CHECK_ALL(!ScreenRowContains(&ts, statusRow, "thinking"),
              !ScreenRowContains(&ts, statusRow, "ready"),
              !AnyRow(&as, &ts, "Thinking"));
    Tui_ComposeFrame(&ts, 60, 12, 5200);
    CHECK(AnyRow(&as, &ts, "Thinking\xe2\x80\xa6"));
    Tui_ComposeFrame(&ts, 60, 12, 7300);
    const Entry* thinking = &ts.Model.Entries.Data[ts.Model.Entries.Count - 1];
    CHECK_ALL(thinking->Kind == EntryKind::Thinking, thinking->Thinking.ElapsedSeconds == 2);

    Tui_AppendAssistantText(&ts, SVL("done"));
    DrainDisplay(&ts);
    CHECK_ALL(!AnyRow(&as, &ts, "Thinking"), AnyRow(&as, &ts, "done"));
    Usage use = {};
    use.Input = 1200;
    use.Output = 345;
    Tui_AssistantMessageEnded(&ts, StopReason::Stop, use, {});
    Tui_TurnEnded(&ts);
    DrainDisplay(&ts);
    const Entry* footer = &ts.Model.Entries.Data[ts.Model.Entries.Count - 1];
    CHECK_ALL(ts.State == TuiState::Idle, footer->Kind == EntryKind::Footer,
              footer->Footer.InputTokens == 1200, footer->Footer.OutputTokens == 345,
              footer->Footer.Tools == 0,
              AnyRow(&as, &ts, "\xe2\x86\x91" "1.2k \xe2\x86\x93" "345"));

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  ev = {};
  ev.Kind = AgentHarnessEventKind::TransientRetryStart;
  ev.Retry.Layer = RetryLayer::AssistantTurn;
  ev.Retry.Attempt = 1;
  ev.Retry.MaxAttempts = 3;
  ev.Retry.DelayMs = 250;
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK_ALL(t.State == TuiState::Retry,
            StrView_Contains(t.RetryStatus.Text, "assistant turn"),
            StrView_Contains(t.RetryStatus.Text, "250 ms"));
  ev.Kind = AgentHarnessEventKind::TransientRetryEnd;
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK_ALL(t.State == TuiState::Thinking, !t.RetryStatus.Text.Length);

  ev = {};
  ev.Kind = AgentHarnessEventKind::TransientPermissionReviewStart;
  ev.PermissionReview.ToolName = SVL("shell");
  ev.PermissionReview.Model = SVL("reviewer");
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK_ALL(t.State == TuiState::PermissionReview,
            StrView_Eq(t.StateTool.Text, SVL("shell")));
  ev.Kind = AgentHarnessEventKind::TransientPermissionReviewEnd;
  ev.PermissionReview.Outcome = AgentPermissionReviewOutcome::Allow;
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK_ALL(t.State == TuiState::Thinking,
            !t.StateTool.Text.Length);

  ev = {};
  ev.Kind = AgentHarnessEventKind::TransientStream;
  ev.Stream.Kind = StreamEventKind::TextDelta;
  ev.Stream.Delta = SVL("Hello ");
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK(Tui_AdvanceStream(&t, 1000));
  CHECK_ALL(t.Model.Entries.Count == 1,
            t.Model.Entries.Data[0].Text.Content.Length > 0,
            t.Model.Entries.Data[0].Text.Content.Length < sizeof("Hello ") - 1);
  ev.Stream.Delta = SVL("**world**");
  TuiBridge_HarnessEvent(&t, &ev);
  DrainDisplay(&t, 1016);
  CHECK_ALL(t.Model.Entries.Data[0].Text.Content.Length ==
                sizeof("Hello **world**") - 1,
            t.State == TuiState::Streaming);

  m.Stop = StopReason::ToolUse;
  m.Use.Input = 12;
  m.Use.Output = 7;
  SessionRecord assistantRecord = {};
  ev = AssistantRecordEvent(&assistantRecord, &m);
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK(t.ContextTokens == 19);

  ev = {};
  ev.Kind = AgentHarnessEventKind::TransientToolStart;
  ev.Tool.CallId = SVL("shell-1");
  ev.Tool.Name = SVL("shell");
  ev.Tool.ArgumentsJson = SVL("{\"command\":\"ls\"}");
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK(t.State == TuiState::Streaming);
  CHECK(t.Model.Entries.Count == 1);

  ToolResult tr = {};
  tr.Content = Array_Make<Content>(&a, 1);
  Array_Push(&tr.Content, Content_Text(SVL("hello-from-shell")));
  ev = {};
  ev.Kind = AgentHarnessEventKind::TransientToolEnd;
  ev.Tool.CallId = SVL("shell-1");
  ev.Tool.Result = tr;
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK(t.ContextTokens == 19 + 8);

  ev = {};
  ev.Kind = AgentHarnessEventKind::TransientTurnEnd;
  ev.Turn.Kind = AgentTurnKind::Run;
  ev.Turn.Outcome = AgentTurnOutcome::Succeeded;
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK(t.ContextTokens == 27);

  ev = {};
  ev.Kind = AgentHarnessEventKind::TransientAgentEnd;
  TuiBridge_HarnessEvent(&t, &ev);
  CHECK_ALL(!t.AgentRunning, t.State == TuiState::Streaming);
  CHECK(Tui_AdvanceStream(&t, 1032));
  CHECK_ALL(t.Model.Entries.Count == 2,
            t.Model.Entries.Data[1].Kind == EntryKind::Tool,
            !t.Model.Entries.Data[1].Tool.Done,
            t.State == TuiState::Tool, Tui_HasPendingDisplay(&t));
  DrainDisplay(&t, 1048);

  CHECK_ALL(!AnyRow(&a, &t, "assistant"), AnyRow(&a, &t, "Hello world"),
            AnyRow(&a, &t, " \xe2\x80\xa2 Shell ls"),
            !AnyRow(&a, &t, "hello-from-shell"), t.State == TuiState::Idle,
            t.Use.Output == 7);

  u64 assistantEntryId = t.Model.Entries.Data[0].Id;
  u64 toolEntryId = t.Model.Entries.Data[1].Id;
  CHECK(LineModel_IsEntryCollapsed(&t.Model, toolEntryId));

  Tui_ComposeFrame(&t, 80, 12);
  Feed(&t, "\x1b[<35;50;1M");
  CHECK(t.HoveredEntryId == assistantEntryId);
  Feed(&t, "\x1b[<35;2;2M");
  CHECK(t.HoveredEntryId == 0);
  Feed(&t, "\x1b[<35;2;3M");
  CHECK(t.HoveredEntryId == toolEntryId);
  Feed(&t, "\x1b[<35;2;5M");
  CHECK(t.HoveredEntryId == 0);

  Feed(&t, "\x1b[<0;2;3M\x1b[<0;2;3m");
  CHECK(!LineModel_IsEntryCollapsed(&t.Model, toolEntryId));
  CHECK(AnyRow(&a, &t, "hello-from-shell"));
  Tui_ComposeFrame(&t, 80, 13);
  Feed(&t, "\x1b[<35;2;4M");
  CHECK(t.HoveredEntryId == 0);
  Feed(&t, "\x1b[<0;2;4M\x1b[<0;2;4m");
  CHECK(!LineModel_IsEntryCollapsed(&t.Model, toolEntryId));
  Feed(&t, "\x1b[<0;2;3M\x1b[<0;2;1m");
  CHECK(!LineModel_IsEntryCollapsed(&t.Model, toolEntryId));
  Feed(&t, "\x1b[<0;2;3M\x1b[<0;2;3m");
  CHECK(LineModel_IsEntryCollapsed(&t.Model, toolEntryId));
  CHECK(!AnyRow(&a, &t, "hello-from-shell"));

  Feed(&t, "\x0f");
  CHECK(!LineModel_IsEntryCollapsed(&t.Model, toolEntryId));
  CHECK(AnyRow(&a, &t, "hello-from-shell"));
  Feed(&t, "\x0f");
  CHECK(LineModel_IsEntryCollapsed(&t.Model, toolEntryId));
  CHECK(!AnyRow(&a, &t, "hello-from-shell"));

  CHECK(t.QCount == 0);

  for (u32 i = 0; i < 40; i++)
    LineModel_AddNotice(&t.Model, EntryKind::Info, SVL("filler"));

  u64 anchorId = t.Model.Entries.Data[10].Id;
  u32 anchorRow = 0;
  CHECK(LineModel_FindEntryRows(&t.Model, anchorId, &anchorRow, nullptr));
  t.LastPaneH = 10;
  t.Top = anchorRow;
  t.LastTop = anchorRow;
  t.Follow = false;
  Feed(&t, "\x0f");
  CHECK(LineModel_RowEntryId(&t.Model, t.Top) == anchorId);
  Feed(&t, "\x0f");
  CHECK(LineModel_RowEntryId(&t.Model, t.Top) == anchorId);

  t.LastPaneH = 10;
  t.Follow = true;
  Feed(&t, "\x1b[<64;1;1M");
  CHECK(!t.Follow);
  u32 afterUp = t.Top;
  Feed(&t, "\x1b[<64;1;1M");
  CHECK(t.Top < afterUp);
  for (u32 i = 0; i < 20; i++) Feed(&t, "\x1b[<65;1;1M");
  CHECK(t.Follow);

  {
    Arena as = ArenaCreate();
    Tui ts;
    InitHeadlessTui(&ts, &as, false);
    LineModel_AddNotice(&ts.Model, EntryKind::Info,
                        SVL("one\ntwo\nthree\nfour\nfive\nsix\nseven"));
    Tui_SetStartupContext(&ts, SVL("cwd"), SVL("branch"));

    Tui_ComposeFrame(&ts, 40, 12);
    bool gapBlank = true;
    for (u16 y = ts.LastPaneH; y < (u16)(ts.LastPaneH + 3); y++) {
      for (u16 x = 0; x < ts.Scr.Cols; x++) {
        if (Screen_BackAt(&ts.Scr, x, y).Ch != 0) gapBlank = false;
      }
    }
    CHECK_ALL(ts.LastPaneH == 5, gapBlank,
              Screen_BackAt(&ts.Scr, 0, (u16)(ts.LastPaneH + 3)).Ch == 0x2500,
              ScreenRowContains(&ts, (u16)(ts.Scr.Rows - 1), "cwd (branch)"));

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    Tui ts;
    InitHeadlessTui(&ts, &as, false);
    for (u32 i = 0; i < 18; i++)
      LineModel_AddNotice(&ts.Model, EntryKind::Info,
                          SVL("scroll row with enough text to wrap when narrowed"));

    Tui_ComposeFrame(&ts, 20, 12);
    u16 scrollbarX = ScrollbarColumn(&ts);
    CHECK(ScrollbarRendered(&ts, scrollbarX));

    u64 clickedId = LineModel_RowEntryId(&ts.Model, ts.LastTop + 3);
    CHECK(clickedId != 0);
    Feed(&ts, "\x1b[<0;20;4M\x1b[<0;20;4m");
    CHECK_ALL(!LineModel_IsEntryCollapsed(&ts.Model, clickedId),
              !ts.ScrollbarDragging, !ts.Follow);
    Tui_ComposeFrame(&ts, 20, 12);
    u16 thumbCenter =
        (u16)(ts.LastScrollbarThumbTop + ts.LastScrollbarThumbH / 2);
    CHECK(thumbCenter >= 2 && thumbCenter <= 4);

    Feed(&ts, "\x1b[<35;20;4M");
    CHECK(ts.HoveredEntryId == 0);

    Feed(&ts, "\x1b[<0;20;1M\x1b[<0;20;1m");
    CHECK_ALL(ts.Top == 0, !ts.Follow);
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;20;1M\x1b[<32;10;7M\x1b[<0;10;7m");
    CHECK_ALL(!ts.ScrollbarDragging, ts.Follow, ts.Top == ScrollMaxTop(&ts));

    Feed(&ts, "\x1b[<0;20;1M\x1b[<0;20;1m");
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;20;1M\x1b[<0;10;7m");
    CHECK_ALL(ts.Follow, ts.Top == ScrollMaxTop(&ts));

    u64 resizeAnchorId = ts.Model.Entries.Data[6].Id;
    u32 resizeAnchorRow = 0;
    CHECK(LineModel_FindEntryRows(&ts.Model, resizeAnchorId, &resizeAnchorRow, nullptr));
    ts.Follow = false;
    ts.Top = resizeAnchorRow;
    Tui_ComposeFrame(&ts, 20, 12);
    Tui_ComposeFrame(&ts, 14, 12);
    CHECK_ALL(ts.ScrollbarVisible, ts.Model.Width == 13,
              LineModel_RowEntryId(&ts.Model, ts.Top) == resizeAnchorId);
    Tui_ComposeFrame(&ts, 14, 10);
    CHECK_ALL(ts.LastPaneH == 3,
              LineModel_RowEntryId(&ts.Model, ts.Top) == resizeAnchorId);
    Tui_ComposeFrame(&ts, 5, 5);
    Tui_ComposeFrame(&ts, 14, 10);
    CHECK(LineModel_RowEntryId(&ts.Model, ts.Top) == resizeAnchorId);

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    Tui ts;
    InitHeadlessTui(&ts, &as, true);
    LineModel_AddNotice(
        &ts.Model, EntryKind::Info,
        SVL("one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\nnine\nten"));
    u64 entryId = ts.Model.Entries.Data[0].Id;

    Tui_ComposeFrame(&ts, 20, 12);
    u16 scrollbarX = ScrollbarColumn(&ts);
    CHECK_ALL(ts.ScrollbarVisible,
              Screen_BackAt(&ts.Scr, scrollbarX, ts.LastScrollbarThumbTop).St.Fg ==
                  ts.Theme.ScrollThumb);
    u16 colorTrackY =
        ts.LastScrollbarThumbTop == 0 ? ts.LastScrollbarThumbH : (u16)0;
    CHECK(Screen_BackAt(&ts.Scr, scrollbarX, colorTrackY).St.Fg == ts.Theme.Rule);
    ts.Follow = false;
    ts.Top = 0;
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;2;1M\x1b[<0;2;1m");
    CHECK(LineModel_IsEntryCollapsed(&ts.Model, entryId));
    Tui_ComposeFrame(&ts, 20, 12);
    CHECK_ALL(!ts.ScrollbarVisible, ts.Model.Width == 20,
              ts.LastScrollbarThumbH == 0);

    Tui_ComposeFrame(&ts, 5, 5);
    CHECK_ALL(!ts.ScrollbarVisible, !ts.ScrollbarDragging, ts.LastPaneH == 0);

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    Tui ts;
    InitHeadlessTui(&ts, &as, true);
    LineModel_AddNotice(
        &ts.Model, EntryKind::Info,
        SVL("xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
            "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"));

    u16 boundaryCols = 0;
    for (u16 cols = 7; cols <= 80; cols++) {
      LineModel_SetWidth(&ts.Model, cols);
      u32 fullCount = LineModel_Count(&ts.Model);
      LineModel_SetWidth(&ts.Model, (u16)(cols - 1));
      u32 narrowCount = LineModel_Count(&ts.Model);
      if (fullCount <= 5 && narrowCount > 5) {
        boundaryCols = cols;
        break;
      }
    }
    CHECK(boundaryCols != 0);
    if (boundaryCols != 0) {
      Tui_ComposeFrame(&ts, (u16)(boundaryCols - 1), 12);
      CHECK(ts.ScrollbarVisible);
      Tui_ComposeFrame(&ts, boundaryCols, 12);
      CHECK_ALL(!ts.ScrollbarVisible, ts.Model.Width == boundaryCols);
    }

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena a2 = ArenaCreate();
    ScriptProvider script = {};
    MemoryRepository memory = {};
    AgentHarness harness = {};
    CHECK(InitTestHarness(&a2, &memory, &harness, &script));

    TuiOpts o2;
    o2.ModelName = SVL("m");
    o2.Color = false;
    Tui t2;
    Tui_InitModel(&t2, &a2, o2);
    t2.Agent = TuiBridge_AgentHooks(&harness);

    t2.AgentRunning = true;
    Feed(&t2, "steer me\r");
    CHECK(t2.QCount == 1);
    TuiSubmission steeredSubmission = {};
    CHECK(Tui_WaitForSubmit(&t2, &steeredSubmission));
    CHECK_ALL(steeredSubmission.Kind == TuiSubmissionKind::Prompt,
              StrView_Eq(steeredSubmission.Text, SVL("steer me")));
    Tui_AcceptSteer(&t2, steeredSubmission.Text);
    DrainDisplay(&t2);
    StrView steerLabel = t2.Model.Entries.Data[t2.Model.Entries.Count - 1].Text.Timestamp;
    CHECK_ALL(!AnyRow(&a2, &t2, "you"), AnyRow(&a2, &t2, "steer me"),
              StrView_StartsWith(steerLabel, SVL("\xe2\x86\xb3 steer \xc2\xb7 ")),
              steerLabel.Length == 18);

    u32 entriesAfterSteer = t2.Model.Entries.Count;
    Feed(&t2, "  /model  \r");
    CHECK_ALL(t2.QCount == 0,
              StrView_Eq(LineEdit_Text(&t2.Edit), SVL("  /model  ")));
    DrainDisplay(&t2);
    CHECK_ALL(t2.Model.Entries.Count == entriesAfterSteer + 1,
              AnyRow(&a2, &t2, "/model can't run during a turn."));
    LineEdit_Clear(&t2.Edit);

    TuiSubmission submission = {};
    t2.AgentRunning = false;
    Feed(&t2, "next prompt\r");
    CHECK(t2.QCount == 1);
    CHECK(Tui_WaitForSubmit(&t2, &submission));
    CHECK_ALL(submission.Kind == TuiSubmissionKind::Prompt,
              StrView_Eq(submission.Text, SVL("next prompt")));
    DrainDisplay(&t2);
    CHECK(!AnyRow(&a2, &t2, "next prompt"));
    CHECK(Tui_AcceptPrompt(&t2, submission.Text));
    DrainDisplay(&t2);
    CHECK(AnyRow(&a2, &t2, "next prompt"));
    t2.AgentRunning = false;

    u32 entriesAfterPrompt = t2.Model.Entries.Count;
    Feed(&t2, "/unknown\r");
    CHECK(t2.QCount == 1);
    CHECK(Tui_WaitForSubmit(&t2, &submission));
    CHECK_ALL(submission.Kind == TuiSubmissionKind::Command,
              StrView_Eq(submission.Text, SVL("/unknown")));
    DrainDisplay(&t2);
    CHECK_ALL(t2.Model.Entries.Count == entriesAfterPrompt,
              !AnyRow(&a2, &t2, "/unknown"));

    Tui_BeginOperation(&t2, SVL("busy"));
    Feed(&t2, "while busy\r");
    CHECK_ALL(t2.QCount == 0, StrView_Eq(LineEdit_Text(&t2.Edit), SVL("while busy")));
    DrainDisplay(&t2);
    CHECK(AnyRow(&a2, &t2, "Clippi is busy; send it again when it finishes."));
    Tui_EndOperation(&t2);
    Tui_BeginOperation(&t2, SVL("watching"), true);
    Feed(&t2, "\r");
    CHECK_ALL(t2.QCount == 1, LineEdit_Empty(&t2.Edit));
    CHECK(Tui_WaitForSubmit(&t2, &submission));
    CHECK(StrView_Eq(submission.Text, SVL("while busy")));
    Tui_EndOperation(&t2);

    Tui_Stop(&t2);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    MemoryRepository_Destroy(&memory);
    ArenaRelease(&a2);
  }

  {
    Arena ai = ArenaCreate();
    ScriptProvider script = {};
    MemoryRepository memory = {};
    AgentHarness harness = {};
    CHECK(InitTestHarness(&ai, &memory, &harness, &script));

    TuiCommandSpec commands[] = {
        {SVL("debug"), {}, SVL("Toggle overlay"), TuiCommandConcurrency::Immediate},
        {SVL("reload"), {}, SVL("Reload prompt"), TuiCommandConcurrency::QueueAfterTurn},
        {SVL("clear"), {}, SVL("New session"), TuiCommandConcurrency::CancelThenRun},
        {SVL("exit"), SVL("quit"), SVL("Exit"), TuiCommandConcurrency::Stop},
        {SVL("model"), {}, SVL("Change model")},
    };
    TuiOpts oi;
    oi.ModelName = SVL("m");
    oi.Color = false;
    oi.Commands = commands;
    oi.CommandCount = 5;
    Tui ti;
    Tui_InitModel(&ti, &ai, oi);
    ti.Agent = TuiBridge_AgentHooks(&harness);

    ti.AgentRunning = true;
    TuiSubmission submitted = {};
    Feed(&ti, "/deb\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&ti.Edit), SVL("/debug ")),
              ti.QCount == 0, ti.Edit.History.Count == 0);
    Feed(&ti, "\r");
    CHECK(Tui_WaitForSubmit(&ti, &submitted));
    CHECK_ALL(submitted.Kind == TuiSubmissionKind::Command,
              StrView_Eq(submitted.Text, SVL("/debug ")));
    Feed(&ti, "/debug off\r/reload\r");
    CHECK(ti.QCount == 2);
    CHECK(Tui_WaitForSubmit(&ti, &submitted));
    CHECK(StrView_Eq(submitted.Text, SVL("/debug off")));
    CHECK(Tui_WaitForSubmit(&ti, &submitted));
    CHECK(StrView_Eq(submitted.Text, SVL("/reload")));

    harness.Running = true;
    Feed(&ti, "/cle\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&ti.Edit), SVL("/clear ")),
              Atomic_LoadI32(&harness.AbortFlag) == 0, ti.QCount == 0);
    Feed(&ti, "\x7f\r");
    CHECK_ALL(Atomic_LoadI32(&harness.AbortFlag) == 1, ti.QCount == 1);
    DrainDisplay(&ti);
    CHECK(AnyRow(&ai, &ti, "Cancelling the current turn"));
    Tui_TurnEnded(&ti, TuiTurnOutcome::Aborted, SVL("operation cancelled"));
    DrainDisplay(&ti);
    CHECK(!AnyRow(&ai, &ti, "Interrupted by user."));
    TuiSubmission cleared = {};
    CHECK(Tui_WaitForSubmit(&ti, &cleared));
    CHECK_ALL(cleared.Kind == TuiSubmissionKind::Command,
              StrView_Eq(cleared.Text, SVL("/clear")));

    harness.Running = false;
    Atomic_StoreI32(&harness.AbortFlag, 0);
    ti.AgentRunning = false;
    u32 entriesBeforeIdleClear = ti.Model.Entries.Count;
    Feed(&ti, "/clear\r");
    CHECK_ALL(Atomic_LoadI32(&harness.AbortFlag) == 0, ti.QCount == 1);
    DrainDisplay(&ti);
    CHECK(ti.Model.Entries.Count == entriesBeforeIdleClear);
    CHECK(Tui_WaitForSubmit(&ti, &cleared));

    ti.AgentRunning = true;
    Feed(&ti, "/model\r");
    CHECK_ALL(ti.QCount == 0, StrView_Eq(LineEdit_Text(&ti.Edit), SVL("/model")));
    DrainDisplay(&ti);
    CHECK(AnyRow(&ai, &ti, "/model can't run during a turn."));
    Tui_NoticeCommandBusy(&ti, SVL("auth"));
    DrainDisplay(&ti);
    CHECK(AnyRow(&ai, &ti, "/auth can't run during a turn."));
    LineEdit_Clear(&ti.Edit);

    for (u32 i = 0; i < 64; i++) Feed(&ti, "/reload\r");
    CHECK(ti.QCount == 64);
    Tui_NotifyTurnFinished(&ti);
    CHECK(Tui_WaitForSubmit(&ti, &submitted));
    CHECK(submitted.Kind == TuiSubmissionKind::TurnFinished);
    for (u32 i = 0; i < 64; i++) CHECK(Tui_WaitForSubmit(&ti, &submitted));
    CHECK(ti.QCount == 0);
    Tui_NotifyTurnFinished(&ti);
    CHECK(Tui_AcceptPrompt(&ti, SVL("next turn")));
    CHECK(!Tui_SubmissionPending(&ti, 0));

    harness.Running = true;
    Feed(&ti, "/exit now\r");
    CHECK_ALL(ti.QCount == 1, !ti.Quit);
    CHECK(Tui_WaitForSubmit(&ti, &submitted));
    CHECK(StrView_Eq(submitted.Text, SVL("/exit now")));
    Feed(&ti, "/quit\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&ti.Edit), SVL("/exit ")),
              Atomic_LoadI32(&harness.AbortFlag) == 0, ti.QCount == 0,
              !ti.Quit, !ti.Stop);
    Feed(&ti, "\r");
    CHECK_ALL(Atomic_LoadI32(&harness.AbortFlag) == 1, ti.QCount == 0,
              ti.Quit, ti.Stop);
    TuiSubmission none = {};
    CHECK(!Tui_WaitForSubmit(&ti, &none));

    Tui_Stop(&ti);
    harness.Running = false;
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    MemoryRepository_Destroy(&memory);
    ArenaRelease(&ai);
  }

  {
    Arena ae = ArenaCreate();
    TuiOpts oe;
    oe.ModelName = SVL("m");
    oe.Color = false;
    Tui te;
    Tui_InitModel(&te, &ae, oe);

    Feed(&te, "draft prompt");
    Feed(&te, "\x1b");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&te.Edit), SVL("draft prompt")),
              te.EscapeArmed);
    Feed(&te, "\x1b");
    CHECK_ALL(*Tui_Abort(&te) == 0, LineEdit_Empty(&te.Edit),
              !te.EscapeArmed);

    te.AgentRunning = true;
    Feed(&te, "\x1b");
    CHECK(*Tui_Abort(&te) == 0);
    CHECK(te.EscapeArmed);
    te.LastEscapeMs = MonotonicMillis() - 501;
    Feed(&te, "\x1b");
    CHECK(*Tui_Abort(&te) == 0);
    CHECK(te.EscapeArmed);

    Feed(&te, "x");
    CHECK(!te.EscapeArmed);
    Feed(&te, "\x1b");
    CHECK(*Tui_Abort(&te) == 0);
    Feed(&te, "\x1b");
    CHECK(*Tui_Abort(&te) == 1);
    CHECK_ALL(!te.EscapeArmed,
              StrView_Eq(LineEdit_Text(&te.Edit), SVL("x")));

    *Tui_Abort(&te) = 0;
    Feed(&te, "\x1b\x1b");
    CHECK(*Tui_Abort(&te) == 1);

    *Tui_Abort(&te) = 0;
    te.AgentRunning = false;
    Tui_BeginOperation(&te, SVL("preflight"));
    Feed(&te, "\x1b");
    CHECK_ALL(*Tui_OperationAbort(&te) == 0, te.EscapeArmed);
    Feed(&te, "\x1b[<35;6;6M");
    CHECK(te.EscapeArmed);
    Feed(&te, "\x1b");
    CHECK_ALL(*Tui_OperationAbort(&te) == 1, !te.EscapeArmed);
    CHECK(Tui_EndOperation(&te));

    Tui_BeginOperation(&te, SVL("preflight-double"));
    Feed(&te, "\x1b\x1b");
    CHECK(*Tui_OperationAbort(&te) == 1);
    CHECK(Tui_EndOperation(&te));

    auto countNotices = [&](EntryKind kind, StrView text) {
      u32 count = 0;
      for (u32 i = 0; i < te.Model.Entries.Count; i++) {
        const Entry* entry = &te.Model.Entries.Data[i];
        if (entry->Kind == kind &&
            StrView_Eq(StrBuf_View(&entry->Text.Content), text))
          count++;
      }
      return count;
    };

    AgentHarnessEvent startEv = {};
    startEv.Kind = AgentHarnessEventKind::TransientAgentStart;
    TuiBridge_HarnessEvent(&te, &startEv);
    Message interrupted = {};
    interrupted.Kind = Role::Assistant;
    interrupted.Stop = StopReason::Aborted;
    SessionRecord interruptedRecord = {};
    AgentHarnessEvent event = AssistantRecordEvent(&interruptedRecord, &interrupted);
    TuiBridge_HarnessEvent(&te, &event);
    AgentHarnessEvent abortedEnd = {};
    abortedEnd.Kind = AgentHarnessEventKind::TransientAgentEnd;
    abortedEnd.Turn.Outcome = AgentTurnOutcome::Aborted;
    TuiBridge_HarnessEvent(&te, &abortedEnd);
    DrainDisplay(&te);
    CHECK(countNotices(EntryKind::Info, SVL("Interrupted by user.")) == 1);

    TuiBridge_HarnessEvent(&te, &startEv);
    TuiBridge_HarnessEvent(&te, &abortedEnd);
    DrainDisplay(&te);
    CHECK(countNotices(EntryKind::Info, SVL("Interrupted by user.")) == 2);

    TuiBridge_HarnessEvent(&te, &startEv);
    Message errored = {};
    errored.Kind = Role::Assistant;
    errored.Stop = StopReason::Error;
    errored.ErrorMessage = SVL("upstream 502");
    SessionRecord errorRecord = {};
    AgentHarnessEvent errorEv = AssistantRecordEvent(&errorRecord, &errored);
    TuiBridge_HarnessEvent(&te, &errorEv);
    AgentHarnessEvent failedEnd = {};
    failedEnd.Kind = AgentHarnessEventKind::TransientAgentEnd;
    failedEnd.Turn.Outcome = AgentTurnOutcome::Failed;
    failedEnd.Turn.Error = SVL("upstream 502");
    TuiBridge_HarnessEvent(&te, &failedEnd);
    DrainDisplay(&te);
    CHECK(countNotices(EntryKind::Error, SVL("upstream 502")) == 1);

    TuiBridge_HarnessEvent(&te, &startEv);
    AgentHarnessEvent hookFailedEnd = {};
    hookFailedEnd.Kind = AgentHarnessEventKind::TransientAgentEnd;
    hookFailedEnd.Turn.Outcome = AgentTurnOutcome::Failed;
    hookFailedEnd.Turn.Error = SVL("before-tool hook failed");
    TuiBridge_HarnessEvent(&te, &hookFailedEnd);
    DrainDisplay(&te);
    CHECK(countNotices(EntryKind::Error, SVL("before-tool hook failed")) == 1);

    TuiBridge_HarnessEvent(&te, &startEv);
    AgentHarnessEvent turnLimitEnd = {};
    turnLimitEnd.Kind = AgentHarnessEventKind::TransientAgentEnd;
    turnLimitEnd.Turn.Outcome = AgentTurnOutcome::Succeeded;
    turnLimitEnd.Turn.Error = SVL("stopped after 10 turns without input");
    TuiBridge_HarnessEvent(&te, &turnLimitEnd);
    DrainDisplay(&te);
    CHECK(countNotices(EntryKind::Info,
                       SVL("stopped after 10 turns without input")) == 1);

    StrView lengthNotice =
        SVL("assistant response hit the output token limit before completing");
    TuiBridge_HarnessEvent(&te, &startEv);
    Message truncated = {};
    truncated.Kind = Role::Assistant;
    truncated.Stop = StopReason::Length;
    SessionRecord truncatedRecord = {};
    AgentHarnessEvent truncatedEv =
        AssistantRecordEvent(&truncatedRecord, &truncated);
    TuiBridge_HarnessEvent(&te, &truncatedEv);
    AgentHarnessEvent truncatedEnd = {};
    truncatedEnd.Kind = AgentHarnessEventKind::TransientAgentEnd;
    truncatedEnd.Turn.Outcome = AgentTurnOutcome::Failed;
    truncatedEnd.Turn.Error = lengthNotice;
    TuiBridge_HarnessEvent(&te, &truncatedEnd);
    DrainDisplay(&te);
    CHECK(countNotices(EntryKind::Error, lengthNotice) == 1);

    Tui_ReplaceTranscript(&te, &truncated, 1);
    CHECK(countNotices(EntryKind::Error, lengthNotice) == 1);

    Tui_Stop(&te);
    ArenaRelease(&ae);
  }

  {
    Arena an = ArenaCreate();
    Tui tn;
    InitHeadlessTui(&tn, &an, false);

    Feed(&tn, "one");
    Feed(&tn, "\x1b[13;2u");
    Feed(&tn, "two");
    Feed(&tn, "\x1b[27;2;13~");
    Feed(&tn, "three");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tn.Edit), SVL("one\ntwo\nthree")),
              tn.QCount == 0);

    Feed(&tn, "\x1b[106;5u\x1b[13;3u");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tn.Edit), SVL("one\ntwo\nthree\n\n")),
              tn.QCount == 0);

    Feed(&tn, "\x1b[13u");
    CHECK_ALL(tn.QCount == 1, LineEdit_Empty(&tn.Edit));
    TuiSubmission submitted = {};
    CHECK(Tui_WaitForSubmit(&tn, &submitted));
    Feed(&tn, "again\r");
    CHECK_ALL(tn.QCount == 1, LineEdit_Empty(&tn.Edit));

    Feed(&tn, "\x1b[100;7u");
    CHECK_ALL(!tn.Stop, !tn.Quit);

    Feed(&tn, "draft");
    Feed(&tn, "\x1b[27u");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tn.Edit), SVL("draft")), tn.EscapeArmed);
    Feed(&tn, "\x1b[27u");
    CHECK_ALL(LineEdit_Empty(&tn.Edit), !tn.EscapeArmed);

    Tui_Stop(&tn);
    ArenaRelease(&an);
  }

  {
    Arena ap = ArenaCreate();
    TuiCommandSpec commands[] = {
        {SVL("login"), {}, SVL("Model sign in")},
        {SVL("model"), {}, SVL("Change model")},
        {SVL("name"), {}, SVL("Name session")},
        {SVL("clear"), {}, SVL("Clear conversation")},
        {SVL("exit"), SVL("quit"), SVL("Exit")},
    };
    TuiOpts op;
    op.ModelName = SVL("m");
    op.Color = false;
    op.Commands = commands;
    op.CommandCount = 5;
    Tui tp;
    Tui_InitModel(&tp, &ap, op);

    Feed(&tp, "/");
    CHECK(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/")));
    CHECK(tp.CommandPaletteSelected == 0);
    Feed(&tp, "\x1b[B\x1b[B\x1b[B\r");
    TuiSubmission paletteSubmission = {};
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK_ALL(paletteSubmission.Kind == TuiSubmissionKind::Command,
              StrView_Eq(paletteSubmission.Text, SVL("/clear")));

    Feed(&tp, "/ui\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/exit")));

    Feed(&tp, "/DEL\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/model")));

    Feed(&tp, "/versa\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/clear")));

    Feed(&tp, "/unknown\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/unknown")));

    Feed(&tp, "/");
    tp.AgentRunning = true;
    Feed(&tp, "\x1b");
    CHECK_ALL(tp.CommandPaletteDismissed,
              StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/")));
    CHECK(*Tui_Abort(&tp) == 0);
    Feed(&tp, "\x1b");
    CHECK(*Tui_Abort(&tp) == 1);
    tp.AgentRunning = false;
    *Tui_Abort(&tp) = 0;
    Feed(&tp, "m\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/model")));

    CHECK(Tui_ClearSession(&tp));
    CHECK_ALL(tp.CommandCount == 5, !tp.CommandPaletteDismissed);
    Feed(&tp, "/cle\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/clear")));

    Feed(&tp, "/nam\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/name")));

    u32 historyCount = tp.Edit.History.Count;
    Feed(&tp, "/\x1b[B\x1b[B\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/name ")),
              LineEdit_Cursor(&tp.Edit) == 6,
              tp.QCount == 0, tp.Edit.History.Count == historyCount,
              tp.CommandPaletteSelected == 0);
    Feed(&tp, "release review\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK_ALL(StrView_Eq(paletteSubmission.Text, SVL("/name release review")),
              tp.Edit.History.Count == historyCount + 1);

    Feed(&tp, "/DEL");
    Tui_ComposeFrame(&tp, 80, 24);
    Feed(&tp, "\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/model ")),
              tp.QCount == 0);
    Feed(&tp, "\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/model ")));

    Feed(&tp, "/ui\x1b[9u");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/exit ")),
              tp.QCount == 0, !tp.Quit);
    Feed(&tp, "\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/exit ")));

    Feed(&tp, "/versa\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/clear ")),
              tp.QCount == 0);
    Feed(&tp, "\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/clear ")),
              tp.QCount == 0);
    Feed(&tp, "\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/clear ")));

    Feed(&tp, "/unknown\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/unknown")),
              tp.QCount == 0);
    Feed(&tp, "\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/unknown")));

    Feed(&tp, "/lo");
    Feed(&tp, "\x1b");
    Feed(&tp, "\t");
    CHECK_ALL(tp.CommandPaletteDismissed,
              StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/lo")),
              tp.QCount == 0);
    Feed(&tp, "\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/lo")));

    Feed(&tp, "/mod\x1b[D\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/model ")),
              LineEdit_Cursor(&tp.Edit) == 7, tp.QCount == 0);
    Feed(&tp, "\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/model ")));

    Feed(&tp, "/lo");
    Feed(&tp, "\x1b");
    CHECK_ALL(tp.CommandPaletteDismissed, !tp.EscapeArmed,
              StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/lo")));
    Feed(&tp, "\x1b");
    CHECK(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/lo")));
    Feed(&tp, "\x15");

    Feed(&tp, "draft\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("draft")),
              tp.QCount == 0);
    Feed(&tp, "\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK_ALL(paletteSubmission.Kind == TuiSubmissionKind::Prompt,
              StrView_Eq(paletteSubmission.Text, SVL("draft")));

    Feed(&tp, "/nam\x1b[Z");
    CHECK(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/nam")));
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(paletteSubmission.Kind == TuiSubmissionKind::CyclePermission);
    Feed(&tp, "\t");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tp.Edit), SVL("/name ")),
              tp.QCount == 0);
    Feed(&tp, "new name\r");
    CHECK(Tui_WaitForSubmit(&tp, &paletteSubmission));
    CHECK(StrView_Eq(paletteSubmission.Text, SVL("/name new name")));

    Tui_Stop(&tp);
    ArenaRelease(&ap);
  }

  TestCommandPaletteUpgrades();

  {
    Arena a3 = ArenaCreate();
    ScriptStep step = {};
    step.Text = SVL("Here is the explanation");
    step.Stop = StopReason::Stop;
    step.Use.Input = 300;
    step.Use.CacheRead = 20;
    step.Use.Output = 40;
    ScriptProvider script = {};
    script.Steps = &step;
    script.Count = 1;
    MemoryRepository memory = {};
    AgentHarness harness = {};
    CHECK(InitTestHarness(&a3, &memory, &harness, &script));

    TuiOpts o3;
    o3.ModelName = SVL("m");
    o3.Color = false;
    Tui t3;
    Tui_InitModel(&t3, &a3, o3);
    t3.Agent = TuiBridge_AgentHooks(&harness);

    CHECK(SessionResult_IsOk(AgentHarness_Run(&harness, SV("ask"))));
    AgentTranscriptSnapshot snapshot = {};
    CHECK(SessionResult_IsOk(
        AgentHarness_SnapshotTranscript(&a3, &harness, 0, &snapshot)));
    Tui_ReplaceTranscript(&t3, snapshot.Transcript.Data,
                          snapshot.Transcript.Count);
    Tui_SetContextTokens(&t3, snapshot.ContextTokens);
    u32 hydratedEntries = t3.Model.Entries.Count;
    Tui_ReplaceTranscript(&t3, snapshot.Transcript.Data,
                          snapshot.Transcript.Count);

    CHECK_ALL(!AnyRow(&a3, &t3, "assistant"),
              AnyRow(&a3, &t3, "Here is the explanation"),
              t3.Model.Entries.Count == hydratedEntries,
              t3.State == TuiState::Idle, snapshot.ContextTokens == 360,
              t3.ContextTokens == 360);

    Tui_Stop(&t3);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    MemoryRepository_Destroy(&memory);
    ArenaRelease(&a3);
  }

  {
    Arena aq = ArenaCreate();
    TuiOpts oq;
    oq.ModelName = SVL("m");
    oq.Color = false;
    Tui tq;
    Tui_InitModel(&tq, &aq, oq);

    AgentHarnessEvent q = {};
    q.Kind = AgentHarnessEventKind::TransientAgentStart;
    TuiBridge_HarnessEvent(&tq, &q);
    q = {};
    q.Kind = AgentHarnessEventKind::TransientStream;
    q.Stream.Kind = StreamEventKind::TextDelta;
    q.Stream.Delta = SVL("first response");
    TuiBridge_HarnessEvent(&tq, &q);

    Message first = {};
    first.Kind = Role::Assistant;
    first.Stop = StopReason::ToolUse;
    SessionRecord firstRecord = {};
    q = AssistantRecordEvent(&firstRecord, &first);
    TuiBridge_HarnessEvent(&tq, &q);

    char args[] = "{\"command\":\"echo original\"}";
    q = {};
    q.Kind = AgentHarnessEventKind::TransientToolStart;
    q.Tool.CallId = SVL("queued-tool");
    q.Tool.Name = SVL("shell");
    q.Tool.ArgumentsJson = StrView{args, (u32)sizeof(args) - 1};
    TuiBridge_HarnessEvent(&tq, &q);

    char resultText[] = "original result";
    ToolResult result = {};
    result.Content = Array_Make<Content>(&aq, 1);
    Array_Push(&result.Content,
               Content_Text(StrView{resultText, (u32)sizeof(resultText) - 1}));
    q = {};
    q.Kind = AgentHarnessEventKind::TransientToolEnd;
    q.Tool.CallId = SVL("queued-tool");
    q.Tool.Result = result;
    TuiBridge_HarnessEvent(&tq, &q);

    memset(args, 'x', sizeof(args) - 1);
    memset(resultText, 'z', sizeof(resultText) - 1);

    q = {};
    q.Kind = AgentHarnessEventKind::TransientStream;
    q.Stream.Kind = StreamEventKind::TextDelta;
    q.Stream.Delta = SVL("second response");
    TuiBridge_HarnessEvent(&tq, &q);
    Message second = {};
    second.Kind = Role::Assistant;
    second.Stop = StopReason::Stop;
    SessionRecord secondRecord = {};
    q = AssistantRecordEvent(&secondRecord, &second);
    TuiBridge_HarnessEvent(&tq, &q);
    q = {};
    q.Kind = AgentHarnessEventKind::TransientAgentEnd;
    TuiBridge_HarnessEvent(&tq, &q);

    CHECK(tq.Model.Entries.Count == 0);
    DrainDisplay(&tq);
    CHECK_ALL(tq.Model.Entries.Count == 4,
              tq.Model.Entries.Data[0].Kind == EntryKind::Assistant,
              tq.Model.Entries.Data[1].Kind == EntryKind::Tool,
              tq.Model.Entries.Data[2].Kind == EntryKind::Assistant,
              tq.Model.Entries.Data[3].Kind == EntryKind::Footer,
              tq.Model.Entries.Data[3].Footer.Tools == 1);
    CHECK_ALL(AnyRow(&aq, &tq, "first response"), AnyRow(&aq, &tq, "echo original"),
              AnyRow(&aq, &tq, "second response"),
              StrView_Eq(StrBuf_View(&tq.Model.Entries.Data[1].Tool.Preview),
                         SVL("original result")),
              tq.State == TuiState::Idle);

    Tui_Stop(&tq);
    ArenaRelease(&aq);
  }

  {
    Arena ab = ArenaCreate();
    TuiOpts ob;
    ob.ModelName = SVL("m");
    ob.Color = true;
    Tui tb;
    Tui_InitModel(&tb, &ab, ob);

    const u32 kBodyLength = 16 * 1024;
    char* body = (char*)ArenaAlloc(&ab, kBodyLength, 1);
    for (u32 i = 0; i < kBodyLength; i++) body[i] = (char)('a' + (i % 26));
    StrView bodyView{body, kBodyLength};

    AgentHarnessEvent text = {};
    text.Kind = AgentHarnessEventKind::TransientStream;
    text.Stream.Kind = StreamEventKind::TextDelta;
    text.Stream.Delta = bodyView;
    TuiBridge_HarnessEvent(&tb, &text);
    CHECK(Tui_AdvanceStream(&tb, 1000));
    CHECK(tb.Model.Entries.Data[0].Text.Content.Length < bodyView.Length);

    Message pacedMessage = {};
    pacedMessage.Kind = Role::Assistant;
    pacedMessage.Stop = StopReason::ToolUse;
    SessionRecord pacedRecord = {};
    AgentHarnessEvent messageEnd = AssistantRecordEvent(&pacedRecord, &pacedMessage);
    TuiBridge_HarnessEvent(&tb, &messageEnd);

    AgentHarnessEvent start = {};
    start.Kind = AgentHarnessEventKind::TransientToolStart;
    start.Tool.CallId = SVL("paced");
    start.Tool.Name = SVL("shell");
    start.Tool.ArgumentsJson = SVL("{\"command\":\"ls\"}");
    TuiBridge_HarnessEvent(&tb, &start);

    u64 armed = 1016;
    for (u64 now = armed; now <= armed + kRevealDeadlineMs; now += 16)
      Tui_AdvanceStream(&tb, now);
    CHECK_ALL(tb.Model.Entries.Count == 2,
              tb.Model.Entries.Data[1].Kind == EntryKind::Tool,
              tb.Model.Entries.Data[0].Text.Content.Length == bodyView.Length,
              memcmp(tb.Model.Entries.Data[0].Text.Content.Data, bodyView.Data,
                     bodyView.Length) == 0);

    Tui_Stop(&tb);
    ArenaRelease(&ab);
  }

  {
    Arena a4 = ArenaCreate();
    TuiOpts o4;
    o4.ModelName = SVL("m");
    o4.Color = true;
    Tui t4;
    Tui_InitModel(&t4, &a4, o4);

    AgentHarnessEvent start = {};
    start.Kind = AgentHarnessEventKind::TransientToolStart;
    start.Tool.CallId = SVL("long");
    start.Tool.Name = SVL("shell");
    start.Tool.ArgumentsJson = SVL("{\"command\":\"long-output\"}");
    TuiBridge_HarnessEvent(&t4, &start);

    char output[1700];
    for (u32 i = 0; i < sizeof(output); i++) output[i] = (i == 20) ? '\x1b' : 'x';
    ToolResult longResult = {};
    longResult.Content = Array_Make<Content>(&a4, 1);
    Array_Push(&longResult.Content, Content_Text(StrView{output, (u32)sizeof(output)}));

    AgentHarnessEvent end = {};
    end.Kind = AgentHarnessEventKind::TransientToolEnd;
    end.Tool.CallId = SVL("long");
    end.Tool.Result = longResult;
    TuiBridge_HarnessEvent(&t4, &end);
    DrainDisplay(&t4);

    CHECK_ALL(
        t4.Model.Entries.Count == 1,
        t4.Model.Entries.Data[0].Tool.Preview.Length == 1500,
        !StrView_Contains(StrBuf_View(&t4.Model.Entries.Data[0].Tool.Preview), "\x1b"));

    Tui_Stop(&t4);
    ArenaRelease(&a4);
  }

  {
    Arena a5 = ArenaCreate();
    TuiOpts o5;
    o5.ModelName = SVL("m");
    o5.Color = true;
    Tui t5;
    Tui_InitModel(&t5, &a5, o5);
    LineModel_AddNotice(&t5.Model, EntryKind::Info, SVL("first row\ncontent row"));
    u64 noticeId = t5.Model.Entries.Data[0].Id;
    Tui_ComposeFrame(&t5, 20, 8);

    Feed(&t5, "\x1b[<35;2;1M");
    CHECK(t5.HoveredEntryId == noticeId);
    Feed(&t5, "\x1b[<35;2;2M");
    CHECK(t5.HoveredEntryId == 0);

    t5.Follow = true;
    Feed(&t5, "\x1b[<0;2;2M\x1b[<0;2;2m");
    CHECK(t5.Follow);
    Feed(&t5, "\x1b[<0;2;1M\x1b[<32;2;2M\x1b[<32;2;1M\x1b[<0;2;1m");
    CHECK_ALL(!LineModel_IsEntryCollapsed(&t5.Model, noticeId), !t5.Follow);
    t5.Follow = true;
    Feed(&t5, "\x1b[<0;2;1M\x1b[<0;2;1m");
    CHECK_ALL(LineModel_IsEntryCollapsed(&t5.Model, noticeId), t5.Follow);

    Tui_Stop(&t5);
    ArenaRelease(&a5);
  }

  {
    Arena ac = ArenaCreate();
    TuiOpts oc;
    oc.ModelName = SVL("m");
    oc.Color = false;
    Tui tc;
    Tui_InitModel(&tc, &ac, oc);
    LineModel_AddNotice(&tc.Model, EntryKind::Info, SVL("click target"));
    u64 targetId = tc.Model.Entries.Data[0].Id;
    LineModel_BeginAssistant(&tc.Model);
    LineModel_AppendAssistant(&tc.Model, SVL("stream"));
    Tui_ComposeFrame(&tc, 20, 12);

    Feed(&tc, "\x1b[<0;2;1M");
    u64 pressedRevision = tc.TranscriptSelectionRevision;
    LineModel_AppendAssistant(&tc.Model, SVL(" update"));
    CHECK(LineModel_DisplayRevision(&tc.Model) == pressedRevision);
    Tui_ComposeFrame(&tc, 20, 12);
    CHECK_ALL(tc.TranscriptDragging,
              tc.PressedEntryId == targetId);
    Feed(&tc, "\x1b[<0;2;1m");
    CHECK_ALL(LineModel_IsEntryCollapsed(&tc.Model, targetId), tc.Follow);

    Feed(&tc, "\x1b[<0;4;3M\x1b[<32;9;3M\x1b[<0;9;3m");
    CHECK(tc.TranscriptSelectionRevision != 0);
    LineModel_AppendAssistant(&tc.Model, SVL(" more"));
    Tui_ComposeFrame(&tc, 20, 12);
    CHECK(tc.TranscriptSelectionRevision != 0);
    Feed(&tc, "\x03");
    CHECK(StrView_Eq(StrBuf_View(&tc.ClipboardRaw), SVL("stream")));

    Tui_Stop(&tc);
    ArenaRelease(&ac);
  }

  {
    Arena aw = ArenaCreate();
    TuiOpts ow;
    ow.ModelName = SVL("m");
    ow.Color = false;
    Tui tw;
    Tui_InitModel(&tw, &aw, ow);
    LineModel_BeginAssistant(&tw.Model);
    LineModel_AppendAssistant(&tw.Model, SVL("stream"));
    Tui_ComposeFrame(&tw, 20, 12);
    Feed(&tw, "\x1b[<0;11;1M\x1b[<32;13;1M\x1b[<0;13;1m");
    u64 whitespaceRevision = tw.TranscriptSelectionRevision;
    CHECK(whitespaceRevision != 0);
    LineModel_AppendAssistant(&tw.Model, SVL(" more"));
    CHECK(LineModel_DisplayRevision(&tw.Model) == whitespaceRevision);
    Tui_ComposeFrame(&tw, 20, 12);
    CHECK(tw.TranscriptSelectionRevision == 0);
    Tui_Stop(&tw);
    ArenaRelease(&aw);
  }

  {
    Arena a6 = ArenaCreate();
    TuiOpts o6;
    o6.ModelName = SVL("m");
    o6.Color = true;
    Tui t6;
    Tui_InitModel(&t6, &a6, o6);
    LineModel_AddTool(&t6.Model, SVL("early"), SVL("shell"), SVL("{\"command\":\"echo\"}"));
    u64 toolId = t6.Model.Entries.Data[0].Id;
    CHECK(LineModel_ToggleEntry(&t6.Model, toolId));
    for (u32 i = 0; i < 12; i++)
      LineModel_AddNotice(&t6.Model, EntryKind::Info, SVL("later"));
    u64 completionAnchorId = t6.Model.Entries.Data[6].Id;
    u32 completionAnchorRow = 0;
    CHECK(
        LineModel_FindEntryRows(&t6.Model, completionAnchorId, &completionAnchorRow, nullptr));
    t6.Top = completionAnchorRow;
    t6.LastTop = completionAnchorRow;
    t6.LastPaneH = 4;
    t6.Follow = false;

    ToolResult inserted = {};
    inserted.Content = Array_Make<Content>(&a6, 1);
    Array_Push(&inserted.Content, Content_Text(SVL("preview one\npreview two")));
    AgentHarnessEvent finish = {};
    finish.Kind = AgentHarnessEventKind::TransientToolEnd;
    finish.Tool.CallId = SVL("early");
    finish.Tool.Result = inserted;
    TuiBridge_HarnessEvent(&t6, &finish);
    DrainDisplay(&t6);
    CHECK(LineModel_RowEntryId(&t6.Model, t6.Top) == completionAnchorId);

    Tui_Stop(&t6);
    ArenaRelease(&a6);
  }

  {
    Arena au = ArenaCreate();
    TuiOpts ou;
    ou.ModelName = SVL("m");
    Tui tu;
    Tui_InitModel(&tu, &au, ou);

    AgentHarnessEvent start = {};
    start.Kind = AgentHarnessEventKind::TransientToolStart;
    start.Tool.CallId = SVL("streaming-shell");
    start.Tool.Name = SVL("shell");
    start.Tool.ArgumentsJson = SVL("{\"command\":\"echo\"}");
    TuiBridge_HarnessEvent(&tu, &start);

    ToolResult partial = {};
    partial.Content = Array_Make<Content>(&au, 1);
    Array_Push(&partial.Content, Content_Text(SVL("partial output")));
    AgentHarnessEvent update = {};
    update.Kind = AgentHarnessEventKind::TransientToolUpdate;
    update.Tool.CallId = SVL("streaming-shell");
    update.Tool.Result = partial;
    for (u32 i = 0; i < 100; i++) TuiBridge_HarnessEvent(&tu, &update);
    CHECK_ALL(QueuedDisplayCount(&tu) == 2,
              tu.ToolUpdateMem.Used <= 1536);
    DrainDisplay(&tu);
    CHECK_ALL(tu.Model.Entries.Count == 1,
              !tu.Model.Entries.Data[0].Tool.Done,
              StrView_Contains(
                  StrBuf_View(&tu.Model.Entries.Data[0].Tool.Preview),
                  "partial output"));
    for (u32 i = 0; i < 10; i++) {
      TuiBridge_HarnessEvent(&tu, &update);
      DrainDisplay(&tu);
    }
    CHECK(tu.ToolUpdateMem.Used <= 1536);

    ToolResult complete = {};
    complete.Content = Array_Make<Content>(&au, 1);
    Array_Push(&complete.Content, Content_Text(SVL("final output")));
    AgentHarnessEvent finish = {};
    finish.Kind = AgentHarnessEventKind::TransientToolEnd;
    finish.Tool.CallId = SVL("streaming-shell");
    finish.Tool.Result = complete;
    TuiBridge_HarnessEvent(&tu, &finish);
    TuiBridge_HarnessEvent(&tu, &finish);
    DrainDisplay(&tu);
    CHECK_ALL(tu.Model.Entries.Data[0].Tool.Done,
              StrView_Contains(
                  StrBuf_View(&tu.Model.Entries.Data[0].Tool.Preview),
                  "final output"));

    AgentHarnessEvent longUpdate = update;
    longUpdate.Tool.CallId = SVL("long-running-shell");
    TuiBridge_HarnessEvent(&tu, &longUpdate);
    DrainDisplay(&tu);
    for (u32 i = 0; i < 10; i++) {
      TuiBridge_HarnessEvent(&tu, &update);
      DrainDisplay(&tu);
      TuiBridge_HarnessEvent(&tu, &finish);
      DrainDisplay(&tu);
    }
    CHECK(tu.ToolUpdateMem.Used <= (64u << 10));

    Tui_Stop(&tu);
    ArenaRelease(&au);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = true;
    Tui ts;
    Tui_InitModel(&ts, &as, os);

    Feed(&ts, "abcdef");
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;5;10M\x1b[<32;8;10M\x1b[<0;8;10m");
    CHECK_ALL(LineEdit_HasSelection(&ts.Edit),
              StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("bcd")));
    Tui_ComposeFrame(&ts, 20, 12);
    u16 composerTop = ComposerTop(&ts);
    CHECK_ALL(Screen_BackAt(&ts.Scr, 4, composerTop).St.Bg == ts.Theme.SelectBg,
              Screen_BackAt(&ts.Scr, 6, composerTop).St.Bg == ts.Theme.SelectBg,
              Screen_BackAt(&ts.Scr, 3, composerTop).St.Bg != ts.Theme.SelectBg);

    Feed(&ts, "\x1b[<0;6;10M\x1b[<0;6;10m");
    CHECK_ALL(LineEdit_Cursor(&ts.Edit) == 2, !LineEdit_HasSelection(&ts.Edit));

    LineEdit_Clear(&ts.Edit);
    Feed(&ts, "one two");
    Feed(&ts, "\x1b[1;6D");
    CHECK(StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("two")));
    Feed(&ts, "\x1b[D");
    CHECK_ALL(!LineEdit_HasSelection(&ts.Edit), LineEdit_Cursor(&ts.Edit) == 4);
    Feed(&ts, "\x1b[1;2C");
    CHECK(StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("t")));

    LineEdit_Clear(&ts.Edit);
    Feed(&ts, "ab\ncde");
    Feed(&ts, "\x1b[1;2A");
    CHECK(StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("\ncde")));
    Tui_ComposeFrame(&ts, 20, 12);
    CHECK(Screen_BackAt(&ts.Scr, 5, ComposerTop(&ts)).St.Bg == ts.Theme.SelectBg);
    Feed(&ts, "\x1b[1;2B");
    CHECK(!LineEdit_HasSelection(&ts.Edit));
    Feed(&ts, "\x1b[1;2H");
    CHECK(StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("cde")));
    Feed(&ts, "\x1b[1;2D");
    CHECK(StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("\ncde")));
    Feed(&ts, "\x1b[1;2C");
    CHECK(StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("cde")));
    Feed(&ts, "\x1b[1;2F");
    CHECK(!LineEdit_HasSelection(&ts.Edit));

    LineEdit_Clear(&ts.Edit);
    Feed(&ts, "hello");
    Feed(&ts, "\x1b[1;6D");
    Feed(&ts, "z");
    CHECK(StrView_Eq(LineEdit_Text(&ts.Edit), SVL("z")));
    Feed(&ts, "\x1b[1;2D");
    Feed(&ts, "\x1b[200~paste\ntext\x1b[201~");
    CHECK(StrView_Eq(LineEdit_Text(&ts.Edit), SVL("paste\ntext")));

    Feed(&ts, "\x1b[1;6D");
    ts.AgentRunning = true;
    ts.AbortFlag = 0;
    Feed(&ts, "\x03");
    CHECK_ALL(ts.AbortFlag == 0,
              StrView_Eq(StrBuf_View(&ts.ClipboardRaw), SVL("text")),
              StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("text")),
              StrView_Eq(LineEdit_Text(&ts.Edit), SVL("paste\ntext")));

    LineEdit_Clear(&ts.Edit);
    Feed(&ts, "0\n1\n2\n3\n4\n5\n6\n7\n8\n9");
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;4;5M");
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<32;5;10M\x1b[<0;5;10m");
    CHECK(StrView_Eq(LineEdit_SelectedText(&ts.Edit), SVL("4\n5\n6\n7\n8\n9")));

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    Feed(&ts, "a\xcc\x81" "b");
    Feed(&ts, "\x1b[1;2D");
    Tui_ComposeFrame(&ts, 20, 12);
    CHECK((Screen_BackAt(&ts.Scr, 5, ComposerTop(&ts)).St.Attr &
           ATTR_UNDERLINE) != 0);
    CHECK((Screen_BackAt(&ts.Scr, 4, ComposerTop(&ts)).St.Attr &
           ATTR_UNDERLINE) == 0);

    LineEdit_Clear(&ts.Edit);
    LineModel_BeginAssistant(&ts.Model);
    LineModel_AppendAssistant(&ts.Model, SVL("[link](https://example.com)"));
    LineModel_EndAssistant(&ts.Model);
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;5;1M\x1b[<32;8;1M\x1b[<0;8;1m");
    Tui_ComposeFrame(&ts, 20, 12);
    Style selectedLink = Screen_BackAt(&ts.Scr, 4, 0).St;
    CHECK((selectedLink.Attr & ATTR_UNDERLINE) != 0);
    CHECK((selectedLink.Attr & ATTR_REVERSE) != 0);
    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = true;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    LineModel_AddNotice(&ts.Model, EntryKind::Info, SVL("alpha\nbravo\ncharlie"));
    Tui_ComposeFrame(&ts, 20, 12);

    Feed(&ts, "\x1b[<0;4;1M\x1b[<32;6;3M\x1b[<0;6;3m");
    CHECK_ALL(ts.TranscriptSelectionRevision != 0, !ts.Follow);
    Tui_ComposeFrame(&ts, 20, 12);
    CHECK_ALL(Screen_BackAt(&ts.Scr, 3, 0).St.Bg == ts.Theme.SelectBg,
              Screen_BackAt(&ts.Scr, 0, 1).St.Bg != ts.Theme.SelectBg,
              Screen_BackAt(&ts.Scr, 3, 1).St.Bg == ts.Theme.SelectBg,
              Screen_BackAt(&ts.Scr, 4, 2).St.Bg == ts.Theme.SelectBg,
              Screen_BackAt(&ts.Scr, 5, 2).St.Bg == ts.Theme.SelectBg,
              Screen_BackAt(&ts.Scr, 6, 2).St.Bg != ts.Theme.SelectBg);

    ts.AgentRunning = true;
    ts.AbortFlag = 0;
    Feed(&ts, "\x03");
    CHECK_ALL(ts.AbortFlag == 0,
              StrView_Eq(StrBuf_View(&ts.ClipboardRaw),
                         SVL("alpha\nbravo\ncha")),
              ts.TranscriptSelectionRevision != 0);

    Feed(&ts, "\x1b[<0;6;3M\x1b[<32;4;1M\x1b[<0;4;1m");
    Feed(&ts, "\x03");
    CHECK(StrView_Eq(StrBuf_View(&ts.ClipboardRaw), SVL("alpha\nbravo\ncha")));

    Feed(&ts, "\x1b[<0;4;1M\x1b[<32;5;1M\x1b[<32;4;1M\x1b[<0;4;1m");
    CHECK(ts.TranscriptSelectionRevision == 0);
    ts.AbortFlag = 0;
    Feed(&ts, "\x03");
    CHECK(ts.AbortFlag == 1);

    ts.AbortFlag = 0;
    Feed(&ts, "x");
    CHECK_ALL(ts.TranscriptSelectionRevision == 0,
              StrView_Eq(LineEdit_Text(&ts.Edit), SVL("x")));
    Feed(&ts, "\x1b[1;2D");
    CHECK(LineEdit_HasSelection(&ts.Edit));
    Feed(&ts, "\x1b[<0;4;1M\x1b[<32;5;2M\x1b[<0;5;2m");
    CHECK_ALL(ts.TranscriptSelectionRevision != 0,
              !LineEdit_HasSelection(&ts.Edit));
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;4;10M\x1b[<32;5;10M\x1b[<0;5;10m");
    CHECK_ALL(LineEdit_HasSelection(&ts.Edit),
              ts.TranscriptSelectionRevision == 0);

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    LineModel_AddNotice(&ts.Model, EntryKind::Info, SVL("alpha\nbravo"));
    Tui_ComposeFrame(&ts, 20, 12);
    CHECK(ts.LastPaneH > LineModel_Count(&ts.Model));

    Feed(&ts, "\x1b[<0;20;5M\x1b[<32;4;1M\x1b[<0;4;1m\x03");
    CHECK(StrView_Eq(StrBuf_View(&ts.ClipboardRaw), SVL("alpha\nbravo")));

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    LineModel_AddNotice(&ts.Model, EntryKind::Info, SVL("abcdefghijklmnop"));
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;4;1M\x1b[<32;19;1M\x1b[<0;19;1m\x03");
    CHECK(StrView_Eq(StrBuf_View(&ts.ClipboardRaw), SVL("abcdefghijklmnop")));
    Feed(&ts, "\x1b[<0;19;1M\x1b[<32;4;1M\x1b[<0;4;1m\x03");
    CHECK(StrView_Eq(StrBuf_View(&ts.ClipboardRaw), SVL("abcdefghijklmnop")));
    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    LineModel_AddNotice(&ts.Model, EntryKind::Info, SVL("wide \xe5\xa5\xbdx"));
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;10;1M\x1b[<32;9;1M\x1b[<0;9;1m\x03");
    CHECK(StrView_Eq(StrBuf_View(&ts.ClipboardRaw), SVL("\xe5\xa5\xbd")));
    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("model-chrome");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    LineModel_AddUser(&ts.Model, SVL("copy me\nnext"), 1000);
    Tui_ComposeFrame(&ts, 20, 12);
    CHECK(StrView_Eq(DragAndCopy(&ts, 1, 1, 20, 3), SVL("copy me\nnext")));
    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    Tui* ts = ArenaPushStruct(&as, Tui);
    InitHeadlessTui(ts, &as, false);
    LineModel_AddTool(&ts->Model, SVL("copy-tool"), SVL("shell"),
                      SVL("{\"command\":\"echo hi\"}"), 1000);
    CHECK(LineModel_FinishTool(&ts->Model, SVL("copy-tool"), SVL("result"),
                               SVL("hidden preview"), false, 3500));
    LineModel_AddNotice(&ts->Model, EntryKind::Info, SVL("after"));
    Tui_ComposeFrame(ts, 40, 12);
    StrView copied = DragAndCopy(ts, 1, 1, 40, 1);
    CHECK_ALL(StrView_Contains(copied, "echo hi"),
              !StrView_Contains(copied, "\xe2\x80\xa6"),
              !StrView_Contains(copied, "2.5s"),
              !StrView_Contains(copied, "\xe2\x80\xa2"));
    Tui_Stop(ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    Tui* ts = ArenaPushStruct(&as, Tui);
    InitHeadlessTui(ts, &as, true);
    LineModel_BeginAssistant(&ts->Model);
    LineModel_AppendAssistant(
        &ts->Model,
        SVL("```cpp\nint main() {\n\n  return 0;\n}\n```\n\n> quoted text\n\n---\n\n"
            "| Name | Value |\n| --- | --- |\n| foo | 42 |\n"));
    LineModel_EndAssistant(&ts->Model);
    TurnStats stats = {};
    stats.DurationMs = 1200;
    stats.InputTokens = 100;
    stats.OutputTokens = 50;
    LineModel_AddFooter(&ts->Model, stats);
    Tui_ComposeFrame(ts, 50, 24);
    StrView copied = DragAndCopy(ts, 1, 1, 50, LineModel_Count(&ts->Model));
    CHECK(StrView_Eq(copied,
                     SVL("int main() {\n\n  return 0;\n}\n\nquoted text\n\nName\tValue\nfoo\t42")));
    Tui_ComposeFrame(ts, 50, 24);
    CHECK_ALL(Screen_BackAt(&ts->Scr, 0, 1).St.Bg != ts->Theme.SelectBg,
              Screen_BackAt(&ts->Scr, 3, 1).St.Bg != ts->Theme.SelectBg,
              Screen_BackAt(&ts->Scr, 5, 1).St.Bg == ts->Theme.SelectBg);
    Tui_Stop(ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    Tui* ts = ArenaPushStruct(&as, Tui);
    InitHeadlessTui(ts, &as, false);
    LineModel_AddTool(&ts->Model, SVL("t1"), SVL("shell"), SVL("{\"command\":\"ls\"}"));
    CHECK(LineModel_FinishTool(&ts->Model, SVL("t1"), SVL("a\nb"), SVL("line1\nline2"), false));
    CHECK(LineModel_ToggleEntry(&ts->Model, ts->Model.Entries.Data[0].Id));
    LineModel_AddThinking(&ts->Model, SVL("step one\nstep two"), 2000);
    CHECK(LineModel_ToggleEntry(&ts->Model, ts->Model.Entries.Data[1].Id));
    Tui_ComposeFrame(ts, 40, 16);
    StrView copied = DragAndCopy(ts, 1, 2, 40, LineModel_Count(&ts->Model));
    CHECK_ALL(StrView_Contains(copied, "line1\nline2"),
              StrView_Contains(copied, "step one\nstep two"),
              !StrView_Contains(copied, "\xe2\x94\x82"),
              !StrView_Contains(copied, "\xe2\x94\x94"));
    Tui_Stop(ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    Tui* ts = ArenaPushStruct(&as, Tui);
    InitHeadlessTui(ts, &as, false);
    LineModel_BeginAssistant(&ts->Model);
    LineModel_AppendAssistant(
        &ts->Model,
        SVL("hello world wrapped line\n\nhttps://example.com/very/long/path\n\n1. first item wraps here\n2. second item"));
    LineModel_EndAssistant(&ts->Model);
    Tui_ComposeFrame(ts, 18, 20);
    CHECK(StrView_Eq(
        DragAndCopy(ts, 1, 1, 18, LineModel_Count(&ts->Model)),
        SVL("hello world wrapped line\n\nhttps://example.com/very/long/path\n\n1. first item wraps here\n2. second item")));
    Tui_Stop(ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    Tui* ts = ArenaPushStruct(&as, Tui);
    InitHeadlessTui(ts, &as, false);
    LineModel_AddUser(&ts->Model, SVL("hello"), 1000);
    Tui_ComposeFrame(ts, 20, 12);
    CHECK_ALL(DragAndCopy(ts, 1, 1, 3, 1).Length == 0, !ts->CopyNoticeActive);
    CHECK_ALL(DragAndCopy(ts, 1, 2, 15, 2).Length == 0, !ts->CopyNoticeActive);
    Tui_Stop(ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = true;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    Feed(&ts, "copy");
    Feed(&ts, "\x1b[1;6D");
    Feed(&ts, "\x03");
    CHECK_ALL(ts.CopyNoticeActive, ts.CopyNoticeChars == 4,
              ts.CopyNoticeExpiryMs == 0);

    Tui_ComposeFrame(&ts, 20, 12, 100000);
    u16 statusY = (u16)(ts.Scr.Rows - 1);
    CHECK_ALL(ts.CopyNoticeExpiryMs == 101500,
              ScreenRowContains(&ts, statusY, "copied 4 chars"),
              !ScreenRowContains(&ts, statusY, "auto"),
              Screen_BackAt(&ts.Scr, 1, statusY).Ch == 'c',
              Screen_BackAt(&ts.Scr, 1, statusY).St.Fg == ts.Theme.Ok);

    Tui_ComposeFrame(&ts, 20, 12, 101499);
    CHECK_ALL(ts.CopyNoticeActive,
              ScreenRowContains(&ts, statusY, "copied 4 chars"));
    Tui_ComposeFrame(&ts, 20, 12, 101500);
    CHECK_ALL(!ts.CopyNoticeActive, ts.CopyNoticeChars == 0,
              ts.CopyNoticeExpiryMs == 0,
              ScreenRowContains(&ts, statusY, "auto"),
              !ScreenRowContains(&ts, statusY, "copied"));

    ts.State = TuiState::Streaming;
    Tui_ComposeFrame(&ts, 20, 12, 101600);
    CHECK_ALL(ScreenRowContains(&ts, statusY, "responding"),
              Screen_BackAt(&ts.Scr, 1, statusY).St.Fg == ts.Theme.FgSoft,
              Screen_BackAt(&ts.Scr, 3, statusY).St.Fg == ts.Theme.Muted);
    ts.State = TuiState::Idle;
    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    Feed(&ts, "copy");
    Feed(&ts, "\x1b[1;6D");
    Feed(&ts, "\x03");
    Tui_ComposeFrame(&ts, 20, 12, 100000);
    CHECK(ts.CopyNoticeActive);

    Feed(&ts, "\x1b[<35;6;6M");
    CHECK(ts.CopyNoticeActive);

    Feed(&ts, "x");
    u16 statusY = (u16)(ts.Scr.Rows - 1);
    CHECK(!ts.CopyNoticeActive);
    Tui_ComposeFrame(&ts, 20, 12, 100010);
    CHECK_ALL(ScreenRowContains(&ts, statusY, "auto"),
              !ScreenRowContains(&ts, statusY, "copied"));

    ts.AgentRunning = true;
    ts.AbortFlag = 0;
    Feed(&ts, "\x03");
    CHECK_ALL(ts.AbortFlag == 1, !ts.CopyNoticeActive);
    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    LineModel_AddNotice(&ts.Model, EntryKind::Info, SVL("wide \xe5\xa5\xbdx"));
    Tui_ComposeFrame(&ts, 20, 12, 100000);
    Feed(&ts, "\x1b[<0;10;1M\x1b[<32;9;1M\x1b[<0;9;1m\x03");
    CHECK_ALL(ts.ClipboardRaw.Length == 3, ts.CopyNoticeChars == 1);
    Tui_ComposeFrame(&ts, 20, 12, 100010);
    CHECK(ScreenRowContains(&ts, (u16)(ts.Scr.Rows - 1), "copied 1 char"));
    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    for (u32 i = 0; i < 30; i++)
      LineModel_AddNotice(&ts.Model, EntryKind::Info, SVL("scroll row"));
    Tui_ComposeFrame(&ts, 20, 12);
    ts.Follow = false;
    ts.Top = 10;
    Tui_ComposeFrame(&ts, 20, 12);

    Feed(&ts, "\x1b[<0;4;4M\x1b[<32;5;7M");
    CHECK(ts.TranscriptSelectionRevision != 0);
    u32 top = ts.Top;
    u32 focus = ts.TranscriptFocusRow;
    Tui_ComposeFrame(&ts, 20, 12, 1000);
    CHECK(ts.Top == top + 1);
    Tui_ComposeFrame(&ts, 20, 12, 1020);
    CHECK(ts.Top == top + 1);
    Tui_ComposeFrame(&ts, 20, 12, 1050);
    CHECK_ALL(ts.Top == top + 2, ts.TranscriptFocusRow > focus, !ts.Follow);
    Feed(&ts, "\x1b[<32;5;1M");
    Tui_ComposeFrame(&ts, 20, 12, 1060);
    CHECK(ts.Top == top + 1);
    Feed(&ts, "\x1b[<0;5;1m");

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    LineModel_AddNotice(&ts.Model, EntryKind::Info, SVL("one\ntwo"));
    Tui_ComposeFrame(&ts, 20, 12);
    Feed(&ts, "\x1b[<0;5;1M\x1b[<32;6;2M\x1b[<0;6;2m");
    CHECK(ts.TranscriptSelectionRevision != 0);
    LineModel_AddNotice(&ts.Model, EntryKind::Info, SVL("changed"));
    Tui_ComposeFrame(&ts, 20, 12);
    CHECK(ts.TranscriptSelectionRevision == 0);

    Feed(&ts, "\x1b[<0;5;1M\x1b[<32;6;2M\x1b[<0;6;2m");
    CHECK(ts.TranscriptSelectionRevision != 0);
    Tui_ComposeFrame(&ts, 20, 13);
    CHECK(ts.TranscriptSelectionRevision == 0);

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    Feed(&ts, "keep");
    ts.AgentRunning = true;
    Feed(&ts, "\x03");
    CHECK_ALL(ts.AbortFlag == 1,
              StrView_Eq(LineEdit_Text(&ts.Edit), SVL("keep")), !ts.Quit);

    ts.AgentRunning = false;
    ts.AbortFlag = 0;
    Feed(&ts, "\x03");
    CHECK_ALL(LineEdit_Empty(&ts.Edit), !ts.Quit);
    Feed(&ts, "\x03");
    CHECK_ALL(ts.Quit, ts.Stop);

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui ts;
    Tui_InitModel(&ts, &as, os);
    Feed(&ts, "copy");
    Feed(&ts, "\x1b[1;6D");
    Feed(&ts, "\x03\x04");
    CHECK_ALL(ts.Stop, StrView_Eq(StrBuf_View(&ts.ClipboardRaw), SVL("copy")));

    struct ClipboardCapture {
      StrBuf Bytes;
      u32 Writes;
    };
    ClipboardCapture capture = {};
    capture.Bytes = StrBuf_Make(&as, 64);
    auto captureWrite = [](void* user, const char* data, u32 n) {
      ClipboardCapture* cap = (ClipboardCapture*)user;
      StrBuf_Append(&cap->Bytes, StrView{data, n});
      cap->Writes++;
    };
    CHECK(Tui_TestDrainShutdown(&ts, captureWrite, &capture));
    CHECK_ALL(capture.Writes == 1,
              StrView_Eq(StrBuf_View(&capture.Bytes),
                         SVL("\x1b]52;c;Y29weQ==\x07")),
              ts.ClipboardRaw.Length == 0);
    CHECK(Tui_TestDrainShutdown(&ts, captureWrite, &capture));
    CHECK(capture.Writes == 1);

    Tui_Stop(&ts);
    ArenaRelease(&as);
  }

  {
    Arena as = ArenaCreate();
    TuiOpts os;
    os.ModelName = SVL("m");
    os.Color = false;
    Tui* ts = ArenaPushStruct(&as, Tui);
    Tui_InitModel(ts, &as, os);
    LineModel_AddNotice(&ts->Model, EntryKind::Info, SVL("alpha\nbravo"));
    Tui_ComposeFrame(ts, 20, 12);

    ts->AgentRunning = true;
    ts->AbortFlag = 0;
    Feed(ts, "draft");
    Feed(ts, "\x1b[99;9u");
    CHECK_ALL(ts->AbortFlag == 0, !ts->Stop, ts->ClipboardRaw.Length == 0,
              !ts->CopyNoticeActive, StrView_Eq(LineEdit_Text(&ts->Edit), SVL("draft")));

    Feed(ts, "\x1b[1;6D");
    Feed(ts, "\x1b[99;9u");
    CHECK_ALL(ts->AbortFlag == 0, ts->CopyNoticeActive, ts->CopyNoticeChars == 5,
              StrView_Eq(StrBuf_View(&ts->ClipboardRaw), SVL("draft")),
              StrView_Eq(LineEdit_Text(&ts->Edit), SVL("draft")));

    StrBuf_Clear(&ts->ClipboardRaw);
    Feed(ts, "\x1b[<0;4;1M\x1b[<32;8;1M\x1b[<0;8;1m");
#if defined(__APPLE__)
    CHECK_ALL(ts->CopyNoticeActive, ts->CopyNoticeChars == 5,
              StrView_Eq(StrBuf_View(&ts->ClipboardRaw), SVL("alpha")));
    StrBuf_Clear(&ts->ClipboardRaw);
#endif
    Feed(ts, "\x1b[99;9u");
    CHECK_ALL(ts->AbortFlag == 0, ts->CopyNoticeActive,
              StrView_Eq(StrBuf_View(&ts->ClipboardRaw), SVL("alpha")));

#if defined(__APPLE__)
    StrBuf_Clear(&ts->ClipboardRaw);
    Feed(ts, "\x1b[<0;4;10M\x1b[<32;7;10M\x1b[<0;7;10m");
    CHECK_ALL(ts->CopyNoticeActive,
              StrView_Eq(StrBuf_View(&ts->ClipboardRaw), SVL("dra")));
    StrBuf_Clear(&ts->ClipboardRaw);
    Feed(ts, "\x1b[<0;4;10M\x1b[<0;4;10m");
    CHECK_ALL(!ts->CopyNoticeActive, ts->ClipboardRaw.Length == 0);
#endif

    Tui_Stop(ts);
    ArenaRelease(&as);
  }

  {
    Arena am = ArenaCreate();
    TuiOpts om;
    om.ModelName = SVL("old-model");
    om.Color = false;
    Tui tm;
    Tui_InitModel(&tm, &am, om);

    StrView options[] = {SVL("first"), SVL("second"), SVL("third")};
    Tui_ComposeFrame(&tm, 20, 12);
    UiEvent dragStart = {};
    dragStart.Kind = UiEventKind::MouseDown;
    dragStart.X = 3;
    dragStart.Y = ComposerTop(&tm);
    CHECK(Ui_Dispatch(&tm.Ui, dragStart));
    CHECK_ALL(tm.InputUi.Dragging, tm.Ui.Captured != 0);
    CHECK(Tui_BeginSelection(&tm, SVL("Choose"), options, 3));
    CHECK_ALL(!tm.InputUi.Dragging, tm.Ui.Captured == 0);
    CHECK(Tui_GetModalResult(&tm, nullptr, nullptr) == TuiModalResult::Pending);
    Feed(&tm, "\x1b[B\x1b[B\r");
    u32 selected = 0;
    TuiModalResult result = Tui_GetModalResult(&tm, &selected, nullptr);
    CHECK_ALL(result == TuiModalResult::Confirmed, selected == 2,
              LineEdit_Empty(&tm.Edit));

    StrView filterOptions[] = {
        SVL("Alpha"), SVL("Beta"), SVL("Alphabet soup"), SVL("Gamma")};
    CHECK(Tui_BeginSelection(&tm, SVL("Filter"), filterOptions, 4));
    Feed(&tm, "PH");
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tm.ModalEdit), SVL("PH")),
              Tui_GetModalResult(&tm, nullptr, nullptr) ==
                  TuiModalResult::Pending);
    Tui_ComposeFrame(&tm, 40, 14);
    CHECK_ALL(ScreenContains(&tm, "PH"), ScreenContains(&tm, "Alpha"),
              ScreenContains(&tm, "Alphabet soup"),
              !ScreenContains(&tm, "Beta"), !tm.Scr.CursorVisible);
    Feed(&tm, "\x1b[B\r");
    result = Tui_GetModalResult(&tm, &selected, nullptr);
    CHECK_ALL(result == TuiModalResult::Confirmed, selected == 2);

    CHECK(Tui_BeginSelection(&tm, SVL("Filter"), filterOptions, 4));
    Feed(&tm, "be\x7f");
    CHECK_ALL(Tui_GetModalResult(&tm, nullptr, nullptr) ==
                  TuiModalResult::Pending,
              StrView_Eq(LineEdit_Text(&tm.ModalEdit), SVL("b")));
    Feed(&tm, "\x7f");
    CHECK_ALL(Tui_GetModalResult(&tm, nullptr, nullptr) ==
                  TuiModalResult::Pending,
              LineEdit_Empty(&tm.ModalEdit));
    Feed(&tm, "\x7f");
    CHECK(Tui_GetModalResult(&tm, nullptr, nullptr) == TuiModalResult::Back);

    CHECK(Tui_BeginSelection(&tm, SVL("Filter"), filterOptions, 4));
    Feed(&tm, "zzz\r");
    CHECK(Tui_GetModalResult(&tm, nullptr, nullptr) ==
          TuiModalResult::Pending);
    Tui_ComposeFrame(&tm, 40, 14);
    CHECK_ALL(ScreenContains(&tm, "No matching options"),
              !tm.Scr.CursorVisible);
    Feed(&tm, "\x1b");

    CHECK(Tui_BeginSelection(&tm, SVL("Cancel"), options, 3, 1));
    Feed(&tm, "\x1b");
    CHECK(Tui_GetModalResult(&tm, nullptr, nullptr) == TuiModalResult::Cancelled);

    CHECK(Tui_BeginSelection(&tm, SVL("Back"), options, 3, 1));
    Feed(&tm, "\x7f");
    CHECK(Tui_GetModalResult(&tm, nullptr, nullptr) == TuiModalResult::Back);

    CHECK(Tui_BeginTextEntry(&tm, SVL("Model"), SVL("Enter model ID")));
    Feed(&tm, "claude-manual\r");
    StrView entered = {};
    result = Tui_GetModalResult(&tm, nullptr, &entered, &am);
    CHECK_ALL(result == TuiModalResult::Confirmed,
              StrView_Eq(entered, SVL("claude-manual")));

    CHECK(Tui_BeginTextEntry(&tm, SVL("Model"), SVL("Enter model ID"),
                             SVL("x")));
    Feed(&tm, "\x7f");
    CHECK_ALL(Tui_GetModalResult(&tm, nullptr, nullptr) == TuiModalResult::Pending,
              LineEdit_Empty(&tm.ModalEdit));
    Feed(&tm, "\x7f");
    CHECK(Tui_GetModalResult(&tm, nullptr, nullptr) == TuiModalResult::Back);

    CHECK(Tui_BeginTextEntry(&tm, SVL("Session name"),
                             SVL("Name (empty clears)"),
                             SVL("Existing title")));
    Feed(&tm,
         "\x7f\x7f\x7f\x7f\x7f\x7f\x7f"
         "\x7f\x7f\x7f\x7f\x7f\x7f\x7f");
    CHECK_ALL(LineEdit_Empty(&tm.ModalEdit),
              Tui_GetModalResult(&tm, nullptr, nullptr) ==
                  TuiModalResult::Pending);
    Feed(&tm, "\r");
    entered = SVL("not-empty");
    result = Tui_GetModalResult(&tm, nullptr, &entered, &am);
    CHECK_ALL(result == TuiModalResult::Confirmed, entered.Length == 0);

    CHECK(Tui_BeginSelection(&tm, SVL("Choose"), options, 3));
    CHECK(StrView_Eq(tm.Sess.ModalCategory, SVL("Commands")));
    Feed(&tm, "\x1b");
    CHECK(Tui_BeginSelection(&tm, SVL("Pick one"), options, 3, 0,
                             SVL("Question")));
    CHECK(StrView_Eq(tm.Sess.ModalCategory, SVL("Question")));
    Feed(&tm, "\x1b");
    CHECK(Tui_BeginTextEntry(&tm, SVL("How many?"), SVL("Your answer"),
                             StrView{}, SVL("Question")));
    CHECK(StrView_Eq(tm.Sess.ModalCategory, SVL("Question")));
    Feed(&tm, "\x1b");
    CHECK(Tui_BeginTextEntry(&tm, SVL("Bare"), SVL("Value"), StrView{},
                             StrView{}));
    CHECK(tm.Sess.ModalCategory.Length == 0);
    Feed(&tm, "\x1b");

    CHECK(Tui_BeginSelection(&tm, SVL("Allow this action?\n\nRun git push"),
                             options, 3, 0, SVL("Permission")));
    Tui_ComposeFrame(&tm, 76, 18);
    CHECK_ALL(!StrView_Contains(tm.Sess.ModalTitle, "\n"),
              ScreenContains(&tm, "Allow this action?"),
              ScreenContains(&tm, "Run git push"));
    Feed(&tm, "\x1b");

    CHECK(Tui_BeginTextEntry(&tm, SVL("How many?"), SVL("Your answer"),
                             StrView{}, SVL("Question")));
    Tui_ComposeFrame(&tm, 76, 18);
    CHECK_ALL(tm.Scr.CursorVisible, tm.Scr.CursorY > 0);
    Cell caret =
        tm.Scr.Back[(u32)tm.Scr.CursorY * tm.Scr.Cols + tm.Scr.CursorX];
    CHECK((caret.St.Attr & ATTR_REVERSE) == 0);
    u16 textBottom = (u16)(tm.Scr.Rows - 2);
    u16 textTop = (u16)(textBottom - 4);
    CHECK_ALL(Screen_BackAt(&tm.Scr, 0, textTop).Ch == 0x2500,
              Screen_BackAt(&tm.Scr, 0, textBottom).Ch == 0x2500);
    Feed(&tm, "\x1b");
    Tui_ComposeFrame(&tm, 20, 12);

    CHECK(Tui_BeginSelection(&tm, SVL("Choose"), options, 3));
    Tui_ComposeFrame(&tm, 40, 20);
    u16 panelBottom = (u16)(tm.Scr.Rows - 2);
    u16 panelTop = (u16)(panelBottom - 5);
    CHECK_ALL(ComposerNode(&tm) == nullptr,
              Screen_BackAt(&tm.Scr, 0, panelTop).Ch == 0x2500,
              Screen_BackAt(&tm.Scr, 39, panelTop).Ch == 0x2500,
              Screen_BackAt(&tm.Scr, 0, panelBottom).Ch == 0x2500,
              Screen_BackAt(&tm.Scr, 39, panelBottom).Ch == 0x2500,
              ScreenRowContains(&tm, (u16)(panelTop + 1), "Choose"),
              ScreenRowContains(&tm, (u16)(panelTop + 2), "first"));
    Feed(&tm, "\x1b");

    StrView crowded[14] = {};
    for (u32 i = 0; i < 14; i++) crowded[i] = SVL("opt");
    CHECK(Tui_BeginSelection(&tm, SVL("Crowded"), crowded, 14));
    Tui_ComposeFrame(&tm, 40, 20);
    CHECK_ALL(Screen_BackAt(&tm.Scr, 0, (u16)(panelBottom - 9)).Ch == 0x2500,
              Screen_BackAt(&tm.Scr, 0, panelBottom).Ch == 0x2500);
    Feed(&tm, "\x1b");

    Tui_ComposeFrame(&tm, 40, 20);
    CHECK_ALL(ComposerNode(&tm) != nullptr,
              Screen_BackAt(&tm.Scr, 0, panelBottom).Ch == 0x2500);

    Tui_OpenCommandPalette(&tm);
    CHECK_ALL(StrView_Eq(LineEdit_Text(&tm.Edit), SVL("/")),
              tm.ModalKind == TuiModalKind::None,
              tm.ModalResult == TuiModalResult::None);

    BlockingSelect blocking = {};
    blocking.Controller = &tm;
    blocking.Options = options;
    blocking.OptionCount = 3;
    Thread waiter = {};
    CHECK(Thread_Start(&waiter, RunBlockingSelect, &blocking));
    for (u32 i = 0; i < 100 &&
                    Tui_GetModalResult(&tm, nullptr, nullptr) != TuiModalResult::Pending;
         i++)
      Sleep_Ms(1);
    CHECK(Tui_GetModalResult(&tm, nullptr, nullptr) == TuiModalResult::Pending);
    Feed(&tm, "\x1b[B\r");
    Thread_Join(&waiter);
    CHECK_ALL(blocking.Confirmed, blocking.Selected == 1);

    Tui_Stop(&tm);
    ArenaRelease(&am);
  }

  {
    Arena ac = ArenaCreate();
    TuiOpts oc;
    oc.ModelName = SVL("before");
    oc.Profile = ModelRequestProfile{ModelEffort::Low, 200000};
    oc.Color = false;
    Tui tc;
    Tui_InitModel(&tc, &ac, oc);

    Tui_CommandNotice(&tc, SVL("model discovery unavailable; using fallback"));
    Tui_CommandError(&tc, SVL("settings write failed"));
    DrainDisplay(&tc);
    CHECK_ALL(AnyRow(&ac, &tc, "model discovery unavailable"),
              AnyRow(&ac, &tc, "settings write failed"));

    Tui_SetModelProfile(
        &tc, SVL("after"),
        ModelRequestProfile{ModelEffort::Medium, 1000000});
    CHECK_ALL(StrView_Eq(tc.ModelName, SVL("after")),
              tc.Profile.Effort == ModelEffort::Medium,
              tc.Profile.ContextWindow == 1000000);
    Tui_ComposeFrame(&tc, 80, 12);
    ContextBarCells statusBar = {};
    CHECK(ReadContextBar(&tc, 11, &statusBar));
    CHECK_ALL(ScreenRowContains(&tc, 11, "after"),
              ScreenRowContains(&tc, 11, "medium"),
              strcmp(statusBar.Shape, "--------") == 0);
    Tui_ComposeFrame(&tc, 20, 12);
    CHECK_ALL(ScreenRowContains(&tc, 11, "after"),
              !ReadContextBar(&tc, 11, &statusBar));

    Tui_BeginOperation(&tc, SVL("login"));
    Tui_SetOperationStatus(&tc, SVL("waiting for approval"));
    CHECK_ALL(tc.OperationActive, StrView_Eq(tc.OperationLabel.Text, SVL("login")),
              StrView_Eq(tc.OperationStatus.Text, SVL("waiting for approval")),
              *Tui_OperationAbort(&tc) == 0);
    Feed(&tc, "\x03");
    CHECK_ALL(*Tui_OperationAbort(&tc) == 1, !tc.Quit, !tc.Stop);
    CHECK(Tui_EndOperation(&tc));
    CHECK(!tc.OperationActive);
    Tui_BeginOperation(&tc, SVL("models"));
    CHECK(*Tui_OperationAbort(&tc) == 0);
    StrView stopOptions[] = {SVL("one"), SVL("two")};
    CHECK(Tui_BeginSelection(&tc, SVL("Stop"), stopOptions, 2));
    Feed(&tc, "\x04");
    CHECK_ALL(*Tui_OperationAbort(&tc) == 1, tc.Quit, tc.Stop,
              Tui_GetModalResult(&tc, nullptr, nullptr) == TuiModalResult::Cancelled);
    CHECK(Tui_EndOperation(&tc));
    Tui_BeginOperation(&tc, SVL("must not restart"));
    bool selectionStarted = Tui_BeginSelection(&tc, SVL("Stopped"), stopOptions, 2);
    CHECK_ALL(!tc.OperationActive, *Tui_OperationAbort(&tc) == 1,
              !selectionStarted);

    Tui_Stop(&tc);
    ArenaRelease(&ac);
  }

  {
    Arena ab = ArenaCreate();
    TuiOpts ob;
    ob.ModelName = SVL("m");
    ob.Profile = ModelRequestProfile{ModelEffort::High, 1600};
    ob.Color = true;
    Tui tb;
    Tui_InitModel(&tb, &ab, ob);
    const u16 statusY = 11;
    auto barAt = [&](u16 cols) {
      Tui_ComposeFrame(&tb, cols, 12);
      ContextBarCells cells = {};
      ReadContextBar(&tb, statusY, &cells);
      return cells;
    };

    ContextBarCells bar = barAt(80);
    CHECK_ALL(strcmp(bar.Shape, "--------") == 0, bar.TrackFg == tb.Theme.Rule);

    Tui_SetContextTokens(&tb, 1);
    bar = barAt(80);
    CHECK_ALL(strcmp(bar.Shape, ">-------") == 0, bar.FillFg == tb.Theme.ContextFill,
              bar.TrackFg == tb.Theme.Rule);

    Tui_SetContextTokens(&tb, 500);
    bar = barAt(80);
    CHECK_ALL(strcmp(bar.Shape, "==>-----") == 0, bar.FillFg == tb.Theme.ContextFill);

    Tui_AddContextTokens(&tb, 700);
    bar = barAt(80);
    CHECK_ALL(tb.ContextTokens == 1200, strcmp(bar.Shape, "======--") == 0,
              bar.FillFg == tb.Theme.Warn);

    Tui_SetContextTokens(&tb, 1500);
    bar = barAt(80);
    CHECK_ALL(strcmp(bar.Shape, "=======>") == 0, bar.FillFg == tb.Theme.Err);

    Tui_SetContextTokens(&tb, 5000);
    bar = barAt(80);
    CHECK_ALL(strcmp(bar.Shape, "========") == 0, bar.FillFg == tb.Theme.Err);

    tb.Use.Input = 2000;
    tb.Use.Output = 1000;
    Tui_ComposeFrame(&tb, 80, 12);
    CHECK_ALL(ScreenRowContains(&tb, statusY, "high"),
              ReadContextBar(&tb, statusY, &bar),
              ScreenRowContains(&tb, statusY, "2.0k"));
    Tui_ComposeFrame(&tb, 41, 12);
    CHECK_ALL(!ScreenRowContains(&tb, statusY, "high"),
              ReadContextBar(&tb, statusY, &bar),
              ScreenRowContains(&tb, statusY, "2.0k"));
    Tui_ComposeFrame(&tb, 24, 12);
    CHECK_ALL(!ScreenRowContains(&tb, statusY, "high"),
              ReadContextBar(&tb, statusY, &bar),
              !ScreenRowContains(&tb, statusY, "2.0k"),
              ScreenRowContains(&tb, statusY, "auto"));

    Tui_SetModelProfile(&tb, SVL("m"), ModelRequestProfile{ModelEffort::High, 0});
    Tui_ComposeFrame(&tb, 80, 12);
    CHECK(!ReadContextBar(&tb, statusY, &bar));

    Tui_Stop(&tb);
    ArenaRelease(&ab);
  }

  {
    Arena au = ArenaCreate();
    TuiOpts ou;
    ou.ModelName = SVL("m");
    ou.Color = false;
    Tui tu;
    Tui_InitModel(&tu, &au, ou);
    Tui_SetContextTokens(&tu, 1000);

    Message unreported = Message_AssistantEmpty(&au);
    Array_Push(&unreported.Content, Content_Text(SVL("abcdefgh")));
    SessionRecord unreportedRecord = {};
    AgentHarnessEvent recordEvent =
        AssistantRecordEvent(&unreportedRecord, &unreported);
    TuiBridge_HarnessEvent(&tu, &recordEvent);
    CHECK(tu.ContextTokens == 1000 + 2 + 4);

    Message reported = Message_AssistantEmpty(&au);
    reported.Use.Input = 30;
    reported.Use.CacheRead = 100;
    reported.Use.Output = 5;
    SessionRecord reportedRecord = {};
    recordEvent = AssistantRecordEvent(&reportedRecord, &reported);
    TuiBridge_HarnessEvent(&tu, &recordEvent);
    CHECK(tu.ContextTokens == 135);

    Tui_Stop(&tu);
    ArenaRelease(&au);
  }

  {
    Arena ar = ArenaCreate();
    TuiOpts orr;
    orr.ModelName = SVL("kept-model");
    orr.Profile = ModelRequestProfile{ModelEffort::Medium, 1000000};
    orr.Color = false;
    Tui resetTui;
    Tui_InitModel(&resetTui, &ar, orr);
    ScriptProvider script = {};
    MemoryRepository memory = {};
    AgentHarness harness = {};
    CHECK(InitTestHarness(&ar, &memory, &harness, &script));
    resetTui.Agent = TuiBridge_AgentHooks(&harness);
    Tui_SetStartupContext(&resetTui, SVL("kept-cwd"), SVL("kept-branch"));

    LineModel_AddNotice(&resetTui.Model, EntryKind::Info, SVL("old transcript"));
    LineEdit_InsertText(&resetTui.Edit, SVL("draft"));
    CHECK(LineEdit_Submit(&resetTui.Edit).Length == 5);
    Feed(&resetTui, "/queued\r");
    CHECK(resetTui.QCount == 1);
    LineEdit_InsertText(&resetTui.Edit, SVL("second draft"));
    Tui_ComposeFrame(&resetTui, 20, 12);
    UiEvent dragStart = {};
    dragStart.Kind = UiEventKind::MouseDown;
    dragStart.X = 3;
    dragStart.Y = ComposerTop(&resetTui);
    CHECK(Ui_Dispatch(&resetTui.Ui, dragStart));
    CHECK_ALL(resetTui.InputUi.Dragging, resetTui.Ui.Captured != 0);
    Tui_CommandNotice(&resetTui, SVL("pending display"));
    StreamReveal_Push(&resetTui.Reveal, SVL("pending reveal"));
    resetTui.Use.Input = 11;
    resetTui.Use.Output = 7;
    resetTui.ContextTokens = 500;
    Tui_PermissionReviewStarted(&resetTui, SVL("old tool"));
    resetTui.RunStartMs = 9;
    resetTui.RunResponses = 2;
    resetTui.RunStats.Tools = 3;
    resetTui.ThinkingSinceMs = 5;
    resetTui.Hydrated.Open = true;
    resetTui.Top = 4;
    resetTui.LastTop = 3;
    resetTui.LastPaneH = 10;
    resetTui.Follow = false;
    resetTui.HoveredEntryId = 4;
    resetTui.PressedEntryId = 4;
    resetTui.HasMouse = true;
    Tui_BeginOperation(&resetTui, SVL("old operation"), true);
    StrView options[] = {SVL("one"), SVL("two")};
    CHECK(Tui_BeginSelection(&resetTui, SVL("old modal"), options, 2));
    usize usedBeforeClear = resetTui.SessionMem.Used;

    resetTui.AgentRunning = true;
    bool clearedWhileRunning = Tui_ClearSession(&resetTui);
    CHECK_ALL(!clearedWhileRunning, resetTui.Model.Entries.Count != 0);
    resetTui.AgentRunning = false;

    CHECK(Tui_ClearSession(&resetTui));
    CHECK(resetTui.QCount == 1);
    CHECK(SessionUiCleared(&resetTui, usedBeforeClear));
    CHECK(SessionContextPreserved(&resetTui, &harness));

    TuiSubmission preserved = {};
    CHECK(Tui_WaitForSubmit(&resetTui, &preserved));
    CHECK_ALL(preserved.Kind == TuiSubmissionKind::Command,
              StrView_Eq(preserved.Text, SVL("/queued")));

    LineEdit_InsertText(&resetTui.Edit, SVL("new prompt"));
    CHECK(Tui_BeginSelection(&resetTui, SVL("new modal"), options, 2));
    Feed(&resetTui, "\r");
    CHECK(Tui_GetModalResult(&resetTui, nullptr, nullptr) == TuiModalResult::Confirmed);
    Tui_EndOperation(&resetTui);
    Tui_Stop(&resetTui);
    CHECK_ALL(!resetTui.SessionUp, !resetTui.SyncUp);
    Tui_Stop(&resetTui);
    CHECK(SessionResult_IsOk(AgentHarness_Close(&harness)));
    MemoryRepository_Destroy(&memory);
    ArenaRelease(&ar);
  }

  {
    Arena as = ArenaCreate();
    Tui startup;
    InitHeadlessTui(&startup, &as, false);
    char cwd[] = "startup-cwd";
    char branch[] = "startup-branch";
    Tui_SetStartupContext(&startup, SV(cwd), SV(branch));
    cwd[0] = 'x';
    branch[0] = 'x';
    CHECK_ALL(StrView_Eq(startup.Cwd, SVL("startup-cwd")),
              StrView_Eq(startup.Branch, SVL("startup-branch")),
              !startup.InputDirty);
    Feed(&startup, "a");
    CHECK_ALL(startup.InputDirty,
              StrView_Eq(LineEdit_Text(&startup.Edit), SVL("a")));
    Tui_Stop(&startup);
    ArenaRelease(&as);
  }

  {
    Arena ac = ArenaCreate();
    TuiOpts oc;
    oc.ModelName = SVL("m");
    oc.Color = true;
    oc.Theme = TuiThemeMode::Dark;
    Tui tc;
    Tui_InitModel(&tc, &ac, oc);

    Tui_ComposeFrame(&tc, 24, 12);
    u16 borderTop = (u16)(ComposerTop(&tc) - 1);
    u16 borderBottom = (u16)(ComposerTop(&tc) + 1);
    LineModel_AddUser(&tc.Model, SVL("hi"), 0);
    Color darkFgStrong = tc.Theme.FgStrong;
    CHECK_ALL(tc.Theme.Kind == TuiThemeKind::Dark, tc.Model.Theme.Kind == TuiThemeKind::Dark,
              AnyRow(&ac, &tc, " \xe2\x80\xba hi"),
              Screen_BackAt(&tc.Scr, 0, borderTop).Ch == 0x2500,
              Screen_BackAt(&tc.Scr, 23, borderTop).Ch == 0x2500,
              Screen_BackAt(&tc.Scr, 0, borderBottom).Ch == 0x2500,
              Screen_BackAt(&tc.Scr, 1, ComposerTop(&tc)).Ch == 0x203A,
              Screen_BackAt(&tc.Scr, 1, ComposerTop(&tc)).St.Fg == darkFgStrong);

    CHECK(Tui_SetTheme(&tc, TuiThemeMode::Light) == TuiThemeKind::Light);
    Tui_ComposeFrame(&tc, 24, 12);
    Color lightFgStrong = tc.Theme.FgStrong;
    CHECK_ALL(tc.Theme.Kind == TuiThemeKind::Light, tc.Model.Theme.Kind == TuiThemeKind::Light,
              lightFgStrong != darkFgStrong,
              Screen_BackAt(&tc.Scr, 1, ComposerTop(&tc)).St.Fg == lightFgStrong);

    CHECK(Tui_ClearSession(&tc));
    CHECK_ALL(tc.Theme.Kind == TuiThemeKind::Light, tc.Model.Theme.Kind == TuiThemeKind::Light);
    CHECK(Tui_SetTheme(&tc, TuiThemeMode::Dark) == TuiThemeKind::Dark);

    // ThinkingDelta streams through TuiBridge_HarnessEvent into a settled collapsible entry.
    AgentHarnessEvent thinkDelta = {};
    thinkDelta.Kind = AgentHarnessEventKind::TransientStream;
    thinkDelta.Stream.Kind = StreamEventKind::ThinkingDelta;
    thinkDelta.Stream.Delta = SVL("Inspecting layout geometry.");
    TuiBridge_HarnessEvent(&tc, &thinkDelta);
    DrainDisplay(&tc);
    CHECK_ALL(tc.Model.Entries.Count == 1,
              tc.Model.Entries.Data[0].Kind == EntryKind::Thinking,
              tc.Model.Entries.Data[0].Thinking.Live);
    Tui_AppendAssistantText(&tc, SVL("Done."));
    DrainDisplay(&tc);
    CHECK_ALL(tc.Model.Entries.Count == 2,
              !tc.Model.Entries.Data[0].Thinking.Live,
              tc.Model.Entries.Data[0].Collapsed,
              AnyRow(&ac, &tc, "Thought"));
    Tui_Stop(&tc);
    ArenaRelease(&ac);
  }

  {
    Arena ap = ArenaCreate();
    TuiOpts opts = {};
    opts.ModelName = SVL("mode-model");
    opts.Color = false;
    opts.Permission = TuiPermissionMode::Ask;
    Tui permissions;
    Tui_InitModel(&permissions, &ap, opts);

    Tui_ComposeFrame(&permissions, 80, 12, 1000);
    Feed(&permissions, "\x1b[Z");
    TuiSubmission changed = {};
    CHECK(Tui_WaitForSubmit(&permissions, &changed));
    CHECK(changed.Kind == TuiSubmissionKind::CyclePermission);
    Tui_SetPermissionMode(&permissions, TuiPermissionMode::Auto, false);
    CHECK(permissions.Permission == TuiPermissionMode::Auto);
    Tui_ComposeFrame(&permissions, 80, 12, 1100);
    CHECK(ScreenRowContains(&permissions, 11, "auto"));

    Feed(&permissions, "\x1b[Z");
    CHECK(Tui_WaitForSubmit(&permissions, &changed));
    CHECK(changed.Kind == TuiSubmissionKind::CyclePermission);
    Tui_SetPermissionMode(&permissions, TuiPermissionMode::Yolo, false);
    CHECK_ALL(permissions.Permission == TuiPermissionMode::Yolo,
              permissions.YoloWarningActive);
    for (u64 now = 2000; now <= 6000; now += 1000)
      Tui_ComposeFrame(&permissions, 80, 12, now);
    TuiSubmission acknowledged = {};
    CHECK(Tui_WaitForSubmit(&permissions, &acknowledged));
    CHECK_ALL(
        acknowledged.Kind == TuiSubmissionKind::PermissionAcknowledged,
        permissions.YoloAcknowledged, !permissions.YoloWarningActive,
        ScreenRowContains(&permissions, 11, "YOLO"));

    Tui_Stop(&permissions);
    ArenaRelease(&ap);
  }

  CHECK(g_displayDrainsOk);
  Tui_Stop(&t);
  ArenaRelease(&a);
}
