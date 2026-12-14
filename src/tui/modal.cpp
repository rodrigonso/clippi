#include "tui/internal.h"

namespace TuiInternal {

bool ModalOptionMatches(const Tui* t, u32 optionIndex) {
  if (!t || optionIndex >= t->Sess.ModalOptionCount) return false;
  return StrView_ContainsInsensitiveAscii(
      t->Sess.ModalOptions[optionIndex], LineEdit_Text(&t->ModalEdit));
}

u32 ModalMatchCount(const Tui* t) {
  u32 count = 0;
  for (u32 i = 0; i < t->Sess.ModalOptionCount; i++)
    if (ModalOptionMatches(t, i)) count++;
  return count;
}

bool ModalMatchAt(const Tui* t, u32 matchIndex, u32* optionIndex) {
  for (u32 i = 0; i < t->Sess.ModalOptionCount; i++) {
    if (!ModalOptionMatches(t, i)) continue;
    if (matchIndex == 0) {
      if (optionIndex) *optionIndex = i;
      return true;
    }
    matchIndex--;
  }
  return false;
}

void ResetModalMatches(Tui* t) {
  t->ModalSelected = 0;
  t->ModalFirst = 0;
}

StrView DupModalLine(Arena* arena, StrView text) {
  StrBuf line = StrBuf_Make(arena, text.Length + 1);
  for (u32 i = 0; i < text.Length; i++) {
    u8 c = (u8)text.Data[i];
    StrBuf_AppendChar(&line, c < 0x20 || c == 0x7f ? ' ' : (char)c);
  }
  return StrBuf_View(&line);
}

void PaintModalEdit(const UiNode* node, UiCanvas* canvas, Tui* t, u16 textX,
                    u16 textEnd, u16 editY, Style edit) {
  StrView text = LineEdit_Text(&t->ModalEdit);
  u32 avail = textEnd > textX ? (u32)(textEnd - textX) : 0;
  if (t->ModalInputMode == TextInputMode::Secret) {
    u32 count = 0;
    u32 cursor = 0;
    for (u32 at = 0; at < text.Length; count++) {
      Utf8Decode(text, &at);
      if (at <= LineEdit_Cursor(&t->ModalEdit)) cursor++;
    }
    u32 first = avail && cursor >= avail ? cursor - avail + 1 : 0;
    for (u32 i = first; i < count && i - first < avail; i++)
      UiCanvas_PutChar(canvas, textX + i - first, editY, '*', edit);
    UiCanvas_SetCursor(canvas, node->Id, true,
                        (u16)(textX + (avail ? cursor - first : 0)), editY);
    return;
  }
  u32 cursorW = TextWidth(StrView{text.Data, LineEdit_Cursor(&t->ModalEdit)});
  u32 skip = 0;
  u32 offset = 0;
  if (avail && cursorW >= avail) {
    u32 want = cursorW - avail + 1;
    while (offset < text.Length && skip < want)
      skip += CharCellWidth(Utf8Decode(text, &offset));
  }
  UiCanvas_PutTextClipped(canvas, textX, editY,
                          StrView{text.Data + offset, text.Length - offset},
                          edit, textEnd);
  u16 cursorX = (u16)(textX + (cursorW - skip));
  if (avail == 0)
    cursorX = textX;
  else if (cursorX >= textEnd)
    cursorX = (u16)(textEnd - 1);
  UiCanvas_SetCursor(canvas, node->Id, true, cursorX, editY);
}

constexpr u16 kModalMinHeight = 4;
constexpr u16 kModalMaxHeight = 16;

u16 ModalPanelHeight(const Tui* t, u16 rows) {
  if (!t || t->ModalKind == TuiModalKind::None ||
      t->ModalResult != TuiModalResult::Pending)
    return 0;
  if (rows < kModalMinHeight + 2) return 0;
  u32 matches = ModalMatchCount(t);
  u32 desired =
      t->ModalKind == TuiModalKind::Select ? (matches ? matches : 1) + 3 : 5;
  u16 cap = (u16)(rows / 2);
  if (cap < kModalMinHeight) cap = kModalMinHeight;
  if (cap > kModalMaxHeight) cap = kModalMaxHeight;
  if (cap > (u16)(rows - 2)) cap = (u16)(rows - 2);
  return desired < cap ? (u16)desired : cap;
}

void PaintModalNode(UiContext*, const UiNode* node, UiCanvas* canvas) {
  ModalComponentData* data = (ModalComponentData*)node->User;
  Tui* t = data->Controller;
  if (t->ModalKind == TuiModalKind::None ||
      t->ModalResult != TuiModalResult::Pending ||
      data->Height < kModalMinHeight || data->Width < 8)
    return;

  u32 matchCount =
      t->ModalKind == TuiModalKind::Select ? ModalMatchCount(t) : 0;
  u16 panelH = data->Height;
  u16 x0 = data->X;
  u16 y0 = data->Y;
  u16 xEnd = (u16)(x0 + data->Width);
  u16 y1 = (u16)(y0 + panelH - 1);
  bool compactText = t->ModalKind == TuiModalKind::Text && panelH < 5;

  Style base = TuiFg(t, t->Theme.Fg);
  Style rule = TuiFg(t, t->Theme.Rule);
  Style muted = TuiFg(t, t->Theme.Muted);
  Style faint = TuiFg(t, t->Theme.Faint);
  Style strong = TuiFg(t, t->Theme.FgStrong, ATTR_BOLD);

  UiCanvas_Fill(canvas, UiRect{x0, y0, data->Width, panelH}, base);
  UiCanvas_DrawHLine(canvas, x0, y0, data->Width, rule);
  UiCanvas_DrawHLine(canvas, x0, y1, data->Width, rule);

  StrView hint = t->ModalKind == TuiModalKind::Select
                     ? SVL("\xe2\x86\x91\xe2\x86\x93 move \xc2\xb7 \xe2\x86\xb5 select \xc2\xb7 esc")
                     : SVL("\xe2\x86\xb5 confirm \xc2\xb7 esc");
  u16 headerMaxX =
      PaintPanelHeaderHint(canvas, x0, (u16)(y0 + 1), data->Width, 16, hint, faint);

  u16 titleX = (u16)(x0 + 1);
  if (t->Sess.ModalCategory.Length) {
    titleX = UiCanvas_PutTextClipped(canvas, titleX, (u16)(y0 + 1),
                                     t->Sess.ModalCategory, muted, headerMaxX);
    titleX = UiCanvas_PutTextClipped(canvas, titleX, (u16)(y0 + 1), SVL(" / "),
                                     faint, headerMaxX);
  }
  Style titleStyle =
      t->ModalInputTooLong ? TuiFg(t, t->Theme.Err, ATTR_BOLD) : strong;
  titleX = UiCanvas_PutTextClipped(
      canvas, titleX, (u16)(y0 + 1),
      t->ModalInputTooLong ? SVL("Input too long (8192 bytes maximum)")
                          : compactText ? t->Sess.ModalPrompt : t->Sess.ModalTitle,
      titleStyle, headerMaxX);

  if (t->ModalKind == TuiModalKind::Select) {
    StrView filter = LineEdit_Text(&t->ModalEdit);
    if (filter.Length && titleX + 4 < headerMaxX) {
      titleX = UiCanvas_PutTextClipped(canvas, titleX, (u16)(y0 + 1),
                                       SVL("  "), muted, headerMaxX);
      UiCanvas_PutTextClipped(canvas, titleX, (u16)(y0 + 1), filter,
                              TuiFg(t, t->Theme.Accent), headerMaxX);
    }

    u32 visible = panelH > 3 ? panelH - 3 : 1;
    if (matchCount == 0) {
      ResetModalMatches(t);
      UiCanvas_PutTextClipped(canvas, (u16)(x0 + 3), (u16)(y0 + 2),
                              SVL("No matching options"), muted,
                              (u16)(xEnd - 1));
      UiCanvas_SetCursor(canvas, node->Id, false, 0, 0);
      return;
    }
    ClampListViewport(matchCount, visible, &t->ModalSelected, &t->ModalFirst);
    for (u32 row = 0; row < visible; row++) {
      u32 matchIndex = t->ModalFirst + row;
      u32 optionIndex = 0;
      if (!ModalMatchAt(t, matchIndex, &optionIndex)) break;
      u16 y = (u16)(y0 + 2 + row);
      bool selected = matchIndex == t->ModalSelected;
      Style rowStyle = selected
                           ? TuiSt(t, t->Theme.FgStrong, t->Theme.SelectBg, ATTR_BOLD)
                           : TuiFg(t, t->Theme.FgSoft);
      if (selected) {
        if (!t->Theme.Color) rowStyle.Attr |= ATTR_REVERSE;
        UiCanvas_Fill(canvas, UiRect{x0, y, data->Width, 1}, rowStyle);
      }
      Style markStyle = selected
                            ? TuiSt(t, t->Theme.Accent, t->Theme.SelectBg, ATTR_BOLD)
                            : muted;
      if (selected && !t->Theme.Color) markStyle.Attr |= ATTR_REVERSE;
      UiCanvas_PutTextClipped(canvas, (u16)(x0 + 1), y,
                              selected ? SVL("\xe2\x80\xba ") : SVL("  "),
                              markStyle, (u16)(xEnd - 1));
      UiCanvas_PutTextClipped(canvas, (u16)(x0 + 3), y,
                              t->Sess.ModalOptions[optionIndex], rowStyle,
                              (u16)(xEnd - 1));
    }
    UiCanvas_SetCursor(canvas, node->Id, false, 0, 0);
    return;
  }

  if (!compactText && panelH >= 5)
    UiCanvas_PutTextClipped(canvas, (u16)(x0 + 1), (u16)(y0 + 2),
                            t->Sess.ModalPrompt, muted, (u16)(xEnd - 1));

  u16 editY = (u16)(y1 - 1);
  Style editBg = t->Theme.Color
                     ? TuiSt(t, t->Theme.FgStrong, t->Theme.SurfaceBg)
                     : StyleMake(COL_DEFAULT, COL_DEFAULT, ATTR_NONE);
  UiCanvas_Fill(canvas, UiRect{x0, editY, data->Width, 1}, editBg);
  Style promptMark = t->Theme.Color
                         ? TuiSt(t, t->Theme.Accent, t->Theme.SurfaceBg, ATTR_BOLD)
                         : StyleMake(COL_DEFAULT, COL_DEFAULT, ATTR_BOLD);
  UiCanvas_PutTextClipped(canvas, (u16)(x0 + 1), editY, SVL("\xe2\x80\xba "),
                          promptMark, (u16)(xEnd - 1));
  u16 textX = (u16)(x0 + 3);
  u16 textEnd = (u16)(xEnd > 1 ? xEnd - 1 : xEnd);
  PaintModalEdit(node, canvas, t, textX, textEnd, editY, editBg);
}

void ResetModalInput(Tui* t) {
  ArenaResetSecure(&t->ModalMem);
  ArenaTrim(&t->ModalMem, (usize)64 << 10);
  LineEdit_Init(&t->ModalEdit, &t->ModalMem);
  t->Sess.ModalTitle = {};
  t->Sess.ModalCategory = {};
  t->Sess.ModalPrompt = {};
  t->Sess.ModalOptions = nullptr;
  t->Sess.ModalOptionCount = 0;
  t->ModalInputMode = TextInputMode::Plain;
  t->ModalInputTooLong = false;
  t->ModalTextReady = false;
}

static void TakeModalText(Tui* t, Arena* arena, StrView* out) {
  FFI(!arena || !out || arena == &t->ModalMem);
  FFI(t->ModalInputMode == TextInputMode::Secret && arena == &t->SessionMem);
  *out = {};
  if (t->ModalResult != TuiModalResult::Confirmed || !t->ModalTextReady) return;
  *out = StrView_Dup(arena, LineEdit_Text(&t->ModalEdit));
  ResetModalInput(t);
  t->ModalResult = TuiModalResult::None;
}

void FinishModal(Tui* t, TuiModalResult result) {
  if (result != TuiModalResult::Confirmed || !t->ModalTextReady) ResetModalInput(t);
  t->ModalResult = result;
  t->ModalKind = TuiModalKind::None;
  Cond_Broadcast(&t->ModalCv);
}

void RequestStopLocked(Tui* t) {
  Atomic_StoreI32(Tui_Abort(t), 1);
  Atomic_StoreI32(&t->OperationAbortFlag, 1);
  t->Quit = true;
  t->Stop = true;
  KeyDecoder_Init(&t->Dec);
  if (t->ModalResult == TuiModalResult::Pending || t->ModalTextReady)
    FinishModal(t, TuiModalResult::Cancelled);
  Cond_Signal(&t->SubmitCv);
  Cond_Broadcast(&t->ModalCv);
  Wake(t);
}

void HandleSelectKey(Tui* t, const Key& k) {
  u32 matchCount = ModalMatchCount(t);
  switch (k.Kind) {
    case KeyKind::Char:
      if (!k.Alt && k.Codepoint >= 0x20) {
        LineEdit_InsertChar(&t->ModalEdit, k.Codepoint);
        ResetModalMatches(t);
      }
      break;
    case KeyKind::Up:
      if (t->ModalSelected > 0) t->ModalSelected--;
      break;
    case KeyKind::Down:
      if (t->ModalSelected + 1 < matchCount) t->ModalSelected++;
      break;
    case KeyKind::Home: t->ModalSelected = 0; break;
    case KeyKind::End:
      if (matchCount) t->ModalSelected = matchCount - 1;
      break;
    case KeyKind::Left: LineEdit_Left(&t->ModalEdit); break;
    case KeyKind::Right: LineEdit_Right(&t->ModalEdit); break;
    case KeyKind::WordLeft: LineEdit_WordLeft(&t->ModalEdit); break;
    case KeyKind::WordRight: LineEdit_WordRight(&t->ModalEdit); break;
    case KeyKind::Delete:
      LineEdit_Delete(&t->ModalEdit);
      ResetModalMatches(t);
      break;
    case KeyKind::CtrlW:
      LineEdit_DeleteWordBack(&t->ModalEdit);
      ResetModalMatches(t);
      break;
    case KeyKind::CtrlU:
      LineEdit_KillToStart(&t->ModalEdit);
      ResetModalMatches(t);
      break;
    case KeyKind::CtrlK:
      LineEdit_KillToEnd(&t->ModalEdit);
      ResetModalMatches(t);
      break;
    case KeyKind::Enter: {
      u32 optionIndex = 0;
      if (!ModalMatchAt(t, t->ModalSelected, &optionIndex)) break;
      t->ModalSelected = optionIndex;
      FinishModal(t, TuiModalResult::Confirmed);
      break;
    }
    case KeyKind::Backspace:
      if (LineEdit_Empty(&t->ModalEdit))
        FinishModal(t, TuiModalResult::Back);
      else {
        LineEdit_Backspace(&t->ModalEdit);
        ResetModalMatches(t);
      }
      break;
    case KeyKind::Escape: FinishModal(t, TuiModalResult::Cancelled); break;
    case KeyKind::CtrlC:
      if (t->OperationActive) Atomic_StoreI32(&t->OperationAbortFlag, 1);
      FinishModal(t, TuiModalResult::Cancelled);
      break;
    default: break;
  }
}

void HandleTextKey(Tui* t, const Key& k) {
  switch (k.Kind) {
    case KeyKind::Char:
      if (!k.Alt && k.Codepoint >= 0x20 && !t->ModalInputTooLong) {
        u32 bytes = k.Codepoint < 0x80 ? 1 : k.Codepoint < 0x800 ? 2
                                        : k.Codepoint < 0x10000 ? 3 : 4;
        if (LineEdit_Text(&t->ModalEdit).Length + bytes > 8192) {
          TextInputMode mode = t->ModalInputMode;
          ResetModalInput(t);
          t->ModalInputMode = mode;
          t->ModalInputTooLong = true;
        } else {
          LineEdit_InsertChar(&t->ModalEdit, k.Codepoint);
        }
      }
      break;
    case KeyKind::Enter:
      if (t->ModalInputTooLong) break;
      t->ModalTextReady = true;
      FinishModal(t, TuiModalResult::Confirmed);
      break;
    case KeyKind::Backspace:
      if (t->ModalInputTooLong)
        t->ModalInputTooLong = false;
      else if (LineEdit_Empty(&t->ModalEdit))
        FinishModal(t, TuiModalResult::Back);
      else
        LineEdit_Backspace(&t->ModalEdit);
      break;
    case KeyKind::Delete: LineEdit_Delete(&t->ModalEdit); break;
    case KeyKind::Left: LineEdit_Left(&t->ModalEdit); break;
    case KeyKind::Right: LineEdit_Right(&t->ModalEdit); break;
    case KeyKind::Home: LineEdit_Home(&t->ModalEdit); break;
    case KeyKind::End: LineEdit_End(&t->ModalEdit); break;
    case KeyKind::WordLeft: LineEdit_WordLeft(&t->ModalEdit); break;
    case KeyKind::WordRight: LineEdit_WordRight(&t->ModalEdit); break;
    case KeyKind::CtrlW: LineEdit_DeleteWordBack(&t->ModalEdit); break;
    case KeyKind::CtrlU:
      t->ModalInputTooLong = false;
      LineEdit_KillToStart(&t->ModalEdit);
      break;
    case KeyKind::CtrlK: LineEdit_KillToEnd(&t->ModalEdit); break;
    case KeyKind::Escape: FinishModal(t, TuiModalResult::Cancelled); break;
    case KeyKind::CtrlC:
      if (t->OperationActive) Atomic_StoreI32(&t->OperationAbortFlag, 1);
      FinishModal(t, TuiModalResult::Cancelled);
      break;
    default: break;
  }
}

}

