#include <stdio.h>
#include <stdlib.h>

#include "base/arena.h"
#include "check.h"
#include "tools/tools.h"
#include "tui/linemodel.h"

namespace {

StrView BuiltinLabel(StrView name) {
  Tool builtins[] = {ShellTool(), AskUserTool()};
  for (const Tool& tool : builtins)
    if (StrView_Eq(tool.Name, name)) return tool.Label;
  return {};
}

void AddTool(LineModel* m, StrView id, StrView name, StrView args, u64 startMs = 0) {
  LineModel_AddTool(m, id, name, args, startMs, BuiltinLabel(name));
}

StrView RowText(Arena* a, const SpanLine* row) {
  StrBuf text = StrBuf_Make(a, 64);
  for (u32 i = 0; i < row->Spans.Count; i++) StrBuf_Append(&text, row->Spans.Data[i].Text);
  return StrBuf_View(&text);
}

bool RowHas(Arena* a, const SpanLine* row, const char* needle) {
  return StrView_Contains(RowText(a, row), needle);
}

bool RowStartsWith(Arena* a, const SpanLine* row, const char* prefix) {
  StrView text = RowText(a, row);
  StrView wanted = SV(prefix);
  return text.Length >= wanted.Length &&
         (wanted.Length == 0 || memcmp(text.Data, wanted.Data, wanted.Length) == 0);
}

bool TextEq(StrView actual, StrView expected) { return StrView_Eq(actual, expected); }

StrView ExtractRow(Arena* a, const SpanLine* row, u16 columns, u16 anchor, u16 focus) {
  DisplayRowLayout layout = LineModel_LayoutDisplayRow(row, columns);
  return LineModel_ExtractDisplayRow(a, &layout, anchor, focus);
}

u16 RowWidth(const SpanLine* row) {
  u16 width = 0;
  for (u32 i = 0; i < row->Spans.Count; i++)
    width = (u16)(width + TextWidth(row->Spans.Data[i].Text));
  return width;
}

bool AllRowsFit(const LineModel* model, u16 width) {
  for (u32 i = 0; i < LineModel_Count(model); i++) {
    if (RowWidth(LineModel_At(model, i)) > width) return false;
  }
  return true;
}

bool AnyRowHas(Arena* a, LineModel* model, const char* needle) {
  for (u32 i = 0; i < LineModel_Count(model); i++) {
    if (RowHas(a, LineModel_At(model, i), needle)) return true;
  }
  return false;
}

u32 BlankRows(const LineModel* model) {
  u32 count = 0;
  for (u32 i = 0; i < LineModel_Count(model); i++) {
    if (LineModel_At(model, i)->Spans.Count == 0) count++;
  }
  return count;
}

const SpanLine* FindRow(Arena* a, LineModel* model, const char* needle) {
  for (u32 i = 0; i < LineModel_Count(model); i++) {
    const SpanLine* row = LineModel_At(model, i);
    if (RowHas(a, row, needle)) return row;
  }
  return nullptr;
}

bool Finish(LineModel* model, StrView id, StrView result, bool isError = false) {
  return LineModel_FinishTool(model, id, result, result, isError);
}

StrView SpansWithFg(Arena* a, const SpanLine* row, Color fg, u32 from = 0) {
  StrBuf out = StrBuf_Make(a, 64);
  for (u32 i = from; i < row->Spans.Count; i++) {
    if (row->Spans.Data[i].St.Fg == fg) StrBuf_Append(&out, row->Spans.Data[i].Text);
  }
  return StrBuf_View(&out);
}

enum class FuzzOp : u8 {
  User, Notice, Error, Footer, Thinking, EndThinking, BeginAssistant, Append, EndAssistant,
  AddTool, UpdateTool, FinishTool, Tick, Settle, Toggle, ToggleAll, SetWidth, FitsAtWidth,
  Layout,
};

struct FuzzStep {
  FuzzOp Op;
  StrView Text;
  StrView Text2;
  StrView Id;
  u64 A;
  u64 B;
  bool Flag;
};

struct FuzzRng {
  u64 State;
  u64 Next() {
    State ^= State << 13;
    State ^= State >> 7;
    State ^= State << 17;
    return State;
  }
  u32 Below(u32 n) { return (u32)(Next() % n); }
  bool Chance(u32 percent) { return Below(100) < percent; }
};

const char* const kFuzzWords[] = {
    "alpha", "beta", "gamma", "\xce\xb4\xce\xad\xce\xbb\xcf\x84\xce\xb1", "\xe4\xb8\xad\xe6\x96\x87",
    "e\xcc\x81t\xc3\xa9", "\xf0\x9f\x98\x80", "a_very_long_identifier_without_any_breaks_at_all",
    "`code`", "**bold**", "*it*", "[link](http://x.example/path)", "x", "", "\t", "  "};

const char* const kFuzzBlocks[] = {
    "# Heading\n", "## Sub\n", "- item\n", "  - nested item\n", "1. first\n", "> quoted\n",
    "```\ncode line\n```\n", "```cpp\nint x;\n", "| a | b |\n|---|---|\n| 1 | 2 |\n", "\n\n",
    "---\n", "plain paragraph line\n", "\n"};

const char* const kFuzzPreviewLines[] = {
    "+added line", "-removed line", "@@ -1,2 +1,3 @@", "plain output", "", "\t\tindented",
    "\xe4\xb8\xad\xe6\x96\x87 wide",
    ("very long output line that will certainly need wrapping "
     "at most terminal widths used here")};

StrView FuzzText(Arena* a, FuzzRng* rng, u32 maxWords, bool blocks) {
  StrBuf out = StrBuf_Make(a, 64);
  u32 words = 1 + rng->Below(maxWords);
  for (u32 i = 0; i < words; i++) {
    if (blocks && rng->Chance(25)) {
      StrBuf_AppendCStr(&out, kFuzzBlocks[rng->Below(sizeof(kFuzzBlocks) / sizeof(*kFuzzBlocks))]);
      continue;
    }
    if (out.Length) StrBuf_AppendChar(&out, rng->Chance(10) ? '\n' : ' ');
    StrBuf_AppendCStr(&out, kFuzzWords[rng->Below(sizeof(kFuzzWords) / sizeof(*kFuzzWords))]);
  }
  return StrBuf_View(&out);
}

StrView FuzzPreview(Arena* a, FuzzRng* rng) {
  StrBuf out = StrBuf_Make(a, 128);
  u32 lines = rng->Below(30);
  for (u32 i = 0; i < lines; i++) {
    if (i) StrBuf_AppendChar(&out, '\n');
    StrBuf_AppendCStr(
        &out, kFuzzPreviewLines[rng->Below(sizeof(kFuzzPreviewLines) / sizeof(*kFuzzPreviewLines))]);
  }
  return StrBuf_View(&out);
}

void FuzzApply(LineModel* m, const FuzzStep& s) {
  switch (s.Op) {
    case FuzzOp::User: LineModel_AddUser(m, s.Text, s.A, s.Flag); break;
    case FuzzOp::Notice: LineModel_AddNotice(m, EntryKind::Info, s.Text); break;
    case FuzzOp::Error: LineModel_AddNotice(m, EntryKind::Error, s.Text); break;
    case FuzzOp::Footer:
      LineModel_AddFooter(m, TurnStats{s.A, s.B, s.B / 2, s.A / 3, (u32)(s.B % 5)});
      break;
    case FuzzOp::Thinking: LineModel_SetThinking(m, s.A, s.B); break;
    case FuzzOp::EndThinking: LineModel_EndThinking(m); break;
    case FuzzOp::BeginAssistant: LineModel_BeginAssistant(m); break;
    case FuzzOp::Append: LineModel_AppendAssistant(m, s.Text); break;
    case FuzzOp::EndAssistant: LineModel_EndAssistant(m); break;
    case FuzzOp::AddTool: AddTool(m, s.Id, s.Text, s.Text2, s.A); break;
    case FuzzOp::UpdateTool: LineModel_UpdateTool(m, s.Id, s.Text); break;
    case FuzzOp::FinishTool:
      LineModel_FinishTool(m, s.Id, s.Text, s.Text2, s.Flag, s.A);
      break;
    case FuzzOp::Tick: LineModel_TickTools(m, s.A); break;
    case FuzzOp::Settle: LineModel_SettleTools(m); break;
    case FuzzOp::Toggle: LineModel_ToggleEntry(m, s.A); break;
    case FuzzOp::ToggleAll: LineModel_ToggleAllTools(m); break;
    case FuzzOp::SetWidth: LineModel_SetWidth(m, (u16)s.A); break;
    case FuzzOp::FitsAtWidth: LineModel_FitsAtWidth(m, (u16)s.A, (u32)s.B); break;
    case FuzzOp::Layout: LineModel_Layout(m); break;
  }
}

u64 FuzzMix(u64 hash, u64 value) {
  for (u32 i = 0; i < 8; i++) {
    hash ^= (u8)(value >> (i * 8));
    hash *= 1099511628211ull;
  }
  return hash;
}

u64 FuzzRowSignature(const LineModel* m, u32 row) {
  const SpanLine* line = LineModel_At(m, row);
  u64 hash = FuzzMix(1469598103934665603ull, LineModel_RowEntryId(m, row));
  hash = FuzzMix(hash, line->IsEntryStart);
  DisplayRowLayout layout = LineModel_LayoutDisplayRow(line, m->Width);
  hash = FuzzMix(hash, layout.ContentEnd);
  DisplayRowIterator iterator = {};
  DisplayRowRun run;
  while (LineModel_NextDisplayRowRun(&layout, &iterator, &run)) {
    hash = FuzzMix(hash, ((u64)run.Column << 32) | run.CellWidth);
    hash = FuzzMix(hash, ((u64)run.St.Fg.Raw << 32) | run.St.Bg.Raw);
    hash = FuzzMix(hash, run.St.Attr);
    for (u32 i = 0; i < run.Text.Length; i++) {
      hash ^= (u8)run.Text.Data[i];
      hash *= 1099511628211ull;
    }
  }
  return hash;
}

Array<u64> FuzzCapture(Arena* a, const LineModel* m) {
  u32 count = LineModel_Count(m);
  Array<u64> rows = Array_Make<u64>(a, count ? count : 1);
  for (u32 i = 0; i < count; i++) Array_Push(&rows, FuzzRowSignature(m, i));
  return rows;
}

u32 FuzzDiff(const Array<u64>& expected, const Array<u64>& actual) {
  u32 n = ClippiMin(expected.Count, actual.Count);
  for (u32 i = 0; i < n; i++)
    if (expected.Data[i] != actual.Data[i]) return i;
  return expected.Count == actual.Count ? 0xffffffffu : n;
}

void FuzzReport(Arena* a, const char* what, u64 seed, u32 step, const LineModel* m, u32 row,
                const Array<u64>& expected, const Array<u64>& actual) {
  printf("linemodel fuzz: %s differs (seed %llu, step %u, row %u, rows %u vs %u, width %u)\n",
         what, (unsigned long long)seed, step, row, expected.Count, actual.Count, m->Width);
  if (row < LineModel_Count(m)) {
    DisplayRowLayout layout = LineModel_LayoutDisplayRow(LineModel_At(m, row), m->Width);
    StrView text = LineModel_ExtractDisplayRow(a, &layout, 0, m->Width);
    printf("  row now: entry %llu \"%.*s\"\n", (unsigned long long)LineModel_RowEntryId(m, row),
           (int)text.Length, text.Data);
  }
}

bool FuzzInvariants(const LineModel* m, u64 seed, u32 step) {
  u32 count = LineModel_Count(m);
  bool ok = count <= m->Cap;
  u64 previous = 0;
  for (u32 i = 0; i < count; i++) {
    u64 id = LineModel_RowEntryId(m, i);
    if (id && id < previous) ok = false;
    if (id) previous = id;
  }
  usize live = 0;
  for (u32 i = 0; i < m->Entries.Count; i++) {
    const Entry* entry = &m->Entries.Data[i];
    live += entry->RowsBytes;
    u32 first = 0, rows = 0;
    if (!LineModel_FindEntryRows(m, entry->Id, &first, &rows)) continue;
    for (u32 r = first; r < first + rows; r++)
      if (LineModel_RowEntryId(m, r) != entry->Id) ok = false;
  }
  if (live != m->LiveRowsBytes) ok = false;
  if (!m->HasAssistant && m->RowsMem.Used > (usize)64 * 1024 &&
      m->RowsMem.Used > m->LiveRowsBytes * 2)
    ok = false;
  if (!ok)
    printf("linemodel fuzz: invariant broken (seed %llu, step %u, rows %u, cap %u, live %llu/%llu, "
           "rows arena %llu)\n",
           (unsigned long long)seed, step, count, m->Cap, (unsigned long long)live,
           (unsigned long long)m->LiveRowsBytes, (unsigned long long)m->RowsMem.Used);
  return ok;
}

bool FuzzOne(u64 seed, u32 steps) {
  Arena scratch = ArenaCreate();
  Arena modelMem = ArenaCreate();
  FuzzRng rng = {seed * 0x9E3779B97F4A7C15ull + 1};
  const u16 widths[] = {1, 2, 5, 9, 20, 37, 40, 80, 120};
  const u32 caps[] = {8, 30, 200, 1u << 20};
  u32 cap = caps[rng.Below(4)];
  u16 width = widths[rng.Below(sizeof(widths) / sizeof(*widths))];
  LineModel model;
  LineModel_Init(&model, &modelMem, width, cap, rng.Chance(80),
                 rng.Chance(50) ? TuiThemeKind::Light : TuiThemeKind::Dark);
  Array<FuzzStep> log = Array_Make<FuzzStep>(&scratch, steps);
  Array<StrView> openTools = Array_Make<StrView>(&scratch, 8);
  Array<StrView> allTools = Array_Make<StrView>(&scratch, 8);
  u64 now = 1000000;
  u32 nextTool = 0;
  bool ok = true;

  for (u32 step = 0; step < steps && ok; step++) {
    now += rng.Below(2500);
    FuzzStep s = {};
    bool streaming = model.HasAssistant;
    u32 roll = rng.Below(100);
    if (streaming) {
      if (roll < 45) {
        s.Op = FuzzOp::Append;
        s.Text = FuzzText(&scratch, &rng, 6, true);
        if (s.Text.Length > 1 && rng.Chance(20)) s.Text.Length = 1 + rng.Below(s.Text.Length);
      } else if (roll < 55) {
        s.Op = FuzzOp::EndAssistant;
      } else if (roll < 70) {
        s.Op = FuzzOp::Layout;
      } else if (roll < 75 && openTools.Count) {
        s.Op = FuzzOp::UpdateTool;
        s.Id = openTools.Data[rng.Below(openTools.Count)];
        s.Text = FuzzPreview(&scratch, &rng);
      } else if (roll < 80) {
        s.Op = FuzzOp::Tick;
        s.A = now;
      } else if (roll < 85 && model.Entries.Count) {
        s.Op = FuzzOp::Toggle;
        s.A = model.Entries.Data[rng.Below(model.Entries.Count)].Id;
      } else if (roll < 90) {
        s.Op = FuzzOp::SetWidth;
        s.A = widths[rng.Below(sizeof(widths) / sizeof(*widths))];
      } else {
        s.Op = FuzzOp::FitsAtWidth;
        s.A = widths[rng.Below(sizeof(widths) / sizeof(*widths))];
        s.B = 1 + rng.Below(100);
      }
    } else if (roll < 10) {
      s.Op = FuzzOp::User;
      s.Text = FuzzText(&scratch, &rng, 12, false);
      s.A = rng.Chance(30) ? 0 : now;
      s.Flag = rng.Chance(20);
    } else if (roll < 14) {
      s.Op = rng.Chance(50) ? FuzzOp::Notice : FuzzOp::Error;
      s.Text = FuzzText(&scratch, &rng, 10, false);
    } else if (roll < 17) {
      s.Op = FuzzOp::Footer;
      s.A = rng.Below(200000);
      s.B = rng.Below(3000000);
    } else if (roll < 22) {
      s.Op = FuzzOp::Thinking;
      s.A = now - rng.Below(20000);
      s.B = now;
    } else if (roll < 24) {
      s.Op = FuzzOp::EndThinking;
    } else if (roll < 34) {
      s.Op = FuzzOp::BeginAssistant;
    } else if (roll < 44) {
      static const char* const names[] = {"shell", "read", "edit", "write", "grep", "find", "ls",
                                          "unknown_tool"};
      static const char* const args[] = {
          "{\"command\":\"echo hi && ls -la\"}", "{\"path\":\"src/app/main.cpp\"}",
          "{\"path\":\"a.txt\",\"edits\":[{\"oldText\":\"a\",\"newText\":\"b\"}]}",
          "{\"path\":\"b.txt\",\"content\":\"x\\ny\"}", "{\"pattern\":\"TODO\",\"path\":\"src\"}",
          "{\"pattern\":\"*.h\"}", "{}", "not json at all"};
      s.Op = FuzzOp::AddTool;
      StrBuf id = StrBuf_Make(&scratch, 16);
      StrBuf_AppendCStr(&id, "t");
      StrBuf_AppendU64(&id, nextTool++);
      s.Id = StrBuf_View(&id);
      u32 kind = rng.Below(8);
      s.Text = SV(names[kind]);
      s.Text2 = SV(args[rng.Chance(85) ? kind : rng.Below(8)]);
      s.A = rng.Chance(70) ? now : 0;
      Array_Push(&openTools, s.Id);
      Array_Push(&allTools, s.Id);
    } else if (roll < 50 && openTools.Count) {
      s.Op = FuzzOp::UpdateTool;
      s.Id = openTools.Data[rng.Below(openTools.Count)];
      s.Text = FuzzPreview(&scratch, &rng);
    } else if (roll < 57 && allTools.Count) {
      s.Op = FuzzOp::FinishTool;
      u32 pick = rng.Below(allTools.Count);
      s.Id = allTools.Data[pick];
      s.Text = FuzzText(&scratch, &rng, 4, false);
      s.Text2 = FuzzPreview(&scratch, &rng);
      s.Flag = rng.Chance(25);
      s.A = rng.Chance(70) ? now : 0;
      for (u32 i = 0; i < openTools.Count; i++)
        if (StrView_Eq(openTools.Data[i], s.Id)) {
          openTools.Data[i] = openTools.Data[--openTools.Count];
          break;
        }
    } else if (roll < 61) {
      s.Op = FuzzOp::Tick;
      s.A = now;
    } else if (roll < 62) {
      s.Op = FuzzOp::Settle;
    } else if (roll < 70 && model.Entries.Count) {
      s.Op = FuzzOp::Toggle;
      s.A = model.Entries.Data[rng.Below(model.Entries.Count)].Id;
    } else if (roll < 72) {
      s.Op = FuzzOp::ToggleAll;
    } else if (roll < 77) {
      s.Op = FuzzOp::SetWidth;
      s.A = widths[rng.Below(sizeof(widths) / sizeof(*widths))];
    } else if (roll < 80) {
      s.Op = FuzzOp::FitsAtWidth;
      s.A = widths[rng.Below(sizeof(widths) / sizeof(*widths))];
      s.B = 1 + rng.Below(100);
    } else {
      s.Op = FuzzOp::Layout;
    }
    Array_Push(&log, s);

    if (s.Op == FuzzOp::FitsAtWidth) {
      Array<u64> before = FuzzCapture(&scratch, &model);
      FuzzApply(&model, s);
      Array<u64> after = FuzzCapture(&scratch, &model);
      u32 row = FuzzDiff(before, after);
      if (row != 0xffffffffu) {
        FuzzReport(&scratch, "FitsAtWidth probe", seed, step, &model, row, before, after);
        ok = false;
      }
    } else {
      FuzzApply(&model, s);
    }
    if (s.Op == FuzzOp::Layout && !FuzzInvariants(&model, seed, step)) ok = false;

    if (ok && step % 25 == 24) {
      Array<u64> incremental = FuzzCapture(&scratch, &model);
      TuiTheme orig = model.Theme;
      TuiTheme flipped = TuiTheme_Make(
          orig.Kind == TuiThemeKind::Dark ? TuiThemeKind::Light : TuiThemeKind::Dark,
          orig.Color);
      LineModel_SetTheme(&model, flipped);
      LineModel_SetTheme(&model, orig);
      Array<u64> rebuilt = FuzzCapture(&scratch, &model);
      u32 row = FuzzDiff(rebuilt, incremental);
      if (row != 0xffffffffu) {
        FuzzReport(&scratch, "incremental layout", seed, step, &model, row, rebuilt, incremental);
        ok = false;
      }
      if (!FuzzInvariants(&model, seed, step)) ok = false;
    }
  }

  if (ok && cap == (1u << 20)) {
    Array<u64> incremental = FuzzCapture(&scratch, &model);
    Arena freshMem = ArenaCreate();
    LineModel fresh;
    LineModel_Init(&fresh, &freshMem, model.Width, cap, model.Theme.Color, model.Theme.Kind);
    for (u32 i = 0; i < log.Count; i++) {
      FuzzOp op = log.Data[i].Op;
      if (op != FuzzOp::Layout && op != FuzzOp::SetWidth && op != FuzzOp::FitsAtWidth)
        FuzzApply(&fresh, log.Data[i]);
    }
    Array<u64> replayed = FuzzCapture(&scratch, &fresh);
    u32 row = FuzzDiff(replayed, incremental);
    if (row != 0xffffffffu) {
      FuzzReport(&scratch, "fresh replay", seed, steps, &model, row, replayed, incremental);
      ok = false;
    }
    LineModel_Release(&fresh);
    ArenaRelease(&freshMem);
  }
  LineModel_Release(&model);
  ArenaRelease(&modelMem);
  ArenaRelease(&scratch);
  return ok;
}

}

