#include "tui/markdown.h"

#include <string.h>

namespace {

Style Recolour(Style base, bool color, Color fg, u8 extraAttr) {
  Style out = base;
  if (color) out.Fg = fg;
  out.Attr = (u8)(out.Attr | extraAttr);
  return out;
}

bool IsSpaceCh(char c) { return c == ' ' || c == '\t'; }
bool IsDigit(char c) { return c >= '0' && c <= '9'; }

bool IsPunct(char c) {
  return (c >= '!' && c <= '/') || (c >= ':' && c <= '@') ||
         (c >= '[' && c <= '`') || (c >= '{' && c <= '~');
}

bool IsWordByte(char c) { return !IsSpaceCh(c) && !IsPunct(c); }

u32 LeadingSpaces(StrView s) {
  u32 i = 0;
  while (i < s.Length && s.Data[i] == ' ') i++;
  return i;
}

StrView Slice(StrView s, u32 from, u32 to) {
  if (from > s.Length) from = s.Length;
  if (to > s.Length) to = s.Length;
  if (to < from) to = from;
  return StrView{s.Data + from, to - from};
}

StrView TrimAscii(StrView s) {
  u32 a = 0;
  while (a < s.Length && IsSpaceCh(s.Data[a])) a++;
  u32 b = s.Length;
  while (b > a && IsSpaceCh(s.Data[b - 1])) b--;
  return Slice(s, a, b);
}

bool IsBlank(StrView s) {
  for (u32 i = 0; i < s.Length; i++)
    if (!IsSpaceCh(s.Data[i])) return false;
  return true;
}

StrView Repeat(Arena* a, StrView unit, u32 times) {
  if (times == 0 || unit.Length == 0) return StrView{"", 0};
  char* out = (char*)ArenaAlloc(a, (usize)unit.Length * times, 1);
  for (u32 i = 0; i < times; i++) memcpy(out + (usize)i * unit.Length, unit.Data, unit.Length);
  return StrView{out, unit.Length * times};
}

StrView SpacesOf(Arena* a, u32 count) {
  return Repeat(a, SVL(" "), count);
}

enum : u8 { ATOM_TEXT = 0, ATOM_DELIM = 1, ATOM_STYLED = 2 };

struct MdAtom {
  StrView Text;
  Style St;
  u8 Kind;
  u8 Attr;
  char DelimCh;
  u8 DelimLeft;
  bool CanOpen;
  bool CanClose;
};

void PushAtomText(Array<MdAtom>* atoms, StrView text) {
  if (text.Length == 0) return;
  MdAtom atom = {};
  atom.Kind = ATOM_TEXT;
  atom.Text = text;
  Array_Push(atoms, atom);
}

void PushAtomStyled(Array<MdAtom>* atoms, StrView text, Style st) {
  if (text.Length == 0) return;
  MdAtom atom = {};
  atom.Kind = ATOM_STYLED;
  atom.Text = text;
  atom.St = st;
  Array_Push(atoms, atom);
}

u32 RunLength(StrView s, u32 i, char c) {
  u32 n = 0;
  while (i + n < s.Length && s.Data[i + n] == c) n++;
  return n;
}

bool ScanCodeSpan(StrView s, u32 i, u32* contentStart, u32* contentEnd, u32* next) {
  u32 open = RunLength(s, i, '`');
  u32 j = i + open;
  while (j < s.Length) {
    if (s.Data[j] != '`') {
      j++;
      continue;
    }
    u32 close = RunLength(s, j, '`');
    if (close == open) {
      u32 cs = i + open;
      u32 ce = j;
      if (ce > cs + 1 && s.Data[cs] == ' ' && s.Data[ce - 1] == ' ') {
        bool allSpace = true;
        for (u32 k = cs; k < ce; k++)
          if (s.Data[k] != ' ') allSpace = false;
        if (!allSpace) {
          cs++;
          ce--;
        }
      }
      *contentStart = cs;
      *contentEnd = ce;
      *next = j + close;
      return true;
    }
    j += close;
  }
  return false;
}

i32 MatchDelimiter(StrView s, u32 open, char lo, char hi) {
  u32 depth = 0;
  for (u32 i = open; i < s.Length; i++) {
    char c = s.Data[i];
    if (c == '\\') {
      i++;
      continue;
    }
    if (c == lo) depth++;
    else if (c == hi) {
      depth--;
      if (depth == 0) return (i32)i;
    }
  }
  return -1;
}

bool IsUrlStart(StrView s, u32 i, u32* schemeLen) {
  struct Prefix {
    const char* Text;
    u32 Length;
  };
  static const Prefix kPrefixes[] = {
      {"https://", 8}, {"http://", 7}, {"www.", 4}};
  for (u32 p = 0; p < sizeof(kPrefixes) / sizeof(kPrefixes[0]); p++) {
    const Prefix& pre = kPrefixes[p];
    if (i + pre.Length <= s.Length && memcmp(s.Data + i, pre.Text, pre.Length) == 0) {
      *schemeLen = pre.Length;
      return true;
    }
  }
  return false;
}

u32 BareUrlEnd(StrView s, u32 start) {
  u32 i = start;
  while (i < s.Length && !IsSpaceCh(s.Data[i]) && s.Data[i] != '<' && s.Data[i] != '>') i++;
  while (i > start) {
    char c = s.Data[i - 1];
    if (c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?' || c == '"' ||
        c == '\'') {
      i--;
      continue;
    }
    if (c == ')') {
      u32 opens = 0, closes = 0;
      for (u32 k = start; k < i; k++) {
        if (s.Data[k] == '(') opens++;
        else if (s.Data[k] == ')') closes++;
      }
      if (closes >= opens) {
        i--;
        continue;
      }
    }
    break;
  }
  return i;
}

struct InlineCtx {
  Arena* A;
  const TuiTheme* Theme;
  bool Color;
  Style Base;
};

StrView ParseDestination(StrView inner) {
  StrView dest = TrimAscii(inner);
  if (dest.Length >= 2 && dest.Data[0] == '<') {
    for (u32 i = 1; i < dest.Length; i++) {
      if (dest.Data[i] == '>') return Slice(dest, 1, i);
    }
  }
  for (u32 i = 0; i < dest.Length; i++) {
    if (IsSpaceCh(dest.Data[i])) return Slice(dest, 0, i);
  }
  return dest;
}

void PushLinkAtoms(InlineCtx* ic, Array<MdAtom>* atoms, StrView text, StrView url) {
  Style linkSt = Recolour(ic->Base, ic->Color, ic->Theme->Link, ATTR_UNDERLINE);
  PushAtomStyled(atoms, text.Length ? text : url, linkSt);
  if (url.Length == 0 || StrView_Eq(text, url)) return;
  StrView bare = url;
  if (bare.Length > 7 && memcmp(bare.Data, "mailto:", 7) == 0) bare = Slice(bare, 7, bare.Length);
  if (StrView_Eq(text, bare)) return;
  StrBuf suffix = StrBuf_Make(ic->A, url.Length + 4);
  StrBuf_AppendCStr(&suffix, " (");
  StrBuf_Append(&suffix, url);
  StrBuf_AppendChar(&suffix, ')');
  PushAtomStyled(atoms, StrBuf_View(&suffix),
                 Recolour(ic->Base, ic->Color, ic->Theme->LinkUrl, ATTR_NONE));
}

void Tokenize(InlineCtx* ic, StrView s, Array<MdAtom>* atoms) {
  u32 i = 0;
  u32 plain = 0;
  while (i < s.Length) {
    char c = s.Data[i];

    if (c == '\\' && i + 1 < s.Length && IsPunct(s.Data[i + 1])) {
      PushAtomText(atoms, Slice(s, plain, i));
      PushAtomStyled(atoms, Slice(s, i + 1, i + 2), ic->Base);
      i += 2;
      plain = i;
      continue;
    }

    if (c == '`') {
      u32 cs, ce, next;
      if (ScanCodeSpan(s, i, &cs, &ce, &next)) {
        PushAtomText(atoms, Slice(s, plain, i));
        PushAtomStyled(atoms, Slice(s, cs, ce),
                       Recolour(ic->Base, ic->Color, ic->Theme->Code, ATTR_NONE));
        i = next;
        plain = i;
        continue;
      }
      i += RunLength(s, i, '`');
      continue;
    }

    if (c == '<') {
      i32 close = -1;
      bool mail = false;
      bool scheme = false;
      for (u32 k = i + 1; k < s.Length; k++) {
        char d = s.Data[k];
        if (d == ' ' || d == '<') break;
        if (d == '@') mail = true;
        if (d == ':') scheme = true;
        if (d == '>') {
          close = (i32)k;
          break;
        }
      }
      if (close > 0 && (u32)close > i + 1 && (mail || scheme)) {
        StrView url = Slice(s, i + 1, (u32)close);
        PushAtomText(atoms, Slice(s, plain, i));
        PushAtomStyled(atoms, url, Recolour(ic->Base, ic->Color, ic->Theme->Link, ATTR_UNDERLINE));
        i = (u32)close + 1;
        plain = i;
        continue;
      }
    }

    if (c == '!' && i + 1 < s.Length && s.Data[i + 1] == '[') {
      i32 rb = MatchDelimiter(s, i + 1, '[', ']');
      if (rb > 0 && (u32)rb + 1 < s.Length && s.Data[rb + 1] == '(') {
        i32 rp = MatchDelimiter(s, (u32)rb + 1, '(', ')');
        if (rp > 0) {
          PushAtomText(atoms, Slice(s, plain, i));
          PushAtomText(atoms, Slice(s, i + 2, (u32)rb));
          i = (u32)rp + 1;
          plain = i;
          continue;
        }
      }
    }

    if (c == '[') {
      i32 rb = MatchDelimiter(s, i, '[', ']');
      if (rb > 0 && (u32)rb + 1 < s.Length && s.Data[rb + 1] == '(') {
        i32 rp = MatchDelimiter(s, (u32)rb + 1, '(', ')');
        if (rp > 0) {
          PushAtomText(atoms, Slice(s, plain, i));
          PushLinkAtoms(ic, atoms, Slice(s, i + 1, (u32)rb),
                        ParseDestination(Slice(s, (u32)rb + 2, (u32)rp)));
          i = (u32)rp + 1;
          plain = i;
          continue;
        }
      }
    }

    {
      u32 schemeLen = 0;
      bool boundary = i == 0 || !IsWordByte(s.Data[i - 1]);
      if (boundary && IsUrlStart(s, i, &schemeLen)) {
        u32 end = BareUrlEnd(s, i);
        if (end > i + schemeLen) {
          PushAtomText(atoms, Slice(s, plain, i));
          PushAtomStyled(atoms, Slice(s, i, end),
                         Recolour(ic->Base, ic->Color, ic->Theme->Link, ATTR_UNDERLINE));
          i = end;
          plain = i;
          continue;
        }
      }
    }

    if (c == '*' || c == '_' || c == '~') {
      u32 n = RunLength(s, i, c);
      char before = i > 0 ? s.Data[i - 1] : ' ';
      char after = i + n < s.Length ? s.Data[i + n] : ' ';
      bool afterSpace = IsSpaceCh(after) || i + n >= s.Length;
      bool beforeSpace = IsSpaceCh(before) || i == 0;
      bool leftFlank = !afterSpace && (!IsPunct(after) || beforeSpace || IsPunct(before));
      bool rightFlank = !beforeSpace && (!IsPunct(before) || afterSpace || IsPunct(after));

      MdAtom atom = {};
      atom.Kind = ATOM_DELIM;
      atom.Text = Slice(s, i, i + n);
      atom.DelimCh = c;
      atom.DelimLeft = (u8)(n > 255 ? 255 : n);
      if (c == '~') {
        atom.CanOpen = n == 2 && !afterSpace && after != '~';
        atom.CanClose = n == 2 && !beforeSpace && before != '~' && before != '\\';
      } else if (c == '_') {
        atom.CanOpen = leftFlank && (!rightFlank || IsPunct(before));
        atom.CanClose = rightFlank && (!leftFlank || IsPunct(after));
      } else {
        atom.CanOpen = leftFlank;
        atom.CanClose = rightFlank;
      }
      if (atom.CanOpen || atom.CanClose) {
        PushAtomText(atoms, Slice(s, plain, i));
        Array_Push(atoms, atom);
        i += n;
        plain = i;
        continue;
      }
      i += n;
      continue;
    }

    i++;
  }
  PushAtomText(atoms, Slice(s, plain, s.Length));
}

void ResolveEmphasis(Array<MdAtom>* atoms) {
  u32 openBottom[3] = {0, 0, 0};
  u32 spanSteps = 0;
  constexpr u32 MAX_EMPHASIS_SPAN_STEPS = 256000;

  for (u32 close = 0; close < atoms->Count; close++) {
    MdAtom* closer = &atoms->Data[close];
    while (closer->Kind == ATOM_DELIM && closer->CanClose && closer->DelimLeft > 0) {
      u32 chIdx = closer->DelimCh == '*' ? 0u : closer->DelimCh == '_' ? 1u : 2u;
      u32 floor = openBottom[chIdx];
      u32 openIdx = 0;
      bool found = false;
      for (u32 back = close; back > floor; back--) {
        MdAtom* candidate = &atoms->Data[back - 1];
        if (candidate->Kind != ATOM_DELIM) continue;
        if (candidate->DelimCh != closer->DelimCh) continue;
        if (!candidate->CanOpen || candidate->DelimLeft == 0) continue;
        openIdx = back - 1;
        found = true;
        break;
      }
      if (!found) {
        if (close > openBottom[chIdx]) openBottom[chIdx] = close;
        break;
      }

      MdAtom* opener = &atoms->Data[openIdx];
      u8 use;
      u8 attr;
      if (closer->DelimCh == '~') {
        use = 2;
        attr = ATTR_STRIKE;
      } else if (opener->DelimLeft >= 2 && closer->DelimLeft >= 2) {
        use = 2;
        attr = ATTR_BOLD;
      } else {
        use = 1;
        attr = ATTR_ITALIC;
      }
      if (opener->DelimLeft < use || closer->DelimLeft < use) break;

      u32 spanLen = close - openIdx - 1;
      if (spanSteps + spanLen > MAX_EMPHASIS_SPAN_STEPS) return;
      spanSteps += spanLen;
      for (u32 k = openIdx + 1; k < close; k++)
        atoms->Data[k].Attr = (u8)(atoms->Data[k].Attr | attr);
      opener->DelimLeft = (u8)(opener->DelimLeft - use);
      closer->DelimLeft = (u8)(closer->DelimLeft - use);
    }
  }
}

void EmitAtoms(const Array<MdAtom>* atoms, Style base, Array<Span>* out) {
  for (u32 i = 0; i < atoms->Count; i++) {
    const MdAtom& atom = atoms->Data[i];
    if (atom.Kind == ATOM_DELIM) {
      if (atom.DelimLeft == 0) continue;
      Style st = base;
      st.Attr = (u8)(st.Attr | atom.Attr);
      Array_Push(out, Span{Slice(atom.Text, 0, atom.DelimLeft), st, false});
      continue;
    }
    Style st = atom.Kind == ATOM_STYLED ? atom.St : base;
    st.Attr = (u8)(st.Attr | atom.Attr);
    Array_Push(out, Span{atom.Text, st, false});
  }
}

struct MdCtx {
  Arena* A;
  Array<SpanLine>* Out;
  const TuiTheme* Theme;
  Style Base;
  u16 Width;
  u32 ListIndent;
  u32 ListDepth;
  bool Color;
  bool PendingBlank;
  bool EmittedAny;
};

void RenderBlocks(MdCtx* ctx, StrView md);

void PushRow(MdCtx* ctx, Array<Span> spans, Span continuation, bool hasContinuation,
             bool skipOnCopy = false) {
  SpanLine row = {};
  row.Spans = spans;
  row.SkipOnCopy = skipOnCopy;
  if (hasContinuation) {
    row.Continuation = continuation;
    row.HasContinuation = true;
  }
  Array_Push(ctx->Out, row);
  ctx->EmittedAny = true;
}

void PushBlankRow(MdCtx* ctx) {
  SpanLine row = {};
  row.Spans = Array_Make<Span>(ctx->A, 1);
  Array_Push(ctx->Out, row);
  ctx->EmittedAny = true;
}

void FlushPendingBlank(MdCtx* ctx) {
  if (ctx->PendingBlank && ctx->EmittedAny) PushBlankRow(ctx);
  ctx->PendingBlank = false;
}

void PushTextRow(MdCtx* ctx, StrView text, Style style, StrView indent) {
  Array<Span> spans = Array_Make<Span>(ctx->A, 2);
  if (indent.Length) Array_Push(&spans, Span_Decorative(indent, style));
  if (text.Length) Array_Push(&spans, Span{text, style, false});
  PushRow(ctx, spans, Span_Decorative(indent, style), indent.Length != 0);
}

void InlineInto(MdCtx* ctx, StrView text, Style base, Array<Span>* out) {
  InlineCtx ic;
  ic.A = ctx->A;
  ic.Theme = ctx->Theme;
  ic.Color = ctx->Color;
  ic.Base = base;

  Array<MdAtom> atoms = Array_Make<MdAtom>(ctx->A, 8);
  Tokenize(&ic, text, &atoms);
  ResolveEmphasis(&atoms);
  EmitAtoms(&atoms, base, out);
}

struct FenceInfo {
  u32 Indent;
  u32 Length;
  char Char;
  StrView Info;
};

u32 LeadingIndent(StrView line, u32* outBytes = nullptr) {
  u32 cols = 0;
  u32 i = 0;
  while (i < line.Length && (line.Data[i] == ' ' || line.Data[i] == '\t')) {
    cols += line.Data[i] == '\t' ? 3u : 1u;
    i++;
  }
  if (outBytes) *outBytes = i;
  return cols;
}

bool ParseFence(StrView line, FenceInfo* out, u32 maxIndent = 3) {
  u32 byteOffset = 0;
  u32 indent = LeadingIndent(line, &byteOffset);
  if (indent > maxIndent || byteOffset >= line.Length) return false;
  char c = line.Data[byteOffset];
  if (c != '`' && c != '~') return false;
  u32 n = RunLength(line, byteOffset, c);
  if (n < 3) return false;
  StrView info = TrimAscii(Slice(line, byteOffset + n, line.Length));
  if (c == '`') {
    for (u32 i = 0; i < info.Length; i++)
      if (info.Data[i] == '`') return false;
  }
  out->Indent = indent;
  out->Length = n;
  out->Char = c;
  out->Info = info;
  return true;
}

bool IsFenceClose(StrView line, const FenceInfo& open) {
  u32 byteOffset = 0;
  u32 indent = LeadingIndent(line, &byteOffset);
  if (indent > open.Indent + 3 || byteOffset >= line.Length) return false;
  if (line.Data[byteOffset] != open.Char) return false;
  u32 run = RunLength(line, byteOffset, open.Char);
  if (run < open.Length) return false;
  return IsBlank(Slice(line, byteOffset + run, line.Length));
}

StrView StripQuotePrefixes(StrView line, u32* outDepth = nullptr) {
  u32 depth = 0;
  for (;;) {
    u32 byteOffset = 0;
    u32 indent = LeadingIndent(line, &byteOffset);
    if (indent > 3 || byteOffset >= line.Length || line.Data[byteOffset] != '>') break;
    u32 next = byteOffset + 1;
    if (next < line.Length && line.Data[next] == ' ') next++;
    line = Slice(line, next, line.Length);
    depth++;
  }
  if (outDepth) *outDepth = depth;
  return line;
}

bool ParseAtxHeading(StrView line, u32* level, StrView* text) {
  u32 indent = LeadingSpaces(line);
  if (indent > 3 || indent >= line.Length || line.Data[indent] != '#') return false;
  u32 n = RunLength(line, indent, '#');
  if (n > 6) return false;
  u32 after = indent + n;
  if (after < line.Length && !IsSpaceCh(line.Data[after])) return false;
  StrView body = TrimAscii(Slice(line, after, line.Length));
  u32 end = body.Length;
  while (end > 0 && body.Data[end - 1] == '#') end--;
  if (end != body.Length && (end == 0 || IsSpaceCh(body.Data[end - 1])))
    body = TrimAscii(Slice(body, 0, end));
  *level = n;
  *text = body;
  return true;
}

bool IsHorizontalRule(StrView line) {
  u32 i = LeadingSpaces(line);
  if (i > 3 || i >= line.Length) return false;
  char c = line.Data[i];
  if (c != '-' && c != '*' && c != '_') return false;
  u32 count = 0;
  for (; i < line.Length; i++) {
    if (line.Data[i] == c) count++;
    else if (!IsSpaceCh(line.Data[i])) return false;
  }
  return count >= 3;
}

u32 SetextLevel(StrView line) {
  u32 i = LeadingSpaces(line);
  if (i > 3 || i >= line.Length) return 0;
  char c = line.Data[i];
  if (c != '=' && c != '-') return 0;
  u32 count = 0;
  for (; i < line.Length; i++) {
    if (line.Data[i] == c) count++;
    else if (!IsSpaceCh(line.Data[i])) return 0;
  }
  return count ? (c == '=' ? 1u : 2u) : 0u;
}

struct ListMarker {
  u32 Indent;
  u32 ContentCol;
  u32 Number;
  char Delim;
  bool Ordered;
  bool Task;
  bool Checked;
};

bool ParseListMarker(StrView line, ListMarker* out) {
  u32 indent = LeadingSpaces(line);
  if (indent > 3 || indent >= line.Length) return false;
  if (IsHorizontalRule(line)) return false;

  u32 i = indent;
  ListMarker marker = {};
  marker.Indent = indent;
  char c = line.Data[i];
  if (c == '-' || c == '*' || c == '+') {
    marker.Ordered = false;
    marker.Delim = c;
    i++;
  } else if (IsDigit(c)) {
    u32 start = i;
    while (i < line.Length && IsDigit(line.Data[i])) i++;
    if (i - start > 9 || i >= line.Length) return false;
    if (line.Data[i] != '.' && line.Data[i] != ')') return false;
    u32 value = 0;
    for (u32 k = start; k < i; k++) value = value * 10 + (u32)(line.Data[k] - '0');
    marker.Ordered = true;
    marker.Number = value;
    marker.Delim = line.Data[i];
    i++;
  } else {
    return false;
  }

  if (i < line.Length && !IsSpaceCh(line.Data[i])) return false;
  u32 afterMarker = i;
  while (i < line.Length && IsSpaceCh(line.Data[i])) i++;
  if (i >= line.Length || i - afterMarker > 4) i = afterMarker + 1;
  marker.ContentCol = i;

  StrView rest = Slice(line, i, line.Length);
  if (rest.Length >= 3 && rest.Data[0] == '[' && rest.Data[2] == ']' &&
      (rest.Data[1] == ' ' || rest.Data[1] == 'x' || rest.Data[1] == 'X') &&
      (rest.Length == 3 || IsSpaceCh(rest.Data[3]))) {
    marker.Task = true;
    marker.Checked = rest.Data[1] != ' ';
  }
  *out = marker;
  return true;
}

enum class TableAlign : u8 { Left = 0, Center = 1, Right = 2 };

bool ParseTableDelimiter(StrView line, u32* columns, Array<TableAlign>* aligns) {
  StrView s = TrimAscii(line);
  if (s.Length == 0) return false;
  u32 i = 0;
  if (s.Data[i] == '|') i++;
  u32 count = 0;
  bool sawCell = false;
  while (i < s.Length) {
    while (i < s.Length && IsSpaceCh(s.Data[i])) i++;
    bool leftColon = false;
    if (i < s.Length && s.Data[i] == ':') {
      leftColon = true;
      i++;
    }
    u32 dashes = 0;
    while (i < s.Length && s.Data[i] == '-') {
      dashes++;
      i++;
    }
    if (dashes == 0) return false;
    bool rightColon = false;
    if (i < s.Length && s.Data[i] == ':') {
      rightColon = true;
      i++;
    }
    while (i < s.Length && IsSpaceCh(s.Data[i])) i++;
    if (aligns) {
      TableAlign align = TableAlign::Left;
      if (leftColon && rightColon) align = TableAlign::Center;
      else if (rightColon) align = TableAlign::Right;
      Array_Push(aligns, align);
    }
    count++;
    sawCell = true;
    if (i < s.Length) {
      if (s.Data[i] != '|') return false;
      i++;
    }
  }
  if (!sawCell) return false;
  *columns = count;
  return true;
}

bool IsTableDelimiter(StrView line, u32* columns) {
  return ParseTableDelimiter(line, columns, nullptr);
}

u32 CountPrecedingBackslashes(StrView s, u32 pos) {
  u32 n = 0;
  while (pos > n && s.Data[pos - 1 - n] == '\\') n++;
  return n;
}

StrView StripTableEdges(StrView line) {
  StrView s = TrimAscii(line);
  if (!s.Length) return s;
  u32 start = s.Data[0] == '|' ? 1 : 0;
  u32 end = s.Length;
  if (end > start && s.Data[end - 1] == '|' &&
      CountPrecedingBackslashes(s, end - 1) % 2 == 0)
    end--;
  return Slice(s, start, end);
}

bool NextTableCell(StrView s, u32* pos, StrBuf* cell) {
  if (*pos > s.Length) return false;
  u32 i = *pos;
  while (i < s.Length) {
    if (s.Data[i] == '`') {
      u32 cs, ce, next;
      if (ScanCodeSpan(s, i, &cs, &ce, &next)) {
        if (cell) StrBuf_Append(cell, Slice(s, i, next));
        i = next;
        continue;
      }
    }
    if (s.Data[i] == '|' && CountPrecedingBackslashes(s, i) % 2 == 0) {
      *pos = i + 1;
      return true;
    }
    if (s.Data[i] == '\\' && i + 1 < s.Length && s.Data[i + 1] == '|' &&
        CountPrecedingBackslashes(s, i) % 2 == 0) {
      if (cell) StrBuf_AppendChar(cell, '|');
      i += 2;
      continue;
    }
    if (cell) StrBuf_AppendChar(cell, s.Data[i]);
    i++;
  }
  *pos = s.Length + 1;
  return true;
}

u32 CountTableCells(StrView line) {
  StrView s = StripTableEdges(line);
  if (s.Length == 0) return 0;
  u32 count = 0;
  u32 pos = 0;
  while (NextTableCell(s, &pos, nullptr)) count++;
  return count;
}

bool IsHtmlBlockStart(StrView line) {
  u32 i = LeadingSpaces(line);
  if (i > 3 || i + 1 >= line.Length || line.Data[i] != '<') return false;
  char c = line.Data[i + 1];
  return c == '!' || c == '/' || c == '?' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

void RenderNested(MdCtx* ctx, StrView content, Span firstPrefix, Span restPrefix,
                  StrView contPrefix, Style contStyle, u16 innerWidth, Style innerBase,
                  u32 childListIndent = 0, u32 childListDepth = 0) {
  Array<SpanLine> inner = Array_Make<SpanLine>(ctx->A, 8);
  MdCtx sub = {};
  sub.A = ctx->A;
  sub.Out = &inner;
  sub.Theme = ctx->Theme;
  sub.Base = innerBase;
  sub.Width = innerWidth;
  sub.ListIndent = childListIndent;
  sub.ListDepth = childListDepth;
  sub.Color = ctx->Color;
  RenderBlocks(&sub, content);

  for (u32 i = 0; i < inner.Count; i++) {
    const SpanLine& src = inner.Data[i];
    Span prefix = i == 0 ? firstPrefix : restPrefix;
    Array<Span> spans = Array_Make<Span>(ctx->A, src.Spans.Count + 1);
    if (prefix.Text.Length) Array_Push(&spans, prefix);
    for (u32 j = 0; j < src.Spans.Count; j++) Array_Push(&spans, src.Spans.Data[j]);

    StrView continuation = contPrefix;
    Style continuationStyle = contStyle;
    if (src.HasContinuation && src.Continuation.Text.Length) {
      StrBuf joined = StrBuf_Make(ctx->A, contPrefix.Length + src.Continuation.Text.Length + 1);
      StrBuf_Append(&joined, contPrefix);
      StrBuf_Append(&joined, src.Continuation.Text);
      continuation = StrBuf_View(&joined);
      if (IsBlank(contPrefix)) continuationStyle = src.Continuation.St;
    }
    PushRow(ctx, spans, Span_Decorative(continuation, continuationStyle),
            continuation.Length != 0, src.SkipOnCopy);
  }
}

void WrapSpansToWidth(Arena* a, const Array<Span>* spans, u16 width,
                      Array<Array<Span>>* rows) {
  if (width < 1) width = 1;
  Array<Span> current = Array_Make<Span>(a, 4);
  u32 col = 0;

  for (u32 s = 0; s < spans->Count; s++) {
    Span span = spans->Data[s];
    StrView text = span.Text;
    u32 i = 0;
    while (i < text.Length) {
      bool isSpace = text.Data[i] == ' ';
      u32 start = i;
      while (i < text.Length && (text.Data[i] == ' ') == isSpace) i++;
      StrView token = Slice(text, start, i);

      if (isSpace) {
        if (col == 0 || col >= width) continue;
        u32 room = width - col;
        u32 take = token.Length < room ? token.Length : room;
        if (take == 0) continue;
        Span piece = span;
        piece.Text = Slice(token, 0, take);
        piece.KeepLeading = false;
        piece.Live = false;
        Array_Push(&current, piece);
        col += take;
        continue;
      }

      u32 tokenWidth = TextCellWidth(token);
      if (col > 0 && col + tokenWidth > width) {
        Array_Push(rows, current);
        current = Array_Make<Span>(a, 4);
        col = 0;
      }
      if (col + tokenWidth <= width) {
        Span piece = span;
        piece.Text = token;
        piece.KeepLeading = false;
        Array_Push(&current, piece);
        col += tokenWidth;
        continue;
      }
      u32 j = 0;
      while (j < token.Length) {
        u32 segStart = j;
        u32 segWidth = 0;
        while (j < token.Length) {
          u32 next = j;
          u32 cp = Utf8Decode(token, &next);
          u32 cw = CharCellWidth(cp);
          if (segWidth != 0 && col + segWidth + cw > width) break;
          segWidth += cw;
          j = next;
          if (col + segWidth >= width) break;
        }
        Span piece = span;
        piece.Text = Slice(token, segStart, j);
        piece.KeepLeading = false;
        Array_Push(&current, piece);
        col += segWidth;
        if (j < token.Length) {
          Array_Push(rows, current);
          current = Array_Make<Span>(a, 4);
          col = 0;
        }
      }
    }
  }
  Array_Push(rows, current);
}

u32 SpansWidth(const Array<Span>* spans) {
  u32 total = 0;
  for (u32 i = 0; i < spans->Count; i++) total += TextCellWidth(spans->Data[i].Text);
  return total;
}

void RenderHeading(MdCtx* ctx, u32 level, StrView text) {
  FlushPendingBlank(ctx);
  Color fg = ctx->Theme->Heading;
  u8 attr = ATTR_BOLD;
  if (level == 1) {
    attr = (u8)(ATTR_BOLD | ATTR_UNDERLINE);
  } else if (level == 3) {
    fg = ctx->Theme->Fg;
  } else if (level == 4) {
    fg = ctx->Theme->FgSoft;
  } else if (level >= 5) {
    fg = ctx->Theme->Muted;
    attr = (u8)(ATTR_BOLD | ATTR_ITALIC);
  }
  Style style = Recolour(ctx->Base, ctx->Color, fg, attr);
  Array<Span> spans = Array_Make<Span>(ctx->A, 4);
  InlineInto(ctx, text, style, &spans);
  PushRow(ctx, spans, Span{}, false);
  ctx->PendingBlank = true;
}

enum class CodeLang : u8 {
  None = 0,
  Cpp,
  Rust,
  Go,
  Python,
  Js,
  Shell,
  Json,
  Yaml,
  Sql,
  Diff,
};

struct HighlightState {
  bool InBlockComment;
  char TripleQuote;
};

bool IsIdentStart(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool IsIdentCont(char c) { return IsIdentStart(c) || IsDigit(c); }

bool IsHexDigit(char c) {
  return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

CodeLang DetectCodeLang(StrView info) {
  static const struct {
    const char* Name;
    CodeLang Lang;
  } kAliases[] = {
      {"c", CodeLang::Cpp},            {"h", CodeLang::Cpp},
      {"cc", CodeLang::Cpp},           {"cpp", CodeLang::Cpp},
      {"cxx", CodeLang::Cpp},          {"hpp", CodeLang::Cpp},
      {"hxx", CodeLang::Cpp},          {"c++", CodeLang::Cpp},
      {"objc", CodeLang::Cpp},         {"rs", CodeLang::Rust},
      {"rust", CodeLang::Rust},        {"go", CodeLang::Go},
      {"golang", CodeLang::Go},        {"py", CodeLang::Python},
      {"python", CodeLang::Python},    {"py3", CodeLang::Python},
      {"js", CodeLang::Js},            {"jsx", CodeLang::Js},
      {"ts", CodeLang::Js},            {"tsx", CodeLang::Js},
      {"javascript", CodeLang::Js},    {"typescript", CodeLang::Js},
      {"mjs", CodeLang::Js},           {"cjs", CodeLang::Js},
      {"sh", CodeLang::Shell},         {"bash", CodeLang::Shell},
      {"zsh", CodeLang::Shell},        {"shell", CodeLang::Shell},
      {"ps1", CodeLang::Shell},        {"pwsh", CodeLang::Shell},
      {"powershell", CodeLang::Shell}, {"json", CodeLang::Json},
      {"jsonc", CodeLang::Json},       {"yaml", CodeLang::Yaml},
      {"yml", CodeLang::Yaml},         {"toml", CodeLang::Yaml},
      {"sql", CodeLang::Sql},          {"diff", CodeLang::Diff},
      {"patch", CodeLang::Diff},
  };
  if (!info.Length) return CodeLang::None;
  u32 end = 0;
  while (end < info.Length && !IsSpaceCh(info.Data[end])) end++;
  StrView tok = Slice(info, 0, end);
  for (u32 i = 0; i < sizeof(kAliases) / sizeof(kAliases[0]); i++) {
    if (StrView_EqInsensitiveAscii(tok, SV(kAliases[i].Name))) return kAliases[i].Lang;
  }
  return CodeLang::None;
}

bool MatchWordList(StrView word, const char* const* list, bool caseInsensitive = false) {
  for (u32 i = 0; list[i]; i++) {
    StrView kw = SV(list[i]);
    if (caseInsensitive ? StrView_EqInsensitiveAscii(word, kw) : StrView_Eq(word, kw))
      return true;
  }
  return false;
}

bool IsLangKeyword(CodeLang lang, StrView word) {
  static const char* const kCpp[] = {
      "alignas", "alignof", "auto", "break", "case", "catch", "class", "const",
      "constexpr", "consteval", "continue", "default", "delete", "do", "else", "enum",
      "explicit", "extern", "false", "for", "friend", "goto", "if", "inline",
      "namespace", "new", "noexcept", "nullptr", "operator", "override", "private",
      "protected", "public", "return", "sizeof", "static", "static_assert", "struct",
      "switch", "template", "this", "throw", "true", "try", "typedef", "typename",
      "union", "using", "virtual", "volatile", "while", nullptr};
  static const char* const kRust[] = {
      "as", "async", "await", "break", "const", "continue", "crate", "dyn", "else",
      "enum", "extern", "false", "fn", "for", "if", "impl", "in", "let", "loop",
      "match", "mod", "move", "mut", "pub", "ref", "return", "self", "Self", "static",
      "struct", "super", "trait", "true", "type", "unsafe", "use", "where", "while",
      nullptr};
  static const char* const kGo[] = {
      "break", "case", "chan", "const", "continue", "default", "defer", "else",
      "fallthrough", "false", "for", "func", "go", "goto", "if", "import", "interface",
      "map", "nil", "package", "range", "return", "select", "struct", "switch", "true",
      "type", "var", nullptr};
  static const char* const kPython[] = {
      "and", "as", "assert", "async", "await", "break", "class", "continue", "def",
      "del", "elif", "else", "except", "False", "finally", "for", "from", "global",
      "if", "import", "in", "is", "lambda", "match", "None", "nonlocal", "not", "or",
      "pass", "raise", "return", "True", "try", "while", "with", "yield", nullptr};
  static const char* const kJs[] = {
      "as", "async", "await", "break", "case", "catch", "class", "const", "continue",
      "default", "delete", "do", "else", "enum", "export", "extends", "false",
      "finally", "for", "from", "function", "if", "implements", "import", "in",
      "instanceof", "interface", "let", "new", "null", "of", "private", "protected",
      "public", "readonly", "return", "static", "super", "switch", "this", "throw",
      "true", "try", "type", "typeof", "undefined", "var", "void", "while", "yield",
      nullptr};
  static const char* const kShell[] = {
      "case", "do", "done", "elif", "else", "esac", "export", "fi", "for", "function",
      "if", "in", "local", "return", "set", "then", "unset", "until", "while", nullptr};
  static const char* const kJson[] = {"true", "false", "null", nullptr};
  static const char* const kYaml[] = {"true", "false", "null", "yes", "no", nullptr};
  static const char* const kSql[] = {
      "add", "all", "alter", "and", "as", "asc", "between", "by", "case", "create",
      "delete", "desc", "distinct", "drop", "else", "end", "exists", "false", "from",
      "group", "having", "in", "index", "inner", "insert", "into", "is", "join", "key",
      "left", "like", "limit", "not", "null", "offset", "on", "or", "order", "outer",
      "primary", "replace", "right", "select", "set", "table", "then", "true", "union",
      "unique", "update", "values", "when", "where", nullptr};
  switch (lang) {
    case CodeLang::Cpp: return MatchWordList(word, kCpp);
    case CodeLang::Rust: return MatchWordList(word, kRust);
    case CodeLang::Go: return MatchWordList(word, kGo);
    case CodeLang::Python: return MatchWordList(word, kPython);
    case CodeLang::Js: return MatchWordList(word, kJs);
    case CodeLang::Shell: return MatchWordList(word, kShell);
    case CodeLang::Json: return MatchWordList(word, kJson);
    case CodeLang::Yaml: return MatchWordList(word, kYaml, true);
    case CodeLang::Sql: return MatchWordList(word, kSql, true);
    default: return false;
  }
}

bool IsLangType(CodeLang lang, StrView word) {
  static const char* const kBuiltins[] = {
      "bool", "byte", "char", "double", "error", "f32", "f64", "float", "i8", "i16",
      "i32", "i64", "int", "int8_t", "int16_t", "int32_t", "int64_t", "isize", "long",
      "number", "rune", "short", "signed", "size_t", "str", "string", "u8", "u16",
      "u32", "u64", "uint", "uint8_t", "uint16_t", "uint32_t", "uint64_t", "unsigned",
      "usize", "void", "wchar_t", nullptr};
  if (lang == CodeLang::Shell || lang == CodeLang::Sql || lang == CodeLang::Json) return false;
  if (MatchWordList(word, kBuiltins)) return true;
  if (word.Length >= 2 && word.Data[0] >= 'A' && word.Data[0] <= 'Z') {
    for (u32 i = 1; i < word.Length; i++)
      if (word.Data[i] >= 'a' && word.Data[i] <= 'z') return true;
  }
  return false;
}

void PushCodeSpan(Array<Span>* row, StrView text, Style st) {
  if (!text.Length) return;
  if (row->Count > 1) {
    Span* prev = &row->Data[row->Count - 1];
    if (StyleEq(prev->St, st) && prev->Text.Data + prev->Text.Length == text.Data) {
      prev->Text.Length += text.Length;
      return;
    }
  }
  Array_Push(row, Span{text, st, true});
}

u32 ScanBlockComment(StrView line, u32 i, bool* inComment) {
  while (i + 1 < line.Length && !(line.Data[i] == '*' && line.Data[i + 1] == '/')) i++;
  if (i + 1 < line.Length) {
    *inComment = false;
    return i + 2;
  }
  *inComment = true;
  return line.Length;
}

u32 ScanTripleQuote(StrView line, u32 i, char q, char* active) {
  while (i < line.Length) {
    if (line.Data[i] == '\\' && i + 1 < line.Length) {
      i += 2;
      continue;
    }
    if (i + 2 < line.Length && line.Data[i] == q && line.Data[i + 1] == q &&
        line.Data[i + 2] == q) {
      *active = 0;
      return i + 3;
    }
    i++;
  }
  *active = q;
  return line.Length;
}

u32 ScanQuoted(StrView line, u32 start, bool allowEscape) {
  char q = line.Data[start];
  u32 i = start + 1;
  while (i < line.Length) {
    if (allowEscape && line.Data[i] == '\\' && i + 1 < line.Length) {
      i += 2;
      continue;
    }
    if (line.Data[i] == q) return i + 1;
    i++;
  }
  return i;
}

u32 ScanNumber(StrView line, u32 start) {
  char c = line.Data[start];
  u32 i = start + 1;
  if (c == '0' && i < line.Length && (line.Data[i] == 'x' || line.Data[i] == 'X')) {
    i++;
    while (i < line.Length && (IsHexDigit(line.Data[i]) || line.Data[i] == '_')) i++;
  } else if (c == '0' && i < line.Length && (line.Data[i] == 'b' || line.Data[i] == 'B')) {
    i++;
    while (i < line.Length && (line.Data[i] == '0' || line.Data[i] == '1' || line.Data[i] == '_'))
      i++;
  } else {
    while (i < line.Length && (IsDigit(line.Data[i]) || line.Data[i] == '_' ||
                               (line.Data[i] == '.' && i + 1 < line.Length &&
                                IsDigit(line.Data[i + 1]))))
      i++;
  }
  while (i < line.Length && (line.Data[i] == 'u' || line.Data[i] == 'U' || line.Data[i] == 'l' ||
                             line.Data[i] == 'L' || line.Data[i] == 'f' || line.Data[i] == 'F'))
    i++;
  return i;
}

void HighlightCodeLine(MdCtx* ctx, CodeLang lang, HighlightState* st, StrView line,
                       Style bodyStyle, Array<Span>* row) {
  if (!line.Length) return;
  if (!ctx->Color || lang == CodeLang::None) {
    Array_Push(row, Span{line, bodyStyle, true});
    return;
  }

  Style kwSt = Recolour(ctx->Base, true, ctx->Theme->SyntaxKeyword, ATTR_NONE);
  Style strSt = Recolour(ctx->Base, true, ctx->Theme->SyntaxString, ATTR_NONE);
  Style cmtSt = Recolour(ctx->Base, true, ctx->Theme->SyntaxComment, ATTR_ITALIC);
  Style numSt = Recolour(ctx->Base, true, ctx->Theme->SyntaxNumber, ATTR_NONE);
  Style typeSt = Recolour(ctx->Base, true, ctx->Theme->SyntaxType, ATTR_NONE);
  Style keySt = Recolour(ctx->Base, true, ctx->Theme->SyntaxKey, ATTR_NONE);

  if (lang == CodeLang::Diff) {
    Style lineSt = bodyStyle;
    if (StrView_StartsWith(line, SVL("diff --git ")) || StrView_StartsWith(line, SVL("@@")))
      lineSt = Recolour(ctx->Base, true, ctx->Theme->Muted, ATTR_NONE);
    else if (StrView_StartsWith(line, SVL("+++")) || StrView_StartsWith(line, SVL("---")) ||
             StrView_StartsWith(line, SVL("index ")))
      lineSt = cmtSt;
    else if (line.Data[0] == '+')
      lineSt = Recolour(ctx->Base, true, ctx->Theme->DiffAdd, ATTR_NONE);
    else if (line.Data[0] == '-')
      lineSt = Recolour(ctx->Base, true, ctx->Theme->DiffDel, ATTR_NONE);
    Array_Push(row, Span{line, lineSt, true});
    return;
  }

  bool hasSlashComments = lang == CodeLang::Cpp || lang == CodeLang::Rust ||
                          lang == CodeLang::Go || lang == CodeLang::Js ||
                          lang == CodeLang::Json;
  bool hasBlockComments = hasSlashComments || lang == CodeLang::Sql;
  bool hasHashComments = lang == CodeLang::Python || lang == CodeLang::Shell ||
                         lang == CodeLang::Yaml;
  bool hasDashComments = lang == CodeLang::Sql;

  u32 i = 0;
  if (lang == CodeLang::Yaml) {
    i = LeadingSpaces(line);
    if (i < line.Length && line.Data[i] == '#') {
      Array_Push(row, Span{line, cmtSt, true});
      return;
    }
    if (i > 0) PushCodeSpan(row, Slice(line, 0, i), bodyStyle);
    if (i + 1 < line.Length && line.Data[i] == '-' && IsSpaceCh(line.Data[i + 1])) {
      u32 start = i;
      i += 2;
      while (i < line.Length && IsSpaceCh(line.Data[i])) i++;
      PushCodeSpan(row, Slice(line, start, i), bodyStyle);
    }
    u32 colon = i;
    while (colon < line.Length && line.Data[colon] != ':' && line.Data[colon] != '#') colon++;
    if (colon > i && colon < line.Length && line.Data[colon] == ':' &&
        (colon + 1 == line.Length || IsSpaceCh(line.Data[colon + 1]))) {
      PushCodeSpan(row, Slice(line, i, colon), keySt);
      PushCodeSpan(row, Slice(line, colon, colon + 1), bodyStyle);
      i = colon + 1;
    }
  } else if (!st->InBlockComment && !st->TripleQuote && lang == CodeLang::Cpp) {
    u32 indent = LeadingSpaces(line);
    if (indent < line.Length && line.Data[indent] == '#') {
      if (indent > 0) PushCodeSpan(row, Slice(line, 0, indent), bodyStyle);
      u32 d = indent + 1;
      while (d < line.Length && IsSpaceCh(line.Data[d])) d++;
      while (d < line.Length && IsIdentCont(line.Data[d])) d++;
      PushCodeSpan(row, Slice(line, indent, d), typeSt);
      i = d;
      u32 sp = i;
      while (i < line.Length && IsSpaceCh(line.Data[i])) i++;
      PushCodeSpan(row, Slice(line, sp, i), bodyStyle);
      if (i < line.Length && line.Data[i] == '<') {
        u32 start = i++;
        while (i < line.Length && line.Data[i] != '>') i++;
        if (i < line.Length) i++;
        PushCodeSpan(row, Slice(line, start, i), strSt);
      }
    }
  }

  while (i < line.Length) {
    if (st->InBlockComment) {
      u32 end = ScanBlockComment(line, i, &st->InBlockComment);
      PushCodeSpan(row, Slice(line, i, end), cmtSt);
      i = end;
      continue;
    }

    if (st->TripleQuote) {
      u32 end = ScanTripleQuote(line, i, st->TripleQuote, &st->TripleQuote);
      PushCodeSpan(row, Slice(line, i, end), strSt);
      i = end;
      continue;
    }

    char c = line.Data[i];

    if ((hasSlashComments && c == '/' && i + 1 < line.Length && line.Data[i + 1] == '/') ||
        (hasDashComments && c == '-' && i + 1 < line.Length && line.Data[i + 1] == '-') ||
        (hasHashComments && c == '#' &&
         (lang == CodeLang::Python || i == 0 || IsSpaceCh(line.Data[i - 1])))) {
      PushCodeSpan(row, Slice(line, i, line.Length), cmtSt);
      break;
    }
    if (hasBlockComments && c == '/' && i + 1 < line.Length && line.Data[i + 1] == '*') {
      u32 end = ScanBlockComment(line, i + 2, &st->InBlockComment);
      PushCodeSpan(row, Slice(line, i, end), cmtSt);
      i = end;
      continue;
    }

    if (lang == CodeLang::Python && (c == '"' || c == '\'') && i + 2 < line.Length &&
        line.Data[i + 1] == c && line.Data[i + 2] == c) {
      u32 end = ScanTripleQuote(line, i + 3, c, &st->TripleQuote);
      PushCodeSpan(row, Slice(line, i, end), strSt);
      i = end;
      continue;
    }

    if (c == '"' || (c == '\'' && lang != CodeLang::Json && lang != CodeLang::Rust) ||
        (c == '`' && (lang == CodeLang::Js || lang == CodeLang::Go))) {
      bool allowEscape = c != '`' && !(lang == CodeLang::Yaml && c == '\'');
      u32 end = ScanQuoted(line, i, allowEscape);
      Style tokenSt = strSt;
      if (lang == CodeLang::Json && c == '"') {
        u32 look = end;
        while (look < line.Length && IsSpaceCh(line.Data[look])) look++;
        if (look < line.Length && line.Data[look] == ':') tokenSt = keySt;
      }
      PushCodeSpan(row, Slice(line, i, end), tokenSt);
      i = end;
      continue;
    }

    if (lang == CodeLang::Rust && c == '\'' && i + 1 < line.Length) {
      u32 end = i + 1 + (line.Data[i + 1] == '\\' && i + 2 < line.Length ? 2 : 1);
      if (end < line.Length && line.Data[end] == '\'') {
        PushCodeSpan(row, Slice(line, i, end + 1), strSt);
        i = end + 1;
        continue;
      }
    }

    if (lang == CodeLang::Shell && c == '$' && i + 1 < line.Length) {
      u32 start = i++;
      if (line.Data[i] == '{') {
        while (++i < line.Length && line.Data[i] != '}') {}
        if (i < line.Length) i++;
      } else {
        while (i < line.Length && IsIdentCont(line.Data[i])) i++;
      }
      PushCodeSpan(row, Slice(line, start, i), keySt);
      continue;
    }

    if (IsDigit(c) && (i == 0 || !IsIdentCont(line.Data[i - 1]))) {
      u32 end = ScanNumber(line, i);
      PushCodeSpan(row, Slice(line, i, end), numSt);
      i = end;
      continue;
    }

    if (IsIdentStart(c)) {
      u32 start = i++;
      while (i < line.Length && IsIdentCont(line.Data[i])) i++;
      StrView word = Slice(line, start, i);
      Style tokenSt = IsLangKeyword(lang, word) ? kwSt
                      : IsLangType(lang, word)  ? typeSt
                                                : bodyStyle;
      PushCodeSpan(row, word, tokenSt);
      continue;
    }

    PushCodeSpan(row, Slice(line, i, i + 1), bodyStyle);
    i++;
  }
}

void RenderCodeBlock(MdCtx* ctx, StrView info, const StrView* bodyLines, u32 bodyCount,
                     u32 stripIndent) {
  FlushPendingBlank(ctx);
  Style bar = Recolour(ctx->Base, ctx->Color, ctx->Theme->CodeBar, ATTR_NONE);
  Style body = Recolour(ctx->Base, ctx->Color, ctx->Theme->CodeBlock, ATTR_NONE);
  Span barSpan = Span_Decorative(SVL("\xe2\x94\x82 "), bar);
  CodeLang lang = DetectCodeLang(info);
  HighlightState hl = {};

  if (info.Length) {
    Array<Span> head = Array_Make<Span>(ctx->A, 2);
    Array_Push(&head, barSpan);
    Array_Push(&head, Span_Decorative(
                          info, Recolour(ctx->Base, ctx->Color, ctx->Theme->LinkUrl, ATTR_ITALIC),
                          false));
    PushRow(ctx, head, barSpan, true, true);
  }

  for (u32 i = 0; i < bodyCount; i++) {
    StrView line = bodyLines[i];
    u32 strip = LeadingSpaces(line);
    if (strip > stripIndent) strip = stripIndent;
    Array<Span> row = Array_Make<Span>(ctx->A, 4);
    Array_Push(&row, barSpan);
    StrView content = Slice(line, strip, line.Length);
    HighlightCodeLine(ctx, lang, &hl, content, body, &row);
    PushRow(ctx, row, barSpan, true);
  }

  if (!info.Length && bodyCount == 0) {
    Array<Span> empty = Array_Make<Span>(ctx->A, 1);
    Array_Push(&empty, barSpan);
    PushRow(ctx, empty, barSpan, true, true);
  }
  ctx->PendingBlank = true;
}

void RenderHorizontalRule(MdCtx* ctx) {
  FlushPendingBlank(ctx);
  u32 width = ctx->Width < 80 ? ctx->Width : 80u;
  if (width < 1) width = 1;
  Array<Span> spans = Array_Make<Span>(ctx->A, 1);
  Array_Push(&spans,
             Span_Decorative(Repeat(ctx->A, SVL("\xe2\x94\x80"), width),
                             Recolour(ctx->Base, ctx->Color, ctx->Theme->Rule, ATTR_NONE), false));
  PushRow(ctx, spans, Span{}, false, true);
  ctx->PendingBlank = true;
}

void PushInlineRows(MdCtx* ctx, StrView text, Style base) {
  if (text.Length == 0) return;
  Array<Span> spans = Array_Make<Span>(ctx->A, 8);
  InlineInto(ctx, text, base, &spans);

  Array<Span> row = Array_Make<Span>(ctx->A, 8);
  for (u32 i = 0; i < spans.Count; i++) {
    Span sp = spans.Data[i];
    u32 start = 0;
    for (u32 j = 0; j < sp.Text.Length; j++) {
      if (sp.Text.Data[j] != '\n') continue;
      if (j > start) {
        Span piece = sp;
        piece.Text = Slice(sp.Text, start, j);
        Array_Push(&row, piece);
      }
      PushRow(ctx, row, Span{}, false);
      row = Array_Make<Span>(ctx->A, 8);
      start = j + 1;
    }
    if (start < sp.Text.Length) {
      Span piece = sp;
      piece.Text = Slice(sp.Text, start, sp.Text.Length);
      Array_Push(&row, piece);
    }
  }
  PushRow(ctx, row, Span{}, false);
}

void RenderParagraphText(MdCtx* ctx, StrView text) { PushInlineRows(ctx, text, ctx->Base); }

const u32 kMaxColumnWeight = 30;

void SplitTableRow(Arena* a, StrView line, u32 columns, Array<StrView>* cells) {
  StrView s = StripTableEdges(line);
  u32 pos = 0;
  while (cells->Count < columns) {
    StrBuf cell = StrBuf_Make(a, 32);
    if (!NextTableCell(s, &pos, &cell)) break;
    Array_Push(cells, TrimAscii(StrBuf_View(&cell)));
  }
  while (cells->Count < columns) Array_Push(cells, StrView{"", 0});
}

u32 LongestWordInSpans(const Array<Span>* spans) {
  u32 best = 0;
  u32 cur = 0;
  for (u32 s = 0; s < spans->Count; s++) {
    StrView text = spans->Data[s].Text;
    u32 i = 0;
    while (i < text.Length) {
      if (IsSpaceCh(text.Data[i])) {
        if (cur > best) best = cur;
        cur = 0;
        i++;
        continue;
      }
      u32 next = i;
      u32 cp = Utf8Decode(text, &next);
      cur += CharCellWidth(cp);
      i = next;
    }
  }
  if (cur > best) best = cur;
  return best;
}

void RenderTable(MdCtx* ctx, const StrView* lines, u32 lineCount, u32 columns) {
  FlushPendingBlank(ctx);
  Style border = Recolour(ctx->Base, ctx->Color, ctx->Theme->Rule, ATTR_NONE);

  Array<TableAlign> aligns = Array_Make<TableAlign>(ctx->A, columns);
  u32 parsedCols = 0;
  ParseTableDelimiter(lines[1], &parsedCols, &aligns);
  while (aligns.Count < columns) Array_Push(&aligns, TableAlign::Left);

  u32 rowCount = lineCount - 1;
  Array<Array<StrView>> rows = Array_Make<Array<StrView>>(ctx->A, rowCount);
  for (u32 i = 0; i < lineCount; i++) {
    if (i == 1) continue;
    Array<StrView> cells = Array_Make<StrView>(ctx->A, columns);
    SplitTableRow(ctx->A, lines[i], columns, &cells);
    Array_Push(&rows, cells);
  }

  u32* natural = ArenaPushArray(ctx->A, u32, columns);
  u32* weight = ArenaPushArray(ctx->A, u32, columns);
  for (u32 c = 0; c < columns; c++) {
    natural[c] = 0;
    weight[c] = 1;
  }

  Array<Array<Array<Span>>> cellSpans = Array_Make<Array<Array<Span>>>(ctx->A, rows.Count);
  for (u32 r = 0; r < rows.Count; r++) {
    Style cellBase = ctx->Base;
    if (r == 0) cellBase.Attr = (u8)(cellBase.Attr | ATTR_BOLD);
    Array<Array<Span>> rowSpans = Array_Make<Array<Span>>(ctx->A, columns);
    for (u32 c = 0; c < columns; c++) {
      Array<Span> spans = Array_Make<Span>(ctx->A, 4);
      InlineInto(ctx, rows.Data[r].Data[c], cellBase, &spans);
      u32 w = SpansWidth(&spans);
      if (w > natural[c]) natural[c] = w;
      u32 word = LongestWordInSpans(&spans);
      if (word > kMaxColumnWeight) word = kMaxColumnWeight;
      if (word > weight[c]) weight[c] = word;
      Array_Push(&rowSpans, spans);
    }
    Array_Push(&cellSpans, rowSpans);
  }

  u32 overhead = columns * 3 + 1;
  u32 naturalTotal = overhead;
  for (u32 c = 0; c < columns; c++) naturalTotal += natural[c] ? natural[c] : 1;

  u32* width = ArenaPushArray(ctx->A, u32, columns);
  if (naturalTotal <= ctx->Width) {
    for (u32 c = 0; c < columns; c++) width[c] = natural[c] ? natural[c] : 1;
  } else if (ctx->Width <= overhead || ctx->Width - overhead < columns) {
    for (u32 i = 0; i < lineCount; i++) RenderParagraphText(ctx, TrimAscii(lines[i]));
    ctx->PendingBlank = true;
    return;
  } else {
    u32 available = ctx->Width - overhead;
    u32 extra = available - columns;
    u32 weightTotal = 0;
    for (u32 c = 0; c < columns; c++) weightTotal += weight[c];
    u32 assigned = 0;
    for (u32 c = 0; c < columns; c++) {
      u32 nat = natural[c] ? natural[c] : 1;
      u32 share = 1 + (weightTotal ? (extra * weight[c]) / weightTotal : extra / columns);
      if (share > nat) share = nat;
      width[c] = share;
      assigned += share;
    }
    for (u32 c = 0; c < columns && assigned < available; c++) {
      while (assigned < available && width[c] < natural[c]) {
        width[c]++;
        assigned++;
      }
    }
  }

  StrView dash = SVL("\xe2\x94\x80");
  struct Rule {
    const char* Left;
    const char* Mid;
    const char* Right;
  };
  const Rule kTop = {"\xe2\x94\x8c", "\xe2\x94\xac", "\xe2\x94\x90"};
  const Rule kSep = {"\xe2\x94\x9c", "\xe2\x94\xbc", "\xe2\x94\xa4"};
  const Rule kBottom = {"\xe2\x94\x94", "\xe2\x94\xb4", "\xe2\x94\x98"};

  auto pushRule = [&](const Rule& rule) {
    StrBuf line = StrBuf_Make(ctx->A, ctx->Width + 16);
    StrBuf_AppendCStr(&line, rule.Left);
    for (u32 c = 0; c < columns; c++) {
      if (c) StrBuf_AppendCStr(&line, rule.Mid);
      StrBuf_Append(&line, Repeat(ctx->A, dash, width[c] + 2));
    }
    StrBuf_AppendCStr(&line, rule.Right);
    Array<Span> spans = Array_Make<Span>(ctx->A, 1);
    Array_Push(&spans, Span_Decorative(StrBuf_View(&line), border));
    PushRow(ctx, spans, Span{}, false, true);
  };

  pushRule(kTop);
  for (u32 r = 0; r < rows.Count; r++) {
    bool header = r == 0;
    Style cellBase = ctx->Base;
    if (header) cellBase.Attr = (u8)(cellBase.Attr | ATTR_BOLD);

    Array<Array<Array<Span>>> wrapped = Array_Make<Array<Array<Span>>>(ctx->A, columns);
    u32 height = 1;
    for (u32 c = 0; c < columns; c++) {
      Array<Array<Span>> cellRows = Array_Make<Array<Span>>(ctx->A, 1);
      WrapSpansToWidth(ctx->A, &cellSpans.Data[r].Data[c], (u16)width[c], &cellRows);
      Array_Push(&wrapped, cellRows);
      if (cellRows.Count > height) height = cellRows.Count;
    }

    for (u32 line = 0; line < height; line++) {
      Array<Span> spans = Array_Make<Span>(ctx->A, columns * 6 + 2);
      Array_Push(&spans, Span_Decorative(SVL("\xe2\x94\x82 "), border));
      for (u32 c = 0; c < columns; c++) {
        if (c) {
          Array_Push(&spans, Span_Decorative(SVL(" "), border));
          Array_Push(&spans, Span{SVL("\xe2\x94\x82"), border, true, false, SpanRole::TabSeparator});
          Array_Push(&spans, Span_Decorative(SVL(" "), border));
        }
        u32 used = 0;
        Array<Span>* cellRow = line < wrapped.Data[c].Count ? &wrapped.Data[c].Data[line] : nullptr;
        if (cellRow) used = SpansWidth(cellRow);
        u32 padTotal = used < width[c] ? width[c] - used : 0;
        u32 padLeft = 0;
        if (aligns.Data[c] == TableAlign::Right) padLeft = padTotal;
        else if (aligns.Data[c] == TableAlign::Center) padLeft = padTotal / 2;
        u32 padRight = padTotal - padLeft;

        if (padLeft) Array_Push(&spans, Span_Decorative(SpacesOf(ctx->A, padLeft), cellBase));
        if (cellRow) {
          for (u32 k = 0; k < cellRow->Count; k++) {
            Span sp = cellRow->Data[k];
            sp.KeepLeading = true;
            Array_Push(&spans, sp);
          }
        }
        if (padRight) Array_Push(&spans, Span_Decorative(SpacesOf(ctx->A, padRight), cellBase));
      }
      Array_Push(&spans, Span_Decorative(SVL(" \xe2\x94\x82"), border));
      PushRow(ctx, spans, Span{}, false);
    }
    if (header) pushRule(kSep);
  }
  pushRule(kBottom);
  ctx->PendingBlank = true;
}

bool IsItemContinuation(StrView line, u32 contentCol) {
  if (IsBlank(line)) return true;
  return LeadingSpaces(line) >= contentCol;
}

void RenderList(MdCtx* ctx, const Array<StrView>* lines, u32* index);

void RenderListItem(MdCtx* ctx, const Array<StrView>* lines, u32* index, const ListMarker& marker,
                    u32 displayNumber, bool ordered) {
  StrBuf content = StrBuf_Make(ctx->A, 128);
  StrView first = lines->Data[*index];
  u32 contentStart = marker.ContentCol;
  if (marker.Task) {
    StrView rest = Slice(first, contentStart, first.Length);
    u32 skip = 3;
    while (skip < rest.Length && IsSpaceCh(rest.Data[skip])) skip++;
    contentStart += skip;
  }
  StrView firstContent = Slice(first, contentStart, first.Length);
  StrBuf_Append(&content, firstContent);
  (*index)++;

  bool inFence = false;
  FenceInfo openFence = {};
  if (ParseFence(firstContent, &openFence, 0xffffffffu)) inFence = true;

  u32 pendingBlanks = 0;
  while (*index < lines->Count) {
    StrView line = lines->Data[*index];
    if (inFence) {
      while (pendingBlanks) {
        StrBuf_AppendChar(&content, '\n');
        pendingBlanks--;
      }
      StrBuf_AppendChar(&content, '\n');
      u32 strip = LeadingSpaces(line);
      if (strip > marker.ContentCol) strip = marker.ContentCol;
      StrView stripped = Slice(line, strip, line.Length);
      StrBuf_Append(&content, stripped);
      if (IsFenceClose(stripped, openFence) || IsFenceClose(line, openFence)) inFence = false;
      (*index)++;
      continue;
    }
    if (IsBlank(line)) {
      u32 look = *index;
      while (look < lines->Count && IsBlank(lines->Data[look])) look++;
      if (look >= lines->Count || LeadingSpaces(lines->Data[look]) < marker.ContentCol) break;
      pendingBlanks++;
      (*index)++;
      continue;
    }
    ListMarker next;
    bool startsItem = ParseListMarker(line, &next);
    if (startsItem && next.Indent < marker.ContentCol) break;
    FenceInfo probeFence = {};
    bool startsFence = ParseFence(line, &probeFence);
    if (!IsItemContinuation(line, marker.ContentCol) &&
        (startsItem || IsHorizontalRule(line) || startsFence))
      break;
    if (LeadingSpaces(line) < marker.ContentCol && pendingBlanks) break;

    while (pendingBlanks) {
      StrBuf_AppendChar(&content, '\n');
      pendingBlanks--;
    }
    StrBuf_AppendChar(&content, '\n');
    u32 strip = LeadingSpaces(line);
    if (strip > marker.ContentCol) strip = marker.ContentCol;
    StrView stripped = Slice(line, strip, line.Length);
    if (ParseFence(stripped, &openFence, 0xffffffffu)) inFence = true;
    StrBuf_Append(&content, stripped);
    (*index)++;
  }

  StrBuf label = StrBuf_Make(ctx->A, 24);
  StrBuf_Append(&label, SpacesOf(ctx->A, ctx->ListIndent));
  if (ordered) {
    StrBuf_AppendU64(&label, displayNumber);
    StrBuf_AppendChar(&label, marker.Delim == ')' ? ')' : '.');
    StrBuf_AppendChar(&label, ' ');
    if (marker.Task)
      StrBuf_AppendCStr(&label, marker.Checked ? "\xe2\x9c\x93 " : "\xe2\x98\x90 ");
  } else if (marker.Task) {
    StrBuf_AppendCStr(&label, marker.Checked ? "\xe2\x9c\x93 " : "\xe2\x98\x90 ");
  } else {
    const char* glyph = ctx->ListDepth == 0   ? "\xe2\x80\x93 "
                        : ctx->ListDepth == 1 ? "\xe2\x97\xa6 "
                                              : "\xe2\x96\xaa ";
    StrBuf_AppendCStr(&label, glyph);
  }

  StrView markerText = StrBuf_View(&label);
  u32 markerWidth = TextCellWidth(markerText);
  u32 ownWidth = markerWidth - ctx->ListIndent;
  u32 childIndent = ownWidth < 4 ? 4 - ownWidth : 0;
  Color bulletFg = (marker.Task && marker.Checked) ? ctx->Theme->Ok : ctx->Theme->Muted;
  Style bullet = Recolour(ctx->Base, ctx->Color, bulletFg, ATTR_NONE);
  StrView pad = SpacesOf(ctx->A, markerWidth);
  u16 innerWidth = ctx->Width > markerWidth ? (u16)(ctx->Width - markerWidth) : (u16)1;

  RenderNested(ctx, StrBuf_View(&content), Span{markerText, bullet, true},
               Span_Decorative(pad, ctx->Base), pad, ctx->Base, innerWidth,
               ctx->Base, childIndent, ctx->ListDepth + 1);
}

void RenderList(MdCtx* ctx, const Array<StrView>* lines, u32* index) {
  FlushPendingBlank(ctx);
  ListMarker first;
  if (!ParseListMarker(lines->Data[*index], &first)) return;
  bool ordered = first.Ordered;
  u32 number = ordered ? first.Number : 0;
  u32 baseIndent = first.Indent;

  bool loose = false;
  bool firstItem = true;
  while (*index < lines->Count) {
    StrView line = lines->Data[*index];
    if (IsBlank(line)) {
      u32 look = *index;
      while (look < lines->Count && IsBlank(lines->Data[look])) look++;
      ListMarker peek;
      if (look >= lines->Count || !ParseListMarker(lines->Data[look], &peek) ||
          peek.Indent != baseIndent || peek.Ordered != ordered) {
        break;
      }
      loose = true;
      *index = look;
      continue;
    }
    ListMarker marker;
    if (!ParseListMarker(line, &marker) || marker.Indent != baseIndent ||
        marker.Ordered != ordered) {
      break;
    }
    if (!firstItem && loose) PushBlankRow(ctx);
    RenderListItem(ctx, lines, index, marker, number, ordered);
    if (ordered) number++;
    firstItem = false;
  }
  ctx->PendingBlank = true;
}

bool IsQuoteLine(StrView line) {
  u32 i = LeadingSpaces(line);
  return i <= 3 && i < line.Length && line.Data[i] == '>';
}

void RenderQuote(MdCtx* ctx, const Array<StrView>* lines, u32* index) {
  FlushPendingBlank(ctx);
  StrBuf content = StrBuf_Make(ctx->A, 128);
  bool first = true;
  while (*index < lines->Count) {
    StrView line = lines->Data[*index];
    if (IsQuoteLine(line)) {
      u32 i = LeadingSpaces(line) + 1;
      if (i < line.Length && line.Data[i] == ' ') i++;
      if (!first) StrBuf_AppendChar(&content, '\n');
      StrBuf_Append(&content, Slice(line, i, line.Length));
      first = false;
      (*index)++;
      continue;
    }
    if (!first && !IsBlank(line) && !IsHorizontalRule(line)) {
      ListMarker ignored;
      FenceInfo fence;
      u32 level;
      StrView text;
      if (!ParseListMarker(line, &ignored) && !ParseFence(line, &fence) &&
          !ParseAtxHeading(line, &level, &text)) {
        StrBuf_AppendChar(&content, '\n');
        StrBuf_Append(&content, line);
        (*index)++;
        continue;
      }
    }
    break;
  }

  Style borderStyle = Recolour(ctx->Base, ctx->Color, ctx->Theme->Faint, ATTR_NONE);
  Style quoteBase = Recolour(ctx->Base, ctx->Color, ctx->Theme->Quote, ATTR_ITALIC);
  StrView bar = SVL("\xe2\x94\x82 ");
  u16 innerWidth = ctx->Width > 2 ? (u16)(ctx->Width - 2) : (u16)1;
  Span barSpan = Span_Decorative(bar, borderStyle);
  RenderNested(ctx, StrBuf_View(&content), barSpan, barSpan, bar, borderStyle, innerWidth,
               quoteBase);
  ctx->PendingBlank = true;
}

bool IsTableStart(const Array<StrView>* lines, u32 index, u32* columns) {
  if (index + 1 >= lines->Count) return false;
  StrView header = lines->Data[index];
  if (LeadingSpaces(header) > 3) return false;
  u32 headerCells = CountTableCells(header);
  if (headerCells < 2) return false;
  bool hasPipe = false;
  for (u32 i = 0; i < header.Length; i++)
    if (header.Data[i] == '|') hasPipe = true;
  if (!hasPipe) return false;
  u32 delimCells = 0;
  if (!IsTableDelimiter(lines->Data[index + 1], &delimCells)) return false;
  if (delimCells != headerCells) return false;
  *columns = headerCells;
  return true;
}

bool StartsNewBlock(const Array<StrView>* lines, u32 index) {
  StrView line = lines->Data[index];
  FenceInfo fence;
  ListMarker marker;
  u32 level;
  StrView text;
  u32 columns;
  if (ParseFence(line, &fence)) return true;
  if (ParseAtxHeading(line, &level, &text)) return true;
  if (IsHorizontalRule(line)) return true;
  if (IsQuoteLine(line)) return true;
  if (ParseListMarker(line, &marker)) return true;
  if (IsHtmlBlockStart(line)) return true;
  if (IsTableStart(lines, index, &columns)) return true;
  return false;
}

bool HasHardBreak(StrView line, StrView* trimmed) {
  if (line.Length >= 1 && line.Data[line.Length - 1] == '\\') {
    *trimmed = Slice(line, 0, line.Length - 1);
    return true;
  }
  u32 spaces = 0;
  while (spaces < line.Length && line.Data[line.Length - 1 - spaces] == ' ') spaces++;
  if (spaces >= 2) {
    *trimmed = Slice(line, 0, line.Length - spaces);
    return true;
  }
  return false;
}

void RenderParagraph(MdCtx* ctx, const Array<StrView>* lines, u32* index) {
  Array<StrView> collected = Array_Make<StrView>(ctx->A, 4);
  u32 setext = 0;

  while (*index < lines->Count) {
    StrView line = lines->Data[*index];
    if (IsBlank(line)) break;
    if (collected.Count) {
      u32 level = SetextLevel(line);
      if (level) {
        setext = level;
        (*index)++;
        break;
      }
      if (StartsNewBlock(lines, *index)) break;
    }
    Array_Push(&collected, line);
    (*index)++;
  }
  if (collected.Count == 0) return;

  if (setext) {
    StrBuf joined = StrBuf_Make(ctx->A, 128);
    for (u32 i = 0; i < collected.Count; i++) {
      if (i) StrBuf_AppendChar(&joined, ' ');
      StrBuf_Append(&joined, TrimAscii(collected.Data[i]));
    }
    RenderHeading(ctx, setext, StrBuf_View(&joined));
    return;
  }

  FlushPendingBlank(ctx);
  StrBuf joined = StrBuf_Make(ctx->A, 128);
  for (u32 i = 0; i < collected.Count; i++) {
    StrView line = collected.Data[i];
    StrView beforeBreak;
    if (HasHardBreak(line, &beforeBreak)) line = beforeBreak;
    if (i) StrBuf_AppendChar(&joined, '\n');
    StrBuf_Append(&joined, TrimAscii(line));
  }
  RenderParagraphText(ctx, StrBuf_View(&joined));
  ctx->PendingBlank = !(*index < lines->Count && StartsNewBlock(lines, *index) &&
                        [&] {
                          ListMarker marker;
                          return ParseListMarker(lines->Data[*index], &marker);
                        }());
}

void RenderFencedCode(MdCtx* ctx, const Array<StrView>* lines, u32* index, u32 maxIndent = 3) {
  FenceInfo fence;
  ParseFence(lines->Data[*index], &fence, maxIndent);
  (*index)++;
  u32 start = *index;
  while (*index < lines->Count && !IsFenceClose(lines->Data[*index], fence)) (*index)++;
  u32 count = *index - start;
  if (*index < lines->Count) (*index)++;
  RenderCodeBlock(ctx, fence.Info, lines->Data + start, count, fence.Indent);
}

void RenderIndentedCode(MdCtx* ctx, const Array<StrView>* lines, u32* index) {
  u32 start = *index;
  u32 end = *index;
  while (*index < lines->Count) {
    StrView line = lines->Data[*index];
    if (IsBlank(line)) {
      (*index)++;
      continue;
    }
    if (LeadingSpaces(line) < 4) break;
    (*index)++;
    end = *index;
  }
  *index = end;
  RenderCodeBlock(ctx, StrView{"", 0}, lines->Data + start, end - start, 4);
}

void RenderHtmlBlock(MdCtx* ctx, const Array<StrView>* lines, u32* index) {
  FlushPendingBlank(ctx);
  while (*index < lines->Count && !IsBlank(lines->Data[*index])) {
    PushTextRow(ctx, lines->Data[*index], ctx->Base, StrView{"", 0});
    (*index)++;
  }
  ctx->PendingBlank = true;
}

void RenderTableBlock(MdCtx* ctx, const Array<StrView>* lines, u32* index, u32 columns) {
  u32 start = *index;
  *index += 2;
  while (*index < lines->Count) {
    StrView line = lines->Data[*index];
    if (IsBlank(line)) break;
    bool hasPipe = false;
    for (u32 i = 0; i < line.Length; i++)
      if (line.Data[i] == '|') hasPipe = true;
    if (!hasPipe) break;
    (*index)++;
  }
  RenderTable(ctx, lines->Data + start, *index - start, columns);
}

void RenderBlocks(MdCtx* ctx, StrView md) {
  Array<StrView> lines = Array_Make<StrView>(ctx->A, 16);
  u32 i = 0;
  while (i <= md.Length) {
    u32 start = i;
    while (i < md.Length && md.Data[i] != '\n') i++;
    u32 end = i;
    if (end > start && md.Data[end - 1] == '\r') end--;
    Array_Push(&lines, Slice(md, start, end));
    if (i >= md.Length) break;
    i++;
  }
  if (lines.Count && md.Length && md.Data[md.Length - 1] == '\n' &&
      lines.Data[lines.Count - 1].Length == 0) {
    lines.Count--;
  }

  u32 index = 0;
  while (index < lines.Count) {
    StrView line = lines.Data[index];
    if (IsBlank(line)) {
      ctx->PendingBlank = true;
      index++;
      continue;
    }

    FenceInfo fence;
    if (ParseFence(line, &fence)) {
      RenderFencedCode(ctx, &lines, &index);
      continue;
    }
    u32 level;
    StrView text;
    if (ParseAtxHeading(line, &level, &text)) {
      RenderHeading(ctx, level, text);
      index++;
      continue;
    }
    if (IsHorizontalRule(line)) {
      RenderHorizontalRule(ctx);
      index++;
      continue;
    }
    if (IsQuoteLine(line)) {
      RenderQuote(ctx, &lines, &index);
      continue;
    }
    ListMarker marker;
    if (ParseListMarker(line, &marker)) {
      RenderList(ctx, &lines, &index);
      continue;
    }
    u32 columns;
    if (IsTableStart(&lines, index, &columns)) {
      RenderTableBlock(ctx, &lines, &index, columns);
      continue;
    }
    if (LeadingSpaces(line) >= 4) {
      if (ParseFence(line, &fence, 0xffffffffu)) {
        RenderFencedCode(ctx, &lines, &index, 0xffffffffu);
        continue;
      }
      RenderIndentedCode(ctx, &lines, &index);
      continue;
    }
    if (IsHtmlBlockStart(line)) {
      RenderHtmlBlock(ctx, &lines, &index);
      continue;
    }
    RenderParagraph(ctx, &lines, &index);
  }
}

bool NextLine(StrView text, u32* cursor, u32* outStart, StrView* outLine, bool* outHasNewline) {
  if (*cursor > text.Length) return false;
  u32 start = *cursor;
  u32 i = start;
  while (i < text.Length && text.Data[i] != '\n') i++;
  bool hasNewline = i < text.Length;
  u32 end = i;
  if (end > start && text.Data[end - 1] == '\r') end--;
  *outStart = start;
  *outLine = Slice(text, start, end);
  *outHasNewline = hasNewline;
  *cursor = hasNewline ? i + 1 : text.Length + 1;
  return true;
}

StrView StripListPrefixesForFence(StrView line, u32* outExtraIndent = nullptr) {
  u32 extra = 0;
  for (;;) {
    ListMarker marker;
    if (!ParseListMarker(line, &marker)) break;
    extra += marker.ContentCol;
    line = Slice(line, marker.ContentCol, line.Length);
  }
  if (outExtraIndent) *outExtraIndent = extra;
  return line;
}

struct FenceTrackState {
  bool Open;
  FenceInfo Fence;
  u32 QuoteDepth;
};

void ResetClosedQuoteFence(FenceTrackState* state, StrView line, StrView* outUnquoted,
                           u32* outQuoteDepth) {
  u32 quoteDepth = 0;
  StrView unquoted = StripQuotePrefixes(line, &quoteDepth);
  if (state->Open && quoteDepth < state->QuoteDepth) state->Open = false;
  *outUnquoted = unquoted;
  *outQuoteDepth = quoteDepth;
}

bool AdvanceFenceState(FenceTrackState* state, StrView unquoted, u32 quoteDepth) {
  if (!state->Open) {
    u32 listIndent = 0;
    StrView body = StripListPrefixesForFence(unquoted, &listIndent);
    FenceInfo info;
    if (ParseFence(body, &info, 0xffffffffu)) {
      info.Indent += listIndent;
      state->Open = true;
      state->Fence = info;
      state->QuoteDepth = quoteDepth;
      return true;
    }
    return false;
  }
  if (IsFenceClose(unquoted, state->Fence)) state->Open = false;
  return false;
}

bool IsPartialFenceLine(StrView line, char* outChar, u32* outRun) {
  StrView s = StripListPrefixesForFence(StripQuotePrefixes(line));
  u32 byteOffset = 0;
  LeadingIndent(s, &byteOffset);
  if (byteOffset >= s.Length) return false;
  char c = s.Data[byteOffset];
  if (c != '`' && c != '~') return false;
  u32 run = RunLength(s, byteOffset, c);
  if (byteOffset + run != s.Length) return false;
  *outChar = c;
  *outRun = run;
  return true;
}

StrView TrimPartialStreamTail(StrView md) {
  if (!md.Length) return md;
  FenceTrackState state = {};
  bool openedOnLastLine = false;
  u32 lastLineStart = 0;
  bool lastLineHasNewline = false;
  u32 cursor = 0;
  u32 start = 0;
  StrView line = {};
  bool hasNewline = false;
  while (NextLine(md, &cursor, &start, &line, &hasNewline)) {
    StrView unquoted = {};
    u32 quoteDepth = 0;
    ResetClosedQuoteFence(&state, line, &unquoted, &quoteDepth);
    lastLineStart = start;
    lastLineHasNewline = hasNewline;
    openedOnLastLine = AdvanceFenceState(&state, unquoted, quoteDepth);
    if (!hasNewline) break;
  }

  StrView last = Slice(md, lastLineStart, md.Length);
  if (last.Length && last.Data[last.Length - 1] == '\r') last.Length--;
  if (last.Length == 0) return md;

  char ch = 0;
  u32 run = 0;
  bool partialFence = IsPartialFenceLine(last, &ch, &run);
  bool dropTail = false;
  if (state.Open) {
    dropTail = (openedOnLastLine && !lastLineHasNewline) ||
               (partialFence && ch == state.Fence.Char && run < state.Fence.Length);
  } else {
    dropTail = !lastLineHasNewline && partialFence && run < 3;
  }
  if (!dropTail) return md;
  u32 cut = lastLineStart;
  if (cut > 0 && md.Data[cut - 1] == '\n') cut--;
  return Slice(md, 0, cut);
}

StrView NormalizeTabs(Arena* a, StrView md) {
  bool hasTab = false;
  for (u32 i = 0; i < md.Length; i++)
    if (md.Data[i] == '\t') hasTab = true;
  if (!hasTab) return md;
  StrBuf out = StrBuf_Make(a, md.Length + 32);
  for (u32 i = 0; i < md.Length; i++) {
    if (md.Data[i] == '\t') StrBuf_AppendCStr(&out, "   ");
    else StrBuf_AppendChar(&out, md.Data[i]);
  }
  return StrBuf_View(&out);
}

}

u32 Markdown_FindStableSplit(StrView md, u32 fromOffset) {
  if (fromOffset >= md.Length) return fromOffset;
  FenceTrackState state = {};
  bool sawNonBlank = false;
  bool sawBlankAfterContent = false;
  u32 split = fromOffset;

  u32 cursor = fromOffset;
  u32 lineStart = 0;
  StrView line = {};
  bool hasNewline = false;
  while (cursor < md.Length && NextLine(md, &cursor, &lineStart, &line, &hasNewline)) {
    StrView unquoted = {};
    u32 quoteDepth = 0;
    ResetClosedQuoteFence(&state, line, &unquoted, &quoteDepth);

    if (!state.Open) {
      if (IsBlank(line)) {
        if (sawNonBlank) sawBlankAfterContent = true;
      } else {
        if (sawBlankAfterContent && hasNewline && LeadingSpaces(line) == 0 &&
            line.Data[0] != '\t' && line.Data[0] != '>') {
          ListMarker ignored;
          if (!ParseListMarker(line, &ignored)) split = lineStart;
        }
        sawNonBlank = true;
        sawBlankAfterContent = false;
        AdvanceFenceState(&state, unquoted, quoteDepth);
      }
    } else {
      AdvanceFenceState(&state, unquoted, quoteDepth);
    }

    if (!hasNewline) break;
  }
  return split;
}

void Markdown_Inline(Arena* a, StrView line, Style base, Array<Span>* out, bool color,
                     const TuiTheme* theme) {
  TuiTheme fallback = TuiTheme_Make(TuiThemeKind::Dark, color);
  InlineCtx ic = {a, theme ? theme : &fallback, color, base};
  Array<MdAtom> atoms = Array_Make<MdAtom>(a, 8);
  Tokenize(&ic, line, &atoms);
  ResolveEmphasis(&atoms);
  EmitAtoms(&atoms, base, out);
}

void Markdown_Render(Arena* a, StrView md, Array<SpanLine>* out, MarkdownOpts opts) {
  TuiTheme fallback = TuiTheme_Make(TuiThemeKind::Dark, opts.Color);
  const TuiTheme* activeTheme = opts.Theme ? opts.Theme : &fallback;
  MdCtx ctx = {};
  ctx.A = a;
  ctx.Out = out;
  ctx.Theme = activeTheme;
  ctx.Base = TuiTheme_Fg(*activeTheme, activeTheme->Fg);
  ctx.Width = opts.Width ? opts.Width : (u16)80;
  ctx.Color = opts.Color;
  StrView input = opts.Streaming ? TrimPartialStreamTail(md) : md;
  RenderBlocks(&ctx, NormalizeTabs(a, input));
}