using namespace TuiInternal;

bool Tui_BeginSelection(Tui* t, StrView title, const StrView* options, u32 optionCount,
                        u32 initialSelection, StrView category) {
  if (!options || optionCount == 0) return false;
  Mutex_Lock(&t->Lock);
  if (t->Stop || t->Quit || t->ModalResult == TuiModalResult::Pending) {
    Mutex_Unlock(&t->Lock);
    return false;
  }
  Ui_CancelPointer(&t->Ui);
  ResetModalInput(t);
  t->Sess.ModalOptions = ArenaPushArray(&t->ModalMem, StrView, optionCount);
  for (u32 i = 0; i < optionCount; i++)
    t->Sess.ModalOptions[i] = StrView_Dup(&t->ModalMem, options[i]);
  t->Sess.ModalOptionCount = optionCount;
  t->ModalSelected = initialSelection < optionCount ? initialSelection : optionCount - 1;
  t->ModalFirst = 0;
  t->Sess.ModalTitle = DupModalLine(&t->ModalMem, title);
  t->Sess.ModalCategory = StrView_Dup(&t->ModalMem, category);
  t->Sess.ModalPrompt = {};
  t->ModalKind = TuiModalKind::Select;
  t->ModalResult = TuiModalResult::Pending;
  Wake(t);
  Mutex_Unlock(&t->Lock);
  return true;
}

