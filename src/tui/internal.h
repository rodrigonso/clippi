#pragma once

#include "term/cell.h"
#include "tui/tui.h"
#include "ui/ui.h"

namespace TuiInternal {

extern const char* kSpinner[10];
constexpr u64 kDoubleEscapeMs = 500;
constexpr u64 kSpinnerFrameMs = 60;
constexpr u64 kCopyNoticeMs = 1500;

constexpr u32 kContextBarCells = 8;

Style TuiFg(const Tui* t, Color fg, u8 attr = ATTR_NONE);
Style TuiSt(const Tui* t, Color fg, Color bg, u8 attr = ATTR_NONE);
void Wake(Tui* t);
void WakeInput(Tui* t);

void Put(char* buf, u32 cap, u32* len, const char* s);
void PutView(char* buf, u32 cap, u32* len, StrView s);
u32 PutViewCells(char* buf, u32 cap, u32* len, StrView s, u32 maxCells);
void PutNum(char* buf, u32 cap, u32* len, u64 v);
void PutScaled(char* buf, u32 cap, u32* len, u64 v);
void PutTokenCount(char* buf, u32 cap, u32* len, u64 v);

void ClampListViewport(u32 count, u32 visible, u32* selected, u32* first);
u16 PaintPanelHeaderHint(UiCanvas* canvas, u16 x0, u16 y, u16 width,
                         u16 minGap, StrView hint, Style style);

StrView Truncate(StrView s, u32 maxBytes);
StrView TruncateTail(StrView s, u32 maxBytes);
u32 Utf8Count(StrView s);

struct TuiStatusBar {
  u32 Start;
  u32 FillEnd;
  u32 End;
  Color FillFg;
  u32 SpinnerEnd;
  u32 PermStart;
  u32 PermEnd;
  Style PermStyle;
  Style LeftBaseStyle;
};

void FormatStatus(Tui* t, char* left, u32 leftCap, u32* ll, char* right,
                  u32 rightCap, u32* rl, u16 cols, TuiStatusBar* bar);
void BuildStatusComponents(Tui* t, u16 statusY, u16 cols);
UiLayoutStyle Positioned(u16 x, u16 y, u16 width, u16 height);

void BuildDebugOverlayComponent(Tui* t, u16 cols, u16 rows, u64 nowMs);

void ClearCopyNotice(Tui* t);
void ArmCopyNotice(Tui* t, StrView text);
void AdvanceCopyNotice(Tui* t, u64 nowMs);

TuiDisplayEvent* QueueDisplayEvent(Tui* t, TuiDisplayEventKind kind);
void ResetRunStats(Tui* t, u64 startMs);
bool AddAssistantStopNotice(LineModel* model, StopReason stop,
                            StrView errorMessage,
                            bool suppressAborted = false);
void SetDisplayPayload(TuiDisplayEvent* ev, StrView text);
void QueueText(Tui* t, StrView text);
void ResetDisplay(Tui* t);
void SetTransientText(TuiTransientText* field, StrView text);
void ResetToolUpdates(Tui* t);
TuiToolUpdateSlot* FindToolUpdate(Tui* t, StrView toolCallId);
TuiToolUpdateSlot* AcquireToolUpdate(Tui* t, StrView toolCallId, u16* outIndex);

void ResetScrollbar(Tui* t);
void ClearTranscriptSelection(Tui* t);
void ResetCommandPalette(Tui* t);

constexpr usize TUI_SESSION_COMPACT_FLOOR = (usize)2 << 20;

void ClearSessionScopedStringsLocked(Tui* t);
bool SessionArenaSwapSafeLocked(const Tui* t);
void RebuildTranscriptLocked(Tui* t, const Message* messages, u32 count,
                             bool allowSwap);

struct ModalComponentData {
  Tui* Controller;
  u16 X;
  u16 Y;
  u16 Width;
  u16 Height;
};

u16 ModalPanelHeight(const Tui* t, u16 rows);

void PaintModalNode(UiContext*, const UiNode* node, UiCanvas* canvas);
void ResetModalInput(Tui* t);
void FinishModal(Tui* t, TuiModalResult result);
void RequestStopLocked(Tui* t);
void HandleSelectKey(Tui* t, const Key& k);
void HandleTextKey(Tui* t, const Key& k);

struct TranscriptSelection {
  u32 FirstRow;
  u32 LastRow;
  u16 FirstCell;
  u16 LastCell;
};

void FocusComposer(Tui* t);
bool TranscriptPointsDiffer(const Tui* t);
bool NormalizeTranscriptSelection(const Tui* t, TranscriptSelection* selection);
bool TranscriptRangeForRow(const TranscriptSelection* selection, u32 row,
                           const DisplayRowLayout* layout, DisplayRowRange* out);
void RefreshTranscriptSelectionHash(Tui* t);
bool ValidateTranscriptSelection(Tui* t);
bool GetTranscriptSelection(Tui* t, TranscriptSelection* selection);
u16 TranscriptMouseCell(const Tui* t, u16 x);
bool TranscriptMousePoint(const Tui* t, u16 x, u16 y, u32* row, u16* cell);
void ScrollBy(Tui* t, i32 delta);
void UpdateMouseDrag(Tui* t);
bool AdvanceSelectionTick(Tui* t, u64 nowMs);
void QueueClipboard(Tui* t, StrView text);
bool QueueTranscriptClipboard(Tui* t);
constexpr u32 kMaxTitleLabelCells = 48;

bool PrepareClipboardOutput(Tui* t);
StrView FormatTerminalTitleLabel(char* dst, u32 cap, StrView src, u32 maxCells);
bool PrepareTerminalStatusOutput(Tui* t);
void WriteTermOutput(void* user, const char* data, u32 n);
bool DrainShutdownOutput(Tui* t, ScreenWriter write, void* user);

}