void TestLineModelFuzz() {
  u32 seeds = 60;
  if (const char* env = getenv("CLIPPI_LINEMODEL_FUZZ_SEEDS")) seeds = (u32)atoi(env);
  u32 failed = 0;
  for (u64 seed = 1; seed <= seeds; seed++)
    if (!FuzzOne(seed, 300)) failed++;
  CHECK(failed == 0);
}

void TestLineModel() {
  Arena a = ArenaCreate();

  {
    LineModel model;
    LineModel_Init(&model, &a, 40, 5000);
    LineModel_AddUser(&model, SVL("hello world"), 0);

    CHECK_ALL(model.Entries.Count == 1, model.Entries.Data[0].Id != 0,
              !model.Entries.Data[0].Collapsed,
              model.Entries.Data[0].Text.Timestamp.Length == 5,
              model.Entries.Data[0].Text.Timestamp.Data[2] == ':',
              LineModel_Count(&model) == 2);
    const SpanLine* prompt = LineModel_At(&model, 0);
    const SpanLine* userRule = LineModel_At(&model, 1);
    CHECK_ALL(prompt->HasRight, prompt->EntryId == model.Entries.Data[0].Id,
              prompt->IsEntryStart, RowHas(&a, prompt, "hello world"),
              !AnyRowHas(&a, &model, "you"),
              TextEq(prompt->Spans.Data[1].Text, SVL("\xe2\x80\xba")),
              prompt->Spans.Data[1].St.Fg == model.Theme.FgStrong,
              RowStartsWith(&a, userRule, "   \xe2\x94\x80"));

    LineModel_BeginAssistant(&model);
    LineModel_AppendAssistant(&model, SVL("Hello **world**"));
    LineModel_EndAssistant(&model);
    CHECK_ALL(model.Entries.Data[1].Id != model.Entries.Data[0].Id,
              !model.Entries.Data[1].Collapsed, AnyRowHas(&a, &model, " \xe2\x80\xa2 "),
              AnyRowHas(&a, &model, "Hello world"),
              !AnyRowHas(&a, &model, "assistant"));

    LineModel_SetWidth(&model, 10);
    CHECK(AnyRowHas(&a, &model, "world"));
    const SpanLine* assistantContinuation = FindRow(&a, &model, "world");
    const SpanLine* assistantFirst = FindRow(&a, &model, "Hello");
    CHECK(assistantFirst != nullptr && assistantContinuation != nullptr);
    CHECK_ALL(AllRowsFit(&model, 10), RowStartsWith(&a, assistantContinuation, "   "),
              TextEq(assistantFirst->Spans.Data[1].Text, SVL("\xe2\x80\xa2")),
              assistantFirst->Spans.Data[1].St.Fg == model.Theme.FgStrong,
              TextEq(ExtractRow(&a, assistantFirst, 10, 0, 8), SVL(" \xe2\x80\xa2 Hello")),
              TextEq(ExtractRow(&a, assistantContinuation, 10, 0, 8), SVL("   world")));
    LineModel_Release(&model);
  }

  {
    LineModel visual;
    LineModel_Init(&visual, &a, 20, 5000);
    LineModel_AddUser(&visual, SVL("hi"), 0);
    const SpanLine* row = LineModel_At(&visual, 0);
    DisplayRowLayout layout = LineModel_LayoutDisplayRow(row, 20);
    CHECK_ALL(layout.RightColumn == 15, layout.ContentEnd == 20);

    StrBuf expected = StrBuf_Make(&a, 32);
    StrBuf_AppendCStr(&expected, " \xe2\x80\xba hi          ");
    StrBuf_Append(&expected, row->Right.Text);
    StrBuf partial = StrBuf_Make(&a, 24);
    StrBuf_AppendCStr(&partial, "hi          ");
    StrBuf_Append(&partial, StrView{row->Right.Text.Data, 2});
    CHECK_ALL(
        TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, layout.ContentEnd),
               StrBuf_View(&expected)),
        TextEq(LineModel_ExtractDisplayRow(&a, &layout, 3, 17), StrBuf_View(&partial)),
        TextEq(LineModel_ExtractDisplayRow(&a, &layout, 17, 3), StrBuf_View(&partial)));
    LineModel_Release(&visual);
  }

  {
    LineModel hidden;
    LineModel_Init(&hidden, &a, 20, 5000);
    LineModel_AddUser(&hidden, SVL("first line\nsecond line"), 0);
    CHECK(LineModel_ToggleEntry(&hidden, hidden.Entries.Data[0].Id));
    const SpanLine* row = LineModel_At(&hidden, 0);
    DisplayRowLayout layout = LineModel_LayoutDisplayRow(row, 20);
    CHECK_ALL(layout.HiddenColumn == 13, layout.RightColumn == 15);

    StrBuf expected = StrBuf_Make(&a, 32);
    StrBuf_AppendCStr(&expected, " \xe2\x80\xba first line\xe2\x80\xa6 ");
    StrBuf_Append(&expected, row->Right.Text);
    CHECK(TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, 20), StrBuf_View(&expected)));
    LineModel_Release(&hidden);
  }

  {
    SpanLine blanks = {};
    blanks.Spans = Array_Make<Span>(&a, 2);
    Array_Push(&blanks.Spans, Span{SVL("a b  "), StyleDefault()});
    DisplayRowLayout layout = LineModel_LayoutDisplayRow(&blanks, 8);
    CHECK_ALL(layout.ContentEnd == 5,
              TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, 5), SVL("a b  ")),
              TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, 8), SVL("a b     ")),
              TextEq(LineModel_ExtractDisplayRow(&a, &layout, 1, 7), SVL(" b    ")));
  }

  {
    SpanLine clipped = {};
    clipped.Spans = Array_Make<Span>(&a, 1);
    Array_Push(&clipped.Spans, Span{SVL("abcdef"), StyleDefault()});
    clipped.Right = Span{SVL("R"), StyleDefault()};
    clipped.HasRight = true;
    DisplayRowLayout layout = LineModel_LayoutDisplayRow(&clipped, 5);
    CHECK_ALL(layout.LeftLimit == 3,
              TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, 5), SVL("abc R")));

    clipped.HasHiddenContent = true;
    layout = LineModel_LayoutDisplayRow(&clipped, 5);
    CHECK_ALL(layout.LeftLimit == 2, layout.HiddenColumn == 2,
              TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, 5),
                     SVL("ab\xe2\x80\xa6 R")));
  }

  {
    SpanLine wide = {};
    wide.Spans = Array_Make<Span>(&a, 1);
    Array_Push(&wide.Spans, Span{SVL("A\xe4\xbd\xa0" "B"), StyleDefault()});
    DisplayRowLayout layout = LineModel_LayoutDisplayRow(&wide, 6);
    CHECK(layout.ContentEnd == 4);
    DisplayRowRange middle = LineModel_NormalizeDisplayRowRange(&layout, 2, 3);
    DisplayRowRange reverse = LineModel_NormalizeDisplayRowRange(&layout, 4, 2);
    CHECK_ALL(
        middle.Start == 1 && middle.End == 3, reverse.Start == 1 && reverse.End == 4,
        TextEq(LineModel_ExtractDisplayRow(&a, &layout, 2, 3), SVL("\xe4\xbd\xa0")),
        TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, 2), SVL("A\xe4\xbd\xa0")),
        TextEq(LineModel_ExtractDisplayRow(&a, &layout, 2, 4), SVL("\xe4\xbd\xa0" "B")),
        TextEq(LineModel_ExtractDisplayRow(&a, &layout, 4, 2), SVL("\xe4\xbd\xa0" "B")),
        TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, 6), SVL("A\xe4\xbd\xa0" "B  ")));
  }

  {
    LineModel combining;
    LineModel_Init(&combining, &a, 5, 5000);
    LineModel_BeginAssistant(&combining);
    LineModel_AppendAssistant(&combining, SVL("a\xcc\x81" "bc"));
    LineModel_EndAssistant(&combining);
    CHECK(LineModel_Count(&combining) == 3);
    CHECK(TextEq(ExtractRow(&a, LineModel_At(&combining, 0), 5, 0, 3),
                 SVL(" \xe2\x80\xa2 ")));
    CHECK(TextEq(ExtractRow(&a, LineModel_At(&combining, 1), 5, 0, 5),
                 SVL("   a\xcc\x81")));
    CHECK(TextEq(ExtractRow(&a, LineModel_At(&combining, 1), 5, 4, 5),
                 SVL("\xcc\x81")));
    CHECK(TextEq(ExtractRow(&a, LineModel_At(&combining, 2), 5, 0, 5),
                 SVL("   bc")));
    LineModel_Release(&combining);
  }

  {
    SpanLine withRight = {};
    withRight.Spans = Array_Make<Span>(&a, 1);
    Array_Push(&withRight.Spans, Span{SVL("abcd"), StyleDefault()});
    withRight.Right = Span{SVL("R\xcc\x81"), StyleDefault()};
    withRight.HasRight = true;

    DisplayRowLayout layout = LineModel_LayoutDisplayRow(&withRight, 6);
    CHECK_ALL(layout.LeftLimit == 3, layout.RightColumn == 4, layout.ContentEnd == 6,
              TextEq(LineModel_ExtractDisplayRow(&a, &layout, 0, 6),
                     SVL("abc R\xcc\x81")),
              TextEq(LineModel_ExtractCopyRow(&a, &layout, 0, 6), SVL("abc")));
  }

  {
    SpanLine tableRow = {};
    tableRow.Spans = Array_Make<Span>(&a, 7);
    Array_Push(&tableRow.Spans, Span_Decorative(SVL("\xe2\x94\x82 ")));
    Array_Push(&tableRow.Spans, Span{SVL("foo"), StyleDefault(), true});
    Array_Push(&tableRow.Spans, Span_Decorative(SVL("  ")));
    Array_Push(&tableRow.Spans,
               Span{SVL(" \xe2\x94\x82 "), StyleDefault(), true, false, SpanRole::TabSeparator});
    Array_Push(&tableRow.Spans, Span{SVL("42"), StyleDefault(), true});
    Array_Push(&tableRow.Spans, Span_Decorative(SVL(" \xe2\x94\x82")));
    DisplayRowLayout layout = LineModel_LayoutDisplayRow(&tableRow, 20);
    CHECK_ALL(layout.HasContent,
              TextEq(LineModel_ExtractCopyRow(&a, &layout, 0, 20), SVL("foo\t42")),
              TextEq(LineModel_ExtractCopyRow(&a, &layout, 0, 8), SVL("foo")),
              TextEq(LineModel_ExtractCopyRow(&a, &layout, 8, 20), SVL("42")));
  }

  {
    LineModel revision;
    LineModel_Init(&revision, &a, 20, 5000);
    u64 rev = LineModel_DisplayRevision(&revision);
    bool stable = rev != 0;
    LineModel_BeginAssistant(&revision);
    stable = stable && LineModel_DisplayRevision(&revision) == rev;
    LineModel_AppendAssistant(&revision, StrView{});
    stable = stable && LineModel_DisplayRevision(&revision) == rev;
    LineModel_AppendAssistant(&revision, SVL("streaming content"));
    stable = stable && LineModel_DisplayRevision(&revision) == rev;
    LineModel_AppendAssistant(&revision, SVL(" more"));
    stable = stable && LineModel_DisplayRevision(&revision) == rev;
    LineModel_EndAssistant(&revision);
    stable = stable && LineModel_DisplayRevision(&revision) == rev;
    CHECK(stable);

    LineModel_SetWidth(&revision, 8);
    CHECK(LineModel_DisplayRevision(&revision) != rev);
    rev = LineModel_DisplayRevision(&revision);
    LineModel_SetWidth(&revision, 8);
    CHECK(LineModel_DisplayRevision(&revision) == rev);
    LineModel_Release(&revision);

    LineModel cropped;
    LineModel_Init(&cropped, &a, 8, 2);
    LineModel_BeginAssistant(&cropped);
    LineModel_AppendAssistant(&cropped, SVL("one"));
    rev = LineModel_DisplayRevision(&cropped);
    LineModel_AppendAssistant(&cropped, SVL("\ntwo\nthree"));
    CHECK(LineModel_DisplayRevision(&cropped) != rev);
    LineModel_Release(&cropped);

    LineModel cappedStable;
    LineModel_Init(&cappedStable, &a, 20, 2);
    LineModel_BeginAssistant(&cappedStable);
    LineModel_AppendAssistant(&cappedStable, SVL("one\ntwo\nthree"));
    rev = LineModel_DisplayRevision(&cappedStable);
    LineModel_AppendAssistant(&cappedStable, SVL("x"));
    CHECK(LineModel_DisplayRevision(&cappedStable) == rev);
    LineModel_Release(&cappedStable);

    LineModel cappedShift;
    LineModel_Init(&cappedShift, &a, 20, 2);
    LineModel_BeginAssistant(&cappedShift);
    LineModel_AppendAssistant(&cappedShift, SVL("x\nx\nx"));
    rev = LineModel_DisplayRevision(&cappedShift);
    LineModel_AppendAssistant(&cappedShift, SVL("\nx"));
    CHECK(LineModel_DisplayRevision(&cappedShift) != rev);
    LineModel_Release(&cappedShift);

    LineModel reflow;
    LineModel_Init(&reflow, &a, 20, 5000);
    LineModel_BeginAssistant(&reflow);
    LineModel_AppendAssistant(&reflow, SVL("abcdefghijklmnopq"));
    rev = LineModel_DisplayRevision(&reflow);
    LineModel_AppendAssistant(&reflow, SVL("r"));
    CHECK(LineModel_DisplayRevision(&reflow) != rev);
    LineModel_Release(&reflow);
  }

  {
    LineModel wrapped;
    LineModel_Init(&wrapped, &a, 20, 5000);
    LineModel_BeginAssistant(&wrapped);
    LineModel_AppendAssistant(&wrapped, SVL("- alpha beta gamma delta"));
    LineModel_EndAssistant(&wrapped);

    const SpanLine* first = LineModel_At(&wrapped, 0);
    const SpanLine* cont = FindRow(&a, &wrapped, "delta");
    CHECK(cont != nullptr && cont != first);
    CHECK_ALL(AllRowsFit(&wrapped, 20), RowStartsWith(&a, first, " \xe2\x80\xa2 \xe2\x80\x93 "),
              RowStartsWith(&a, cont, "     "));
    LineModel_Release(&wrapped);
  }

  {
    LineModel quoted;
    LineModel_Init(&quoted, &a, 20, 5000);
    LineModel_BeginAssistant(&quoted);
    LineModel_AppendAssistant(&quoted, SVL("> alpha beta gamma delta"));
    LineModel_EndAssistant(&quoted);

    const SpanLine* cont = FindRow(&a, &quoted, "delta");
    CHECK(cont != nullptr);
    CHECK_ALL(AllRowsFit(&quoted, 20), RowStartsWith(&a, cont, "   \xe2\x94\x82 "));
    LineModel_Release(&quoted);
  }

  {
    LineModel reflowMd;
    LineModel_Init(&reflowMd, &a, 30, 5000);
    LineModel_BeginAssistant(&reflowMd);
    LineModel_AppendAssistant(&reflowMd, SVL("---\n\n| a | b |\n|---|---|\n| 1 | 2 |"));
    LineModel_EndAssistant(&reflowMd);
    CHECK(AllRowsFit(&reflowMd, 30));
    LineModel_SetWidth(&reflowMd, 16);
    CHECK(AllRowsFit(&reflowMd, 16));
    LineModel_SetWidth(&reflowMd, 60);
    CHECK(AllRowsFit(&reflowMd, 60));
    LineModel_Release(&reflowMd);
  }

  {
    LineModel collapse;
    LineModel_Init(&collapse, &a, 40, 5000);
    LineModel_AddUser(&collapse, SVL("first line\nsecond line"), 0);
    u64 userId = collapse.Entries.Data[0].Id;
    u32 first = 0;
    u32 count = 0;
    CHECK(LineModel_FindEntryRows(&collapse, userId, &first, &count));
    CHECK_ALL(count == 3, LineModel_At(&collapse, first)->IsEntryStart,
              !LineModel_At(&collapse, first + 1)->IsEntryStart);
    CHECK(LineModel_ToggleEntry(&collapse, userId));
    bool found = LineModel_FindEntryRows(&collapse, userId, &first, &count);
    CHECK_ALL(LineModel_IsEntryCollapsed(&collapse, userId), found, count == 1,
              LineModel_At(&collapse, first)->HasHiddenContent,
              LineModel_At(&collapse, first)->HasRight);
    CHECK(LineModel_ToggleEntry(&collapse, userId));
    found = LineModel_FindEntryRows(&collapse, userId, &first, &count);
    CHECK_ALL(!LineModel_IsEntryCollapsed(&collapse, userId), found, count == 3);

    LineModel_BeginAssistant(&collapse);
    u64 assistantId = collapse.Entries.Data[1].Id;
    LineModel_AppendAssistant(&collapse, SVL("streaming assistant content that wraps"));
    CHECK(LineModel_ToggleEntry(&collapse, assistantId));
    found = LineModel_FindEntryRows(&collapse, assistantId, &first, &count);
    CHECK_ALL(found, count == 1, LineModel_At(&collapse, first)->HasHiddenContent);
    LineModel_AppendAssistant(&collapse, SVL(" and keeps growing"));
    found = LineModel_FindEntryRows(&collapse, assistantId, &first, &count);
    CHECK_ALL(found, count == 1);
    CHECK(LineModel_ToggleEntry(&collapse, assistantId));
    found = LineModel_FindEntryRows(&collapse, assistantId, &first, &count);
    CHECK_ALL(found, count > 1);
    LineModel_EndAssistant(&collapse);

    LineModel_AddNotice(&collapse, EntryKind::Info, SVL("notice line one\nnotice line two"));
    u64 noticeId = collapse.Entries.Data[2].Id;
    CHECK(!LineModel_IsEntryCollapsed(&collapse, noticeId));
    CHECK(LineModel_ToggleEntry(&collapse, noticeId));
    found = LineModel_FindEntryRows(&collapse, noticeId, &first, &count);
    CHECK_ALL(found, count == 1, LineModel_At(&collapse, first)->HasHiddenContent);
    LineModel_Release(&collapse);
  }

  {
    LineModel narrow;
    LineModel_Init(&narrow, &a, 7, 5000);
    LineModel_AddUser(&narrow, SVL("long prompt"), 0);
    CHECK_ALL(LineModel_Count(&narrow) > 1, !LineModel_At(&narrow, 0)->HasRight,
              RowStartsWith(&a, LineModel_At(&narrow, 0), " \xe2\x80\xba "),
              RowStartsWith(&a, LineModel_At(&narrow, 1), "   "), AllRowsFit(&narrow, 7));
    LineModel_Release(&narrow);
  }

  {
    LineModel wideGlyph;
    LineModel_Init(&wideGlyph, &a, 3, 5000);
    LineModel_BeginAssistant(&wideGlyph);
    LineModel_AppendAssistant(&wideGlyph, SVL("\xe4\xbd\xa0"));
    LineModel_EndAssistant(&wideGlyph);
    CHECK_ALL(AnyRowHas(&a, &wideGlyph, "\xe4\xbd\xa0"), AllRowsFit(&wideGlyph, 3));
    LineModel_Release(&wideGlyph);
  }

  {
    LineModel inc, batch;
    LineModel_Init(&inc, &a, 60, 5000);
    LineModel_Init(&batch, &a, 60, 5000);
    StrView full = SVL(
        "Intro paragraph.\n\n"
        "```cpp\nint x = 1;\n\nint y = 2;\n```\n\n"
        "- item one\n\n- item two\n\n"
        "Final paragraph line.\n");
    LineModel_BeginAssistant(&inc);
    for (u32 i = 0; i < full.Length; i += 7) {
      u32 n = i + 7 <= full.Length ? 7 : full.Length - i;
      LineModel_AppendAssistant(&inc, StrView{full.Data + i, n});
      LineModel_Layout(&inc);
    }
    CHECK(inc.StreamFrozenBytes > 0);
    LineModel_EndAssistant(&inc);

    LineModel_BeginAssistant(&batch);
    LineModel_AppendAssistant(&batch, full);
    LineModel_EndAssistant(&batch);
    CHECK(LineModel_Count(&inc) == LineModel_Count(&batch));
    bool rowsMatch = true;
    for (u32 i = 0; i < LineModel_Count(&inc); i++) {
      if (!StrView_Eq(RowText(&a, LineModel_At(&inc, i)),
                      RowText(&a, LineModel_At(&batch, i))))
        rowsMatch = false;
    }
    CHECK(rowsMatch);
    LineModel_Release(&inc);
    LineModel_Release(&batch);
  }

  {
    LineModel tools;
    LineModel_Init(&tools, &a, 100, 5000);
    AddTool(&tools, SVL("shell-id"), SVL("shell"), SVL("{\"command\":\"echo hi\"}"));
    AddTool(&tools, SVL("custom-id"), SVL("custom"), SVL("{\"path\":\"src/main.cpp\"}"));
    CHECK_ALL(BlankRows(&tools) == 0, tools.Entries.Count == 2,
              StrView_Eq(tools.Entries.Data[0].Tool.View.Marker, SVL("$")),
              tools.Entries.Data[0].Collapsed, tools.Entries.Data[1].Collapsed,
              !tools.Entries.Data[0].Tool.Done, !tools.Entries.Data[1].Tool.Done);

    CHECK(Finish(&tools, SVL("shell-id"), SVL("hi")));
    CHECK_ALL(tools.Entries.Data[0].Tool.Done, !tools.Entries.Data[1].Tool.Done);
    CHECK(Finish(&tools, SVL("custom-id"), SVL("alpha-preview\nbeta-preview\ngamma-preview")));
    const SpanLine* shellRow = FindRow(&a, &tools, "Shell echo hi");
    CHECK(shellRow != nullptr);
    CHECK_ALL(TextEq(shellRow->Spans.Data[1].Text, SVL("\xe2\x80\xa2")),
              shellRow->Spans.Data[1].St.Fg == tools.Theme.Ok,
              shellRow->Spans.Data[1].St.Attr == ATTR_NONE,
              AnyRowHas(&a, &tools, " \xe2\x80\xa2 Shell echo hi  exit 0 \xc2\xb7 1 line"),
              AnyRowHas(&a, &tools, "completed"),
              !AnyRowHas(&a, &tools, "alpha-preview"));
    u64 shellEntryId = tools.Entries.Data[0].Id;
    u64 customEntryId = tools.Entries.Data[1].Id;
    u32 customFirst = 0;
    u32 customRows = 0;
    bool found = LineModel_FindEntryRows(&tools, customEntryId, &customFirst, &customRows);
    CHECK_ALL(found, customRows == 1, !LineModel_At(&tools, customFirst)->HasHiddenContent);

    CHECK(LineModel_ToggleAllTools(&tools));
    CHECK_ALL(!LineModel_IsEntryCollapsed(&tools, shellEntryId),
              !LineModel_IsEntryCollapsed(&tools, customEntryId),
              AnyRowHas(&a, &tools, "alpha-preview"),
              AnyRowHas(&a, &tools, "beta-preview"),
              AnyRowHas(&a, &tools, "gamma-preview"));
    const SpanLine* customPreview = FindRow(&a, &tools, "alpha-preview");
    CHECK(customPreview != nullptr);
    CHECK_ALL(RowStartsWith(&a, customPreview, "   \xe2\x94\x82 "),
              customPreview->EntryId == customEntryId);
    CHECK(LineModel_ToggleAllTools(&tools));
    CHECK_ALL(LineModel_IsEntryCollapsed(&tools, shellEntryId),
              LineModel_IsEntryCollapsed(&tools, customEntryId),
              !AnyRowHas(&a, &tools, "alpha-preview"));

    CHECK(LineModel_ToggleEntry(&tools, shellEntryId));
    CHECK_ALL(!LineModel_IsEntryCollapsed(&tools, shellEntryId),
              LineModel_IsEntryCollapsed(&tools, customEntryId));
    CHECK(LineModel_ToggleAllTools(&tools));
    CHECK_ALL(!LineModel_IsEntryCollapsed(&tools, shellEntryId),
              !LineModel_IsEntryCollapsed(&tools, customEntryId));
    CHECK(LineModel_ToggleAllTools(&tools));

    AddTool(
        &tools, SVL("control-id"), SVL("shell"),
        SVL("{\"command\":\"first line\\n\\u001b[31msecond line\\u001b[0m\"}"));
    CHECK_ALL(AnyRowHas(&a, &tools, " \xe2\x80\xa2 Shell first line second line"),
              !StrView_Contains(StrBuf_View(&tools.Entries.Data[2].Tool.View.Detail), "\n"),
              !StrView_Contains(StrBuf_View(&tools.Entries.Data[2].Tool.View.Detail), "\x1b"));
    LineModel_Release(&tools);
  }

  {
    LineModel toolWrap;
    LineModel_Init(&toolWrap, &a, 16, 5000);
    AddTool(&toolWrap, SVL("shell"), SVL("shell"),
                      SVL("{\"command\":\"echo this command wraps\"}"));
    u64 shellId = toolWrap.Entries.Data[0].Id;
    CHECK_ALL(RowStartsWith(&a, LineModel_At(&toolWrap, 0), " \xe2\x80\xa2 "),
              LineModel_Count(&toolWrap) == 1, AllRowsFit(&toolWrap, 16),
              AnyRowHas(&a, &toolWrap, "\xe2\x80\xa6"));
    CHECK(LineModel_ToggleEntry(&toolWrap, shellId));
    CHECK(RowStartsWith(&a, LineModel_At(&toolWrap, 1), "   "));
    LineModel_Release(&toolWrap);
  }

  {
    LineModel compact;
    LineModel_Init(&compact, &a, 48, 5000);
    AddTool(&compact, SVL("unicode"), SVL("shell"),
                      SVL("{\"command\":\"echo src/a_very_long_directory/\xe4\xb8\xad\xe6\x96\x87/status.cpp\"}"));
    CHECK(Finish(&compact, SVL("unicode"), SVL("line 1\nline 2\nline 3")));
    const SpanLine* row = LineModel_At(&compact, 0);
    CHECK_ALL(LineModel_Count(&compact) == 1,
              RowHas(&a, row, "\xe2\x80\xa6"), RowHas(&a, row, "3 lines"));
    bool fits = true;
    for (u16 width = 1; width <= 100; width++) {
      LineModel_SetWidth(&compact, width);
      const SpanLine* header = LineModel_At(&compact, 0);
      DisplayRowLayout layout = LineModel_LayoutDisplayRow(header, width);
      StrView displayed = LineModel_ExtractDisplayRow(&a, &layout, 0, width);
      fits = fits && LineModel_Count(&compact) == 1 && AllRowsFit(&compact, width) &&
             TextWidth(displayed) <= width;
      if (width >= 32) fits = fits && StrView_Contains(displayed, "3 lines");
    }
    CHECK(fits);
    LineModel_SetWidth(&compact, 100);
    CHECK(LineModel_ToggleEntry(&compact, compact.Entries.Data[0].Id));
    CHECK_ALL(AnyRowHas(&a, &compact, "src/a_very_long_directory/"),
              TextEq(LineModel_At(&compact, 0)->Spans.Data[1].Text, SVL("\xe2\x96\xbe")),
              AnyRowHas(&a, &compact, "line 3"));
    LineModel_Release(&compact);
  }

  {
    LineModel failures;
    LineModel_Init(&failures, &a, 72, 5000, false);
    AddTool(&failures, SVL("custom-fail"), SVL("custom"), SVL("{\"x\":1}"));
    CHECK(Finish(&failures, SVL("custom-fail"),
                 SVL("Target text was not found.\nCheck the original text.\nMore details."), true));
    CHECK_ALL(failures.Entries.Data[0].Collapsed, LineModel_Count(&failures) == 3,
              AnyRowHas(&a, &failures, "Target text was not found."),
              !AnyRowHas(&a, &failures, "More details."));
    const SpanLine* excerpt = FindRow(&a, &failures, "Target text");
    CHECK(excerpt && TextEq(SpansWithFg(&a, excerpt, COL_DEFAULT), RowText(&a, excerpt)));
    CHECK(LineModel_ToggleEntry(&failures, failures.Entries.Data[0].Id));
    CHECK(AnyRowHas(&a, &failures, "More details."));
    CHECK(LineModel_ToggleEntry(&failures, failures.Entries.Data[0].Id));
    CHECK(!AnyRowHas(&a, &failures, "More details."));

    StrBuf result = StrBuf_Make(&a, 4096);
    for (u32 i = 0; i < 200; i++) StrBuf_AppendCStr(&result, "compiling source\n");
    StrBuf_AppendCStr(&result, "error C2065: unknown identifier\ncompilation stopped\n"
                              "extra output\n\nCommand exited with code 1");
    AddTool(&failures, SVL("build-fail"), SVL("shell"),
                      SVL("{\"command\":\"build\"}"), 1000);
    CHECK(LineModel_FinishTool(&failures, SVL("build-fail"), StrBuf_View(&result),
                               StrView{result.Data, 1500}, true, 4500));
    CHECK_ALL(AnyRowHas(&a, &failures, "error C2065: unknown identifier"),
              AnyRowHas(&a, &failures, "compilation stopped"),
              !AnyRowHas(&a, &failures, "compiling source"),
              !AnyRowHas(&a, &failures, "extra output"),
              AnyRowHas(&a, &failures, "exit 1"),
              failures.Entries.Data[1].Tool.ErrorExcerpt.Length <= 480);
    CHECK(LineModel_ToggleEntry(&failures, failures.Entries.Data[1].Id));
    CHECK_ALL(AnyRowHas(&a, &failures, "error C2065: unknown identifier"),
              AnyRowHas(&a, &failures, "compiling source"));
    LineModel_Release(&failures);
  }

  {
    LineModel simpleTurns;
    LineModel_Init(&simpleTurns, &a, 12, 5000);
    LineModel_AddNotice(&simpleTurns, EntryKind::Info, SVL("info message wraps\nnext"));
    const SpanLine* nextLine = FindRow(&a, &simpleTurns, "next");
    CHECK(nextLine != nullptr);
    CHECK_ALL(RowStartsWith(&a, LineModel_At(&simpleTurns, 0), " \xc2\xb7 info"),
              RowStartsWith(&a, LineModel_At(&simpleTurns, 1), "   message"),
              RowStartsWith(&a, nextLine, "   next"));
    LineModel_AddNotice(&simpleTurns, EntryKind::Error, SVL("error message wraps"));
    const SpanLine* error = FindRow(&a, &simpleTurns, "error");
    CHECK(error != nullptr);
    CHECK(RowStartsWith(&a, error, " ! "));
    LineModel_Release(&simpleTurns);
  }

  {
    LineModel themed;
    LineModel_Init(&themed, &a, 40, 5000, true, TuiThemeKind::Light);
    LineModel_AddUser(&themed, SVL("go"), 0);
    const SpanLine* row = FindRow(&a, &themed, "go");
    CHECK(row != nullptr && row->Spans.Data[1].St.Fg == themed.Theme.FgStrong);
    LineModel_SetThinking(&themed, 1000, 1200);
    row = FindRow(&a, &themed, "Thinking");
    CHECK(row != nullptr && row->Spans.Data[1].Live &&
          row->Spans.Data[1].St.Fg == themed.Theme.Muted);
    AddTool(&themed, SVL("t1"), SVL("shell"), SVL("{\"command\":\"echo a.md\"}"), 1000);
    row = FindRow(&a, &themed, "a.md");
    CHECK(row != nullptr && row->Spans.Data[1].St.Fg == themed.Theme.FgSoft);
    CHECK(Finish(&themed, SVL("t1"), SVL("ok")));
    row = FindRow(&a, &themed, "a.md");
    CHECK(row != nullptr && row->Spans.Data[1].St.Fg == themed.Theme.Ok);
    LineModel_BeginAssistant(&themed);
    LineModel_AppendAssistant(&themed, SVL("> quoted"));
    LineModel_EndAssistant(&themed);
    row = FindRow(&a, &themed, "quoted");
    CHECK(row != nullptr && TextEq(SpansWithFg(&a, row, themed.Theme.Faint), SVL("\xe2\x94\x82 ")));
    LineModel_Release(&themed);
  }

  {
    LineModel live;
    LineModel_Init(&live, &a, 40, 5000);
    LineModel_AddUser(&live, SVL("go"), 0);
    u32 rows = LineModel_Count(&live);
    CHECK(LineModel_SetThinking(&live, 1000, 1400));
    const SpanLine* last = LineModel_At(&live, LineModel_Count(&live) - 1);
    CHECK_ALL(live.Entries.Count == 2, live.Entries.Data[1].Kind == EntryKind::Thinking,
              RowHas(&a, last, "Thinking\xe2\x80\xa6"), !last->HasRight,
              !last->IsEntryStart);
    CHECK(!LineModel_SetThinking(&live, 1000, 1900));
    CHECK(LineModel_SetThinking(&live, 1000, 3100));
    last = LineModel_At(&live, LineModel_Count(&live) - 1);
    CHECK_ALL(live.Entries.Count == 2, live.Entries.Data[1].Thinking.ElapsedSeconds == 2,
              last->HasRight, TextEq(last->Right.Text, SVL("2s")));
    CHECK(LineModel_EndThinking(&live));
    CHECK_ALL(live.Entries.Count == 1, LineModel_Count(&live) == rows,
              !AnyRowHas(&a, &live, "Thinking"), !LineModel_EndThinking(&live));

    // Collapsible thinking with streamed reasoning text persists settled and toggles open/closed.
    LineModel_AppendThinking(&live, SVL("Check the cache ratio first.\nThen update status."));
    CHECK(LineModel_EndThinking(&live, 1800));
    CHECK(live.Entries.Count == 2);
    u64 thinkingId = live.Entries.Data[1].Id;
    CHECK_ALL(live.Entries.Data[1].Kind == EntryKind::Thinking,
              !live.Entries.Data[1].Thinking.Live,
              LineModel_IsEntryCollapsed(&live, thinkingId),
              AnyRowHas(&a, &live, "Thought for 1.8s"),
              AnyRowHas(&a, &live, "Check the cache"),
              !AnyRowHas(&a, &live, "Then update status."));
    CHECK(LineModel_ToggleEntry(&live, thinkingId));
    CHECK_ALL(!LineModel_IsEntryCollapsed(&live, thinkingId),
              AnyRowHas(&a, &live, "Then update status."));
    CHECK(LineModel_ToggleEntry(&live, thinkingId));
    CHECK(LineModel_IsEntryCollapsed(&live, thinkingId));

    LineModel_SetThinking(&live, 1000, 1200);
    AddTool(&live, SVL("t1"), SVL("read"), SVL("{\"path\":\"a.md\"}"));
    CHECK_ALL(live.Entries.Count == 3, live.Entries.Data[2].Kind == EntryKind::Tool,
              !AnyRowHas(&a, &live, "Thinking"));
    LineModel_SetThinking(&live, 1000, 1200);
    LineModel_BeginAssistant(&live);
    LineModel_AppendAssistant(&live, SVL("answer"));
    LineModel_EndAssistant(&live);
    CHECK_ALL(live.Entries.Count == 4, live.Entries.Data[3].Kind == EntryKind::Assistant,
              !AnyRowHas(&a, &live, "Thinking"));

    LineModel_SetThinking(&live, 1000, 1200);
    LineModel_AddUser(&live, SVL("also b"), 0, true);
    CHECK_ALL(live.Entries.Count == 5, live.Entries.Data[4].Kind == EntryKind::User,
              StrView_StartsWith(live.Entries.Data[4].Text.Timestamp,
                                 SVL("\xe2\x86\xb3 steer \xc2\xb7 ")),
              live.Entries.Data[4].Text.Timestamp.Length == 18);
    LineModel_Release(&live);
  }

  {
    LineModel footer;
    LineModel_Init(&footer, &a, 60, 5000);
    TurnStats stats = {};
    stats.DurationMs = 3400;
    stats.Tools = 2;
    stats.InputTokens = 1234;
    stats.OutputTokens = 842;
    LineModel_AddFooter(&footer, stats);
    const SpanLine* rule = LineModel_At(&footer, 0);
    CHECK_ALL(LineModel_Count(&footer) == 1, !rule->IsEntryStart,
              RowStartsWith(&a, rule,
                            "   3.4s \xc2\xb7 2 tools \xc2\xb7 "
                            "\xe2\x86\x91" "1.2k \xe2\x86\x93" "842"));
    stats = {};
    stats.DurationMs = 75000;
    stats.Tools = 1;
    stats.InputTokens = 2345;
    stats.CacheReadTokens = 10000;
    stats.OutputTokens = 1250000;
    LineModel_AddFooter(&footer, stats);
    stats = {};
    stats.DurationMs = 500;
    LineModel_AddFooter(&footer, stats);
    CHECK_ALL(AnyRowHas(&a, &footer,
                        "1m15s \xc2\xb7 1 tool \xc2\xb7 81% cache \xc2\xb7 "
                        "\xe2\x86\x91" "12k \xe2\x86\x93" "1.3M"),
              AnyRowHas(&a, &footer, "   0.5s"));
    LineModel_Release(&footer);
  }

  {
    LineModel summaries;
    LineModel_Init(&summaries, &a, 120, 5000);

    AddTool(&summaries, SVL("unknown"), SVL("custom"), SVL("{\"value\":1}"));
    bool unknownFinished = Finish(&summaries, SVL("unknown"), SVL("done"));
    CHECK_ALL(unknownFinished, AnyRowHas(&a, &summaries, "custom"),
              AnyRowHas(&a, &summaries, "completed"));

    AddTool(&summaries, SVL("error"), SVL("shell"), SVL("{\"command\":\"false\"}"));
    CHECK(Finish(&summaries, SVL("error"), SVL("Command exited with code 1"), true));
    const SpanLine* failed = FindRow(&a, &summaries, "Shell false  exit 1");
    CHECK(failed != nullptr);
    if (failed != nullptr) {
      CHECK_ALL(TextEq(failed->Spans.Data[1].Text, SVL("\xe2\x80\xa2")),
                failed->Spans.Data[1].St.Fg == summaries.Theme.Err);
    }

    struct ShellCase {
      StrView Result;
      bool IsError;
      const char* Expected;
    };
    ShellCase shellCases[] = {
        {SVL("a\nb\n"), false, "exit 0 \xc2\xb7 2 lines"},
        {SVL("(no output)"), false, "exit 0 \xc2\xb7 no output"},
        {SVL("x\ny\n\n[Showing lines 9-10 of 10 (50.0KB limit). Full output: o.log]"), false,
         "exit 0 \xc2\xb7 10 lines"},
        {SVL("partial\n\nCommand timed out after 5 seconds"), true, "timed out"},
        {SVL("partial\n\nCommand cancelled"), true, "cancelled"},
        {SVL("out\n\nCommand exited with code -2"), true, "exit -2"},
        {SVL("failed to run command: missing"), true, "failed"},
    };
    bool shellMatch = true;
    for (u32 i = 0; i < sizeof(shellCases) / sizeof(shellCases[0]); i++) {
      AddTool(&summaries, SVL("sh"), SVL("shell"), SVL("{\"command\":\"run\"}"));
      bool finished = Finish(&summaries, SVL("sh"), shellCases[i].Result, shellCases[i].IsError);
      const ToolEntry& tool = summaries.Entries.Data[summaries.Entries.Count - 1].Tool;
      shellMatch = finished && TextEq(StrBuf_View(&tool.View.Outcome), SV(shellCases[i].Expected)) &&
                   shellMatch;
    }
    CHECK(shellMatch);

    AddTool(&summaries, SVL("ask"), SVL("ask_user"),
            SVL("{\"question\":\"Which DB?\",\"choices\":[\"PostgreSQL\",\"MySQL\"]}"));
    CHECK(Finish(&summaries, SVL("ask"), SVL("PostgreSQL")));
    CHECK_ALL(AnyRowHas(&a, &summaries, " \xe2\x80\xa2 Ask user \"Which DB?\"  PostgreSQL"),
              !AnyRowHas(&a, &summaries, "choices"));

    AddTool(&summaries, SVL("ask-long"), SVL("ask_user"), SVL("{\"question\":\"Why?\"}"));
    StrBuf longAnswer = StrBuf_Make(&a, 128);
    for (u32 i = 0; i < 100; i++) StrBuf_AppendChar(&longAnswer, i == 30 ? '\n' : 'x');
    CHECK(Finish(&summaries, SVL("ask-long"), StrBuf_View(&longAnswer)));
    StrView longOutcome =
        StrBuf_View(&summaries.Entries.Data[summaries.Entries.Count - 1].Tool.View.Outcome);
    CHECK_ALL(longOutcome.Length == 63, StrView_EndsWith(longOutcome, SVL("...")),
              !StrView_Contains(longOutcome, "\n"));

    struct AskCase {
      StrView Args;
      StrView Result;
      bool IsError;
      const char* Detail;
      const char* Outcome;
    };
    AskCase askCases[] = {
        {SVL("{\"permission_request_id\":\"p1\"}"),
         SVL("Permission granted for this session. Retry the exact original tool call."), false,
         "permission request", "granted"},
        {SVL("{\"permission_request_id\":\"p2\"}"),
         SVL("Permission denied. Do not retry the unchanged tool call."), false,
         "permission request", "denied"},
        {SVL("{\"question\":\"Go?\"}"),
         SVL("the user dismissed the question without answering"), true, "\"Go?\"", "dismissed"},
        {SVL("{\"question\":\"Go?\"}"),
         SVL("no user is available to answer questions in this session; proceed without asking"),
         true, "\"Go?\"", "unavailable"},
    };
    bool askMatch = true;
    for (u32 i = 0; i < sizeof(askCases) / sizeof(askCases[0]); i++) {
      AddTool(&summaries, SVL("ask-case"), SVL("ask_user"), askCases[i].Args);
      bool finished =
          Finish(&summaries, SVL("ask-case"), askCases[i].Result, askCases[i].IsError);
      const ToolEntry& tool = summaries.Entries.Data[summaries.Entries.Count - 1].Tool;
      askMatch = finished && tool.View.Kind == ToolViewKind::Ask &&
                 TextEq(StrBuf_View(&tool.View.Detail), SV(askCases[i].Detail)) &&
                 TextEq(StrBuf_View(&tool.View.Outcome), SV(askCases[i].Outcome)) && askMatch;
    }
    CHECK(askMatch);

    LineModel_AddTool(&summaries, SVL("unlabeled"), SVL("shell"), SVL("{\"command\":\"pwd\"}"));
    LineModel_AddTool(&summaries, SVL("relabeled"), SVL("shell"), SVL("{\"command\":\"pwd\"}"), 0,
                      SVL("Run"));
    CHECK_ALL(AnyRowHas(&a, &summaries, " \xe2\x80\xa2 shell pwd"),
              AnyRowHas(&a, &summaries, " \xe2\x80\xa2 Run pwd"),
              StrView_Eq(summaries.Entries.Data[summaries.Entries.Count - 1].Tool.View.Marker,
                         SVL("$")));
    LineModel_Release(&summaries);
  }

  {
    LineModel noColor;
    LineModel_Init(&noColor, &a, 40, 5000, false);
    LineModel_AddUser(&noColor, SVL("plain"), 0);
    CHECK(LineModel_At(&noColor, 0)->Spans.Data[1].St.Fg == COL_DEFAULT);
    AddTool(&noColor, SVL("id"), SVL("shell"), SVL("{\"command\":\"echo\"}"));
    CHECK(Finish(&noColor, SVL("id"), SVL("ok")));
    const SpanLine* row = FindRow(&a, &noColor, " \xe2\x80\xa2 Shell echo");
    CHECK(row != nullptr);
    CHECK(row->Spans.Data[1].St.Fg == COL_DEFAULT);
    LineModel_Release(&noColor);
  }

  {
    LineModel themed;
    LineModel_Init(&themed, &a, 40, 5000, true, TuiThemeKind::Dark);
    LineModel_AddUser(&themed, SVL("hi"), 0);
    AddTool(&themed, SVL("t1"), SVL("shell"), SVL("{\"command\":\"echo\"}"));
    CHECK(Finish(&themed, SVL("t1"), SVL("ok")));
    Color darkFgStrong = themed.Theme.FgStrong;
    u64 beforeRevision = LineModel_DisplayRevision(&themed);
    u32 beforeRows = LineModel_Count(&themed);
    CHECK(!LineModel_SetTheme(&themed, TuiTheme_Make(TuiThemeKind::Dark, true)));
    CHECK(LineModel_DisplayRevision(&themed) == beforeRevision);

    TuiTheme light = TuiTheme_Make(TuiThemeKind::Light, true);
    CHECK(LineModel_SetTheme(&themed, light));
    CHECK_ALL(themed.Theme.Kind == TuiThemeKind::Light,
              LineModel_Count(&themed) == beforeRows,
              LineModel_DisplayRevision(&themed) != beforeRevision,
              LineModel_At(&themed, 0)->Spans.Data[1].St.Fg == light.FgStrong,
              light.FgStrong != darkFgStrong);
    LineModel_Release(&themed);
  }

  {
    LineModel timed;
    LineModel_Init(&timed, &a, 60, 5000);
    AddTool(&timed, SVL("slow"), SVL("shell"), SVL("{\"command\":\"make\"}"), 1000);
    AddTool(&timed, SVL("fast"), SVL("shell"), SVL("{\"command\":\"true\"}"), 1000);
    const SpanLine* slowRow = FindRow(&a, &timed, "Shell make");
    CHECK_ALL(timed.LiveTools == 2, slowRow != nullptr);
    if (slowRow != nullptr) {
      CHECK_ALL(slowRow->Spans.Data[1].Live, slowRow->Spans.Data[1].St.Fg == timed.Theme.FgSoft,
                !slowRow->HasRight);
      DisplayRowLayout layout = LineModel_LayoutDisplayRow(slowRow, 60);
      layout.LiveGlyph = SVL("\xe2\xa0\x8b");
      DisplayRowIterator iterator = {};
      DisplayRowRun run = {};
      StrBuf painted = StrBuf_Make(&a, 64);
      while (LineModel_NextDisplayRowRun(&layout, &iterator, &run))
        StrBuf_Append(&painted, run.Text);
      CHECK_ALL(StrView_StartsWith(StrBuf_View(&painted), SVL(" \xe2\xa0\x8b Shell make")),
                TextEq(ExtractRow(&a, slowRow, 60, 0, 13), SVL(" \xe2\xa0\x8b Shell make")));
    }

    bool subSecondTick = LineModel_TickTools(&timed, 1900);
    bool secondTick = LineModel_TickTools(&timed, 3500);
    CHECK_ALL(!subSecondTick, secondTick);
    slowRow = FindRow(&a, &timed, "Shell make");
    CHECK_ALL(slowRow != nullptr, slowRow && slowRow->HasRight,
              slowRow && TextEq(slowRow->Right.Text, SVL("2s")));
    CHECK(!LineModel_TickTools(&timed, 3900));

    CHECK(LineModel_FinishTool(&timed, SVL("slow"), SVL("ok"), SVL("ok"), false, 5240));
    CHECK(LineModel_FinishTool(&timed, SVL("fast"), SVL("x"), SVL("x"), false, 1400));
    slowRow = FindRow(&a, &timed, "Shell make");
    const SpanLine* fastRow = FindRow(&a, &timed, "Shell true");
    CHECK_ALL(timed.LiveTools == 0, slowRow != nullptr, fastRow != nullptr,
              slowRow && !slowRow->Spans.Data[1].Live,
              slowRow && TextEq(slowRow->Right.Text, SVL("4.2s")),
              fastRow && !fastRow->HasRight);

    AddTool(&timed, SVL("lost"), SVL("shell"), SVL("{\"command\":\"hang\"}"), 6000);
    CHECK(timed.LiveTools == 1);
    LineModel_SettleTools(&timed);
    const SpanLine* lostRow = FindRow(&a, &timed, "Shell hang");
    CHECK_ALL(timed.LiveTools == 0, lostRow != nullptr, lostRow && !lostRow->Spans.Data[1].Live);
    CHECK(!LineModel_TickTools(&timed, 99000));
    LineModel_Release(&timed);
  }

  {
    LineModel tail;
    LineModel_Init(&tail, &a, 60, 5000);
    AddTool(&tail, SVL("t"), SVL("shell"), SVL("{\"command\":\"build\"}"), 1);
    u64 tailId = tail.Entries.Data[0].Id;
    CHECK_ALL(LineModel_Count(&tail) == 1, !LineModel_At(&tail, 0)->HasHiddenContent);
    CHECK(LineModel_UpdateTool(&tail, SVL("t"), SVL("l1\nl2\nl3\nl4\nl5\nl6\nl7\n")));
    CHECK_ALL(LineModel_Count(&tail) == 3, !LineModel_At(&tail, 0)->HasHiddenContent,
              !AnyRowHas(&a, &tail, "l5"), AnyRowHas(&a, &tail, "l6"),
              AnyRowHas(&a, &tail, "l7"));
    CHECK(LineModel_ToggleEntry(&tail, tailId));
    CHECK_ALL(LineModel_Count(&tail) == 6, !AnyRowHas(&a, &tail, "l2"),
              AnyRowHas(&a, &tail, "l3"), AnyRowHas(&a, &tail, "l7"));
    CHECK(LineModel_UpdateTool(&tail, SVL("t"), SVL("l8\n")));
    CHECK_ALL(LineModel_Count(&tail) == 2, AnyRowHas(&a, &tail, "l8"),
              !AnyRowHas(&a, &tail, "l7"));
    CHECK(LineModel_ToggleEntry(&tail, tailId));
    CHECK(LineModel_UpdateTool(&tail, SVL("t"), SVL("l9\nl10\n")));
    CHECK_ALL(LineModel_Count(&tail) == 3, AnyRowHas(&a, &tail, "l10"),
              !AnyRowHas(&a, &tail, "l8"));
    CHECK(LineModel_FinishTool(&tail, SVL("t"), SVL("l9\nl10\n"),
                               SVL("l9\nl10\n"), false, 3000));
    CHECK_ALL(LineModel_Count(&tail) == 1, !AnyRowHas(&a, &tail, "l10"),
              AnyRowHas(&a, &tail, "exit 0"), !AnyRowHas(&a, &tail, "running"));
    LineModel_Release(&tail);
  }

  {
    LineModel bounded;
    LineModel_Init(&bounded, &a, 100, 50);
    AddTool(&bounded, SVL("one"), SVL("read"), SVL("{\"path\":\"one.txt\"}"));
    bool firstFinished =
        Finish(&bounded, SVL("one"), SVL("first-preview-that-fits-on-one-row"));
    AddTool(&bounded, SVL("two"), SVL("read"), SVL("{\"path\":\"two.txt\"}"));
    bool secondFinished =
        Finish(&bounded, SVL("two"), SVL("second-preview-that-fits-on-one-row"));
    CHECK_ALL(firstFinished, secondFinished);
    CHECK(LineModel_ToggleAllTools(&bounded));
    LineModel_Layout(&bounded);
    usize expandedUsed = bounded.LiveRowsBytes;
    CHECK_ALL(LineModel_Count(&bounded) <= bounded.Cap,
              AnyRowHas(&a, &bounded, "first-preview-that-fits-on-one-row"),
              AnyRowHas(&a, &bounded, "second-preview-that-fits-on-one-row"));
    CHECK(LineModel_ToggleAllTools(&bounded));
    LineModel_Layout(&bounded);
    CHECK(LineModel_ToggleAllTools(&bounded));
    LineModel_Layout(&bounded);
    CHECK_ALL(bounded.LiveRowsBytes == expandedUsed,
              LineModel_Count(&bounded) <= bounded.Cap);
    for (u32 i = 0; i < 1000; i++) {
      LineModel_ToggleAllTools(&bounded);
      LineModel_Layout(&bounded);
    }
    CHECK_ALL(bounded.LiveRowsBytes == expandedUsed,
              bounded.RowsMem.Used <= 64 * 1024 + 2 * bounded.LiveRowsBytes,
              AnyRowHas(&a, &bounded, "first-preview-that-fits-on-one-row"),
              AnyRowHas(&a, &bounded, "second-preview-that-fits-on-one-row"));
    LineModel_Release(&bounded);
  }

  {
    LineModel cached;
    LineModel_Init(&cached, &a, 80, 5000);
    for (u32 i = 0; i < 24; i++)
      LineModel_AddNotice(&cached, EntryKind::Info, SVL("retained history"));
    CHECK_ALL(cached.RowsMem.Used == 0, cached.LayoutMem.Used == 0);
    LineModel_Layout(&cached);
    const SpanLine* history[24] = {};
    for (u32 i = 0; i < 24; i++) history[i] = cached.Entries.Data[i].Rows.Data;
    usize historyBytes = cached.RowsMem.Used;

    LineModel_AddUser(&cached, SVL("next prompt"), 0);
    AddTool(&cached, SVL("tool"), SVL("shell"), SVL("{\"command\":\"echo ok\"}"));
    for (u32 i = 0; i < 128; i++)
      CHECK(LineModel_UpdateTool(&cached, SVL("tool"), SVL("progress")));
    CHECK(cached.RowsMem.Used == historyBytes);
    CHECK(LineModel_FinishTool(&cached, SVL("tool"), SVL("exit code: 0"),
                               SVL("final preview"), false));
    LineModel_Layout(&cached);
    bool untouched = true;
    for (u32 i = 0; i < 24; i++)
      untouched = untouched && history[i] == cached.Entries.Data[i].Rows.Data;
    CHECK(untouched);
    usize beforeStream = cached.RowsMem.Used;
    LineModel_BeginAssistant(&cached);
    for (u32 i = 0; i < 512; i++) LineModel_AppendAssistant(&cached, SVL("x"));
    CHECK_ALL(cached.RowsMem.Used == beforeStream,
              cached.Entries.Data[26].Rows.Count == 0);
    LineModel_Layout(&cached);
    CHECK_ALL(cached.RowsMem.Used == beforeStream + cached.Entries.Data[26].RowsBytes,
              cached.Entries.Data[26].Text.Content.Length == 512);
    for (u32 i = 0; i < 24; i++)
      untouched = untouched && history[i] == cached.Entries.Data[i].Rows.Data;
    CHECK(untouched);
    LineModel_EndAssistant(&cached);
    LineModel_Layout(&cached);

    cached.Cap = 8;
    LineModel_AddNotice(&cached, EntryKind::Info, SVL("newest"));
    usize beforeEviction = cached.RowsMem.Used;
    LineModel_Layout(&cached);
    CHECK_ALL(cached.Entries.Count == 1, LineModel_Count(&cached) == 1,
              cached.RowsMem.Used == beforeEviction + cached.Entries.Data[0].RowsBytes,
              AnyRowHas(&a, &cached, "newest"));
    LineModel_Release(&cached);
  }

  {
    LineModel bulk;
    LineModel_Init(&bulk, &a, 80, 20);
    for (u32 i = 0; i < 20; i++)
      AddTool(&bulk, StrView{}, SVL("custom"), SVL("{}"));
    LineModel_Layout(&bulk);
    const SpanLine* survivor = bulk.Entries.Data[19].Rows.Data;
    u64 survivorId = bulk.Entries.Data[19].Id;
    usize before = bulk.RowsMem.Used;
    StrBuf tail = StrBuf_Make(&a, 64);
    for (u32 i = 0; i < 16; i++) StrBuf_AppendCStr(&tail, "tail\n");
    StrBuf_AppendCStr(&tail, "last");
    LineModel_AddNotice(&bulk, EntryKind::Info, StrBuf_View(&tail));
    LineModel_Layout(&bulk);
    CHECK_ALL(bulk.Entries.Count == 3, bulk.Entries.Data[1].Id == survivorId,
              bulk.Entries.Data[1].Rows.Data == survivor,
              bulk.RowsMem.Used == before + bulk.Entries.Data[2].RowsBytes,
              LineModel_Count(&bulk) == 20);
    LineModel_Release(&bulk);
  }

  {
    const u32 historyCounts[] = {16, 256, 1024};
    for (u32 n = 0; n < 3; n++) {
      u32 historyCount = historyCounts[n];
      LineModel tail;
      LineModel_Init(&tail, &a, 80, historyCount * 2 + 4);
      for (u32 i = 0; i < historyCount; i++)
        LineModel_AddNotice(&tail, EntryKind::Info, SVL("history"));
      LineModel_Layout(&tail);
      LineModel_BeginAssistant(&tail);
      LineModel_AppendAssistant(&tail, SVL("tail"));
      LineModel_Layout(&tail);
      const SpanLine* historyCache = tail.Entries.Data[0].Rows.Data;
      const SpanLine* survivor = LineModel_At(&tail, 2);
      u64 expanded = tail.ExpandedEntryId;
      for (u32 row = 0; row < tail.AssistantStart; row++) {
        SpanLine* flat = &tail.Lines.Data[(tail.LinesHead + row) % tail.Lines.Capacity];
        flat->Continuation.Text = SVL("flat-only sentinel");
      }
      CHECK(historyCache[0].Continuation.Text.Length == 0);
      for (u32 i = 0; i < 64; i++) LineModel_AppendAssistant(&tail, SVL("x"));
      CHECK_ALL(tail.FirstDirtyEntry == historyCount,
                tail.Entries.Count - tail.FirstDirtyEntry == 1,
                !tail.PreviewBudgetDirty, tail.LayoutEntries == historyCount + 1);
      LineModel_Layout(&tail);
      bool untouched = tail.Entries.Data[0].Rows.Data == historyCache &&
                       tail.ExpandedEntryId == expanded;
      for (u32 row = 0; row < tail.AssistantStart; row++)
        untouched = untouched && StrView_Eq(LineModel_At(&tail, row)->Continuation.Text,
                                            SVL("flat-only sentinel"));
      CHECK(untouched);

      LineModel_AppendAssistant(&tail, SVL("\nnext\nthird\nfourth\nfifth"));
      CHECK_ALL(tail.FirstDirtyEntry == historyCount, !tail.PreviewBudgetDirty);
      LineModel_Layout(&tail);
      CHECK_ALL(tail.RowOffset == 1, LineModel_Count(&tail) == tail.Cap,
                LineModel_At(&tail, 1) == survivor,
                tail.Entries.Data[0].Rows.Data == historyCache);
      untouched = true;
      for (u32 row = 0; row < tail.AssistantStart; row++)
        untouched = untouched && StrView_Eq(LineModel_At(&tail, row)->Continuation.Text,
                                            SVL("flat-only sentinel"));
      CHECK(untouched);
      LineModel_Release(&tail);
    }
  }

  {
    LineModel middle;
    LineModel_Init(&middle, &a, 80, 100);
    LineModel_AddNotice(&middle, EntryKind::Info, SVL("first"));
    LineModel_AddNotice(&middle, EntryKind::Info, SVL("second"));
    AddTool(&middle, SVL("middle"), SVL("read"), SVL("{\"path\":\"file\"}"));
    LineModel_AddNotice(&middle, EntryKind::Info, SVL("later"));
    LineModel_Layout(&middle);
    const SpanLine* suffixCache = middle.Entries.Data[3].Rows.Data;
    middle.Lines.Data[middle.LinesHead].Continuation.Text = SVL("untouched prefix");
    CHECK(Finish(&middle, SVL("middle"), SVL("a\nb\nc")));
    CHECK(LineModel_ToggleEntry(&middle, middle.Entries.Data[2].Id));
    CHECK(middle.FirstDirtyEntry == 2);
    LineModel_Layout(&middle);
    u32 first = 0;
    u32 count = 0;
    CHECK(LineModel_FindEntryRows(&middle, middle.Entries.Data[3].Id, &first, &count));
    CHECK_ALL(first == 9, count == 1, middle.Entries.Data[3].Rows.Data == suffixCache,
              StrView_Eq(LineModel_At(&middle, 0)->Continuation.Text, SVL("untouched prefix")),
              RowHas(&a, LineModel_At(&middle, first), "later"));
    CHECK(LineModel_ToggleEntry(&middle, middle.Entries.Data[2].Id));
    LineModel_Layout(&middle);
    CHECK(LineModel_FindEntryRows(&middle, middle.Entries.Data[3].Id, &first, &count));
    CHECK_ALL(first == 6, count == 1, middle.Entries.Data[3].Rows.Data == suffixCache,
              StrView_Eq(LineModel_At(&middle, 0)->Continuation.Text, SVL("untouched prefix")));
    LineModel_Release(&middle);
  }

  {
    LineModel shrinking;
    LineModel_Init(&shrinking, &a, 40, 8);
    for (u32 i = 0; i < 4; i++)
      LineModel_AddNotice(&shrinking, EntryKind::Info, SVL("history"));
    LineModel_Layout(&shrinking);
    LineModel_BeginAssistant(&shrinking);
    LineModel_AppendAssistant(&shrinking, SVL("one\ntwo\nthree\nfour"));
    LineModel_Layout(&shrinking);
    CHECK(shrinking.RowOffset == 4);
    const SpanLine* preserved = LineModel_At(&shrinking, 0);
    shrinking.Lines.Data[shrinking.LinesHead].Continuation.Text = SVL("preserved slot");
    LineModel_AppendAssistant(&shrinking, SVL("\n---"));
    LineModel_Layout(&shrinking);
    u32 first = 0;
    u32 count = 0;
    CHECK_ALL(shrinking.RowOffset == 1, LineModel_Count(&shrinking) == 8,
              LineModel_At(&shrinking, 3) == preserved,
              StrView_Eq(LineModel_At(&shrinking, 3)->Continuation.Text, SVL("preserved slot")),
              RowHas(&a, LineModel_At(&shrinking, 1), "history"),
              LineModel_FindEntryRows(&shrinking, shrinking.Entries.Data[1].Id, &first, &count));
    CHECK_ALL(first == 1, count == 1);
    LineModel_Release(&shrinking);
  }

  {
    LineModel incremental;
    LineModel reference;
    LineModel_Init(&incremental, &a, 24, 10);
    LineModel_Init(&reference, &a, 24, 10);
    for (u32 i = 0; i < 4; i++) {
      LineModel_AddNotice(&incremental, EntryKind::Info, SVL("history"));
      LineModel_AddNotice(&reference, EntryKind::Info, SVL("history"));
    }
    LineModel_Layout(&incremental);
    LineModel_Layout(&reference);
    LineModel_BeginAssistant(&incremental);
    LineModel_BeginAssistant(&reference);
    const StrView parts[] = {
        SVL("# Title\n\n"), SVL("```cpp\n"), SVL("one\ntwo\nthree\nfour\n"),
        SVL("`"), SVL("`"), SVL("`\n"), SVL("\nlast **"), SVL("word**"),
        SVL("\n\n| a | b |\n"), SVL("| --- | --- |\n"), SVL("| cell | value |\n")};
    for (u32 p = 0; p < sizeof(parts) / sizeof(parts[0]); p++) {
      LineModel_AppendAssistant(&incremental, parts[p]);
      LineModel_AppendAssistant(&reference, parts[p]);
      TuiTheme orig = reference.Theme;
      LineModel_SetTheme(&reference, TuiTheme_Make(TuiThemeKind::Light, orig.Color));
      LineModel_SetTheme(&reference, orig);
      LineModel_Layout(&incremental);
      LineModel_Layout(&reference);
      bool same = LineModel_Count(&incremental) == LineModel_Count(&reference) &&
                  incremental.AssistantStart == reference.AssistantStart &&
                  incremental.AssistantRowOffset == reference.AssistantRowOffset;
      for (u32 row = 0; same && row < LineModel_Count(&incremental); row++) {
        const SpanLine* actual = LineModel_At(&incremental, row);
        const SpanLine* expected = LineModel_At(&reference, row);
        DisplayRowLayout actualLayout = LineModel_LayoutDisplayRow(actual, 24);
        DisplayRowLayout expectedLayout = LineModel_LayoutDisplayRow(expected, 24);
        same = actual->EntryId == expected->EntryId &&
               actual->IsEntryStart == expected->IsEntryStart &&
               LineModel_HashDisplayRow(&actualLayout, 0, 24) ==
                   LineModel_HashDisplayRow(&expectedLayout, 0, 24);
      }
      CHECK(same);
    }
    LineModel_Release(&incremental);
    LineModel_Release(&reference);
  }

  {
    LineModel backlog;
    LineModel_Init(&backlog, &a, 80, 5);
    for (u32 i = 0; i < 2048; i++)
      LineModel_AddNotice(&backlog, EntryKind::Info, SVL("notice"));
    CHECK(backlog.RowsMem.Used == 0);
    LineModel_Layout(&backlog);
    CHECK_ALL(backlog.Entries.Count == 3, LineModel_Count(&backlog) == 5,
              backlog.Entries.Data[0].Id == 2046,
              backlog.RowsMem.Used <= backlog.LiveRowsBytes + backlog.Entries.Data[0].RowsBytes);
    LineModel_Release(&backlog);
  }

  {
    LineModel croppedHistory;
    LineModel_Init(&croppedHistory, &a, 20, 3);
    LineModel_AddUser(&croppedHistory, SVL("history"), 0);
    LineModel_Layout(&croppedHistory);
    const SpanLine* history = croppedHistory.Entries.Data[0].Rows.Data;
    LineModel_BeginAssistant(&croppedHistory);
    LineModel_AppendAssistant(&croppedHistory, SVL("one\ntwo\nthree\nfour"));
    LineModel_Layout(&croppedHistory);
    u64 revision = LineModel_DisplayRevision(&croppedHistory);
    u32 offset = croppedHistory.AssistantRowOffset;
    CHECK_ALL(croppedHistory.Entries.Count == 2, offset == 2,
              croppedHistory.AssistantStart == 0,
              RowHas(&a, LineModel_At(&croppedHistory, 0), "two"));
    LineModel_AppendAssistant(&croppedHistory, SVL("x"));
    CHECK(LineModel_DisplayRevision(&croppedHistory) == revision);
    CHECK_ALL(croppedHistory.AssistantRowOffset == offset,
              croppedHistory.Entries.Data[0].Rows.Data == history,
              RowHas(&a, LineModel_At(&croppedHistory, 2), "fourx"));
    LineModel_EndAssistant(&croppedHistory);
    LineModel_Layout(&croppedHistory);
    CHECK_ALL(croppedHistory.Entries.Count == 1, LineModel_Count(&croppedHistory) == 3,
              RowHas(&a, LineModel_At(&croppedHistory, 0), "two"),
              RowHas(&a, LineModel_At(&croppedHistory, 2), "fourx"));
    LineModel_Release(&croppedHistory);
  }

  {
    LineModel previews;
    LineModel_Init(&previews, &a, 40, 5);
    AddTool(&previews, SVL("first"), SVL("read"), SVL("{\"path\":\"one\"}"));
    Finish(&previews, SVL("first"), SVL("first a\nfirst b\nfirst c"));
    AddTool(&previews, SVL("second"), SVL("read"), SVL("{\"path\":\"two\"}"));
    Finish(&previews, SVL("second"), SVL("second a\nsecond b\nsecond c"));
    LineModel_Layout(&previews);
    LineModel_ToggleAllTools(&previews);
    LineModel_Layout(&previews);
    CHECK_ALL(previews.Entries.Count == 2, !previews.Entries.Data[0].PreviewShown,
              previews.Entries.Data[1].PreviewShown, LineModel_Count(&previews) == 5,
              !AnyRowHas(&a, &previews, "first a"), AnyRowHas(&a, &previews, "second a"));
    LineModel_ToggleEntry(&previews, previews.Entries.Data[1].Id);
    LineModel_Layout(&previews);
    CHECK_ALL(previews.Entries.Data[0].PreviewShown, !previews.Entries.Data[1].PreviewShown,
              AnyRowHas(&a, &previews, "first a"), !AnyRowHas(&a, &previews, "second a"));
    const SpanLine* firstCache = previews.Entries.Data[0].Rows.Data;
    usize beforeProbe = previews.RowsMem.Used;
    CHECK(!LineModel_FitsAtWidth(&previews, 20, 4));
    CHECK_ALL(previews.Entries.Data[0].Rows.Data == firstCache,
              previews.RowsMem.Used == beforeProbe, previews.Width == 40);
    LineModel_Release(&previews);
  }

  {
    LineModel parseMemory;
    LineModel_Init(&parseMemory, &a, 80, 5000);
    StrBuf args = StrBuf_Make(&a, 5000);
    StrBuf_AppendCStr(&args, "{\"command\":\"echo large.txt\",\"extra\":\"");
    for (u32 i = 0; i < 4096; i++) StrBuf_AppendChar(&args, 'x');
    StrBuf_AppendCStr(&args, "\"}");
    usize before = a.Used;
    AddTool(&parseMemory, SVL("id"), SVL("shell"), StrBuf_View(&args));
    CHECK_ALL(a.Used - before < 2048, AnyRowHas(&a, &parseMemory, "Shell echo large.txt"));
    LineModel_Release(&parseMemory);
  }

  {
    LineModel settled;
    LineModel_Init(&settled, &a, 60, 5000);
    LineModel_BeginAssistant(&settled);
    LineModel_AppendAssistant(&settled, SVL("hello\n``"));
    LineModel_Layout(&settled);
    CHECK_ALL(AnyRowHas(&a, &settled, "hello"), !AnyRowHas(&a, &settled, "``"));
    LineModel_EndAssistant(&settled);
    LineModel_Layout(&settled);
    CHECK_ALL(AnyRowHas(&a, &settled, "hello"), AnyRowHas(&a, &settled, "``"));
    LineModel_Release(&settled);
  }

  ArenaRelease(&a);
  TestLineModelFuzz();
}