bool Tui_BeginTextEntry(Tui* t, StrView title, StrView prompt, StrView initial,
                        StrView category, TextInputMode mode) {
  FFI(mode == TextInputMode::Secret && initial.Length);
  Mutex_Lock(&t->Lock);
  if (t->Stop || t->Quit || t->ModalResult == TuiModalResult::Pending) {
    Mutex_Unlock(&t->Lock);
    return false;
  }
  Ui_CancelPointer(&t->Ui);
  ResetModalInput(t);
  t->ModalInputMode = mode;
  LineEdit_InsertText(&t->ModalEdit, initial);
  t->Sess.ModalTitle = DupModalLine(&t->ModalMem, title);
  t->Sess.ModalCategory = StrView_Dup(&t->ModalMem, category);
  t->Sess.ModalPrompt = DupModalLine(&t->ModalMem, prompt);
  t->Sess.ModalOptions = nullptr;
  t->Sess.ModalOptionCount = 0;
  t->ModalSelected = 0;
  t->ModalFirst = 0;
  t->ModalKind = TuiModalKind::Text;
  t->ModalResult = TuiModalResult::Pending;
  Wake(t);
  Mutex_Unlock(&t->Lock);
  return true;
}

TuiModalResult Tui_GetModalResult(Tui* t, u32* selected, StrView* text, Arena* arena) {
  Mutex_Lock(&t->Lock);
  TuiModalResult result = t->ModalResult;
  if (selected) *selected = t->ModalSelected;
  if (text) TakeModalText(t, arena, text);
  Mutex_Unlock(&t->Lock);
  return result;
}

