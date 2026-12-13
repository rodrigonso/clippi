#pragma once
#include "base/array.h"
#include "base/str.h"
#include "term/cell.h"
#include "tui/theme.h"
#include "tui/toolview.h"

enum class SpanRole : u8 {
  Content = 0,
  Decorative = 1,
  TabSeparator = 2,
};

enum class RowWrap : u8 {
  HardNewline = 0,
  SoftSpace = 1,
  SoftDirect = 2,
};

struct Span {
  StrView Text;
  Style St;
  bool KeepLeading = false;
  bool Live = false;
  SpanRole Role = SpanRole::Content;
};

inline Span Span_Decorative(StrView text, Style st = StyleDefault(),
                            bool keepLeading = true, bool live = false) {
  return Span{text, st, keepLeading, live, SpanRole::Decorative};
}

struct SpanLine {
  Array<Span> Spans;
  Span Right;
  Span Continuation;
  Span Hidden;
  u64 EntryId;
  bool HasRight;
  bool HasContinuation;
  bool HasHiddenContent;
  bool IsEntryStart;
  bool SkipOnCopy;
  RowWrap Wrap;
};

struct DisplayRowLayout {
  const SpanLine* Line;
  StrView LiveGlyph;
  u16 Columns;
  u16 LeftLimit;
  u16 HiddenColumn;
  u16 RightColumn;
  u16 ContentEnd;
  bool HasContent;
};

struct DisplayRowRun {
  StrView Text;
  Style St;
  u16 Column;
  u16 CellWidth;
  SpanRole Role;
};

struct DisplayRowIterator {
  u32 SpanIndex;
  u16 Column;
};

struct DisplayRowRange {
  u16 Start;
  u16 End;
};

enum class EntryKind : u8 { User, Assistant, Tool, Info, Error, Thinking, Footer };

struct TextEntry {
  StrBuf Content;
  StrView Timestamp;
};

struct ThinkingEntry {
  StrBuf Content;
  u64 DurationMs;
  u32 ElapsedSeconds;
  bool Live;
};

struct TurnStats {
  u64 DurationMs;
  u64 InputTokens;
  u64 CacheReadTokens;
  u64 OutputTokens;
  u32 Tools;
};

struct ToolEntry {
  StrView Id;
  ToolView View;
  StrBuf Preview;
  StrView ErrorExcerpt;
  u64 StartMs;
  u64 EndMs;
  u32 ElapsedSeconds;
  bool Done;
  bool Error;
  bool Live;
};

struct Entry {
  u64 Id;
  EntryKind Kind;
  bool Collapsed;
  bool Dirty;
  bool PreviewShown;
  bool Separator;
  u32 PreviewRows;
  u32 PreviousVisible;
  u64 RowStart;
  Array<SpanLine> Rows;
  usize RowsMark;
  usize RowsBytes;
  union {
    TextEntry Text;
    ToolEntry Tool;
    ThinkingEntry Thinking;
    TurnStats Footer;
  };
};

struct LineModel {
  Arena* Mem;
  Arena RowsMem;
  Arena LayoutMem;
  Arena StreamMem;
  Array<Entry> Entries;
  Array<SpanLine> Lines;
  Array<SpanLine> StreamFrozen;
  u32 StreamFrozenBytes;
  usize StreamTailMark;
  u32 LinesHead;
  u32 FirstDirtyEntry;
  u32 LayoutEntries;
  u32 LastVisibleEntry;
  u64 RowsBegin;
  u64 RowsEnd;
  u64 RowOffset;
  u64 ExpandedEntryId;
  u16 Width;
  u32 Cap;
  u32 AssistantStart;
  u32 AssistantRowOffset;
  usize LiveRowsBytes;
  u64 NextEntryId;
  u64 DisplayRevision;
  u32 LiveTools;
  bool PreviewBudgetDirty;
  bool TrimPending;
  bool HasAssistant;
  TuiTheme Theme;
};

void LineModel_Init(LineModel* m, Arena* mem, u16 width, u32 cap,
                    bool color = true, TuiThemeKind themeKind = TuiThemeKind::Dark);
void LineModel_Release(LineModel* m);
void LineModel_Layout(LineModel* m);
void LineModel_SetWidth(LineModel* m, u16 width);
bool LineModel_SetTheme(LineModel* m, TuiTheme theme);
u32 LineModel_Count(const LineModel* m);
bool LineModel_FitsAtWidth(LineModel* m, u16 width, u32 maxRows);
const SpanLine* LineModel_At(const LineModel* m, u32 i);
u64 LineModel_RowEntryId(const LineModel* m, u32 row);
u64 LineModel_DisplayRevision(const LineModel* m);
bool LineModel_HasConversation(const LineModel* m);
bool LineModel_FindEntryRows(const LineModel* m, u64 entryId, u32* firstRow, u32* rowCount);
bool LineModel_IsEntryCollapsed(const LineModel* m, u64 entryId);
bool LineModel_ToggleEntry(LineModel* m, u64 entryId);
bool LineModel_ToggleAllTools(LineModel* m);

DisplayRowLayout LineModel_LayoutDisplayRow(const SpanLine* line, u16 columns);
bool LineModel_NextDisplayRowRun(const DisplayRowLayout* layout, DisplayRowIterator* iterator,
                                 DisplayRowRun* run);
DisplayRowRange LineModel_NormalizeDisplayRowRange(const DisplayRowLayout* layout, u16 anchor,
                                                   u16 focus);
StrView LineModel_ExtractDisplayRow(Arena* arena, const DisplayRowLayout* layout, u16 anchor,
                                    u16 focus);
StrView LineModel_ExtractCopyRow(Arena* arena, const DisplayRowLayout* layout, u16 anchor,
                                 u16 focus);
u64 LineModel_HashDisplayRow(const DisplayRowLayout* layout, u16 anchor, u16 focus);

void LineModel_BeginAssistant(LineModel* m);
void LineModel_AppendAssistant(LineModel* m, StrView delta);
void LineModel_EndAssistant(LineModel* m);
void LineModel_AddNotice(LineModel* m, EntryKind kind, StrView text);
void LineModel_AddUser(LineModel* m, StrView text, u64 timestampMs, bool steered = false);
void LineModel_AddFooter(LineModel* m, TurnStats stats);
bool LineModel_SetThinking(LineModel* m, u64 startMs, u64 nowMs);
void LineModel_AppendThinking(LineModel* m, StrView delta);
void LineModel_AddThinking(LineModel* m, StrView text, u64 durationMs = 0);
bool LineModel_EndThinking(LineModel* m, u64 durationMs = 0);
void LineModel_AddTool(LineModel* m, StrView toolId, StrView name, StrView argsJson,
                       u64 startMs = 0, StrView label = {});
bool LineModel_UpdateTool(LineModel* m, StrView toolId, StrView preview);
bool LineModel_FinishTool(LineModel* m, StrView toolId, StrView result, StrView preview,
                          bool isError, u64 endMs = 0);
bool LineModel_TickTools(LineModel* m, u64 nowMs);
void LineModel_SettleTools(LineModel* m);
