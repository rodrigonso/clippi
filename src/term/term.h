#pragma once
#include "base/basics.h"
#include "base/str.h"

struct Term {
  bool Active;
#if defined(_WIN32)
  void* HOut;
  void* HIn;
  u32 SavedOutMode;
  u32 SavedInMode;
  u32 SavedCP;
#else
  int InFd;
  int OutFd;
  int WakeReadFd;
  int WakeWriteFd;
  alignas(8) unsigned char SavedTermios[128];
#endif
};

enum class TermProgressState : u8 {
  None = 0,
  Normal = 1,
  Error = 2,
  Indeterminate = 3,
  Paused = 4,
};

bool Term_IsInteractive();

bool Term_SupportsTrueColor();

bool Term_PrefersLightTheme();

bool Term_Enter(Term* t);

void Term_Exit(Term* t);

void Term_Size(const Term* t, u16* cols, u16* rows);

void Term_Write(const char* data, u32 len);
void Term_WriteStr(const char* s);

const char* Term_SetupSequence();
const char* Term_TeardownSequence();

void Term_AppendOSC52(StrBuf* out, StrView data);
void Term_AppendTitle(StrBuf* out, StrView title);
void Term_AppendProgress(StrBuf* out, TermProgressState state, u8 percent = 0);

bool Term_CopySystemClipboard(StrView data);

u32 Term_ReadInput(const Term* t, char* buf, u32 cap);

bool Term_WaitInput(const Term* t, u32 timeoutMs);

void Term_WakeInput(const Term* t);

void Term_TrackForRestore(Term* t);