TuiModalResult Tui_Select(Tui* t, StrView title, const StrView* options,
                         u32 optionCount, u32* selected,
                         u32 initialSelection, StrView category) {
  if (!Tui_BeginSelection(t, title, options, optionCount, initialSelection, category))
    return TuiModalResult::Cancelled;
  Mutex_Lock(&t->Lock);
  while (t->ModalResult == TuiModalResult::Pending && !t->Stop)
    Cond_Wait(&t->ModalCv, &t->Lock);
  TuiModalResult result = t->ModalResult;
  if (selected) *selected = t->ModalSelected;
  Mutex_Unlock(&t->Lock);
  return result;
}

TuiModalResult Tui_ReadText(Tui* t, Arena* arena, StrView title, StrView prompt,
                           StrView initial, StrView* out, StrView category,
                           TextInputMode mode) {
  FFI(!arena || !out);
  *out = {};
  if (!Tui_BeginTextEntry(t, title, prompt, initial, category, mode))
    return TuiModalResult::Cancelled;
  Mutex_Lock(&t->Lock);
  while (t->ModalResult == TuiModalResult::Pending && !t->Stop)
    Cond_Wait(&t->ModalCv, &t->Lock);
  TuiModalResult result = t->ModalResult;
  TakeModalText(t, arena, out);
  Mutex_Unlock(&t->Lock);
  return result;
}

void Tui_OpenCommandPalette(Tui* t) {
  Mutex_Lock(&t->Lock);
  if (!t->Stop && !t->Quit) {
    if (t->ModalResult == TuiModalResult::Pending || t->ModalTextReady) {
      FinishModal(t, TuiModalResult::Cancelled);
    } else {
      ResetModalInput(t);
      t->ModalKind = TuiModalKind::None;
      t->ModalResult = TuiModalResult::None;
    }
    LineEdit_Clear(&t->Edit);
    LineEdit_InsertText(&t->Edit, SVL("/"));
    ResetCommandPalette(t);
    Wake(t);
  }
  Mutex_Unlock(&t->Lock);
}
