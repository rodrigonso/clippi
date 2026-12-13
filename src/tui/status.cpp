#include "tui/internal.h"

#include <string.h>

#include "base/sysinfo.h"

namespace TuiInternal {

const char* kSpinner[10] = {"\xe2\xa0\x8b", "\xe2\xa0\x99", "\xe2\xa0\xb9", "\xe2\xa0\xb8",
                            "\xe2\xa0\xbc", "\xe2\xa0\xb4", "\xe2\xa0\xa6", "\xe2\xa0\xa7",
                            "\xe2\xa0\x87", "\xe2\xa0\x8f"};

Style TuiFg(const Tui* t, Color fg, u8 attr) {
  return TuiTheme_Fg(t->Theme, fg, attr);
}

Style TuiSt(const Tui* t, Color fg, Color bg, u8 attr) {
  return TuiTheme_Style(t->Theme, fg, bg, attr);
}

void Put(char* buf, u32 cap, u32* len, const char* s) {
  while (*s && *len < cap - 1) buf[(*len)++] = *s++;
}
void PutView(char* buf, u32 cap, u32* len, StrView s) {
  for (u32 i = 0; i < s.Length && *len < cap - 1; i++)
    buf[(*len)++] = s.Data[i];
}
u32 PutViewCells(char* buf, u32 cap, u32* len, StrView s,
                 u32 maxCells) {
  u32 offset = 0;
  u32 cells = 0;
  while (offset < s.Length) {
    u32 start = offset;
    u32 cp = Utf8Decode(s, &offset);
    u32 width = CharCellWidth(cp);
    if (cells + width > maxCells || *len + offset - start >= cap)
      break;
    for (u32 i = start; i < offset; i++) buf[(*len)++] = s.Data[i];
    cells += width;
  }
  return cells;
}
void PutNum(char* buf, u32 cap, u32* len, u64 v) {
  char tmp[20];
  u32 n = 0;
  if (v == 0) tmp[n++] = '0';
  while (v) {
    tmp[n++] = (char)('0' + v % 10);
    v /= 10;
  }
  while (n && *len < cap - 1) buf[(*len)++] = tmp[--n];
}

void PutScaled(char* buf, u32 cap, u32* len, u64 v) {
  const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  u32 unit = 0;
  u64 divisor = 1;
  while (unit + 1 < sizeof(units) / sizeof(units[0]) &&
         v / divisor >= 1024) {
    divisor *= 1024;
    unit++;
  }
  if (unit == 0) {
    PutNum(buf, cap, len, v);
  } else {
    u64 scaled10 = (v / divisor) * 10;
    scaled10 += ((v % divisor) * 10 + divisor / 2) / divisor;
    PutNum(buf, cap, len, scaled10 / 10);
    Put(buf, cap, len, ".");
    char d[2] = {(char)('0' + scaled10 % 10), 0};
    Put(buf, cap, len, d);
  }
  Put(buf, cap, len, units[unit]);
}

void PutTokenCount(char* buf, u32 cap, u32* len, u64 v) {
  if (v < 1000) {
    PutNum(buf, cap, len, v);
    return;
  }
  bool millions = v >= 1000000;
  u64 unit = millions ? 1000000 : 1000;
  if (v < unit * 10) {
    u64 tenths = (v + unit / 20) / (unit / 10);
    PutNum(buf, cap, len, tenths / 10);
    Put(buf, cap, len, ".");
    char d[2] = {(char)('0' + tenths % 10), 0};
    Put(buf, cap, len, d);
  } else {
    PutNum(buf, cap, len, (v + unit / 2) / unit);
  }
  Put(buf, cap, len, millions ? "M" : "k");
}

void PutContextBar(char* buf, u32 cap, u32* len, u32 tokens, u32 window,
                   u32* fillEnd) {
  constexpr u64 kSteps = kContextBarCells * 2;
  u64 halves = ((u64)tokens * kSteps + window / 2) / window;
  if (halves > kSteps) halves = kSteps;
  if (tokens && halves == 0) halves = 1;
  for (u64 i = 0; i < halves / 2; i++) Put(buf, cap, len, "\xe2\x94\x81");
  if (halves % 2) Put(buf, cap, len, "\xe2\x95\xb8");
  *fillEnd = *len;
  for (u64 i = (halves + 1) / 2; i < kContextBarCells; i++)
    Put(buf, cap, len, "\xe2\x94\x80");
}

void FormatStatus(Tui* t, char* left, u32 leftCap, u32* ll, char* right,
                  u32 rightCap, u32* rl, u16 cols, TuiStatusBar* bar) {
  *bar = {};
  *ll = 0;
  bar->LeftBaseStyle = TuiFg(t, t->Theme.Muted);

  StrView permission =
      t->Permission == TuiPermissionMode::Yolo
          ? SVL("YOLO")
          : t->Permission == TuiPermissionMode::Ask ? SVL("ask")
                                                    : SVL("auto");
  Style permStyle =
      t->Permission == TuiPermissionMode::Yolo
          ? TuiFg(t, t->Theme.Err, ATTR_BOLD)
          : t->Permission == TuiPermissionMode::Ask
                ? TuiFg(t, t->Theme.Warn)
                : TuiFg(t, t->Theme.Muted);

  *rl = 0;
  u32 permCells = TextCellWidth(permission);
  u32 minLeft = permCells + 2;
  u32 rightLimit = cols > minLeft ? (u32)(cols - minLeft) : 0;
  u32 rightCells = PutViewCells(right, rightCap, rl, t->ModelName, rightLimit);

  char effort[32] = {};
  u32 effortLength = 0;
  if (t->Profile.Effort != ModelEffort::None) {
    Put(effort, 32, &effortLength, " ");
    PutView(effort, 32, &effortLength, ModelEffort_Name(t->Profile.Effort));
  }

  char usage[64] = {};
  u32 usageLength = 0;
  u64 promptTokens = (u64)t->Use.Input + (u64)t->Use.CacheRead;
  if (promptTokens || t->Use.Output) {
    Put(usage, 64, &usageLength, " \xc2\xb7 \xe2\x86\x91");
    PutTokenCount(usage, 64, &usageLength, promptTokens);
    Put(usage, 64, &usageLength, " \xe2\x86\x93");
    PutTokenCount(usage, 64, &usageLength, t->Use.Output);
  }

  u32 effortCells = TextCellWidth(StrView{effort, effortLength});
  u32 usageCells = TextCellWidth(StrView{usage, usageLength});

  constexpr StrView kContextLabel = SVL(" \xc2\xb7 ctx ");
  u32 window = t->Profile.ContextWindow;
  u32 contextLabelCells = TextCellWidth(kContextLabel);
  u32 contextCells = window ? contextLabelCells + kContextBarCells : 0;

  bool showContext = window && rightCells + contextCells <= rightLimit;
  u32 reserved = rightCells + (showContext ? contextCells : 0);
  bool showUsage = usageLength && reserved + usageCells <= rightLimit;
  if (showUsage) reserved += usageCells;
  bool showEffort = effortLength && reserved + effortCells <= rightLimit;

  if (showEffort) {
    PutView(right, rightCap, rl, StrView{effort, effortLength});
    rightCells += effortCells;
  }
  if (showContext) {
    PutView(right, rightCap, rl, kContextLabel);
    bar->Start = *rl;
    PutContextBar(right, rightCap, rl, t->ContextTokens, window, &bar->FillEnd);
    bar->End = *rl;
    rightCells += contextCells;
    u64 used = (u64)t->ContextTokens * 10;
    bar->FillFg = used > (u64)window * 9   ? t->Theme.Err
                  : used > (u64)window * 7 ? t->Theme.Warn
                                           : t->Theme.ContextFill;
  }
  if (showUsage) {
    PutView(right, rightCap, rl, StrView{usage, usageLength});
    rightCells += usageCells;
  }

  u32 leftBudget = cols > rightCells + 2 ? (u32)(cols - rightCells - 2) : 0;

  if (t->YoloWarningActive) {
    Put(left, leftCap, ll, "YOLO enabled: Clippi permission checks disabled");
    bar->LeftBaseStyle = TuiFg(t, t->Theme.Err, ATTR_BOLD);
  } else if (t->CopyNoticeActive) {
    Put(left, leftCap, ll, "copied ");
    PutNum(left, leftCap, ll, t->CopyNoticeChars);
    Put(left, leftCap, ll, t->CopyNoticeChars == 1 ? " char" : " chars");
    bar->LeftBaseStyle = TuiFg(t, t->Theme.Ok);
  } else if (t->OperationActive) {
    Put(left, leftCap, ll, kSpinner[t->Spinner % 10]);
    bar->SpinnerEnd = *ll;
    Put(left, leftCap, ll, " ");
    PutView(left, leftCap, ll, t->OperationLabel.Text);
    if (t->OperationStatus.Text.Length) {
      Put(left, leftCap, ll, ": ");
      PutView(left, leftCap, ll, t->OperationStatus.Text);
    }
  } else if (t->State != TuiState::Idle && t->State != TuiState::Thinking) {
    Put(left, leftCap, ll, kSpinner[t->Spinner % 10]);
    bar->SpinnerEnd = *ll;
    Put(left, leftCap, ll, " ");
    if (t->State == TuiState::Tool) {
      Put(left, leftCap, ll, "running ");
      PutView(left, leftCap, ll, t->StateTool.Text);
    } else if (t->State == TuiState::Retry) {
      Put(left, leftCap, ll, "retrying ");
      PutView(left, leftCap, ll, t->RetryStatus.Text);
    } else if (t->State == TuiState::PermissionReview) {
      Put(left, leftCap, ll, "reviewing ");
      PutView(left, leftCap, ll, t->StateTool.Text);
      Put(left, leftCap, ll, " permission");
    } else {
      Put(left, leftCap, ll, "responding");
    }
  } else {
    u32 sepCells = 3;
    constexpr u32 kSepBytes = 4;
    u32 permReserve = kSepBytes + permission.Length;
    u32 prefixCap = leftCap > permReserve ? leftCap - permReserve : 1;
    if (t->Cwd.Length && leftBudget > permCells + sepCells + 4) {
      u32 branchCells = t->Branch.Length ? TextCellWidth(t->Branch) + 3 : 0;
      u32 cwdMax = leftBudget - permCells - sepCells;
      bool showBranch = branchCells && cwdMax > branchCells + 8;
      if (showBranch) cwdMax -= branchCells;
      u32 cwdCells = TextCellWidth(t->Cwd);
      if (cwdCells <= cwdMax) {
        PutView(left, prefixCap, ll, t->Cwd);
      } else if (cwdMax >= 3) {
        Put(left, prefixCap, ll, "\xe2\x80\xa6");
        u32 keep = cwdMax - 1;
        u32 skipCells = cwdCells - keep;
        u32 at = 0;
        u32 skipped = 0;
        while (at < t->Cwd.Length && skipped < skipCells)
          skipped += CharCellWidth(Utf8Decode(t->Cwd, &at));
        PutView(left, prefixCap, ll,
                StrView{t->Cwd.Data + at, t->Cwd.Length - at});
      }
      if (showBranch) {
        Put(left, prefixCap, ll, " (");
        PutView(left, prefixCap, ll, t->Branch);
        Put(left, prefixCap, ll, ")");
      }
      Put(left, leftCap, ll, " \xc2\xb7 ");
    }
    bar->PermStart = *ll;
    PutView(left, leftCap, ll, permission);
    bar->PermEnd = *ll;
    bar->PermStyle = permStyle;
  }
}

void BuildStatusComponents(Tui* t, u16 statusY, u16 cols) {
  u32 bufCap = (u32)cols * 4 + 64;
  if (bufCap < 256) bufCap = 256;
  char* left = (char*)Ui_FrameAlloc(&t->Ui, bufCap, alignof(char));
  char* right = (char*)Ui_FrameAlloc(&t->Ui, bufCap, alignof(char));
  u32 leftLength = 0;
  u32 rightLength = 0;
  constexpr u16 kStatusInset = 1;
  u16 contentCols = cols > 2 * kStatusInset ? (u16)(cols - 2 * kStatusInset) : 0;
  TuiStatusBar bar = {};
  FormatStatus(t, left, bufCap, &leftLength, right, bufCap, &rightLength,
               contentCols, &bar);

  UiLayoutStyle row = Positioned(0, statusY, cols, 1);
  row.Padding.Left = kStatusInset;
  row.Padding.Right = kStatusInset;
  Ui_BeginRow(&t->Ui, Ui_Key(SVL("status")), row);
  Style muted = TuiFg(t, t->Theme.Muted);
  UiTextProps leftProps = {};
  leftProps.Layout.Width = Ui_Fill();
  leftProps.Layout.Height = Ui_Fill();
  leftProps.StyleValue = bar.LeftBaseStyle;
  UiTextSpan leftSpans[4];
  u32 leftCount = 0;
  if (bar.SpinnerEnd) {
    leftSpans[leftCount++] =
        UiTextSpan{StrView{left, bar.SpinnerEnd}, TuiFg(t, t->Theme.FgSoft)};
    leftSpans[leftCount++] = UiTextSpan{
        StrView{left + bar.SpinnerEnd, leftLength - bar.SpinnerEnd},
        bar.LeftBaseStyle};
  } else if (bar.PermEnd > bar.PermStart) {
    if (bar.PermStart > 0)
      leftSpans[leftCount++] =
          UiTextSpan{StrView{left, bar.PermStart}, bar.LeftBaseStyle};
    leftSpans[leftCount++] = UiTextSpan{
        StrView{left + bar.PermStart, bar.PermEnd - bar.PermStart},
        bar.PermStyle};
    if (bar.PermEnd < leftLength)
      leftSpans[leftCount++] = UiTextSpan{
          StrView{left + bar.PermEnd, leftLength - bar.PermEnd},
          bar.LeftBaseStyle};
  } else {
    leftSpans[leftCount++] =
        UiTextSpan{StrView{left, leftLength}, bar.LeftBaseStyle};
  }
  Ui_StyledText(&t->Ui, Ui_Key(SVL("left")), leftSpans, leftCount, leftProps);

  UiTextProps rightProps = {};
  rightProps.Layout.Width = Ui_Content();
  rightProps.Layout.Height = Ui_Fill();
  rightProps.StyleValue = muted;
  UiTextSpan spans[4];
  u32 count = 0;
  auto span = [&](u32 from, u32 to, Style spanStyle) {
    if (to > from)
      spans[count++] = UiTextSpan{StrView{right + from, to - from}, spanStyle};
  };
  if (bar.End > bar.Start) {
    span(0, bar.Start, muted);
    span(bar.Start, bar.FillEnd, TuiFg(t, bar.FillFg));
    span(bar.FillEnd, bar.End, TuiFg(t, t->Theme.Rule));
    span(bar.End, rightLength, muted);
  } else {
    spans[count++] = UiTextSpan{StrView{right, rightLength}, muted};
  }
  Ui_StyledText(&t->Ui, Ui_Key(SVL("right")), spans, count, rightProps);
  Ui_EndContainer(&t->Ui);
}

static StrView WorkspaceBasename(StrView cwd) {
  u32 len = cwd.Length;
  while (len > 1 && (cwd.Data[len - 1] == '/' || cwd.Data[len - 1] == '\\')) len--;
  u32 start = 0;
  for (u32 i = len; i > 0; i--) {
    if (cwd.Data[i - 1] == '/' || cwd.Data[i - 1] == '\\') {
      start = i;
      break;
    }
  }
  if (start < len) return StrView{cwd.Data + start, len - start};
  return StrView{cwd.Data, len};
}

StrView FormatTerminalTitleLabel(char* dst, u32 cap, StrView src, u32 maxCells) {
  if (cap < 2 || !src.Length || !maxCells) return StrView{};
  u32 limit = cap - 1;
  u32 budget = maxCells > 1 ? maxCells - 1 : 0;
  u32 outLen = 0;
  u32 cells = 0;
  u32 fitLen = 0;
  bool pendingSpace = false;
  bool truncated = false;
  u32 at = 0;
  while (at < src.Length) {
    u32 before = at;
    u32 cp = Utf8Decode(src, &at);
    if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n') {
      if (outLen) pendingSpace = true;
      continue;
    }
    if (cp < 0x20 || cp == 0x7f || (cp >= 0x80 && cp <= 0x9f)) continue;
    u32 bytes = at - before;
    u32 w = CharCellWidth(cp);
    u32 addBytes = bytes + (pendingSpace ? 1u : 0u);
    u32 addCells = w + (pendingSpace ? 1u : 0u);
    if (cells + addCells > maxCells || outLen + addBytes > limit) {
      truncated = true;
      break;
    }
    if (pendingSpace) {
      dst[outLen++] = ' ';
      cells++;
      pendingSpace = false;
    }
    memcpy(dst + outLen, src.Data + before, bytes);
    outLen += bytes;
    cells += w;
    if (cells <= budget && outLen + 3 <= limit) fitLen = outLen;
  }
  if (truncated) {
    outLen = fitLen;
    while (outLen && dst[outLen - 1] == ' ') outLen--;
    if (outLen + 3 <= limit) {
      memcpy(dst + outLen, "\xe2\x80\xa6", 3);
      outLen += 3;
    }
  }
  dst[outLen] = 0;
  return StrView{dst, outLen};
}

