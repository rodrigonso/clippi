#include "tui/internal.h"

#include <string.h>

#include "base/sysinfo.h"
#include "base/thread.h"
#include "term/cell.h"
#include "term/sanitize.h"

namespace TuiInternal {

bool QPush(Tui* t, TuiSubmission submission) {
  if (t->QCount >= 64) return false;
  t->Queue[t->QTail] = submission;
  t->QTail = (t->QTail + 1) % 64;
  t->QCount++;
  return true;
}
bool QPop(Tui* t, TuiSubmission* out) {
  if (t->QCount == 0) return false;
  *out = t->Queue[t->QHead];
  t->QHead = (t->QHead + 1) % 64;
  t->QCount--;
  return true;
}

bool IsSlashCommand(StrView line) {
  u32 i = 0;
  while (i < line.Length && Ascii_IsSpace(line.Data[i])) i++;
  return i < line.Length && line.Data[i] == '/';
}

constexpr u8 kTextNoMatch = 4;
constexpr u8 kCommandBusyOffset = 5;
constexpr u8 kCommandNoMatch = 10;

bool StartsWithInsensitiveAscii(StrView hay, StrView needle) {
  if (needle.Length > hay.Length) return false;
  for (u32 i = 0; i < needle.Length; i++) {
    if (Ascii_ToLower(hay.Data[i]) != Ascii_ToLower(needle.Data[i])) return false;
  }
  return true;
}

bool SubsequenceInsensitiveAscii(StrView hay, StrView needle) {
  u32 j = 0;
  for (u32 i = 0; i < hay.Length && j < needle.Length; i++) {
    if (Ascii_ToLower(hay.Data[i]) == Ascii_ToLower(needle.Data[j])) j++;
  }
  return j == needle.Length;
}

u8 TextMatchTier(StrView hay, StrView query) {
  if (query.Length == 0) return 0;
  if (StrView_EqInsensitiveAscii(hay, query)) return 0;
  if (StartsWithInsensitiveAscii(hay, query)) return 1;
  if (StrView_ContainsInsensitiveAscii(hay, query)) return 2;
  if (query.Length >= 2 && SubsequenceInsensitiveAscii(hay, query)) return 3;
  return kTextNoMatch;
}

const TuiCommandSpec* FindCommand(const Tui* t, StrView name) {
  for (u32 i = 0; i < t->CommandCount; i++) {
    const TuiCommandSpec& candidate = t->Commands[i];
    if (StrView_Eq(candidate.Name, name) ||
        (candidate.Alias.Length && StrView_Eq(candidate.Alias, name)))
      return &candidate;
  }
  return nullptr;
}

bool CommandAllowedNow(const Tui* t, const TuiCommandSpec& command) {
  return !t->AgentRunning ||
         command.Concurrency != TuiCommandConcurrency::IdleOnly;
}

u8 CommandNameTier(StrView name, StrView query) {
  u8 tier = TextMatchTier(name, query);
  StrView skillPrefix = SVL("skill:");
  if (name.Length > skillPrefix.Length &&
      StartsWithInsensitiveAscii(name, skillPrefix)) {
    u8 shortTier = TextMatchTier(
        StrView{name.Data + skillPrefix.Length, name.Length - skillPrefix.Length},
        query);
    if (shortTier < tier) tier = shortTier;
  }
  return tier;
}

bool IsAliasMatch(const TuiCommandSpec& command, StrView query) {
  return query.Length && command.Alias.Length &&
         CommandNameTier(command.Name, query) == kTextNoMatch &&
         TextMatchTier(command.Alias, query) < kTextNoMatch;
}

u8 CommandMatchTier(const Tui* t, const TuiCommandSpec& command, StrView query) {
  u8 best = CommandNameTier(command.Name, query);
  if (command.Alias.Length) {
    u8 aliasTier = TextMatchTier(command.Alias, query);
    if (aliasTier < best) best = aliasTier;
  }
  if (best == kTextNoMatch &&
      (!command.Description.Length ||
       !StrView_ContainsInsensitiveAscii(command.Description, query)))
    return kCommandNoMatch;
  return CommandAllowedNow(t, command) ? best : (u8)(best + kCommandBusyOffset);
}

u32 CommandMatchCount(const Tui* t, StrView query) {
  u32 count = 0;
  for (u32 i = 0; i < t->CommandCount; i++)
    if (CommandMatchTier(t, t->Commands[i], query) < kCommandNoMatch) count++;
  return count;
}

const TuiCommandSpec* CommandMatchAt(const Tui* t, StrView query, u32 matchIndex) {
  for (u8 tier = 0; tier < kCommandNoMatch; tier++) {
    for (u32 i = 0; i < t->CommandCount; i++) {
      if (CommandMatchTier(t, t->Commands[i], query) != tier) continue;
      if (matchIndex == 0) return &t->Commands[i];
      matchIndex--;
    }
  }
  return nullptr;
}

u32 SubcommandMatchCount(const TuiCommandSpec* command, StrView query) {
  if (!command || !command->SubcommandCount) return 0;
  u32 count = 0;
  for (u32 i = 0; i < command->SubcommandCount; i++)
    if (TextMatchTier(command->Subcommands[i].Name, query) < kTextNoMatch)
      count++;
  return count;
}

const TuiSubcommandSpec* SubcommandMatchAt(const TuiCommandSpec* command,
                                           StrView query, u32 matchIndex) {
  if (!command || !command->SubcommandCount) return nullptr;
  for (u8 tier = 0; tier < kTextNoMatch; tier++) {
    for (u32 i = 0; i < command->SubcommandCount; i++) {
      if (TextMatchTier(command->Subcommands[i].Name, query) != tier) continue;
      if (matchIndex == 0) return &command->Subcommands[i];
      matchIndex--;
    }
  }
  return nullptr;
}

struct PaletteQuery {
  bool IsSubcommand;
  const TuiCommandSpec* Command;
  StrView Query;
};

bool ResolvePaletteQuery(const Tui* t, PaletteQuery* out) {
  if (!t->Commands || t->CommandCount == 0 || t->CommandPaletteDismissed ||
      t->ModalResult == TuiModalResult::Pending)
    return false;

  StrView text = LineEdit_Text(&t->Edit);
  u32 cursor = LineEdit_Cursor(&t->Edit);
  u32 first = 0;
  while (first < text.Length && Ascii_IsSpace(text.Data[first])) first++;
  if (first >= text.Length || text.Data[first] != '/') return false;

  u32 cmdEnd = first + 1;
  while (cmdEnd < text.Length && !Ascii_IsSpace(text.Data[cmdEnd])) cmdEnd++;

  if (cmdEnd == text.Length) {
    if (cursor <= first) return false;
    *out = PaletteQuery{false, nullptr,
                        StrView{text.Data + first + 1, cmdEnd - first - 1}};
    return true;
  }

  StrView cmdName{text.Data + first + 1, cmdEnd - first - 1};
  const TuiCommandSpec* cmd = FindCommand(t, cmdName);
  if (!cmd || cmd->SubcommandCount == 0) return false;

  u32 argStart = cmdEnd;
  while (argStart < text.Length && Ascii_IsSpace(text.Data[argStart])) argStart++;
  u32 argEnd = argStart;
  while (argEnd < text.Length && !Ascii_IsSpace(text.Data[argEnd])) argEnd++;
  if (argEnd != text.Length || cursor < argStart) return false;

  *out = PaletteQuery{true, cmd, StrView{text.Data + argStart, argEnd - argStart}};
  return true;
}

u32 PaletteMatchCount(const Tui* t, const PaletteQuery& pq) {
  return pq.IsSubcommand ? SubcommandMatchCount(pq.Command, pq.Query)
                         : CommandMatchCount(t, pq.Query);
}

void ResetCommandPalette(Tui* t) {
  t->CommandPaletteSelected = 0;
  t->CommandPaletteFirst = 0;
  t->CommandPaletteDismissed = false;
  t->CommandPaletteNavigated = false;
}

void Wake(Tui* t) {
  t->Dirty = true;
  Cond_Signal(&t->RenderCv);
}

void WakeInput(Tui* t) {
  t->InputDirty = true;
  Wake(t);
}

void SetPermissionMode(Tui* t, TuiPermissionMode mode,
                       bool yoloAcknowledged) {
  bool enteringYolo =
      mode == TuiPermissionMode::Yolo &&
      t->Permission != TuiPermissionMode::Yolo;
  t->Permission = mode;
  t->YoloAcknowledged = yoloAcknowledged;
  if (enteringYolo && !yoloAcknowledged) {
    t->YoloWarningActive = true;
    t->YoloWarningVisibleMs = 0;
    t->YoloWarningLastFrameMs = 0;
  } else if (mode != TuiPermissionMode::Yolo || yoloAcknowledged) {
    t->YoloWarningActive = false;
    t->YoloWarningLastFrameMs = 0;
  }
}

bool HasQueuedDisplayEvents(const Tui* t) {
  return t->DisplayFirst != nullptr;
}

void ReleaseDisplayBatch(TuiDisplayBatch* batch) {
  Arena mem = batch->Mem;
  ArenaRelease(&mem);
}

void RetireDisplayBatch(Tui* t, TuiDisplayBatch* batch) {
  if (t->DisplaySpare) {
    ReleaseDisplayBatch(batch);
  } else {
    Arena mem = batch->Mem;
    ArenaReset(&mem);
    ArenaTrim(&mem, (usize)64 << 10);
    batch = ArenaPushStruct(&mem, TuiDisplayBatch);
    *batch = {};
    batch->Mem = mem;
    t->DisplaySpare = batch;
  }
}

TuiDisplayEvent* QueueDisplayEvent(Tui* t, TuiDisplayEventKind kind) {
  TuiDisplayBatch* batch = t->DisplayLast;
  if (!batch || batch->Count == 32 || batch->Mem.Used >= ((usize)256 << 10)) {
    batch = t->DisplaySpare;
    t->DisplaySpare = nullptr;
    if (!batch) {
      Arena mem = ArenaCreate();
      batch = ArenaPushStruct(&mem, TuiDisplayBatch);
      *batch = {};
      batch->Mem = mem;
    }
    if (t->DisplayLast) t->DisplayLast->Next = batch;
    else t->DisplayFirst = batch;
    t->DisplayLast = batch;
  }
  TuiDisplayEvent* ev = &batch->Events[batch->Count++];
  *ev = {};
  ev->Kind = kind;
  ev->Mem = &batch->Mem;
  return ev;
}

void ConsumeDisplayEvent(Tui* t) {
  TuiDisplayBatch* batch = t->DisplayFirst;
  batch->Head++;
  if (batch->Head != batch->Count) return;
  t->DisplayFirst = batch->Next;
  if (!t->DisplayFirst) t->DisplayLast = nullptr;
  batch->Next = nullptr;
  if (batch != t->RevealBatch) RetireDisplayBatch(t, batch);
}

void FinishReveal(Tui* t) {
  FFI(StreamReveal_HasPending(&t->Reveal));
  t->Reveal = {};
  ArenaReset(&t->RevealMem);
  ArenaTrim(&t->RevealMem, (usize)64 << 10);
  StreamReveal_Init(&t->Reveal, &t->RevealMem);
  TuiDisplayBatch* batch = t->RevealBatch;
  t->RevealBatch = nullptr;
  if (batch && batch->Head == batch->Count) RetireDisplayBatch(t, batch);
}

void SetTransientText(TuiTransientText* field, StrView text) {
  if (!field->Mem.Base && text.Length) field->Mem = ArenaCreate();
  if (text.Length) {
    const byte* src = (const byte*)text.Data;
    bool aliases = field->Mem.Base && src >= field->Mem.Base &&
                   src < field->Mem.Base + field->Mem.Used;
    char* data = nullptr;
    if (aliases) {
      if ((usize)text.Length + 1 > field->Mem.Used)
        ArenaAlloc(&field->Mem, (usize)text.Length + 1 - field->Mem.Used, 1);
      data = (char*)field->Mem.Base;
      memmove(data, text.Data, text.Length);
      data[text.Length] = 0;
      ArenaRestore(&field->Mem, (usize)text.Length + 1);
    } else {
      ArenaReset(&field->Mem);
      data = (char*)ArenaAlloc(&field->Mem, (usize)text.Length + 1, 1);
      memcpy(data, text.Data, text.Length);
      data[text.Length] = 0;
    }
    field->Text = StrView{data, text.Length};
  } else {
    ArenaReset(&field->Mem);
    field->Text = {};
  }
  ArenaTrim(&field->Mem, field->Mem.Used);
}

void ResetToolUpdates(Tui* t) {
  ArenaReset(&t->ToolUpdateMem);
  ArenaTrim(&t->ToolUpdateMem, 0);
  memset(t->ToolUpdates, 0, sizeof(t->ToolUpdates));
}

void ReclaimToolUpdates(Tui* t) {
  usize liveBytes = 0;
  for (const TuiToolUpdateSlot& slot : t->ToolUpdates) {
    if (slot.Active || slot.Queued)
      liveBytes += slot.ToolCallId.Length + (usize)1 +
                   (slot.Payload.Length > 1500 ? slot.Payload.Length + 1 : 1501u);
  }
  if (!liveBytes) {
    ResetToolUpdates(t);
    return;
  }
  usize budget = liveBytes * 4;
  if (budget < ((usize)64 << 10)) budget = (usize)64 << 10;
  if (t->ToolUpdateMem.Used <= budget && t->ToolUpdateMem.Committed <= budget)
    return;
  Arena next = ArenaCreate();
  for (TuiToolUpdateSlot& slot : t->ToolUpdates) {
    if (!slot.Active && !slot.Queued) {
      slot = {};
      continue;
    }
    slot.ToolCallId = StrView_Dup(&next, slot.ToolCallId);
    StrBuf payload = StrBuf_Make(
        &next, slot.Payload.Length > 1500 ? slot.Payload.Length + 1 : 1501u);
    StrBuf_Append(&payload, StrBuf_View(&slot.Payload));
    slot.Payload = payload;
    slot.Payload.Backing = &t->ToolUpdateMem;
  }
  ArenaRelease(&t->ToolUpdateMem);
  t->ToolUpdateMem = next;
}

void ResetDisplay(Tui* t) {
  t->Reveal = {};
  TuiDisplayBatch* pinned = t->RevealBatch;
  t->RevealBatch = nullptr;
  while (t->DisplayFirst) {
    TuiDisplayBatch* batch = t->DisplayFirst;
    t->DisplayFirst = batch->Next;
    if (batch == pinned) pinned = nullptr;
    ReleaseDisplayBatch(batch);
  }
  if (pinned) ReleaseDisplayBatch(pinned);
  if (t->DisplaySpare) ReleaseDisplayBatch(t->DisplaySpare);
  t->DisplayLast = t->DisplaySpare = nullptr;
  ArenaReset(&t->RevealMem);
  ArenaTrim(&t->RevealMem, 0);
  if (t->RevealMem.Base) StreamReveal_Init(&t->Reveal, &t->RevealMem);
  ResetToolUpdates(t);
}

TuiToolUpdateSlot* FindToolUpdate(Tui* t, StrView toolCallId) {
  for (u32 i = 0; i < TUI_TOOL_UPDATE_SLOT_COUNT; i++) {
    TuiToolUpdateSlot* slot = &t->ToolUpdates[i];
    if ((slot->Active || slot->Queued) &&
        StrView_Eq(slot->ToolCallId, toolCallId))
      return slot;
  }
  return nullptr;
}

TuiToolUpdateSlot* AcquireToolUpdate(Tui* t, StrView toolCallId,
                                     u16* outIndex) {
  if (TuiToolUpdateSlot* existing = FindToolUpdate(t, toolCallId)) {
    *outIndex = (u16)(existing - t->ToolUpdates);
    return existing;
  }

  bool anyInUse = false;
  for (u32 i = 0; i < TUI_TOOL_UPDATE_SLOT_COUNT; i++)
    if (t->ToolUpdates[i].Active || t->ToolUpdates[i].Queued)
      anyInUse = true;
  if (!anyInUse) ResetToolUpdates(t);

  for (u32 i = 0; i < TUI_TOOL_UPDATE_SLOT_COUNT; i++) {
    TuiToolUpdateSlot* slot = &t->ToolUpdates[i];
    if (slot->Active || slot->Queued) continue;
    slot->ToolCallId = StrView_Dup(&t->ToolUpdateMem, toolCallId);
    if (!slot->Payload.Data)
      slot->Payload = StrBuf_Make(&t->ToolUpdateMem, 1501);
    slot->Active = true;
    *outIndex = (u16)i;
    return slot;
  }
  return nullptr;
}

void SetDisplayPayload(TuiDisplayEvent* ev, StrView text) {
  ev->Payload = StrBuf_Make(ev->Mem, text.Length + 1);
  StrBuf_Append(&ev->Payload, text);
}

StrView DisplayPayload(const TuiDisplayEvent& ev) {
  return StrView{ev.Payload.Data, ev.Payload.Length};
}

void QueueText(Tui* t, StrView text) {
  if (text.Length == 0) return;
  if (!HasQueuedDisplayEvents(t)) {
    StreamReveal_Push(&t->Reveal, text);
    t->State = TuiState::Streaming;
    return;
  }

  TuiDisplayEvent* last = &t->DisplayLast->Events[t->DisplayLast->Count - 1];
  if (last->Kind != TuiDisplayEventKind::Text) {
    last = QueueDisplayEvent(t, TuiDisplayEventKind::Text);
    SetDisplayPayload(last, text);
  } else {
    StrBuf_Append(&last->Payload, text);
  }
}

StrView Truncate(StrView s, u32 maxBytes) {
  if (s.Length <= maxBytes) return s;
  u32 n = maxBytes;
  while (n > 0 && Utf8IsContinuation(s.Data[n])) n--;
  return StrView{s.Data, n};
}

StrView TruncateTail(StrView s, u32 maxBytes) {
  if (s.Length <= maxBytes) return s;
  u32 start = s.Length - maxBytes;
  while (start < s.Length && Utf8IsContinuation(s.Data[start])) start++;
  for (u32 i = start; i + 1 < s.Length; i++) {
    if (s.Data[i] != '\n') continue;
    start = i + 1;
    break;
  }
  return StrView{s.Data + start, s.Length - start};
}

u32 Utf8Count(StrView s) {
  u32 offset = 0;
  u32 count = 0;
  while (offset < s.Length) {
    Utf8Decode(s, &offset);
    count++;
  }
  return count;
}

void ClearCopyNotice(Tui* t) {
  t->CopyNoticeActive = false;
  t->CopyNoticeChars = 0;
  t->CopyNoticeExpiryMs = 0;
}

void ArmCopyNotice(Tui* t, StrView text) {
  t->CopyNoticeActive = true;
  t->CopyNoticeChars = Utf8Count(text);
  t->CopyNoticeExpiryMs = 0;
}

void AdvanceCopyNotice(Tui* t, u64 nowMs) {
  if (!t->CopyNoticeActive) return;
  if (t->CopyNoticeExpiryMs == 0) {
    t->CopyNoticeExpiryMs = nowMs + kCopyNoticeMs;
    return;
  }
  if (nowMs >= t->CopyNoticeExpiryMs) ClearCopyNotice(t);
}

u32 MaxTop(u32 count, u16 paneH) { return count > paneH ? count - paneH : 0; }

u16 ScrollbarX(const Tui* t) { return t->Scr.Cols ? (u16)(t->Scr.Cols - 1) : 0; }

void ResetScrollbar(Tui* t) {
  t->ScrollbarVisible = false;
  t->ScrollbarDragging = false;
  t->LastScrollbarThumbTop = 0;
  t->LastScrollbarThumbH = 0;
  t->ScrollbarDragOffset = 0;
}

struct ViewportAnchor {
  u64 EntryId;
  u32 EntryRowOffset;
  u32 ScreenRow;
};

ViewportAnchor CaptureViewportAnchor(const Tui* t) {
  ViewportAnchor anchor = {};
  if (t->Follow) return anchor;

  u32 count = LineModel_Count(&t->Model);
  u32 maxTop = MaxTop(count, t->LastPaneH);
  u32 top = t->Top < maxTop ? t->Top : maxTop;
  for (u32 row = top; row < count; row++) {
    u64 id = LineModel_RowEntryId(&t->Model, row);
    u32 first = 0;
    if (id == 0 || !LineModel_FindEntryRows(&t->Model, id, &first, nullptr)) continue;
    anchor.EntryId = id;
    anchor.EntryRowOffset = row - first;
    anchor.ScreenRow = row - top;
    break;
  }
  return anchor;
}

void RestoreViewportAnchor(Tui* t, ViewportAnchor anchor) {
  if (t->Follow) return;

  u32 first = 0;
  u32 count = 0;
  if (anchor.EntryId != 0 &&
      LineModel_FindEntryRows(&t->Model, anchor.EntryId, &first, &count)) {
    u32 offset = anchor.EntryRowOffset < count ? anchor.EntryRowOffset : count - 1;
    u32 target = first + offset;
    t->Top = target > anchor.ScreenRow ? target - anchor.ScreenRow : 0;
  }

  u32 lineCount = LineModel_Count(&t->Model);
  u32 maxTop = MaxTop(lineCount, t->LastPaneH);
  if (t->Top > maxTop) t->Top = maxTop;
}

struct ScrollbarGeometry {
  u16 ThumbTop;
  u16 ThumbH;
};

ScrollbarGeometry CalcScrollbarGeometry(u32 count, u16 paneH, u32 top) {
  ScrollbarGeometry out = {};
  u32 maxTop = count - paneH;
  u32 thumbH = (u32)(((u64)paneH * paneH) / count);
  if (thumbH < 1) thumbH = 1;
  if (thumbH > paneH) thumbH = paneH;
  u32 travel = paneH - thumbH;
  u32 clampedTop = top < maxTop ? top : maxTop;
  u32 thumbTop =
      travel ? (u32)(((u64)clampedTop * travel + maxTop / 2u) / maxTop) : 0;
  out.ThumbTop = (u16)thumbTop;
  out.ThumbH = (u16)thumbH;
  return out;
}

void ResetRunStats(Tui* t, u64 startMs) {
  t->RunStartMs = startMs;
  t->RunResponses = 0;
  t->RunStats = {};
  t->RunOutcomeReported = false;
}

bool AddAssistantStopNotice(LineModel* model, StopReason stop,
                            StrView errorMessage, bool suppressAborted) {
  if (stop == StopReason::Error) {
    LineModel_AddNotice(
        model, EntryKind::Error,
        errorMessage.Length ? errorMessage : SVL("Provider request failed."));
    return true;
  }
  if (stop == StopReason::Aborted) {
    if (!suppressAborted)
      LineModel_AddNotice(model, EntryKind::Info, SVL("Interrupted by user."));
    return true;
  }
  if (stop == StopReason::Length) {
    LineModel_AddNotice(
        model, EntryKind::Error,
        SVL("assistant response hit the output token limit before completing"));
    return true;
  }
  return false;
}

void ApplyDisplayEvent(Tui* t, const TuiDisplayEvent& ev) {
  switch (ev.Kind) {
    case TuiDisplayEventKind::ThinkingText:
      if (t->Model.HasAssistant) LineModel_EndAssistant(&t->Model);
      if (!t->ThinkingSinceMs) t->ThinkingSinceMs = MonotonicMillis();
      LineModel_AppendThinking(&t->Model, DisplayPayload(ev));
      break;
    case TuiDisplayEventKind::MessageEnd:
      if (t->Model.HasAssistant) LineModel_EndAssistant(&t->Model);
      t->Use = ev.Use;
      t->RunResponses++;
      t->RunStats.InputTokens += ev.Use.Input;
      t->RunStats.CacheReadTokens += ev.Use.CacheRead;
      t->RunStats.OutputTokens += ev.Use.Output;
      if (AddAssistantStopNotice(&t->Model, ev.Stop, DisplayPayload(ev),
                                 t->RunCancelledForCommand))
        t->RunOutcomeReported = true;
      if (t->AgentRunning && t->State == TuiState::Streaming) t->State = TuiState::Thinking;
      break;
    case TuiDisplayEventKind::ToolStart:
      LineModel_AddTool(&t->Model, ev.ToolCallId, ev.ToolName, ev.ToolArgsJson, ev.Timestamp,
                        ToolLabel_Find(t->ToolLabels, t->ToolLabelCount, ev.ToolName));
      t->RunStats.Tools++;
      t->State = TuiState::Tool;
      SetTransientText(&t->StateTool, ev.ToolName);
      break;
    case TuiDisplayEventKind::ToolUpdate:
      if (ev.ToolUpdateSlot < TUI_TOOL_UPDATE_SLOT_COUNT) {
        TuiToolUpdateSlot* slot = &t->ToolUpdates[ev.ToolUpdateSlot];
        LineModel_UpdateTool(&t->Model, slot->ToolCallId,
                             TruncateTail(StrBuf_View(&slot->Payload), 1500));
        slot->Queued = false;
        ReclaimToolUpdates(t);
      }
      break;
    case TuiDisplayEventKind::ToolEnd:
      {
        StrView payload = DisplayPayload(ev);
        if (!LineModel_FinishTool(&t->Model, ev.ToolCallId, payload, Truncate(payload, 1500),
                                  ev.IsError, ev.Timestamp))
          LineModel_AddNotice(&t->Model, EntryKind::Error,
                              SVL("tool result did not match a pending call"));
      }
      if (t->Model.LiveTools) break;
      t->State = TuiState::Thinking;
      SetTransientText(&t->StateTool, {});
      break;
    case TuiDisplayEventKind::User:
      if (t->Model.HasAssistant) LineModel_EndAssistant(&t->Model);
      LineModel_AddUser(&t->Model, DisplayPayload(ev), ev.Timestamp, ev.Steer);
      break;
    case TuiDisplayEventKind::Notice:
      if (t->Model.HasAssistant) LineModel_EndAssistant(&t->Model);
      LineModel_AddNotice(&t->Model, EntryKind::Info, DisplayPayload(ev));
      break;
    case TuiDisplayEventKind::Error:
      if (t->Model.HasAssistant) LineModel_EndAssistant(&t->Model);
      LineModel_AddNotice(&t->Model, EntryKind::Error, DisplayPayload(ev));
      break;
    case TuiDisplayEventKind::AgentStart:
    case TuiDisplayEventKind::AgentEnd:
      if (ev.Kind == TuiDisplayEventKind::AgentStart) {
        ResetRunStats(t, ev.Timestamp);
      } else {
        LineModel_SettleTools(&t->Model);
        if (t->Model.HasAssistant) LineModel_EndAssistant(&t->Model);
        if (!t->RunOutcomeReported) {
          StrView message = DisplayPayload(ev);
          if (ev.Stop == StopReason::Error && !message.Length)
            message = SVL("Run failed.");
          if (!AddAssistantStopNotice(&t->Model, ev.Stop, message,
                                      t->RunCancelledForCommand) &&
              message.Length)
            LineModel_AddNotice(&t->Model, EntryKind::Info, message);
        }
        if (t->RunResponses) {
          TurnStats stats = t->RunStats;
          stats.DurationMs = t->RunStartMs && ev.Timestamp > t->RunStartMs
                                 ? ev.Timestamp - t->RunStartMs
                                 : 0;
          LineModel_AddFooter(&t->Model, stats);
        }
        ResetRunStats(t, 0);
        t->RunCancelledForCommand = false;
      }
      t->State = t->AgentRunning ? TuiState::Thinking : TuiState::Idle;
      SetTransientText(&t->StateTool, {});
      break;
    case TuiDisplayEventKind::Text: break;
  }
}

bool PumpDisplay(Tui* t, u64 nowMs) {
  ViewportAnchor anchor = CaptureViewportAnchor(t);
  bool changed = false;
  bool toolStartedThisFrame = false;

  for (;;) {
    if (StreamReveal_HasPending(&t->Reveal)) {
      if (!t->Model.HasAssistant) {
        LineModel_BeginAssistant(&t->Model);
        t->State = TuiState::Streaming;
      }
      StrView next =
          StreamReveal_NextFrame(&t->Reveal, nowMs, HasQueuedDisplayEvents(t));
      if (next.Length) {
        LineModel_AppendAssistant(&t->Model, next);
        changed = true;
      }
      if (StreamReveal_HasPending(&t->Reveal)) {
        LineModel_Layout(&t->Model);
        RestoreViewportAnchor(t, anchor);
        return changed;
      }
      FinishReveal(t);
    }

    if (!HasQueuedDisplayEvents(t)) break;
    TuiDisplayBatch* batch = t->DisplayFirst;
    TuiDisplayEvent* ev = &batch->Events[batch->Head];
    if (toolStartedThisFrame && ev->Kind != TuiDisplayEventKind::ToolStart) break;
    if (ev->Kind == TuiDisplayEventKind::Text) {
      StreamReveal_Adopt(&t->Reveal, ev->Payload);
      t->RevealBatch = batch;
      ConsumeDisplayEvent(t);
      t->State = TuiState::Streaming;
      continue;
    }
    ApplyDisplayEvent(t, *ev);
    if (ev->Kind == TuiDisplayEventKind::ToolStart)
      toolStartedThisFrame = true;
    ConsumeDisplayEvent(t);
    changed = true;
  }

  LineModel_Layout(&t->Model);
  RestoreViewportAnchor(t, anchor);
  return changed;
}

struct CommandPaletteComponentData {
  Tui* Controller;
  PaletteQuery Query;
  u32 MatchCount;
  u16 Height;
  u16 Cols;
};

constexpr u32 kCommandPaletteMaxRows = 8;

void MarkMatchMask(StrView text, StrView query, bool* mask, u32 cap) {
  if (!query.Length || !text.Length) return;
  u32 len = text.Length < cap ? text.Length : cap;
  if (query.Length <= len) {
    u32 bestStart = len;
    if (StartsWithInsensitiveAscii(text, query)) {
      bestStart = 0;
    } else if (text.Length > 6 && StartsWithInsensitiveAscii(text, SVL("skill:")) &&
               StartsWithInsensitiveAscii(StrView{text.Data + 6, text.Length - 6}, query)) {
      bestStart = 6;
    } else {
      for (u32 i = 0; i + query.Length <= len; i++) {
        if (StartsWithInsensitiveAscii(StrView{text.Data + i, len - i}, query)) {
          bestStart = i;
          break;
        }
      }
    }
    if (bestStart < len) {
      for (u32 k = 0; k < query.Length && bestStart + k < len; k++)
        mask[bestStart + k] = true;
      return;
    }
  }
  if (query.Length >= 2) {
    u32 j = 0;
    for (u32 i = 0; i < len && j < query.Length; i++) {
      if (Ascii_ToLower(text.Data[i]) == Ascii_ToLower(query.Data[j])) {
        mask[i] = true;
        j++;
      }
    }
    if (j != query.Length) Memory_Zero(mask, len);
  }
}

void ClampListViewport(u32 count, u32 visible, u32* selected, u32* first) {
  if (count == 0) {
    *selected = 0;
    *first = 0;
    return;
  }
  if (*selected >= count) *selected = 0;
  if (*selected < *first) *first = *selected;
  if (visible && *selected >= *first + visible) *first = *selected - visible + 1;
  u32 maxFirst = count > visible ? count - visible : 0;
  if (*first > maxFirst) *first = maxFirst;
}

u16 PaintPanelHeaderHint(UiCanvas* canvas, u16 x0, u16 y, u16 width,
                         u16 minGap, StrView hint, Style style) {
  u16 xEnd = (u16)(x0 + width);
  u16 headerMaxX = (u16)(xEnd > 1 ? xEnd - 1 : xEnd);
  u32 hintW = TextWidth(hint);
  if (width > hintW + minGap) {
    u16 hintX = (u16)(xEnd - hintW - 1);
    UiCanvas_PutTextClipped(canvas, hintX, y, hint, style, xEnd);
    headerMaxX = (u16)(hintX > 2 ? hintX - 2 : hintX);
  }
  return headerMaxX;
}

u16 PutRightBadge(UiCanvas* canvas, u16 y, u16 minLeftX, u16 rightX,
                  StrView badge, Style style) {
  if (!badge.Length) return rightX;
  u32 badgeW = TextWidth(badge);
  if ((u32)minLeftX + badgeW + 2 > rightX) return rightX;
  u16 badgeX = (u16)(rightX - badgeW);
  UiCanvas_PutTextClipped(canvas, badgeX, y, badge, style, rightX);
  return (u16)(badgeX - 2);
}

u16 PutHighlightedText(UiCanvas* canvas, u16 x, u16 y, StrView text, StrView query,
                       Style normalSt, Style matchSt, u16 limitX) {
  if (!query.Length || !text.Length || x >= limitX)
    return UiCanvas_PutTextClipped(canvas, x, y, text, normalSt, limitX);
  bool mask[128] = {};
  MarkMatchMask(text, query, mask, 128);
  auto cpHighlighted = [&](u32 pos, u32 next) {
    for (u32 b = pos; b < next && b < 128; b++)
      if (mask[b]) return true;
    return false;
  };
  u32 i = 0;
  while (i < text.Length && x < limitX) {
    u32 next = i;
    Utf8Decode(text, &next);
    bool hl = cpHighlighted(i, next);
    u32 start = i;
    i = next;
    while (i < text.Length) {
      u32 after = i;
      Utf8Decode(text, &after);
      if (cpHighlighted(i, after) != hl) break;
      i = after;
    }
    x = UiCanvas_PutTextClipped(canvas, x, y, StrView{text.Data + start, i - start},
                                hl ? matchSt : normalSt, limitX);
  }
  return x;
}

static StrView ConcurrencyBadge(TuiCommandConcurrency concurrency) {
  if (concurrency == TuiCommandConcurrency::IdleOnly) return SVL("busy");
  if (concurrency == TuiCommandConcurrency::QueueAfterTurn) return SVL("queued");
  if (concurrency == TuiCommandConcurrency::CancelThenRun) return SVL("cancels");
  return {};
}

static bool CommandNeedsArgumentsNow(const Tui* t,
                                     const TuiCommandSpec* command) {
  return command &&
         (command->RequiresArguments ||
          (t->AgentRunning && command->RequiresArgumentsWhileBusy));
}

StrView CommandBadge(const Tui* t, const TuiCommandSpec& command) {
  if (t->AgentRunning) {
    StrView badge = ConcurrencyBadge(command.Concurrency);
    if (badge.Length) return badge;
  }
  if (command.Source == TuiCommandSource::Skill) return SVL("skill");
  if (command.Source == TuiCommandSource::Template) return SVL("template");
  return command.ArgumentHint;
}

void PaintCommandPaletteNode(UiContext*, const UiNode* node,
                             UiCanvas* canvas) {
  CommandPaletteComponentData* data =
      (CommandPaletteComponentData*)node->User;
  Tui* t = data->Controller;
  if (data->Height < 3) return;
  u16 xEnd = data->Cols;

  Style base = TuiFg(t, t->Theme.Fg);
  Style rule = TuiFg(t, t->Theme.Rule);
  Style strong = TuiFg(t, t->Theme.FgStrong, ATTR_BOLD);
  Style muted = TuiFg(t, t->Theme.Muted);
  Style faint = TuiFg(t, t->Theme.Faint);

  UiCanvas_Fill(canvas, UiRect{0, 0, data->Cols, data->Height}, base);
  UiCanvas_DrawHLine(canvas, 0, 0, data->Cols, rule);

  u32 visible = data->Height - 2;
  ClampListViewport(data->MatchCount, visible, &t->CommandPaletteSelected,
                    &t->CommandPaletteFirst);

  bool selectedNeedsArgs = false;
  if (!data->Query.IsSubcommand && data->MatchCount > 0) {
    const TuiCommandSpec* sel =
        CommandMatchAt(t, data->Query.Query, t->CommandPaletteSelected);
    selectedNeedsArgs = CommandNeedsArgumentsNow(t, sel);
  }

  StrView hint =
      selectedNeedsArgs
          ? SVL("\xe2\x86\x91\xe2\x86\x93 move \xc2\xb7 \xe2\x86\xb5 complete \xc2\xb7 esc")
          : SVL("\xe2\x86\x91\xe2\x86\x93 move \xc2\xb7 tab complete \xc2\xb7 \xe2\x86\xb5 run \xc2\xb7 esc");
  u16 headerMaxX =
      PaintPanelHeaderHint(canvas, 0, 1, data->Cols, 18, hint, faint);

  u16 hx = 1;
  if (data->Query.IsSubcommand && data->Query.Command) {
    hx = UiCanvas_PutTextClipped(canvas, hx, 1, SVL("/"), strong, headerMaxX);
    hx = UiCanvas_PutTextClipped(canvas, hx, 1, data->Query.Command->Name, strong,
                                 headerMaxX);
  } else {
    hx = UiCanvas_PutTextClipped(canvas, hx, 1, SVL("Commands"), strong,
                                 headerMaxX);
  }
  if (data->MatchCount > 0 && hx + 4 < headerMaxX) {
    char countBuf[32];
    u32 countLen = 0;
    Put(countBuf, sizeof(countBuf), &countLen, "  ");
    PutNum(countBuf, sizeof(countBuf), &countLen, t->CommandPaletteSelected + 1);
    Put(countBuf, sizeof(countBuf), &countLen, "/");
    PutNum(countBuf, sizeof(countBuf), &countLen, data->MatchCount);
    UiCanvas_PutTextClipped(canvas, hx, 1, StrView{countBuf, countLen},
                            faint, headerMaxX);
  }

  if (data->MatchCount == 0) {
    UiCanvas_PutTextClipped(
        canvas, 3, 2,
        data->Query.IsSubcommand ? SVL("No matching arguments")
                                 : SVL("No matching commands"),
        muted, (u16)(xEnd > 1 ? xEnd - 1 : xEnd));
    return;
  }

  bool hasScroll = data->MatchCount > visible && data->Cols > 10;
  u16 rowLimitX = hasScroll ? (u16)(xEnd - 2) : (u16)(xEnd > 1 ? xEnd - 1 : xEnd);

  u32 nameColW = 14;
  u32 maxNameW = data->Cols / 2;
  if (maxNameW > 28) maxNameW = 28;
  if (maxNameW < 10) maxNameW = 10;
  if (!data->Query.IsSubcommand) {
    for (u32 row = 0; row < visible; row++) {
      const TuiCommandSpec* cmd =
          CommandMatchAt(t, data->Query.Query, t->CommandPaletteFirst + row);
      if (!cmd) break;
      u32 w = 1 + TextWidth(cmd->Name);
      if (IsAliasMatch(*cmd, data->Query.Query))
        w += 4 + TextWidth(cmd->Alias);
      if (w > nameColW) nameColW = w;
    }
    if (nameColW > maxNameW) nameColW = maxNameW;
  }

  ScrollbarGeometry scrollGeom =
      hasScroll ? CalcScrollbarGeometry(data->MatchCount, (u16)visible,
                                        t->CommandPaletteFirst)
                : ScrollbarGeometry{};
  Style thumbSt = TuiFg(t, t->Theme.ScrollThumb);
  Style trackSt = TuiFg(t, t->Theme.Rule);

  for (u32 row = 0; row < visible; row++) {
    u32 matchIndex = t->CommandPaletteFirst + row;
    if (matchIndex >= data->MatchCount) break;
    u16 y = (u16)(2 + row);
    bool selected = matchIndex == t->CommandPaletteSelected;
    u8 selAttr = selected && !t->Theme.Color ? ATTR_REVERSE : ATTR_NONE;
    Style bgFill = selected
                       ? TuiSt(t, t->Theme.FgStrong, t->Theme.SelectBg, selAttr)
                       : base;
    if (selected) UiCanvas_Fill(canvas, UiRect{0, y, data->Cols, 1}, bgFill);

    const TuiCommandSpec* command =
        data->Query.IsSubcommand
            ? nullptr
            : CommandMatchAt(t, data->Query.Query, matchIndex);
    const TuiSubcommandSpec* sub =
        data->Query.IsSubcommand
            ? SubcommandMatchAt(data->Query.Command, data->Query.Query,
                                matchIndex)
            : nullptr;
    if (data->Query.IsSubcommand ? !sub : !command) break;

    bool allowed =
        data->Query.IsSubcommand
            ? (!t->AgentRunning ||
               sub->Concurrency != TuiCommandConcurrency::IdleOnly)
            : CommandAllowedNow(t, *command);
    u8 matchAttr = (u8)(ATTR_BOLD | (t->Theme.Color ? ATTR_NONE : ATTR_UNDERLINE));
    Style markSt = selected
                       ? TuiSt(t, allowed ? t->Theme.Accent : t->Theme.Muted,
                               t->Theme.SelectBg, (u8)(ATTR_BOLD | selAttr))
                       : muted;
    Style nameSt =
        selected
            ? TuiSt(t, allowed ? t->Theme.FgStrong : t->Theme.Muted,
                    t->Theme.SelectBg, (u8)((allowed ? ATTR_BOLD : ATTR_NONE) | selAttr))
            : TuiFg(t, allowed ? t->Theme.FgStrong : t->Theme.Faint);
    Style matchSt =
        selected
            ? TuiSt(t, allowed ? t->Theme.Accent : t->Theme.FgSoft,
                    t->Theme.SelectBg, (u8)(matchAttr | selAttr))
            : TuiFg(t, allowed ? t->Theme.Accent : t->Theme.Muted, matchAttr);

    u16 x = UiCanvas_PutTextClipped(
        canvas, 1, y, selected ? SVL("\xe2\x80\xba ") : SVL("  "), markSt, rowLimitX);
    if (data->Query.IsSubcommand) {
      Style badgeSt = selected
                          ? TuiSt(t, t->Theme.Muted, t->Theme.SelectBg, selAttr)
                          : faint;
      StrView badge =
          t->AgentRunning ? ConcurrencyBadge(sub->Concurrency) : StrView{};
      u16 subLimitX = PutRightBadge(canvas, y, (u16)(x + TextWidth(sub->Name)),
                                    rowLimitX, badge, badgeSt);
      PutHighlightedText(canvas, x, y, sub->Name, data->Query.Query, nameSt,
                         matchSt, subLimitX);
    } else {
      Style descSt = selected
                         ? TuiSt(t, allowed ? t->Theme.FgSoft : t->Theme.Muted,
                                 t->Theme.SelectBg, selAttr)
                         : (allowed ? muted : faint);
      Style badgeSt = selected
                          ? TuiSt(t, t->Theme.Muted, t->Theme.SelectBg, selAttr)
                          : faint;

      x = UiCanvas_PutTextClipped(canvas, x, y, SVL("/"), nameSt, rowLimitX);
      bool matchedByName =
          data->Query.Query.Length &&
          CommandNameTier(command->Name, data->Query.Query) < kTextNoMatch;
      bool matchedByAlias = IsAliasMatch(*command, data->Query.Query);
      x = PutHighlightedText(canvas, x, y, command->Name,
                             matchedByName ? data->Query.Query : StrView{},
                             nameSt, matchSt, rowLimitX);
      if (matchedByAlias && x + 4 < rowLimitX) {
        x = UiCanvas_PutTextClipped(canvas, x, y, SVL(" (/"), descSt, rowLimitX);
        x = PutHighlightedText(canvas, x, y, command->Alias, data->Query.Query,
                               descSt, matchSt, rowLimitX);
        x = UiCanvas_PutTextClipped(canvas, x, y, SVL(")"), descSt, rowLimitX);
      }

      u16 descX = (u16)(3 + nameColW + 2);
      if (descX < x + 2) descX = (u16)(x + 2);
      StrView badge = CommandBadge(t, *command);
      u16 descLimitX = PutRightBadge(canvas, y, (u16)(descX + 13), rowLimitX,
                                     badge, badgeSt);
      if (descX < descLimitX && command->Description.Length) {
        bool matchedByDesc = data->Query.Query.Length && !matchedByName && !matchedByAlias;
        PutHighlightedText(canvas, descX, y, command->Description,
                           matchedByDesc ? data->Query.Query : StrView{},
                           descSt, matchSt, descLimitX);
      }
    }

    if (hasScroll) {
      bool onThumb =
          row >= scrollGeom.ThumbTop && row < (u32)scrollGeom.ThumbTop + scrollGeom.ThumbH;
      Style st = onThumb ? thumbSt : trackSt;
      if (selected && t->Theme.Color) st.Bg = t->Theme.SelectBg;
      UiCanvas_PutTextClipped(canvas, (u16)(xEnd - 1), y,
                              onThumb ? SVL("\xe2\x94\x83") : SVL("\xe2\x94\x82"),
                              st, xEnd);
    }
  }
}

bool EventCommandPaletteNode(UiContext*, UiNode* node, const UiEvent& event);

struct TranscriptLayout {
  u16 Cols;
  u32 Count;
  u32 Top;
};

TranscriptLayout LayoutTranscript(Tui* t, u16 cols, u16 paneH, bool geometryChanged) {
  ViewportAnchor anchor = CaptureViewportAnchor(t);
  if (geometryChanged) t->ScrollbarDragging = false;

  u16 contentCols = t->ScrollbarVisible ? (u16)(cols - 1) : cols;
  LineModel_SetWidth(&t->Model, contentCols);
  u32 count = LineModel_Count(&t->Model);
  if (!t->ScrollbarVisible && count > paneH) {
    t->ScrollbarVisible = true;
    contentCols = (u16)(cols - 1);
    LineModel_SetWidth(&t->Model, contentCols);
    count = LineModel_Count(&t->Model);
  } else if (t->ScrollbarVisible && LineModel_FitsAtWidth(&t->Model, cols, paneH)) {
    ResetScrollbar(t);
    contentCols = cols;
    LineModel_SetWidth(&t->Model, contentCols);
    count = LineModel_Count(&t->Model);
  }

  t->LastPaneH = paneH;
  RestoreViewportAnchor(t, anchor);
  u32 maxTop = MaxTop(count, paneH);
  u32 top = t->Follow ? maxTop : t->Top;
  t->LastTop = top;
  return TranscriptLayout{contentCols, count, top};
}

void DoSubmit(Tui* t);

void ComposerSubmit(void* user) { DoSubmit((Tui*)user); }

void ComposerChanged(void* user) { ResetCommandPalette((Tui*)user); }

void ComposerInteract(void* user) {
  Tui* t = (Tui*)user;
  FocusComposer(t);
  t->PressedEntryId = 0;
  t->ScrollbarDragging = false;
}

bool ComposerHistoryPrevious(void* user) {
  Tui* t = (Tui*)user;
  LineEdit_HistoryPrev(&t->Edit);
  return true;
}

bool ComposerHistoryNext(void* user) {
  Tui* t = (Tui*)user;
  LineEdit_HistoryNext(&t->Edit);
  return true;
}

struct TranscriptComponentData {
  Tui* Controller;
  TranscriptLayout Layout;
  u16 Height;
  bool HasSelection;
  TranscriptSelection Selection;
  bool EmptyState;
  u8 MascotFrame;
};

enum : u8 { kMascotBase, kMascotBlink, kMascotBrows };
constexpr u16 kMascotFrames[][26] = {
    {
        0b0000000000000000, 0b0000001111110000, 0b0000010000001000, 0b0000010000001000,
        0b0000010000001000, 0b0000010000001000, 0b0111100000001000, 0b1000010000001000,
        0b0111100001111000, 0b1111110010000100, 0b1110010001111000, 0b1110010011111100,
        0b1111110011100100, 0b0111100011100100, 0b0000000011111100, 0b0100000001111000,
        0b0100100001000010, 0b0100100001000100, 0b0100100001000100, 0b0100100001000100,
        0b0100100001000100, 0b0100011110000100, 0b0100000000000100, 0b0010000000001000,
        0b0001111111110000, 0b0000000000000000,
    },
    {
        0b0000000000000000, 0b0000001111110000, 0b0000010000001000, 0b0000010000001000,
        0b0000010000001000, 0b0000010000001000, 0b0111100000001000, 0b1000010000001000,
        0b0000000001111000, 0b0000000010000100, 0b0000000000000000, 0b1111110000000000,
        0b0111100000000000, 0b0000000011111100, 0b0000000001111000, 0b0100000000000000,
        0b0100100001000010, 0b0100100001000100, 0b0100100001000100, 0b0100100001000100,
        0b0100100001000100, 0b0100011110000100, 0b0100000000000100, 0b0010000000001000,
        0b0001111111110000, 0b0000000000000000,
    },
    {
        0b0000000000000000, 0b0000001111110000, 0b0000010000001000, 0b0000010000001000,
        0b0000010000001000, 0b0111100000001000, 0b1000010000001000, 0b0000000001111000,
        0b0111100010000100, 0b1111110000000000, 0b1110010001111000, 0b1110010011111100,
        0b1111110011100100, 0b0111100011100100, 0b0000000011111100, 0b0100000001111000,
        0b0100100001000010, 0b0100100001000100, 0b0100100001000100, 0b0100100001000100,
        0b0100100001000100, 0b0100011110000100, 0b0100000000000100, 0b0010000000001000,
        0b0001111111110000, 0b0000000000000000,
    },
};
constexpr u16 kMascotCols = 15;
constexpr u16 kMascotRows = 13;

struct MascotKey {
  u32 StartMs;
  u8 Frame;
};
constexpr MascotKey kMascotTimeline[] = {
    {0, kMascotBase},    {2500, kMascotBlink}, {2660, kMascotBase}, {4500, kMascotBrows},
    {5100, kMascotBase}, {6000, kMascotBlink}, {6160, kMascotBase},
};
constexpr u32 kMascotPeriodMs = 7000;
constexpr u32 kMascotKeys = sizeof(kMascotTimeline) / sizeof(kMascotTimeline[0]);

u8 MascotFrameAt(u32 phaseMs, u32* untilChangeMs) {
  u32 key = 0;
  while (key + 1 < kMascotKeys && kMascotTimeline[key + 1].StartMs <= phaseMs) key++;
  u32 nextMs = key + 1 < kMascotKeys ? kMascotTimeline[key + 1].StartMs : kMascotPeriodMs;
  *untilChangeMs = nextMs - phaseMs;
  return kMascotTimeline[key].Frame;
}

void PaintEmptyState(const Tui* t, UiCanvas* canvas, u16 top, u16 rows, u16 cols, u8 frame) {
  StrView name = SVL("Clippi");
  StrView hints = SVL("/model \xc2\xb7 /theme \xc2\xb7 /sessions \xc2\xb7 /dream \xc2\xb7 shift+tab permissions");
  char subBuf[160] = {};
  u32 subLen = 0;
  if (t->ModelName.Length) {
    PutView(subBuf, sizeof(subBuf), &subLen, t->ModelName);
    if (t->Profile.Effort != ModelEffort::None) {
      Put(subBuf, sizeof(subBuf), &subLen, " \xc2\xb7 effort: ");
      PutView(subBuf, sizeof(subBuf), &subLen, ModelEffort_Name(t->Profile.Effort));
    }
  }
  StrView sub{subBuf, subLen};

  bool showHints = cols >= TextWidth(hints) + 2;
  u16 textRows = (u16)(1 + (sub.Length ? 1 : 0) + (showHints ? 2 : 0));
  u16 height = (u16)(kMascotRows + 1 + textRows);
  if (rows < height || cols < kMascotCols + 2) return;

  u16 y = (u16)(top + (rows - height) / 2);
  u16 x = (u16)((cols - kMascotCols) / 2);
  Style mascotStyle = TuiFg(t, t->Theme.FgSoft);
  const u16* pixels = kMascotFrames[frame];
  for (u16 r = 0; r < kMascotRows; r++) {
    u16 upper = pixels[2 * r];
    u16 lower = pixels[2 * r + 1];
    for (u16 c = 0; c < kMascotCols; c++) {
      u16 bit = (u16)(0x8000u >> c);
      bool a = (upper & bit) != 0;
      bool b = (lower & bit) != 0;
      if (!a && !b) continue;
      UiCanvas_PutChar(canvas, x + c, y + r, a && b ? 0x2588u : a ? 0x2580u : 0x2584u,
                       mascotStyle);
    }
  }
  y = (u16)(y + kMascotRows + 1);

  u32 titleCells = name.Length + (t->Version.Length ? 2 + t->Version.Length : 0);
  if (cols > titleCells) {
    u16 tx = (u16)((cols - titleCells) / 2);
    tx = UiCanvas_PutTextClipped(canvas, tx, y, name,
                                 TuiFg(t, t->Theme.FgStrong, ATTR_BOLD), cols);
    if (t->Version.Length) {
      tx = UiCanvas_PutTextClipped(canvas, tx, y, SVL(" v"),
                                   TuiFg(t, t->Theme.Muted), cols);
      UiCanvas_PutTextClipped(canvas, tx, y, t->Version,
                              TuiFg(t, t->Theme.Muted), cols);
    }
  }
  y++;
  if (sub.Length) {
    u32 subCells = TextWidth(sub);
    u16 sx = cols > subCells ? (u16)((cols - subCells) / 2) : 0;
    UiCanvas_PutTextClipped(canvas, sx, y, sub, TuiFg(t, t->Theme.Muted), cols);
    y++;
  }
  if (showHints) {
    y++;
    u32 hintCells = TextWidth(hints);
    u16 hx = (u16)((cols - hintCells) / 2);
    UiCanvas_PutTextClipped(canvas, hx, y, hints, TuiFg(t, t->Theme.Faint), cols);
  }
}

bool EventTranscriptNode(UiContext* ui, UiNode* node, const UiEvent& event);

void CancelTranscriptCapture(void* persistent) {
  Tui* t = (Tui*)persistent;
  if (!t) return;
  t->ScrollbarDragging = false;
  t->PressedEntryId = 0;
  t->TranscriptDragging = false;
  t->SelectionEdgeDirection = 0;
  t->NextSelectionScrollMs = 0;
}

Style SelectionTransform(Style style, void* user) {
  Tui* t = (Tui*)user;
  if (t->Theme.Color)
    style.Bg = t->Theme.SelectBg;
  else if (style.Attr & ATTR_UNDERLINE)
    style.Attr |= ATTR_REVERSE;
  else
    style.Attr |= ATTR_UNDERLINE;
  return style;
}

Style TranscriptHoverStyle(const Tui* t, Style style) {
  if (t->Theme.Color)
    style.Bg = t->Theme.HoverBg;
  else
    style.Attr |= ATTR_DIM;
  return style;
}

void PaintTranscriptNode(UiContext*, const UiNode* node, UiCanvas* canvas) {
  TranscriptComponentData* data = (TranscriptComponentData*)node->User;
  Tui* t = data->Controller;
  for (u16 r = 0; r < data->Height; r++) {
    u32 idx = data->Layout.Top + r;
    if (idx >= data->Layout.Count) break;
    const SpanLine* line = LineModel_At(&t->Model, idx);
    bool hovered =
        line->IsEntryStart && line->EntryId != 0 &&
        line->EntryId == t->HoveredEntryId;
    if (data->Layout.Cols && hovered)
      UiCanvas_Fill(
          canvas, UiRect{0, r, data->Layout.Cols, 1},
          TranscriptHoverStyle(t, StyleDefault()));
    DisplayRowLayout layout =
        LineModel_LayoutDisplayRow(line, data->Layout.Cols);
    layout.LiveGlyph = SV(kSpinner[t->Spinner % 10]);
    DisplayRowRange selected = {};
    bool hasSelected =
        data->HasSelection && !line->SkipOnCopy &&
        TranscriptRangeForRow(&data->Selection, idx, &layout, &selected);
    DisplayRowIterator iterator = {};
    DisplayRowRun run;
    while (LineModel_NextDisplayRowRun(&layout, &iterator, &run)) {
      Style style =
          hovered ? TranscriptHoverStyle(t, run.St) : run.St;
      UiCanvas_PutTextClipped(
          canvas, run.Column, r, run.Text, style,
          (u16)(run.Column + run.CellWidth));
      if (hasSelected && run.Role == SpanRole::Content) {
        u16 runEnd = (u16)(run.Column + run.CellWidth);
        u16 start = run.Column > selected.Start ? run.Column : selected.Start;
        u16 end = runEnd < selected.End ? runEnd : selected.End;
        if (start < end)
          UiCanvas_TransformStyles(
              canvas, UiRect{start, r, (u16)(end - start), 1},
              SelectionTransform, t);
      }
    }
  }

  if (data->EmptyState && data->Layout.Count < data->Height) {
    u16 top = data->Layout.Count ? (u16)(data->Layout.Count + 1) : 0;
    if (top < data->Height)
      PaintEmptyState(t, canvas, top, (u16)(data->Height - top), data->Layout.Cols,
                      data->MascotFrame);
  }

  t->LastScrollbarThumbTop = 0;
  t->LastScrollbarThumbH = 0;
  if (!t->ScrollbarVisible || data->Height == 0 ||
      data->Layout.Count <= data->Height)
    return;
  ScrollbarGeometry geometry =
      CalcScrollbarGeometry(data->Layout.Count, data->Height, data->Layout.Top);
  t->LastScrollbarThumbTop = geometry.ThumbTop;
  t->LastScrollbarThumbH = geometry.ThumbH;
  u16 x = (u16)(t->Scr.Cols - 1);
  Style track = t->Theme.Color ? TuiFg(t, t->Theme.Rule)
                               : StyleMake(COL_DEFAULT, COL_DEFAULT, ATTR_DIM);
  Style thumb = t->Theme.Color ? TuiFg(t, t->Theme.ScrollThumb)
                               : StyleMake(COL_DEFAULT, COL_DEFAULT, ATTR_BOLD);
  for (u16 y = 0; y < data->Height; y++)
    UiCanvas_PutChar(canvas, x, y, 0x2595, track);
  for (u16 y = 0; y < geometry.ThumbH; y++)
    UiCanvas_PutChar(canvas, x, (u16)(geometry.ThumbTop + y), 0x2595,
                     thumb);
}

UiLayoutStyle Positioned(u16 x, u16 y, u16 width, u16 height) {
  UiLayoutStyle layout = {};
  layout.Width = Ui_Cells(width);
  layout.Height = Ui_Cells(height);
  layout.OffsetX = (i16)x;
  layout.OffsetY = (i16)y;
  return layout;
}

constexpr u64 kThinkingDelayMs = 150;

void UpdateThinkingRow(Tui* t, u64 nowMs) {
  bool due = t->AgentRunning && t->State == TuiState::Thinking && !t->Model.HasAssistant &&
             !t->Model.LiveTools && !t->OperationActive &&
             t->ModalResult != TuiModalResult::Pending && !Tui_HasPendingDisplay(t);
  ViewportAnchor anchor = CaptureViewportAnchor(t);
  bool changed = false;
  if (!due) {
    u64 elapsed = t->ThinkingSinceMs && nowMs > t->ThinkingSinceMs
                      ? nowMs - t->ThinkingSinceMs
                      : 0;
    t->ThinkingSinceMs = 0;
    changed = LineModel_EndThinking(&t->Model, elapsed);
  } else {
    if (!t->ThinkingSinceMs || nowMs < t->ThinkingSinceMs) t->ThinkingSinceMs = nowMs;
    if (nowMs - t->ThinkingSinceMs >= kThinkingDelayMs)
      changed = LineModel_SetThinking(&t->Model, t->ThinkingSinceMs, nowMs);
  }
  if (!changed) return;
  LineModel_Layout(&t->Model);
  RestoreViewportAnchor(t, anchor);
}

struct ComposerChromeData {
  Tui* Controller;
  u16 TopY;
  u16 InputY;
  u16 BottomY;
  u16 Cols;
};

void PaintComposerChromeNode(UiContext*, const UiNode* node, UiCanvas* canvas) {
  ComposerChromeData* data = (ComposerChromeData*)node->User;
  Tui* t = data->Controller;
  Style rule = TuiFg(t, t->Theme.Rule);
  UiCanvas_DrawHLine(canvas, 0, data->TopY, data->Cols, rule);
  UiCanvas_DrawHLine(canvas, 0, data->BottomY, data->Cols, rule);
  UiCanvas_PutTextClipped(canvas, 1, data->InputY, SVL("\xe2\x80\xba"),
                          TuiFg(t, t->Theme.FgStrong, ATTR_BOLD), data->Cols);
}

void ComposeAtSize(Tui* t, u16 cols, u16 rows, u64 nowMs) {
  bool sizeChanged = cols != t->Scr.Cols || rows != t->Scr.Rows;
  if (sizeChanged) {
    ClearTranscriptSelection(t);
    Screen_Resize(&t->Scr, cols, rows);
  }
  AdvanceCopyNotice(t, nowMs);
  if (t->YoloWarningActive) {
    bool visible = cols >= 6 && rows >= 6 &&
                   t->Permission == TuiPermissionMode::Yolo &&
                   t->ModalResult != TuiModalResult::Pending &&
                   !t->OperationActive && !t->CopyNoticeActive;
    if (t->YoloWarningLastFrameMs && nowMs >= t->YoloWarningLastFrameMs &&
        visible) {
      u64 elapsed = nowMs - t->YoloWarningLastFrameMs;
      u32 step = elapsed > 1000 ? 1000 : (u32)elapsed;
      t->YoloWarningVisibleMs += step;
    }
    t->YoloWarningLastFrameMs = nowMs;
    if (t->YoloWarningVisibleMs >= 4000) {
      TuiSubmission acknowledged = {};
      acknowledged.Kind = TuiSubmissionKind::PermissionAcknowledged;
      if (QPush(t, acknowledged)) {
        t->YoloAcknowledged = true;
        t->YoloWarningActive = false;
        Cond_Signal(&t->SubmitCv);
      }
    }
  }
  if (cols < 6 || rows < 6) {
    ViewportAnchor anchor = CaptureViewportAnchor(t);
    ResetScrollbar(t);
    t->LastPaneH = 0;
    t->LastTop = 0;
    LineModel_SetWidth(&t->Model, cols);
    RestoreViewportAnchor(t, anchor);
    Ui_BeginFrame(&t->Ui, &t->Scr);
    Ui_EndFrame(&t->Ui);
    Ui_Render(&t->Ui, cols, rows);
    return;
  }

  PumpDisplay(t, nowMs);
  UpdateThinkingRow(t, nowMs);
  if (t->Model.LiveTools) {
    ViewportAnchor anchor = CaptureViewportAnchor(t);
    if (LineModel_TickTools(&t->Model, nowMs)) {
      LineModel_Layout(&t->Model);
      RestoreViewportAnchor(t, anchor);
    }
  }
  AdvanceSelectionTick(t, nowMs);
  if (t->State != TuiState::Idle || t->OperationActive) {
    if (t->SpinnerStartMs == 0 || nowMs < t->SpinnerStartMs)
      t->SpinnerStartMs = nowMs;
    t->Spinner = (u32)((nowMs - t->SpinnerStartMs) / kSpinnerFrameMs);
  } else {
    t->Spinner = 0;
    t->SpinnerStartMs = 0;
  }

  u16 textW = (u16)(cols > 4 ? cols - 4 : 1);
  LineEditLayout inputLayout;
  LineEdit_Layout(&t->Edit, textW, &inputLayout);
  u16 maxInputH = (u16)(rows / 2);
  if (maxInputH < 1) maxInputH = 1;
  if (maxInputH > 10) maxInputH = 10;
  u16 inputH =
      (u16)(inputLayout.Count < maxInputH ? inputLayout.Count : maxInputH);
  if (inputH < 1) inputH = 1;

  u16 statusY = (u16)(rows - 1);
  u16 maxInput = (u16)(rows - 4);
  if (inputH > maxInput) inputH = maxInput;
  if (inputH < 1) inputH = 1;
  u16 bottomBorderY = (u16)(statusY - 1);
  u16 inputTop = (u16)(bottomBorderY - inputH);
  u16 topBorderY = (u16)(inputTop - 1);

  u16 modalH = ModalPanelHeight(t, rows);

  PaletteQuery commandQuery = {};
  bool commandPalette = ResolvePaletteQuery(t, &commandQuery);
  u32 commandMatches = commandPalette ? PaletteMatchCount(t, commandQuery) : 0;
  u16 paletteH = 0;
  if (commandPalette) {
    u32 visible = commandMatches ? commandMatches : 1;
    if (visible > kCommandPaletteMaxRows) visible = kCommandPaletteMaxRows;
    u16 desired = (u16)(visible + 2);
    if (topBorderY >= 3) paletteH = desired < topBorderY ? desired : topBorderY;
  }
  u16 blockTopY = modalH ? (u16)(statusY - modalH) : topBorderY;
  u16 composerGap = blockTopY >= 6 ? (u16)3
                    : (blockTopY >= 4 ? (u16)2 : (blockTopY >= 2 ? (u16)1 : (u16)0));
  u16 paneH = (u16)(blockTopY - composerGap);
  TranscriptLayout transcript =
      LayoutTranscript(t, cols, paneH, sizeChanged || paneH != t->LastPaneH);

  bool pointerInPalette =
      commandPalette && paletteH && t->HasMouse &&
      t->MouseY >= (u16)(topBorderY - paletteH) && t->MouseY < topBorderY;
  if (t->HasMouse && !pointerInPalette && t->MouseY < paneH &&
      (!t->ScrollbarVisible || t->MouseX != ScrollbarX(t))) {
    const SpanLine* hoverLine = LineModel_At(&t->Model, transcript.Top + t->MouseY);
    t->HoveredEntryId = hoverLine && hoverLine->IsEntryStart ? hoverLine->EntryId : 0;
  } else {
    t->HoveredEntryId = 0;
  }
  TranscriptSelection selection = {};
  bool hasSelection = GetTranscriptSelection(t, &selection);
  u32 firstRow = inputLayout.CursorRow >= inputH
                     ? inputLayout.CursorRow - inputH + 1
                     : 0;
  if (t->InputUi.Dragging) {
    u32 maxFirstRow =
        inputLayout.Count > inputH ? inputLayout.Count - inputH : 0;
    firstRow = t->InputUi.FirstRow < maxFirstRow
                   ? t->InputUi.FirstRow
                   : maxFirstRow;
  }

  Ui_BeginFrame(&t->Ui, &t->Scr);
  UiLayoutStyle root = {};
  root.Width = Ui_Fill();
  root.Height = Ui_Fill();
  Ui_BeginStack(&t->Ui, Ui_Key(SVL("root")), root);

  TranscriptComponentData* transcriptData =
      (TranscriptComponentData*)Ui_FrameAlloc(
          &t->Ui, sizeof(TranscriptComponentData),
          alignof(TranscriptComponentData));
  bool emptyState = !t->AgentRunning && !LineModel_HasConversation(&t->Model);
  u8 mascotFrame = kMascotBase;
  t->MascotWakeMs = 0;
  if (!emptyState) {
    t->MascotActive = false;
  } else {
    if (!t->MascotActive || nowMs < t->MascotSinceMs) t->MascotSinceMs = nowMs;
    t->MascotActive = true;
    u32 phase = (u32)((nowMs - t->MascotSinceMs) % kMascotPeriodMs);
    mascotFrame = MascotFrameAt(phase, &t->MascotWakeMs);
  }
  *transcriptData = TranscriptComponentData{t, transcript, paneH, hasSelection, selection,
                                            emptyState, mascotFrame};
  UiNodeDesc transcriptNode = {};
  transcriptNode.Kind = UiNodeKind::Custom;
  transcriptNode.Key = Ui_Key(SVL("transcript"));
  transcriptNode.Ops.Paint = PaintTranscriptNode;
  transcriptNode.Ops.Event = EventTranscriptNode;
  transcriptNode.Ops.Cancel = CancelTranscriptCapture;
  transcriptNode.User = transcriptData;
  transcriptNode.Persistent = t;
  transcriptNode.Layout = Positioned(0, 0, cols, paneH);
  Ui_Leaf(&t->Ui, transcriptNode);

  if (!modalH) {
    ComposerChromeData* chromeData =
        (ComposerChromeData*)Ui_FrameAlloc(&t->Ui, sizeof(ComposerChromeData),
                                           alignof(ComposerChromeData));
    *chromeData = ComposerChromeData{t, topBorderY, inputTop, bottomBorderY, cols};
    UiNodeDesc chromeNode = {};
    chromeNode.Kind = UiNodeKind::Custom;
    chromeNode.Key = Ui_Key(SVL("composer-chrome"));
    chromeNode.Ops.Paint = PaintComposerChromeNode;
    chromeNode.User = chromeData;
    chromeNode.Layout.Width = Ui_Fill();
    chromeNode.Layout.Height = Ui_Fill();
    Ui_Leaf(&t->Ui, chromeNode);

    t->InputUi.Edit = &t->Edit;
    t->InputUi.FirstRow = firstRow;
    UiTextInputProps inputProps = {};
    inputProps.Layout = Positioned(3, inputTop, textW, inputH);
    inputProps.State = &t->InputUi;
    inputProps.TextStyle = TuiFg(t, t->Theme.FgStrong);
    inputProps.SelectionStyle =
        t->Theme.Color ? TuiSt(t, t->Theme.FgStrong, t->Theme.SelectBg)
                       : StyleMake(COL_DEFAULT, COL_DEFAULT, ATTR_UNDERLINE);
    inputProps.Placeholder =
        SVL("Ask anything, steer mid-turn, or type / for commands\xe2\x80\xa6");
    inputProps.PlaceholderStyle = TuiFg(t, t->Theme.Faint);
    inputProps.WrapWidth = textW;
    inputProps.InsetLeft = 0;
    inputProps.InsetRight = 0;
    inputProps.OnSubmit = ComposerSubmit;
    inputProps.OnChange = ComposerChanged;
    inputProps.OnInteract = ComposerInteract;
    inputProps.OnUpBoundary = ComposerHistoryPrevious;
    inputProps.OnDownBoundary = ComposerHistoryNext;
    inputProps.User = t;
    Ui_TextInput(&t->Ui, Ui_Key(SVL("composer-input")), inputProps);
  }

  BuildStatusComponents(t, statusY, cols);

  BuildDebugOverlayComponent(t, cols, rows, nowMs);

  if (commandPalette && paletteH) {
    CommandPaletteComponentData* paletteData =
        (CommandPaletteComponentData*)Ui_FrameAlloc(
            &t->Ui, sizeof(CommandPaletteComponentData),
            alignof(CommandPaletteComponentData));
    *paletteData = CommandPaletteComponentData{
        t, commandQuery, commandMatches, paletteH, cols};
    UiNodeDesc paletteNode = {};
    paletteNode.Kind = UiNodeKind::Custom;
    paletteNode.Key = Ui_Key(SVL("command-palette"));
    paletteNode.Ops.Paint = PaintCommandPaletteNode;
    paletteNode.Ops.Event = EventCommandPaletteNode;
    paletteNode.User = paletteData;
    paletteNode.Layout =
        Positioned(0, (u16)(topBorderY - paletteH), cols, paletteH);
    Ui_Leaf(&t->Ui, paletteNode);
  }

  if (modalH) {
    ModalComponentData* modalData =
        (ModalComponentData*)Ui_FrameAlloc(
            &t->Ui, sizeof(ModalComponentData), alignof(ModalComponentData));
    *modalData = ModalComponentData{t, 0, blockTopY, cols, modalH};
    UiNodeDesc modalNode = {};
    modalNode.Kind = UiNodeKind::Custom;
    modalNode.Key = Ui_Key(SVL("modal"));
    modalNode.Ops.Paint = PaintModalNode;
    modalNode.User = modalData;
    modalNode.Layout.Width = Ui_Fill();
    modalNode.Layout.Height = Ui_Fill();
    Ui_Leaf(&t->Ui, modalNode);
  }

  Ui_EndContainer(&t->Ui);
  Ui_EndFrame(&t->Ui);
  Ui_Render(&t->Ui, cols, rows);
}

void Compose(Tui* t) {
  u16 cols = 0, rows = 0;
  Term_Size(&t->Trm, &cols, &rows);
  ComposeAtSize(t, cols, rows, MonotonicMillis());
}

TuiDisplayEvent* QueueUserDisplayLocked(Tui* t, StrView line) {
  TuiDisplayEvent* display = QueueDisplayEvent(t, TuiDisplayEventKind::User);
  SetDisplayPayload(display, line);
  display->Timestamp = NowMillis();
  t->Follow = true;
  return display;
}

static StrView CommandToken(StrView line, StrView* outArguments) {
  *outArguments = StrView{};
  u32 i = 0;
  while (i < line.Length && Ascii_IsSpace(line.Data[i])) i++;
  if (i >= line.Length || line.Data[i] != '/') return StrView{};
  i++;
  u32 nameStart = i;
  while (i < line.Length && !Ascii_IsSpace(line.Data[i])) i++;
  StrView name{line.Data + nameStart, i - nameStart};
  while (i < line.Length && Ascii_IsSpace(line.Data[i])) i++;
  u32 end = line.Length;
  while (end > i && Ascii_IsSpace(line.Data[end - 1])) end--;
  if (end > i) *outArguments = StrView{line.Data + i, end - i};
  return name;
}

static TuiCommandConcurrency CommandConcurrencyFor(const TuiCommandSpec* command,
                                                   StrView arguments) {
  if (!command) return TuiCommandConcurrency::IdleOnly;
  if (!arguments.Length)
    return command->RequiresArgumentsWhileBusy
               ? TuiCommandConcurrency::IdleOnly
               : command->Concurrency;
  if (command->Concurrency == TuiCommandConcurrency::Stop ||
      command->Concurrency == TuiCommandConcurrency::CancelThenRun)
    return TuiCommandConcurrency::Immediate;
  if (command->Subcommands && command->SubcommandCount) {
    u32 verbLen = 0;
    while (verbLen < arguments.Length && !Ascii_IsSpace(arguments.Data[verbLen]))
      verbLen++;
    StrView verb{arguments.Data, verbLen};
    for (u32 i = 0; i < command->SubcommandCount; i++)
      if (StrView_Eq(command->Subcommands[i].Name, verb))
        return command->Subcommands[i].Concurrency;
  }
  return command->Concurrency;
}

static void RequestCancelLocked(Tui* t) {
  if (!t->Agent.RequestCancel || !t->Agent.RequestCancel(t->Agent.User))
    Atomic_StoreI32(Tui_Abort(t), 1);
}

static bool UserSubmissionPending(const Tui* t) {
  for (u32 i = 0; i < t->QCount; i++) {
    TuiSubmissionKind kind = t->Queue[(t->QHead + i) % 64].Kind;
    if (kind == TuiSubmissionKind::Prompt || kind == TuiSubmissionKind::Command) return true;
  }
  return false;
}

static void QueueBusyCommandNotice(Tui* t, StrView commandName) {
  StrView refusal = SVL(
      " can't run during a turn. Press Esc twice to interrupt, then send it again.");
  TuiDisplayEvent* display = QueueDisplayEvent(t, TuiDisplayEventKind::Notice);
  display->Payload =
      StrBuf_Make(display->Mem, commandName.Length + refusal.Length + 2);
  if (commandName.Length) {
    StrBuf_AppendChar(&display->Payload, '/');
    StrBuf_Append(&display->Payload, commandName);
  }
  StrBuf_Append(&display->Payload, refusal);
  t->Follow = true;
  Wake(t);
}

static void QueueNoticeLocked(Tui* t, TuiDisplayEventKind kind, StrView text) {
  TuiDisplayEvent* display = QueueDisplayEvent(t, kind);
  SetDisplayPayload(display, text);
  t->Follow = true;
  Wake(t);
}

static bool RefuseSubmission(Tui* t, StrView input, StrView commandName,
                             TuiCommandConcurrency concurrency) {
  if (!input.Length) return false;
  if (IsSlashCommand(input)) {
    if (concurrency == TuiCommandConcurrency::Stop) return false;
    if (t->AgentRunning && concurrency == TuiCommandConcurrency::IdleOnly) {
      QueueBusyCommandNotice(t, commandName);
      return true;
    }
  }
  if ((t->OperationActive && !t->OperationYields) ||
      (!t->AgentRunning && UserSubmissionPending(t))) {
    QueueNoticeLocked(t, TuiDisplayEventKind::Notice,
                      SVL("Clippi is busy; send it again when it finishes."));
    return true;
  }
  return false;
}

void DoSubmit(Tui* t) {
  StrView input = LineEdit_Text(&t->Edit);
  StrView arguments = {};
  StrView name = CommandToken(input, &arguments);
  const TuiCommandSpec* command = name.Length ? FindCommand(t, name) : nullptr;
  TuiCommandConcurrency concurrency = CommandConcurrencyFor(command, arguments);
  if (RefuseSubmission(t, input, name, concurrency)) return;
  bool privateArguments = command && command->PrivateArguments && arguments.Length;
  StrView line = {};
  StrView publicLine = {};
  if (privateArguments) {
    line = StrView_Dup(&t->SessionMem, input);
    publicLine = StrView_Dup(
        &t->SessionMem, StrView{input.Data, (u32)(name.Data - input.Data) + name.Length});
    Array_Push(&t->Edit.History, publicLine);
    Memory_Zero(t->Edit.Text.Data, t->Edit.Text.Capacity);
    LineEdit_Clear(&t->Edit);
  } else {
    line = LineEdit_Submit(&t->Edit);
    publicLine = line;
  }
  ResetCommandPalette(t);
  if (line.Length == 0) return;
  if (IsSlashCommand(line)) {
    if (concurrency == TuiCommandConcurrency::Stop) {
      if (t->AgentRunning) RequestCancelLocked(t);
      RequestStopLocked(t);
      return;
    }
    bool cancelling =
        concurrency == TuiCommandConcurrency::CancelThenRun && t->AgentRunning;
    if (!QPush(t, TuiSubmission{TuiSubmissionKind::Command, line})) {
      QueueNoticeLocked(t, TuiDisplayEventKind::Error,
                        SVL("Submission queue is full; command was not sent."));
      return;
    }
    if (cancelling) {
      RequestCancelLocked(t);
      t->RunCancelledForCommand = true;
      StrView prefix = SVL("Cancelling the current turn, then: ");
      TuiDisplayEvent* display = QueueDisplayEvent(t, TuiDisplayEventKind::Notice);
      display->Payload =
          StrBuf_Make(display->Mem, publicLine.Length + prefix.Length + 1);
      StrBuf_Append(&display->Payload, prefix);
      StrBuf_Append(&display->Payload, publicLine);
      t->Follow = true;
      Wake(t);
    }
    Cond_Signal(&t->SubmitCv);
    return;
  }

  if (!QPush(t, TuiSubmission{TuiSubmissionKind::Prompt, line})) {
    QueueNoticeLocked(t, TuiDisplayEventKind::Error,
                      SVL("Submission queue is full; prompt was not sent."));
    return;
  }
  Cond_Signal(&t->SubmitCv);
}

bool CompletePaletteSelection(Tui* t, const PaletteQuery& pq, bool trailingSpace,
                              bool submit) {
  u32 matchCount = PaletteMatchCount(t, pq);
  if (matchCount == 0) {
    if (submit) DoSubmit(t);
    return false;
  }
  if (t->CommandPaletteSelected >= matchCount) t->CommandPaletteSelected = 0;

  if (pq.IsSubcommand) {
    const TuiSubcommandSpec* sub =
        SubcommandMatchAt(pq.Command, pq.Query, t->CommandPaletteSelected);
    if (!sub || !sub->Name.Length) return false;
    FocusComposer(t);
    LineEdit_Clear(&t->Edit);
    LineEdit_InsertText(&t->Edit, SVL("/"));
    LineEdit_InsertText(&t->Edit, pq.Command->Name);
    LineEdit_InsertChar(&t->Edit, ' ');
    LineEdit_InsertText(&t->Edit, sub->Name);
    ResetCommandPalette(t);
    if (submit) DoSubmit(t);
    return true;
  }

  const TuiCommandSpec* command =
      CommandMatchAt(t, pq.Query, t->CommandPaletteSelected);
  if (!command) return false;
  bool needsArgs = CommandNeedsArgumentsNow(t, command);
  bool addSpace = trailingSpace || (submit && needsArgs);
  bool shouldSubmit = submit && !needsArgs;
  FocusComposer(t);
  LineEdit_Clear(&t->Edit);
  LineEdit_InsertText(&t->Edit, SVL("/"));
  LineEdit_InsertText(&t->Edit, command->Name);
  if (addSpace) LineEdit_InsertChar(&t->Edit, ' ');
  ResetCommandPalette(t);
  if (shouldSubmit) DoSubmit(t);
  return true;
}

bool PaletteRowAt(const Tui* t, const UiNode* node, u32 matchCount, i32 eventY,
                  u32* outIndex) {
  if (matchCount == 0 || node->Rect.Height <= 2) return false;
  i32 row = eventY - (node->Rect.Y + 2);
  if (row < 0 || (u32)row >= (u32)(node->Rect.Height - 2)) return false;
  u32 idx = t->CommandPaletteFirst + (u32)row;
  if (idx >= matchCount) return false;
  *outIndex = idx;
  return true;
}

bool EventCommandPaletteNode(UiContext*, UiNode* node, const UiEvent& event) {
  CommandPaletteComponentData* data = (CommandPaletteComponentData*)node->User;
  Tui* t = data->Controller;
  if (event.Kind != UiEventKind::Wheel && event.Kind != UiEventKind::MouseMove &&
      event.Kind != UiEventKind::MouseDown && event.Kind != UiEventKind::MouseUp)
    return false;

  PaletteQuery pq = {};
  if (!ResolvePaletteQuery(t, &pq)) return true;
  u32 matchCount = PaletteMatchCount(t, pq);

  if (event.Kind == UiEventKind::Wheel) {
    if (matchCount > 0) {
      i32 next = (i32)t->CommandPaletteSelected + event.Delta;
      if (next < 0) next = 0;
      if (next >= (i32)matchCount) next = (i32)matchCount - 1;
      t->CommandPaletteSelected = (u32)next;
      t->CommandPaletteNavigated = true;
    }
    return true;
  }

  if (event.Kind == UiEventKind::MouseMove) {
    t->HoveredEntryId = 0;
    u32 idx = 0;
    if (PaletteRowAt(t, node, matchCount, event.Y, &idx)) {
      t->CommandPaletteSelected = idx;
      t->CommandPaletteNavigated = true;
    }
    return true;
  }

  if (event.Kind == UiEventKind::MouseDown) {
    u32 idx = 0;
    if (PaletteRowAt(t, node, matchCount, event.Y, &idx)) {
      t->CommandPaletteSelected = idx;
      t->CommandPaletteNavigated = true;
      CompletePaletteSelection(t, pq, false, true);
    }
    return true;
  }

  return true;
}

const i32 kWheelStep = 3;

u64 HitTestEntry(const Tui* t, u16 x, u16 y) {
  if (y >= t->LastPaneH) return 0;
  if (t->ScrollbarVisible && x == ScrollbarX(t)) return 0;
  const SpanLine* line = LineModel_At(&t->Model, t->LastTop + y);
  return line && line->IsEntryStart ? line->EntryId : 0;
}

u16 TranscriptMouseCell(const Tui* t, u16 x) {
  return x < t->Model.Width ? x : (u16)(t->Model.Width - 1u);
}

bool TranscriptMousePoint(const Tui* t, u16 x, u16 y, u32* row, u16* cell) {
  u32 count = LineModel_Count(&t->Model);
  if (count == 0 || t->LastPaneH == 0 || y >= t->LastPaneH) return false;
  u32 pointRow = t->LastTop + y;
  if (pointRow < count) {
    *row = pointRow;
    *cell = TranscriptMouseCell(t, x);
    return true;
  }

  *row = count - 1u;
  DisplayRowLayout layout =
      LineModel_LayoutDisplayRow(LineModel_At(&t->Model, *row), t->Model.Width);
  *cell = layout.ContentEnd ? (u16)(layout.ContentEnd - 1u) : 0;
  return true;
}

void UpdateMousePosition(Tui* t, const Key& key) {
  t->MouseX = key.MouseX;
  t->MouseY = key.MouseY;
  t->HasMouse = true;
}

void UpdateMouse(Tui* t, const Key& key) {
  UpdateMousePosition(t, key);
  t->HoveredEntryId = HitTestEntry(t, key.MouseX, key.MouseY);
}

void SetScrollTop(Tui* t, i64 value, u32 maxTop) {
  if (value < 0) value = 0;
  if (value > (i64)maxTop) value = maxTop;
  t->Top = (u32)value;
  t->Follow = (t->Top >= maxTop);
}

void ScrollBy(Tui* t, i32 delta) {
  u32 count = LineModel_Count(&t->Model);
  u32 maxTop = MaxTop(count, t->LastPaneH);
  u32 cur = t->Follow ? maxTop : t->Top;
  SetScrollTop(t, (i64)cur + delta, maxTop);
}

bool IsScrollbarHit(const Tui* t, const Key& key) {
  return t->ScrollbarVisible && t->LastScrollbarThumbH != 0 &&
         key.MouseX == ScrollbarX(t) && key.MouseY < t->LastPaneH;
}

void ScrollToThumb(Tui* t, i32 thumbTop) {
  u32 count = LineModel_Count(&t->Model);
  if (t->LastPaneH == 0 || count <= t->LastPaneH) return;
  u32 travel = t->LastPaneH - t->LastScrollbarThumbH;
  if (travel == 0) return;
  if (thumbTop < 0) thumbTop = 0;
  if (thumbTop > (i32)travel) thumbTop = (i32)travel;
  u32 maxTop = MaxTop(count, t->LastPaneH);
  u32 top = (u32)(((u64)(u32)thumbTop * maxTop + travel / 2u) / travel);
  SetScrollTop(t, top, maxTop);
}

void BeginScrollbarDrag(Tui* t, const Key& key) {
  UpdateMousePosition(t, key);
  t->HoveredEntryId = 0;
  t->PressedEntryId = 0;

  u16 thumbBottom = (u16)(t->LastScrollbarThumbTop + t->LastScrollbarThumbH);
  if (key.MouseY >= t->LastScrollbarThumbTop && key.MouseY < thumbBottom) {
    t->ScrollbarDragOffset = (u16)(key.MouseY - t->LastScrollbarThumbTop);
  } else {
    t->ScrollbarDragOffset = (u16)(t->LastScrollbarThumbH / 2);
    ScrollToThumb(t, (i32)key.MouseY - t->ScrollbarDragOffset);
  }
  t->ScrollbarDragging = true;
}

void DragScrollbar(Tui* t, const Key& key) {
  UpdateMousePosition(t, key);
  t->HoveredEntryId = 0;
  t->PressedEntryId = 0;
  ScrollToThumb(t, (i32)key.MouseY - t->ScrollbarDragOffset);
}

Key MouseKey(const UiEvent& event) {
  Key key = {};
  key.MouseX =
      event.X < 0 ? 0 : (event.X > 0xffff ? 0xffff : (u16)event.X);
  key.MouseY =
      event.Y < 0 ? 0 : (event.Y > 0xffff ? 0xffff : (u16)event.Y);
  return key;
}

bool EventTranscriptNode(UiContext* ui, UiNode* node,
                         const UiEvent& event) {
  TranscriptComponentData* data = (TranscriptComponentData*)node->User;
  Tui* t = data->Controller;
  if (event.Kind == UiEventKind::Wheel) {
    ScrollBy(t, event.Delta * kWheelStep);
    return true;
  }

  if (event.Kind != UiEventKind::MouseMove &&
      event.Kind != UiEventKind::MouseDown &&
      event.Kind != UiEventKind::MouseUp)
    return false;
  Key key = MouseKey(event);

  if (event.Kind == UiEventKind::MouseMove) {
    if (t->ScrollbarDragging) {
      DragScrollbar(t, key);
      return true;
    }
    UpdateMouse(t, key);
    UpdateMouseDrag(t);
    return true;
  }

  if (event.Kind == UiEventKind::MouseDown) {
    if (IsScrollbarHit(t, key)) {
      BeginScrollbarDrag(t, key);
      Ui_CapturePointer(ui, node->Id);
      return true;
    }
    UpdateMouse(t, key);
    t->MouseDragMoved = false;
    t->MouseDownX = t->MouseX;
    t->MouseDownY = t->MouseY;
    LineEdit_ClearSelection(&t->Edit);
    if (TranscriptMousePoint(
            t, t->MouseX, t->MouseY, &t->TranscriptAnchorRow,
            &t->TranscriptAnchorCell)) {
      ClearTranscriptSelection(t);
      t->Top = t->LastTop;
      t->TranscriptFocusRow = t->TranscriptAnchorRow;
      t->TranscriptFocusCell = t->TranscriptAnchorCell;
      t->TranscriptSelectionRevision =
          LineModel_DisplayRevision(&t->Model);
      RefreshTranscriptSelectionHash(t);
      t->TranscriptDragging = true;
      t->PressedEntryId = t->HoveredEntryId;
      Ui_CapturePointer(ui, node->Id);
    } else {
      ClearTranscriptSelection(t);
      t->TranscriptDragging = false;
      t->PressedEntryId = 0;
    }
    return true;
  }

  if (t->ScrollbarDragging) {
    DragScrollbar(t, key);
    t->ScrollbarDragging = false;
    Ui_ReleasePointer(ui, node->Id);
    return true;
  }
  UpdateMouse(t, key);
  UpdateMouseDrag(t);
  bool transcriptDragging = t->TranscriptDragging;
  u64 pressed = t->PressedEntryId;
  t->PressedEntryId = 0;
  bool activate =
      !t->MouseDragMoved && pressed != 0 && pressed == t->HoveredEntryId;
  t->TranscriptDragging = false;
  t->SelectionEdgeDirection = 0;
  t->NextSelectionScrollMs = 0;
  if (activate) {
    ViewportAnchor anchor = CaptureViewportAnchor(t);
    if (LineModel_ToggleEntry(&t->Model, pressed))
      RestoreViewportAnchor(t, anchor);
    ClearTranscriptSelection(t);
  } else if (transcriptDragging &&
             (!t->MouseDragMoved || !TranscriptPointsDiffer(t))) {
    ClearTranscriptSelection(t);
  }
#if defined(__APPLE__)
  else if (transcriptDragging && QueueTranscriptClipboard(t)) {
    ArmCopyNotice(t, StrBuf_View(&t->ClipboardRaw));
  }
#endif
  Ui_ReleasePointer(ui, node->Id);
  return true;
}

bool IsComposerKey(KeyKind kind) {
  switch (kind) {
    case KeyKind::Char:
    case KeyKind::Enter:
    case KeyKind::Newline:
    case KeyKind::Backspace:
    case KeyKind::Delete:
    case KeyKind::Tab:
    case KeyKind::Left:
    case KeyKind::Right:
    case KeyKind::Up:
    case KeyKind::Down:
    case KeyKind::Home:
    case KeyKind::End:
    case KeyKind::WordLeft:
    case KeyKind::WordRight:
    case KeyKind::CtrlU:
    case KeyKind::CtrlK:
    case KeyKind::CtrlW:
      return true;
    default:
      return false;
  }
}

bool DispatchComposerKey(Tui* t, const Key& key) {
  if (t->Ui.Nodes.Count == 0 || !IsComposerKey(key.Kind)) return false;
  return Ui_Dispatch(&t->Ui, Ui_EventFromKey(key));
}

bool DispatchPointerKey(Tui* t, const Key& key) {
  bool hasFrame = t->Ui.Nodes.Count != 0;
  if (key.Kind == KeyKind::ScrollUp || key.Kind == KeyKind::ScrollDown) {
    if (hasFrame && Ui_Dispatch(&t->Ui, Ui_EventFromKey(key))) return true;
    ScrollBy(t, key.Kind == KeyKind::ScrollUp ? -kWheelStep : kWheelStep);
    return true;
  }
  if (key.Kind != KeyKind::MouseMove &&
      key.Kind != KeyKind::MouseLeftDown &&
      key.Kind != KeyKind::MouseLeftUp)
    return false;

  UpdateMousePosition(t, key);
  if (key.Kind == KeyKind::MouseLeftUp) {
    if (hasFrame) {
#if defined(__APPLE__)
      bool composerDragging = t->InputUi.Dragging;
#endif
      Ui_Dispatch(&t->Ui, Ui_EventFromKey(key));
#if defined(__APPLE__)
      if (composerDragging && LineEdit_HasSelection(&t->Edit)) {
        QueueClipboard(t, LineEdit_SelectedText(&t->Edit));
        ArmCopyNotice(t, StrBuf_View(&t->ClipboardRaw));
      }
#endif
    }
    return true;
  }
  if (hasFrame && Ui_Dispatch(&t->Ui, Ui_EventFromKey(key))) return true;
  if (key.Kind == KeyKind::MouseMove) {
    t->HoveredEntryId = 0;
    return true;
  }

  Ui_CancelPointer(&t->Ui);
  LineEdit_ClearSelection(&t->Edit);
  ClearTranscriptSelection(t);
  CancelTranscriptCapture(t);
  return true;
}

bool CopyCurrentSelection(Tui* t) {
  bool copied = false;
  if (LineEdit_HasSelection(&t->Edit)) {
    QueueClipboard(t, LineEdit_SelectedText(&t->Edit));
    copied = true;
  } else {
    copied = QueueTranscriptClipboard(t);
  }
  if (copied) ArmCopyNotice(t, StrBuf_View(&t->ClipboardRaw));
  return copied;
}

void HandleKey(Tui* t, const Key& k) {
  ValidateTranscriptSelection(t);
  if (k.Kind != KeyKind::None && k.Kind != KeyKind::MouseMove)
    ClearCopyNotice(t);
  if (k.Kind == KeyKind::Escape) {
    PaletteQuery escPalette = {};
    bool paletteOpen = ResolvePaletteQuery(t, &escPalette);
    bool canArm =
        t->ModalResult != TuiModalResult::Pending &&
        ((t->OperationActive && !Atomic_LoadI32(&t->OperationAbortFlag)) ||
         (t->AgentRunning && !Atomic_LoadI32(Tui_Abort(t))) ||
         (!t->AgentRunning && !t->OperationActive && !paletteOpen));
    if (canArm) {
      u64 now = MonotonicMillis();
      bool doubleEscape =
          t->EscapeArmed && now - t->LastEscapeMs <= kDoubleEscapeMs;
      t->LastEscapeMs = now;
      t->EscapeArmed = !doubleEscape;
      if (doubleEscape) {
        if (t->OperationActive) {
          Atomic_StoreI32(&t->OperationAbortFlag, 1);
        } else if (t->AgentRunning) {
          RequestCancelLocked(t);
        } else {
          FocusComposer(t);
          LineEdit_Clear(&t->Edit);
          ResetCommandPalette(t);
        }
      }
    } else {
      t->EscapeArmed = false;
      t->LastEscapeMs = 0;
    }
  } else if (k.Kind != KeyKind::None && k.Kind != KeyKind::MouseMove) {
    t->EscapeArmed = false;
    t->LastEscapeMs = 0;
  }

  if (k.Kind == KeyKind::CtrlD) {
    RequestStopLocked(t);
    return;
  }

  if (t->ModalResult == TuiModalResult::Pending) {
    if (t->ModalKind == TuiModalKind::Select)
      HandleSelectKey(t, k);
    else if (t->ModalKind == TuiModalKind::Text)
      HandleTextKey(t, k);
    return;
  }

  if (k.Kind == KeyKind::Tab && k.Shift) {
    if (QPush(t, TuiSubmission{TuiSubmissionKind::CyclePermission, {}})) {
      Cond_Signal(&t->SubmitCv);
    } else {
      QueueNoticeLocked(
          t, TuiDisplayEventKind::Error,
          SVL("Submission queue is full; permission mode was not changed."));
    }
    return;
  }

  PaletteQuery commandQuery = {};
  if (ResolvePaletteQuery(t, &commandQuery)) {
    u32 matchCount = PaletteMatchCount(t, commandQuery);
    if (t->CommandPaletteSelected >= matchCount) t->CommandPaletteSelected = 0;
    switch (k.Kind) {
      case KeyKind::Up:
      case KeyKind::CtrlP:
        if (matchCount > 0) {
          t->CommandPaletteSelected =
              t->CommandPaletteSelected > 0 ? t->CommandPaletteSelected - 1
                                            : matchCount - 1;
          t->CommandPaletteNavigated = true;
        }
        return;
      case KeyKind::Down:
      case KeyKind::CtrlN:
        if (matchCount > 0) {
          t->CommandPaletteSelected =
              (t->CommandPaletteSelected + 1) % matchCount;
          t->CommandPaletteNavigated = true;
        }
        return;
      case KeyKind::PageUp:
        if (matchCount > 0) {
          t->CommandPaletteSelected =
              t->CommandPaletteSelected > kCommandPaletteMaxRows
                  ? t->CommandPaletteSelected - kCommandPaletteMaxRows
                  : 0;
          t->CommandPaletteNavigated = true;
        }
        return;
      case KeyKind::PageDown:
        if (matchCount > 0) {
          u32 next = t->CommandPaletteSelected + kCommandPaletteMaxRows;
          t->CommandPaletteSelected = next < matchCount ? next : matchCount - 1;
          t->CommandPaletteNavigated = true;
        }
        return;
      case KeyKind::Tab:
        if (!k.Shift && !k.Ctrl && !k.Alt) {
          CompletePaletteSelection(t, commandQuery, !commandQuery.IsSubcommand,
                                   false);
          return;
        }
        break;
      case KeyKind::Enter:
        if (commandQuery.IsSubcommand &&
            !t->CommandPaletteNavigated &&
            (commandQuery.Command->FreeformArguments ||
             (commandQuery.Query.Length == 0 &&
              !CommandNeedsArgumentsNow(t, commandQuery.Command)))) {
          DoSubmit(t);
        } else {
          CompletePaletteSelection(t, commandQuery, false, true);
        }
        return;
      case KeyKind::Escape:
        t->CommandPaletteDismissed = true;
        return;
      default: break;
    }
  }

  if (DispatchPointerKey(t, k)) {
    return;
  }
  if (DispatchComposerKey(t, k)) {
    return;
  }

  switch (k.Kind) {
    case KeyKind::Char:
      if (!k.Alt && k.Codepoint >= 0x20) {
        FocusComposer(t);
        LineEdit_InsertChar(&t->Edit, k.Codepoint);
        ResetCommandPalette(t);
      }
      break;
    case KeyKind::Enter:
      FocusComposer(t);
      DoSubmit(t);
      break;
    case KeyKind::Newline:
      FocusComposer(t);
      LineEdit_Newline(&t->Edit);
      ResetCommandPalette(t);
      break;
    case KeyKind::Backspace:
      FocusComposer(t);
      LineEdit_Backspace(&t->Edit);
      ResetCommandPalette(t);
      break;
    case KeyKind::Delete:
      FocusComposer(t);
      LineEdit_Delete(&t->Edit);
      ResetCommandPalette(t);
      break;
    case KeyKind::Left:
      FocusComposer(t);
      LineEdit_Left(&t->Edit, k.Shift);
      break;
    case KeyKind::Right:
      FocusComposer(t);
      LineEdit_Right(&t->Edit, k.Shift);
      break;
    case KeyKind::Up:
      FocusComposer(t);
      if (k.Shift)
        LineEdit_Up(&t->Edit, true);
      else if (!LineEdit_Up(&t->Edit))
        LineEdit_HistoryPrev(&t->Edit);
      ResetCommandPalette(t);
      break;
    case KeyKind::Down:
      FocusComposer(t);
      if (k.Shift)
        LineEdit_Down(&t->Edit, true);
      else if (!LineEdit_Down(&t->Edit))
        LineEdit_HistoryNext(&t->Edit);
      ResetCommandPalette(t);
      break;
    case KeyKind::Home:
      FocusComposer(t);
      LineEdit_Home(&t->Edit, k.Shift);
      break;
    case KeyKind::End:
      FocusComposer(t);
      LineEdit_End(&t->Edit, k.Shift);
      break;
    case KeyKind::WordLeft:
      FocusComposer(t);
      LineEdit_WordLeft(&t->Edit, k.Shift);
      break;
    case KeyKind::WordRight:
      FocusComposer(t);
      LineEdit_WordRight(&t->Edit, k.Shift);
      break;
    case KeyKind::CtrlW:
      FocusComposer(t);
      LineEdit_DeleteWordBack(&t->Edit);
      ResetCommandPalette(t);
      break;
    case KeyKind::CtrlU:
      FocusComposer(t);
      LineEdit_KillToStart(&t->Edit);
      ResetCommandPalette(t);
      break;
    case KeyKind::CtrlK:
      FocusComposer(t);
      LineEdit_KillToEnd(&t->Edit);
      ResetCommandPalette(t);
      break;
    case KeyKind::CtrlL: t->Scr.ForceRepaint = true; break;
    case KeyKind::CtrlO: {
      ViewportAnchor anchor = CaptureViewportAnchor(t);
      if (LineModel_ToggleAllTools(&t->Model)) {
        RestoreViewportAnchor(t, anchor);
        ClearTranscriptSelection(t);
        t->ScrollbarDragging = false;
      }
      break;
    }
    case KeyKind::Copy:
      CopyCurrentSelection(t);
      break;
    case KeyKind::CtrlC: {
      if (CopyCurrentSelection(t)) break;
      if (t->OperationActive)
        Atomic_StoreI32(&t->OperationAbortFlag, 1);
      else if (t->AgentRunning) {
        RequestCancelLocked(t);
      }
      else if (!LineEdit_Empty(&t->Edit)) {
        LineEdit_Clear(&t->Edit);
        ResetCommandPalette(t);
      } else {
        RequestStopLocked(t);
      }
      break;
    }
    case KeyKind::PasteStart:
      FocusComposer(t);
      break;
    case KeyKind::PasteEnd: break;
    default: break;
  }
}

void InputLoop(void* arg) {
  Tui* t = (Tui*)arg;
  char buf[1024];
  for (;;) {
    Mutex_Lock(&t->Lock);
    bool stop = t->Stop;
    Mutex_Unlock(&t->Lock);
    if (stop) break;
    if (!Term_WaitInput(&t->Trm, 50)) continue;

    u32 n = Term_ReadInput(&t->Trm, buf, sizeof(buf));
    if (n == 0) {
      Mutex_Lock(&t->Lock);
      if (t->Stop) {
        Mutex_Unlock(&t->Lock);
        break;
      }
      RequestStopLocked(t);
      Mutex_Unlock(&t->Lock);
      break;
    }
    Mutex_Lock(&t->Lock);
    stop = t->Stop;
    Mutex_Unlock(&t->Lock);
    if (stop) {
      Memory_Zero(buf, sizeof(buf));
      break;
    }
    Tui_FeedInput(t, buf, n);
    Memory_Zero(buf, sizeof(buf));
  }
  Memory_Zero(buf, sizeof(buf));
}

const u32 kMinFrameMs = 16;

void RenderLoop(void* arg) {
  Tui* t = (Tui*)arg;
  for (;;) {
    if (DrainShutdownOutput(t, WriteTermOutput, nullptr)) break;
    Mutex_Lock(&t->Lock);
    if (t->Stop) {
      Mutex_Unlock(&t->Lock);
      continue;
    }
    Compose(t);
    t->InputDirty = false;
    bool writeClipboard = PrepareClipboardOutput(t);
    bool writeStatusOsc = PrepareTerminalStatusOutput(t);
    Mutex_Unlock(&t->Lock);
    Screen_Flush(&t->Scr);
    u64 frameEndUs = MonotonicMicros();
    if (writeStatusOsc) Term_Write(t->StatusOsc.Data, t->StatusOsc.Length);
    if (writeClipboard) {
      Term_Write(t->ClipboardOsc.Data, t->ClipboardOsc.Length);
#if defined(__APPLE__)
      Term_CopySystemClipboard(StrBuf_View(&t->ClipboardSend));
#endif
    }
    u64 lastFrame = MonotonicMillis();

    Mutex_Lock(&t->Lock);
    TuiPerf_FrameRendered(&t->Perf, frameEndUs);
    bool edgeDragging =
        t->TranscriptDragging && t->SelectionEdgeDirection != 0;
    u32 interval = edgeDragging
                       ? kMinFrameMs
                       : (Tui_HasPendingDisplay(t)
                              ? kMinFrameMs
                              : ((t->State != TuiState::Idle ||
                                  t->OperationActive || t->CopyNoticeActive)
                                     ? 60
                                     : 200));
    if (t->MascotWakeMs && t->MascotWakeMs < interval) interval = t->MascotWakeMs;
    if (!t->Dirty && !t->Stop) Cond_WaitTimeout(&t->RenderCv, &t->Lock, interval);
    t->Dirty = false;
    while (!t->Stop) {
      if (t->InputDirty) break;
      u64 elapsed = MonotonicMillis() - lastFrame;
      if (elapsed >= kMinFrameMs) break;
      Cond_WaitTimeout(&t->RenderCv, &t->Lock, (u32)(kMinFrameMs - elapsed));
    }
    Mutex_Unlock(&t->Lock);
  }
}

}

