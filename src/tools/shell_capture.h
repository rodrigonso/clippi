#pragma once
#include "base/arena.h"
#include "base/str.h"

struct ShellCaptureIo {
  void* User;
  void* (*Open)(void* user, Arena* arena, StrView directory, StrView* path);
  bool (*Write)(void* user, void* file, StrView bytes);
  bool (*Close)(void* user, void* file);
};

struct ShellCapture {
  Arena* Mem;
  ShellCaptureIo Io;
  StrView Directory;
  char* Tail;
  u32 Head;
  u32 Count;
  u64 TotalBytes;
  u64 Newlines;
  char LastByte;
  StrBuf Held;
  void* File;
  StrView Path;
  StrView Error;
  bool Finished;
};

void ShellCapture_Init(ShellCapture* capture, Arena* arena, StrView directory,
                       const ShellCaptureIo* io = nullptr);
bool ShellCapture_Feed(ShellCapture* capture, StrView chunk);
// Output held back as a possible partial secret only appears after this.
bool ShellCapture_Finish(ShellCapture* capture);
u64 ShellCapture_LineCount(const ShellCapture* capture);
StrView ShellCapture_Tail(Arena* scratch, const ShellCapture* capture,
                         bool* byBytes = nullptr);
StrView ShellCapture_SaveOutput(Arena* arena, StrView directory, const StrView* chunks,
                                u32 count);