bool PrepareTerminalStatusOutput(Tui* t) {
  bool attention = t->AgentRunning && t->ModalKind != TuiModalKind::None;
  bool working =
      !attention && (t->AgentRunning || t->State != TuiState::Idle ||
                     (t->OperationActive && t->ModalKind == TuiModalKind::None));
  TermProgressState progress =
      attention ? TermProgressState::Paused
                : (working ? TermProgressState::Indeterminate
                           : TermProgressState::None);
  u8 percent = attention ? 100 : 0;

  char titleBuf[192];
  u32 titleLen = 0;
  if (attention)
    Put(titleBuf, (u32)sizeof(titleBuf), &titleLen, "! ");
  else if (working)
    Put(titleBuf, (u32)sizeof(titleBuf), &titleLen, "\xe2\x97\x8f ");
  Put(titleBuf, (u32)sizeof(titleBuf), &titleLen, "clippi");

  char labelBuf[160];
  StrView label =
      t->SessionTitle.Length
          ? t->SessionTitle
          : FormatTerminalTitleLabel(labelBuf, (u32)sizeof(labelBuf),
                                     WorkspaceBasename(t->Cwd),
                                     kMaxTitleLabelCells);
  if (label.Length) {
    Put(titleBuf, (u32)sizeof(titleBuf), &titleLen, " \xc2\xb7 ");
    PutView(titleBuf, (u32)sizeof(titleBuf), &titleLen, label);
  }

  StrView title{titleBuf, titleLen};
  bool titleChanged =
      !t->HasTermStatus || !StrView_Eq(title, StrBuf_View(&t->LastTermTitle));
  bool progressChanged = !t->HasTermStatus || progress != t->LastTermProgress;
  if (!titleChanged && !progressChanged) return false;

  StrBuf_Clear(&t->StatusOsc);
  if (titleChanged) {
    Term_AppendTitle(&t->StatusOsc, title);
    StrBuf_Clear(&t->LastTermTitle);
    StrBuf_Append(&t->LastTermTitle, title);
  }
  if (progressChanged) {
    Term_AppendProgress(&t->StatusOsc, progress, percent);
    t->LastTermProgress = progress;
  }
  t->HasTermStatus = true;
  return true;
}

}