using namespace TuiInternal;

bool Tui_AdvanceStream(Tui* t, u64 nowMs) {
  bool changed = PumpDisplay(t, nowMs);
  ValidateTranscriptSelection(t);
  return changed;
}

bool Tui_HasPendingDisplay(const Tui* t) {
  return StreamReveal_HasPending(&t->Reveal) || HasQueuedDisplayEvents(t);
}

void Tui_ComposeFrame(Tui* t, u16 cols, u16 rows, u64 nowMs) {
  ComposeAtSize(t, cols, rows, nowMs ? nowMs : MonotonicMillis());
}

bool Tui_TestDrainShutdown(Tui* t, ScreenWriter write, void* user) {
  return DrainShutdownOutput(t, write, user);
}

bool Tui_TestPrepareTerminalStatus(Tui* t, StrBuf* out) {
  Mutex_Lock(&t->Lock);
  bool changed = PrepareTerminalStatusOutput(t);
  if (changed && out) StrBuf_Append(out, StrBuf_View(&t->StatusOsc));
  Mutex_Unlock(&t->Lock);
  return changed;
}

bool Tui_Start(Tui* t, Arena* mem, TuiOpts opts) {
  if (!Term_IsInteractive()) return false;
  Tui_InitModel(t, mem, opts);
  if (!Term_Enter(&t->Trm)) {
    Tui_Stop(t);
    return false;
  }

  u16 cols = 80, rows = 24;
  Term_Size(&t->Trm, &cols, &rows);
  t->Scr.Write = [](void* u, const char* d, u32 n) { (void)u; Term_Write(d, n); };
  Screen_Resize(&t->Scr, cols, rows);
  LineModel_SetWidth(&t->Model, cols);

  Compose(t);
  Screen_Flush(&t->Scr);
  if (PrepareTerminalStatusOutput(t))
    Term_Write(t->StatusOsc.Data, t->StatusOsc.Length);

  if (!Thread_Start(&t->InputThread, InputLoop, t)) {
    Tui_Stop(t);
    return false;
  }
  t->InputThreadUp = true;
  if (!Thread_Start(&t->RenderThread, RenderLoop, t)) {
    Tui_Stop(t);
    return false;
  }
  t->RenderThreadUp = true;
  return true;
}

static StrView CopyStartupText(char* dst, u32 cap, StrView text) {
  u32 n = text.Length < cap - 1 ? text.Length : cap - 1;
  if (n) memcpy(dst, text.Data, n);
  dst[n] = 0;
  return StrView{dst, n};
}

void Tui_SetStartupContext(Tui* t, StrView cwd, StrView branch) {
  Mutex_Lock(&t->Lock);
  t->Cwd = CopyStartupText(t->CwdStorage, (u32)sizeof(t->CwdStorage), cwd);
  t->Branch =
      CopyStartupText(t->BranchStorage, (u32)sizeof(t->BranchStorage), branch);
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

static void SetSessionTitleLocked(Tui* t, StrView title) {
  t->SessionTitle = FormatTerminalTitleLabel(
      t->SessionTitleStorage, (u32)sizeof(t->SessionTitleStorage), title,
      kMaxTitleLabelCells);
}

void Tui_SetSessionTitle(Tui* t, StrView title) {
  Mutex_Lock(&t->Lock);
  SetSessionTitleLocked(t, title);
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_LoadStartupContext(Tui* t, StrView raw) {
  Arena scratch = ArenaCreate((usize)4 << 20);
  StrView cwd = Sys_AbbreviatePath(&scratch, raw, Sys_HomeDir(&scratch));
  StrView branch = Sys_GitBranch(&scratch, raw);
  Tui_SetStartupContext(t, cwd, branch);
  ArenaRelease(&scratch);
}

static void SetCommandsUnlocked(Tui* t, const TuiCommandSpec* commands,
                                u32 count) {
  ArenaReset(&t->CommandMem);
  t->Commands = nullptr;
  t->CommandCount = 0;
  ResetCommandPalette(t);
  if (!commands || !count) return;
  t->Commands = ArenaPushArray(&t->CommandMem, TuiCommandSpec, count);
  t->CommandCount = count;
  for (u32 i = 0; i < count; i++) {
    t->Commands[i] = {};
    t->Commands[i].Name = StrView_Dup(&t->CommandMem, commands[i].Name);
    t->Commands[i].Alias = StrView_Dup(&t->CommandMem, commands[i].Alias);
    t->Commands[i].Description =
        StrView_Dup(&t->CommandMem, commands[i].Description);
    t->Commands[i].Concurrency = commands[i].Concurrency;
    t->Commands[i].PrivateArguments = commands[i].PrivateArguments;
    t->Commands[i].RequiresArguments = commands[i].RequiresArguments;
    t->Commands[i].RequiresArgumentsWhileBusy =
        commands[i].RequiresArgumentsWhileBusy;
    t->Commands[i].Source = commands[i].Source;
    t->Commands[i].ArgumentHint =
        StrView_Dup(&t->CommandMem, commands[i].ArgumentHint);
    if (commands[i].Subcommands && commands[i].SubcommandCount) {
      TuiSubcommandSpec* subs = ArenaPushArray(&t->CommandMem, TuiSubcommandSpec,
                                               commands[i].SubcommandCount);
      for (u32 j = 0; j < commands[i].SubcommandCount; j++) {
        subs[j].Name =
            StrView_Dup(&t->CommandMem, commands[i].Subcommands[j].Name);
        subs[j].Concurrency = commands[i].Subcommands[j].Concurrency;
      }
      t->Commands[i].Subcommands = subs;
      t->Commands[i].SubcommandCount = commands[i].SubcommandCount;
    }
  }
}

void Tui_SetCommands(Tui* t, const TuiCommandSpec* commands, u32 count) {
  if (!t->CommandMemUp) return;
  if (t->SyncUp) Mutex_Lock(&t->Lock);
  SetCommandsUnlocked(t, commands, count);
  if (t->SyncUp) {
    Wake(t);
    Mutex_Unlock(&t->Lock);
  }
}

void Tui_InitModel(Tui* t, Arena* mem, TuiOpts opts) {
  memset(t, 0, sizeof(*t));
  t->Interrupt = opts.Interrupt;
  t->Mem = mem;
  t->TrueColor = opts.TrueColor;
  t->ThemeMode = opts.Theme;
  t->Theme = TuiTheme_Make(TuiTheme_Resolve(opts.Theme), opts.Color);
  t->ModelName = StrView_Dup(mem, opts.ModelName);
  t->Version = StrView_Dup(mem, opts.Version);
  t->Profile = opts.Profile;
  SetPermissionMode(t, opts.Permission, opts.YoloAcknowledged);
  t->CommandMem = ArenaCreate((usize)64 << 20);
  t->ModalMem = ArenaCreate((usize)1 << 20);
  t->CommandMemUp = true;
  SetCommandsUnlocked(t, opts.Commands, opts.CommandCount);
  if (opts.ToolLabelCount) {
    t->ToolLabels = (ToolLabel*)ArenaAlloc(mem, sizeof(ToolLabel) * opts.ToolLabelCount,
                                           alignof(ToolLabel));
    for (u32 i = 0; i < opts.ToolLabelCount; i++) {
      t->ToolLabels[i].Name = StrView_Dup(mem, opts.ToolLabels[i].Name);
      t->ToolLabels[i].Label = StrView_Dup(mem, opts.ToolLabels[i].Label);
    }
    t->ToolLabelCount = opts.ToolLabelCount;
  }
  t->ScreenMem = ArenaCreate();
  t->ScreenUp = true;
  Screen_Init(&t->Scr, &t->ScreenMem, nullptr, nullptr, opts.TrueColor);
  Ui_Init(&t->Ui);
  t->UiUp = true;
  t->SessionMem = ArenaCreate();
  t->ToolUpdateMem = ArenaCreate();
  t->ToolUpdateUp = true;
  t->RevealMem = ArenaCreate();
  LineModel_Init(&t->Model, &t->SessionMem, 80, 5000, t->Theme.Color, t->Theme.Kind);
  LineEdit_Init(&t->Edit, &t->SessionMem);
  t->InputUi.Edit = &t->Edit;
  ResetModalInput(t);
  KeyDecoder_Init(&t->Dec);
  ResetDisplay(t);
  t->ClipboardRaw = StrBuf_Make(mem, 256);
#if defined(__APPLE__)
  t->ClipboardSend = StrBuf_Make(mem, 256);
#endif
  t->ClipboardOsc = StrBuf_Make(mem, 384);
  t->StatusOsc = StrBuf_Make(mem, 256);
  t->LastTermTitle = StrBuf_Make(mem, 192);
  Mutex_Init(&t->Lock);
  Cond_Init(&t->SubmitCv);
  Cond_Init(&t->ModalCv);
  Cond_Init(&t->RenderCv);
  t->SyncUp = true;
  t->SessionUp = true;
  t->Follow = true;
  t->State = TuiState::Idle;
}

bool Tui_ClearSession(Tui* t, const TuiAgentHooks* nextAgent) {
  Mutex_Lock(&t->Lock);
  if (t->AgentRunning || (t->Agent.IsBusy && t->Agent.IsBusy(t->Agent.User)) || t->Stop ||
      t->Quit) {
    Mutex_Unlock(&t->Lock);
    return false;
  }

  if (nextAgent) t->Agent = *nextAgent;
  bool cancelModal = t->ModalResult == TuiModalResult::Pending;
  Ui_CancelPointer(&t->Ui);
  t->Ui.Active = 0;
  u16 width = t->Model.Width;
  u32 cap = t->Model.Cap;
  Arena nextSession = ArenaCreate();
  TuiSubmission preserved[64] = {};
  u32 preservedCount = t->QCount;
  for (u32 i = 0; i < preservedCount; i++) {
    const TuiSubmission& queued = t->Queue[(t->QHead + i) % 64];
    preserved[i] = queued;
    preserved[i].Text = StrView_Dup(&nextSession, queued.Text);
  }

  LineModel_Release(&t->Model);
  ArenaRelease(&t->SessionMem);
  t->SessionMem = nextSession;
  LineModel_Init(&t->Model, &t->SessionMem, width, cap, t->Theme.Color, t->Theme.Kind);
  LineEdit_Init(&t->Edit, &t->SessionMem);
  t->InputUi = UiTextInputState{&t->Edit, 0, false};
  ResetModalInput(t);
  KeyDecoder_Init(&t->Dec);
  ResetDisplay(t);

  memset(t->Queue, 0, sizeof(t->Queue));
  for (u32 i = 0; i < preservedCount; i++) t->Queue[i] = preserved[i];
  t->QHead = 0;
  t->QTail = preservedCount % 64;
  t->QCount = preservedCount;
  t->AgentRunning = false;
  Atomic_StoreI32(Tui_Abort(t), 0);
  t->LastEscapeMs = 0;
  t->EscapeArmed = false;
  ClearCopyNotice(t);
  t->State = TuiState::Idle;
  ClearSessionScopedStringsLocked(t);
  t->SessionTitle = {};
  t->SessionTitleStorage[0] = 0;
  t->Use = {};
  t->ContextTokens = 0;
  t->Spinner = 0;
  t->SpinnerStartMs = 0;
  ResetCommandPalette(t);
  t->OperationActive = false;
  t->OperationYields = false;
  Atomic_StoreI32(&t->OperationAbortFlag, 0);
  ResetRunStats(t, 0);
  t->RunCancelledForCommand = false;
  t->ThinkingSinceMs = 0;
  t->Hydrated = {};
  t->ModalKind = TuiModalKind::None;
  t->ModalResult = TuiModalResult::None;
  t->ModalSelected = 0;
  t->ModalFirst = 0;
  t->Follow = true;
  t->Top = 0;
  t->LastTop = 0;
  t->LastPaneH = 0;
  ResetScrollbar(t);
  t->HoveredEntryId = 0;
  t->PressedEntryId = 0;
  t->MouseX = 0;
  t->MouseY = 0;
  t->MouseDownX = 0;
  t->MouseDownY = 0;
  t->HasMouse = false;
  t->MouseDragMoved = false;
  t->TranscriptDragging = false;
  t->TranscriptAnchorRow = 0;
  t->TranscriptFocusRow = 0;
  t->TranscriptAnchorCell = 0;
  t->TranscriptFocusCell = 0;
  t->TranscriptSelectionRevision = 0;
  t->TranscriptSelectionHash = 0;
  t->SelectionEdgeDirection = 0;
  t->NextSelectionScrollMs = 0;

  if (cancelModal) Cond_Broadcast(&t->ModalCv);
  Wake(t);
  Mutex_Unlock(&t->Lock);
  return true;
}

void Tui_Stop(Tui* t) {
  if (t->SyncUp) {
    Mutex_Lock(&t->Lock);
    RequestStopLocked(t);
    Mutex_Unlock(&t->Lock);
  }
  if (t->InputThreadUp) Term_WakeInput(&t->Trm);
  if (t->RenderThreadUp) {
    Thread_Join(&t->RenderThread);
    t->RenderThreadUp = false;
  }
  if (t->InputThreadUp) {
    Thread_Join(&t->InputThread);
    t->InputThreadUp = false;
  }
  Term_Exit(&t->Trm);
  ArenaReleaseSecure(&t->ModalMem);
  if (t->UiUp) {
    Ui_Release(&t->Ui);
    t->UiUp = false;
  }
  if (t->ScreenUp) {
    ArenaRelease(&t->ScreenMem);
    t->ScreenUp = false;
  }
  if (t->SessionUp) {
    ResetDisplay(t);
    ArenaRelease(&t->RevealMem);
    t->Reveal = {};
    ArenaRelease(&t->StateTool.Mem);
    ArenaRelease(&t->RetryStatus.Mem);
    ArenaRelease(&t->OperationLabel.Mem);
    ArenaRelease(&t->OperationStatus.Mem);
    t->StateTool.Text = t->RetryStatus.Text = {};
    t->OperationLabel.Text = t->OperationStatus.Text = {};
    LineModel_Release(&t->Model);
    ArenaRelease(&t->SessionMem);
    t->SessionUp = false;
  }
  if (t->CommandMemUp) {
    ArenaRelease(&t->CommandMem);
    t->CommandMemUp = false;
  }
  if (t->ToolUpdateUp) {
    ArenaRelease(&t->ToolUpdateMem);
    t->ToolUpdateUp = false;
  }
  if (t->SyncUp) {
    Cond_Destroy(&t->RenderCv);
    Cond_Destroy(&t->ModalCv);
    Cond_Destroy(&t->SubmitCv);
    Mutex_Destroy(&t->Lock);
    t->SyncUp = false;
  }
}

bool Tui_WaitForSubmit(Tui* t, TuiSubmission* out) {
  return Tui_WaitForSubmitUntil(t, out, 0) == TuiWaitResult::Submitted;
}

TuiWaitResult Tui_WaitForSubmitUntil(Tui* t, TuiSubmission* out, u64 deadlineMs) {
  const u32 kDeferMs = 5000;
  Mutex_Lock(&t->Lock);
  for (;;) {
    if (t->Quit || t->Stop) {
      Mutex_Unlock(&t->Lock);
      return TuiWaitResult::Stopped;
    }
    if (t->TurnFinishedPending) {
      t->TurnFinishedPending = false;
      *out = TuiSubmission{TuiSubmissionKind::TurnFinished, {}};
      Mutex_Unlock(&t->Lock);
      return TuiWaitResult::Submitted;
    }
    if (QPop(t, out)) {
      Mutex_Unlock(&t->Lock);
      return TuiWaitResult::Submitted;
    }
    if (!deadlineMs) {
      Cond_Wait(&t->SubmitCv, &t->Lock);
      continue;
    }
    u64 now = MonotonicMillis();
    if (now >= deadlineMs) {
      if (LineEdit_Empty(&t->Edit) && t->ModalKind == TuiModalKind::None &&
          !t->AgentRunning && !t->OperationActive) {
        Mutex_Unlock(&t->Lock);
        return TuiWaitResult::Deadline;
      }
      Cond_WaitTimeout(&t->SubmitCv, &t->Lock, kDeferMs);
      continue;
    }
    u64 remaining = deadlineMs - now;
    Cond_WaitTimeout(&t->SubmitCv, &t->Lock,
                     remaining > 0xffffffffull ? 0xffffffffu : (u32)remaining);
  }
}

bool Tui_SubmissionPending(Tui* t, u32 waitMs) {
  Mutex_Lock(&t->Lock);
  bool pending = t->TurnFinishedPending || t->QCount || t->Quit || t->Stop;
  if (!pending && waitMs) {
    Cond_WaitTimeout(&t->SubmitCv, &t->Lock, waitMs);
    pending = t->TurnFinishedPending || t->QCount || t->Quit || t->Stop;
  }
  Mutex_Unlock(&t->Lock);
  return pending;
}

bool Tui_AcceptPrompt(Tui* t, StrView text) {
  Mutex_Lock(&t->Lock);
  if (t->Stop || t->Quit) {
    Mutex_Unlock(&t->Lock);
    return false;
  }
  t->TurnFinishedPending = false;
  t->AgentRunning = true;
  if (!t->SessionTitle.Length && text.Length) SetSessionTitleLocked(t, text);
  QueueUserDisplayLocked(t, text);
  Wake(t);
  Mutex_Unlock(&t->Lock);
  return true;
}

void Tui_AcceptSteer(Tui* t, StrView text) {
  Mutex_Lock(&t->Lock);
  QueueUserDisplayLocked(t, text)->Steer = true;
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_NotifyTurnFinished(Tui* t) {
  Mutex_Lock(&t->Lock);
  t->TurnFinishedPending = true;
  Cond_Signal(&t->SubmitCv);
  Mutex_Unlock(&t->Lock);
}

void Tui_CommandNotice(Tui* t, StrView text) {
  Mutex_Lock(&t->Lock);
  QueueNoticeLocked(t, TuiDisplayEventKind::Notice, text);
  Mutex_Unlock(&t->Lock);
}

void Tui_CommandError(Tui* t, StrView text) {
  Mutex_Lock(&t->Lock);
  QueueNoticeLocked(t, TuiDisplayEventKind::Error, text);
  Mutex_Unlock(&t->Lock);
}

bool Tui_UpdateDebugOverlay(Tui* t, TuiToggleAction action) {
  Mutex_Lock(&t->Lock);
  bool wasVisible = t->Perf.Visible;
  t->Perf.Visible = action == TuiToggleAction::Toggle
                        ? !t->Perf.Visible
                        : action == TuiToggleAction::Enable;
  bool visible = t->Perf.Visible;
  if (!wasVisible && visible) t->Perf.LastRssSampleMs = 0;
  Wake(t);
  Mutex_Unlock(&t->Lock);
  return visible;
}

TuiThemeKind Tui_SetTheme(Tui* t, TuiThemeMode mode) {
  Mutex_Lock(&t->Lock);
  t->ThemeMode = mode;
  TuiThemeKind kind = TuiTheme_Resolve(mode);
  t->Theme = TuiTheme_Make(kind, t->Theme.Color);
  LineModel_SetTheme(&t->Model, t->Theme);
  Wake(t);
  Mutex_Unlock(&t->Lock);
  return kind;
}

void Tui_SetModelProfile(Tui* t, StrView modelName,
                         ModelRequestProfile profile) {
  Mutex_Lock(&t->Lock);
  t->ModelName = StrView_Dup(t->Mem, modelName);
  t->Profile = profile;
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_SetPermissionMode(Tui* t, TuiPermissionMode mode,
                           bool yoloAcknowledged) {
  Mutex_Lock(&t->Lock);
  SetPermissionMode(t, mode, yoloAcknowledged);
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_BeginOperation(Tui* t, StrView label, bool yieldsToInput) {
  Mutex_Lock(&t->Lock);
  if (t->Stop || t->Quit) {
    t->OperationActive = false;
    t->OperationYields = false;
    SetTransientText(&t->OperationLabel, {});
    SetTransientText(&t->OperationStatus, {});
    Atomic_StoreI32(&t->OperationAbortFlag, 1);
    Mutex_Unlock(&t->Lock);
    return;
  }
  t->OperationActive = true;
  t->OperationYields = yieldsToInput;
  t->LastEscapeMs = 0;
  t->EscapeArmed = false;
  SetTransientText(&t->OperationLabel, label);
  SetTransientText(&t->OperationStatus, {});
  Atomic_StoreI32(&t->OperationAbortFlag, 0);
  t->Spinner = 0;
  t->SpinnerStartMs = 0;
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_SetOperationStatus(Tui* t, StrView status) {
  Mutex_Lock(&t->Lock);
  if (t->OperationActive) SetTransientText(&t->OperationStatus, status);
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

bool Tui_EndOperation(Tui* t) {
  Mutex_Lock(&t->Lock);
  bool cancelled = Atomic_LoadI32(&t->OperationAbortFlag) != 0 || t->Stop || t->Quit;
  t->OperationActive = false;
  t->OperationYields = false;
  t->LastEscapeMs = 0;
  t->EscapeArmed = false;
  SetTransientText(&t->OperationLabel, {});
  SetTransientText(&t->OperationStatus, {});
  Wake(t);
  Mutex_Unlock(&t->Lock);
  return cancelled;
}

volatile i32* Tui_OperationAbort(Tui* t) { return &t->OperationAbortFlag; }

volatile i32* Tui_Abort(Tui* t) { return t->Interrupt ? t->Interrupt : &t->AbortFlag; }

void Tui_FeedInput(Tui* t, const char* data, u32 n) {
  Mutex_Lock(&t->Lock);
  if (n == 1 && data[0] == '\x1b' && t->Dec.Len == 0) {
    Key escape = {};
    escape.Kind = KeyKind::Escape;
    HandleKey(t, escape);
    WakeInput(t);
    Mutex_Unlock(&t->Lock);
    return;
  }
  KeyDecoder_Push(&t->Dec, data, n);
  Key k;
  while (KeyDecoder_Next(&t->Dec, &k)) {
    bool secret = t->ModalInputMode == TextInputMode::Secret;
    HandleKey(t, k);
    if (secret && t->ModalResult != TuiModalResult::Pending) {
      KeyDecoder_Init(&t->Dec);
      break;
    }
  }
  Memory_Zero(&k, sizeof(k));
  WakeInput(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_TurnStarted(Tui* t) {
  Mutex_Lock(&t->Lock);
  t->AgentRunning = true;
  SetTransientText(&t->RetryStatus, {});
  t->LastEscapeMs = 0;
  t->EscapeArmed = false;
  u64 now = NowMillis();
  if (Tui_HasPendingDisplay(t)) {
    QueueDisplayEvent(t, TuiDisplayEventKind::AgentStart)->Timestamp = now;
  } else {
    t->State = TuiState::Thinking;
    ResetRunStats(t, now);
  }
  t->Spinner = 0;
  t->SpinnerStartMs = 0;
  TuiPerf_TurnStarted(&t->Perf, MonotonicMicros());
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_AppendThinkingText(Tui* t, StrView text) {
  if (!text.Length) return;
  Mutex_Lock(&t->Lock);
  TuiDisplayEvent* last =
      HasQueuedDisplayEvents(t)
          ? &t->DisplayLast->Events[t->DisplayLast->Count - 1]
          : nullptr;
  if (last && last->Kind == TuiDisplayEventKind::ThinkingText) {
    StrBuf_Append(&last->Payload, text);
  } else {
    TuiDisplayEvent* ev = QueueDisplayEvent(t, TuiDisplayEventKind::ThinkingText);
    SetDisplayPayload(ev, text);
  }
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_AppendAssistantText(Tui* t, StrView text) {
  Mutex_Lock(&t->Lock);
  QueueText(t, text);
  TuiPerf_AssistantDelta(&t->Perf, MonotonicMicros());
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_AssistantMessageEnded(Tui* t, StopReason stop, Usage use,
                               StrView errorMessage) {
  Mutex_Lock(&t->Lock);
  TuiDisplayEvent* display = QueueDisplayEvent(t, TuiDisplayEventKind::MessageEnd);
  display->Stop = stop;
  display->Use = use;
  if (errorMessage.Length) SetDisplayPayload(display, errorMessage);
  TuiPerf_TurnMessageEnded(&t->Perf, use, MonotonicMicros());
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_ToolStarted(Tui* t, StrView callId, StrView name, StrView argumentsJson) {
  Mutex_Lock(&t->Lock);
  TuiDisplayEvent* display = QueueDisplayEvent(t, TuiDisplayEventKind::ToolStart);
  display->ToolCallId = StrView_Dup(display->Mem, callId);
  display->ToolName = StrView_Dup(display->Mem, name);
  display->ToolArgsJson = StrView_Dup(display->Mem, argumentsJson);
  display->Timestamp = MonotonicMillis();
  TuiPerf_ToolStarted(&t->Perf, name, MonotonicMicros());
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_ToolProgress(Tui* t, StrView callId, StrView preview) {
  Mutex_Lock(&t->Lock);
  u16 slotIndex = 0;
  TuiToolUpdateSlot* slot = AcquireToolUpdate(t, callId, &slotIndex);
  if (slot) {
    StrBuf_Clear(&slot->Payload);
    Sanitize_Display(&slot->Payload, TruncateTail(preview, 1500));
    if (!slot->Queued) {
      TuiDisplayEvent* display =
          QueueDisplayEvent(t, TuiDisplayEventKind::ToolUpdate);
      display->ToolUpdateSlot = slotIndex;
      slot->Queued = true;
    }
  }
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_ToolEnded(Tui* t, StrView callId, StrView preview, bool isError) {
  Mutex_Lock(&t->Lock);
  TuiDisplayEvent* display = QueueDisplayEvent(t, TuiDisplayEventKind::ToolEnd);
  display->ToolCallId = StrView_Dup(display->Mem, callId);
  display->Payload = StrBuf_Make(display->Mem, preview.Length + 1);
  Sanitize_Display(&display->Payload, preview);
  display->IsError = isError;
  display->Timestamp = MonotonicMillis();
  if (TuiToolUpdateSlot* slot = FindToolUpdate(t, callId)) slot->Active = false;
  ReclaimToolUpdates(t);
  TuiPerf_ToolEnded(&t->Perf, MonotonicMicros());
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_TurnEnded(Tui* t, TuiTurnOutcome outcome, StrView message) {
  Mutex_Lock(&t->Lock);
  t->AgentRunning = false;
  SetTransientText(&t->RetryStatus, {});
  t->LastEscapeMs = 0;
  t->EscapeArmed = false;
  TuiDisplayEvent* display = QueueDisplayEvent(t, TuiDisplayEventKind::AgentEnd);
  display->Timestamp = NowMillis();
  display->Stop = outcome == TuiTurnOutcome::Aborted ? StopReason::Aborted
                  : outcome == TuiTurnOutcome::Failed ? StopReason::Error
                                                      : StopReason::Stop;
  if (message.Length) SetDisplayPayload(display, message);
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_NoticeCommandBusy(Tui* t, StrView commandName) {
  if (!t) return;
  Mutex_Lock(&t->Lock);
  QueueBusyCommandNotice(t, commandName);
  Mutex_Unlock(&t->Lock);
}

void Tui_RetryStarted(Tui* t, bool providerLevel, u32 delayMs, u32 attempt,
                      u32 maxAttempts) {
  Mutex_Lock(&t->Lock);
  char data[96];
  StrBuf status = {nullptr, data, 0, sizeof(data)};
  StrBuf_AppendCStr(&status, providerLevel ? "provider request" : "assistant turn");
  StrBuf_AppendCStr(&status, " in ");
  StrBuf_AppendU64(&status, delayMs);
  StrBuf_AppendCStr(&status, " ms (");
  StrBuf_AppendU64(&status, attempt);
  StrBuf_AppendChar(&status, '/');
  StrBuf_AppendU64(&status, maxAttempts);
  StrBuf_AppendChar(&status, ')');
  SetTransientText(&t->RetryStatus, StrBuf_View(&status));
  t->State = TuiState::Retry;
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_RetryEnded(Tui* t) {
  Mutex_Lock(&t->Lock);
  SetTransientText(&t->RetryStatus, {});
  if (t->State == TuiState::Retry) t->State = TuiState::Thinking;
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_PermissionReviewStarted(Tui* t, StrView toolName) {
  Mutex_Lock(&t->Lock);
  SetTransientText(&t->StateTool, toolName);
  t->State = TuiState::PermissionReview;
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_PermissionReviewEnded(Tui* t) {
  Mutex_Lock(&t->Lock);
  SetTransientText(&t->StateTool, {});
  if (t->State == TuiState::PermissionReview)
    t->State = t->AgentRunning ? TuiState::Thinking : TuiState::Idle;
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_SetContextTokens(Tui* t, u32 tokens) {
  Mutex_Lock(&t->Lock);
  t->ContextTokens = tokens;
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_AddContextTokens(Tui* t, u32 tokens) {
  Mutex_Lock(&t->Lock);
  t->ContextTokens = AddSaturated(t->ContextTokens, tokens);
  Wake(t);
  Mutex_Unlock(&t->Lock);
}

void Tui_NoticeDroppedEvents(Tui* t, u32 count) {
  Mutex_Lock(&t->Lock);
  TuiDisplayEvent* display = QueueDisplayEvent(t, TuiDisplayEventKind::Notice);
  StrBuf notice = StrBuf_Make(display->Mem, 64);
  StrBuf_AppendCStr(&notice, "skipped ");
  StrBuf_AppendU64(&notice, count);
  StrBuf_AppendCStr(&notice, " progress updates to keep up");
  display->Payload = notice;
  t->Perf.DroppedEvents = AddSaturated(t->Perf.DroppedEvents, count);
  Wake(t);
  Mutex_Unlock(&t->Lock);
}
