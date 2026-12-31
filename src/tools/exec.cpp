#include "tools/exec.h"

#include <stdlib.h>
#include <string.h>

#include "auth/secrets.h"
#include "base/thread.h"
#include "crypto/random.h"

static void Exec_AppendSbplString(StrBuf* out, StrView text) {
  StrBuf_AppendChar(out, '"');
  for (u32 i = 0; i < text.Length; i++) {
    char c = text.Data[i];
    if (c == '\\' || c == '"') StrBuf_AppendChar(out, '\\');
    StrBuf_AppendChar(out, c);
  }
  StrBuf_AppendChar(out, '"');
}

static void Exec_AppendSbplSubpath(StrBuf* out, StrView path) {
  if (!path.Length) return;
  StrBuf_AppendCStr(out, "  (subpath ");
  Exec_AppendSbplString(out, path);
  StrBuf_AppendCStr(out, ")\n");
}

StrView Exec_BuildMacOSSandboxProfile(Arena* arena, const ExecSandbox* sandbox) {
  StrBuf sbpl = StrBuf_Make(arena, 1024);
  StrBuf_AppendCStr(&sbpl, "(version 1)\n(allow default)\n(deny file-write*)\n");
  StrBuf_AppendCStr(&sbpl, "(allow file-write*\n");
  Exec_AppendSbplSubpath(&sbpl, SVL("/dev"));
  Exec_AppendSbplSubpath(&sbpl, SVL("/tmp"));
  Exec_AppendSbplSubpath(&sbpl, SVL("/private/tmp"));
#if !defined(_WIN32)
  const char* tmp = getenv("TMPDIR");
  if (tmp && tmp[0]) {
    Exec_AppendSbplSubpath(&sbpl, SV(tmp));
    char resolved[4096];
    if (realpath(tmp, resolved) && strcmp(resolved, tmp) != 0)
      Exec_AppendSbplSubpath(&sbpl, SV(resolved));
  }
#endif
  if (sandbox) {
    for (u32 i = 0; i < sandbox->WritableRootCount; i++) {
      StrView root = sandbox->WritableRoots[i];
      if (!root.Length) continue;
      Exec_AppendSbplSubpath(&sbpl, root);
#if !defined(_WIN32)
      char resolved[4096];
      const char* raw = StrView_DupCStr(arena, root);
      if (realpath(raw, resolved) && !StrView_EqCStr(root, resolved))
        Exec_AppendSbplSubpath(&sbpl, SV(resolved));
#endif
    }
  }
  StrBuf_AppendCStr(&sbpl, ")\n");

  if (sandbox && sandbox->DeniedReadPathCount) {
    bool any = false;
    for (u32 i = 0; i < sandbox->DeniedReadPathCount; i++)
      if (sandbox->DeniedReadPaths[i].Length) any = true;
    if (any) {
      StrBuf_AppendCStr(&sbpl, "(deny file-read*\n");
      for (u32 i = 0; i < sandbox->DeniedReadPathCount; i++) {
        StrView denied = sandbox->DeniedReadPaths[i];
        if (!denied.Length) continue;
        Exec_AppendSbplSubpath(&sbpl, denied);
#if !defined(_WIN32)
        char resolved[4096];
        const char* raw = StrView_DupCStr(arena, denied);
        if (realpath(raw, resolved) && !StrView_EqCStr(denied, resolved))
          Exec_AppendSbplSubpath(&sbpl, SV(resolved));
#endif
      }
      StrBuf_AppendCStr(&sbpl, ")\n");
    }
  }

  if (!sandbox || !sandbox->AllowNetwork) {
    StrBuf_AppendCStr(&sbpl, "(deny network-outbound)\n(deny network-inbound)\n");
  }
  return StrBuf_View(&sbpl);
}

#if defined(_WIN32)
#include <wchar.h>
#include <windows.h>
#include <tlhelp32.h>
#include "base/win32_utf8.h"

static SRWLOCK g_execSpawnLock = SRWLOCK_INIT;

struct ExecSpawnGuard {
  bool Held;
  ExecSpawnGuard() : Held(true) { AcquireSRWLockExclusive(&g_execSpawnLock); }
  ~ExecSpawnGuard() { Release(); }
  void Release() {
    if (Held) ReleaseSRWLockExclusive(&g_execSpawnLock);
    Held = false;
  }
  ExecSpawnGuard(const ExecSpawnGuard&) = delete;
  ExecSpawnGuard& operator=(const ExecSpawnGuard&) = delete;
};

static wchar_t* Exec_Wide(Arena* arena, StrView text) {
  int length = 0;
  if (text.Length) {
    if (text.Length > 0x7ffffffeu) return nullptr;
    length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.Data,
                                 (int)text.Length, nullptr, 0);
    if (length <= 0 || length >= 32767) return nullptr;
  }
  wchar_t* wide = ArenaPushArray(arena, wchar_t, (u32)length + 1);
  if (length &&
      MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.Data,
                          (int)text.Length, wide, length) != length)
    return nullptr;
  wide[length] = 0;
  return wide;
}

static bool Exec_SystemCmdPath(wchar_t* out, u32 capacity) {
  static const wchar_t kSuffix[] = L"\\cmd.exe";
  const u32 suffixLength = (u32)(sizeof(kSuffix) / sizeof(kSuffix[0])) - 1;
  UINT length = GetSystemDirectoryW(out, capacity);
  if (!length || length + suffixLength + 1 > capacity) return false;
  memcpy(out + length, kSuffix, (suffixLength + 1) * sizeof(wchar_t));
  return true;
}

static wchar_t* Exec_ShellEnvironment(Arena* arena, bool sandboxed = false,
                                      bool gitBash = false,
                                      const wchar_t* pathPrefix = nullptr) {
  static const wchar_t kSandboxEntry[] = L"CLIPPI_SANDBOX=1";
  static const wchar_t kMsysEntry[] = L"MSYS_NO_PATHCONV=1";
  static const wchar_t kEntry[] = L"NoDefaultCurrentDirectoryInExePath=1";
  static const wchar_t kPathName[] = L"PATH";
  const int sandboxNameLength = 14;
  const int msysNameLength = 16;
  const int nameLength = 34;
  const int pathNameLength = 4;
  const u32 sandboxLength = (u32)(sizeof(kSandboxEntry) / sizeof(kSandboxEntry[0]));
  const u32 msysLength = (u32)(sizeof(kMsysEntry) / sizeof(kMsysEntry[0]));
  const u32 entryLength = (u32)(sizeof(kEntry) / sizeof(kEntry[0]));
  const usize pathPrefixLen = pathPrefix ? wcslen(pathPrefix) : 0;
  wchar_t* parent = GetEnvironmentStringsW();
  if (!parent) return nullptr;
  usize parentLength = 0;
  while (parent[parentLength]) parentLength += wcslen(parent + parentLength) + 1;
  wchar_t* block = ArenaPushArray(
      arena, wchar_t,
      parentLength + sandboxLength + msysLength + entryLength + pathPrefixLen + 8);
  usize at = 0;
  bool insertedSandbox = !sandboxed;
  bool insertedMsys = !gitBash;
  bool inserted = false;
  bool sawPath = false;
  for (const wchar_t* entry = parent; *entry;) {
    usize length = wcslen(entry) + 1;
    const wchar_t* equals = entry[0] == L'=' ? nullptr : wcschr(entry, L'=');
    int sandboxOrder = CSTR_LESS_THAN;
    int msysOrder = CSTR_LESS_THAN;
    int order = CSTR_LESS_THAN;
    int pathOrder = CSTR_LESS_THAN;
    if (equals) {
      StrView envName = {};
      if (Win32_Utf8(arena, entry, (u32)(equals - entry), &envName) &&
          SecretRegistry_IsScrubbedEnvName(envName)) {
        entry += length;
        continue;
      }
      int keyLen = (int)(equals - entry);
      sandboxOrder = CompareStringOrdinal(entry, keyLen, kSandboxEntry,
                                          sandboxNameLength, TRUE);
      msysOrder = CompareStringOrdinal(entry, keyLen, kMsysEntry,
                                       msysNameLength, TRUE);
      order = CompareStringOrdinal(entry, keyLen, kEntry, nameLength, TRUE);
      pathOrder =
          CompareStringOrdinal(entry, keyLen, kPathName, pathNameLength, TRUE);
    }
    if (!insertedSandbox && sandboxOrder != CSTR_LESS_THAN) {
      memcpy(block + at, kSandboxEntry, sandboxLength * sizeof(wchar_t));
      at += sandboxLength;
      insertedSandbox = true;
    }
    if (!insertedMsys && msysOrder != CSTR_LESS_THAN) {
      if (msysOrder != CSTR_EQUAL) {
        memcpy(block + at, kMsysEntry, msysLength * sizeof(wchar_t));
        at += msysLength;
      }
      insertedMsys = true;
    }
    if (!inserted && order != CSTR_LESS_THAN) {
      memcpy(block + at, kEntry, entryLength * sizeof(wchar_t));
      at += entryLength;
      inserted = true;
    }
    if (pathPrefixLen && !sawPath && pathOrder == CSTR_EQUAL && equals) {
      sawPath = true;
      usize keyEqLen = (usize)(equals - entry) + 1;
      const wchar_t* val = equals + 1;
      usize valLen = length - keyEqLen;
      bool alreadyPrefixed =
          valLen >= pathPrefixLen &&
          CompareStringOrdinal(val, (int)pathPrefixLen, pathPrefix,
                               (int)pathPrefixLen, TRUE) == CSTR_EQUAL;
      memcpy(block + at, entry, keyEqLen * sizeof(wchar_t));
      at += keyEqLen;
      if (!alreadyPrefixed) {
        memcpy(block + at, pathPrefix, pathPrefixLen * sizeof(wchar_t));
        at += pathPrefixLen;
      }
      memcpy(block + at, val, valLen * sizeof(wchar_t));
      at += valLen;
    } else if (order != CSTR_EQUAL && (!sandboxed || sandboxOrder != CSTR_EQUAL)) {
      memcpy(block + at, entry, length * sizeof(wchar_t));
      at += length;
    }
    entry += length;
  }
  if (!insertedSandbox) {
    memcpy(block + at, kSandboxEntry, sandboxLength * sizeof(wchar_t));
    at += sandboxLength;
  }
  if (!insertedMsys) {
    memcpy(block + at, kMsysEntry, msysLength * sizeof(wchar_t));
    at += msysLength;
  }
  if (!inserted) {
    memcpy(block + at, kEntry, entryLength * sizeof(wchar_t));
    at += entryLength;
  }
  if (pathPrefixLen && !sawPath) {
    memcpy(block + at, L"PATH=", 5 * sizeof(wchar_t));
    at += 5;
    memcpy(block + at, pathPrefix, pathPrefixLen * sizeof(wchar_t));
    at += pathPrefixLen;
    block[at++] = 0;
  }
  block[at] = 0;
  FreeEnvironmentStringsW(parent);
  return block;
}

static bool Exec_SystemPowerShellPath(wchar_t* out, u32 capacity) {
  static const wchar_t kSuffix[] = L"\\WindowsPowerShell\\v1.0\\powershell.exe";
  const u32 suffixLength = (u32)(sizeof(kSuffix) / sizeof(kSuffix[0])) - 1;
  UINT length = GetSystemDirectoryW(out, capacity);
  if (!length || length + suffixLength + 1 > capacity) return false;
  memcpy(out + length, kSuffix, (suffixLength + 1) * sizeof(wchar_t));
  return true;
}

static bool Exec_IsExistingFileW(const wchar_t* path) {
  DWORD attr = GetFileAttributesW(path);
  return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool Exec_IsDirW(const wchar_t* path) {
  DWORD attr = GetFileAttributesW(path);
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

enum class WinShellKind : u8 {
  PowerShell,
  GitBash,
};

struct WinShellSpec {
  WinShellKind Kind;
  wchar_t* Path;
  wchar_t* PathPrefix;
};

static bool Exec_WcsEqI(const wchar_t* a, u32 aLen, const wchar_t* b) {
  return CompareStringOrdinal(a, (int)aLen, b, -1, TRUE) == CSTR_EQUAL;
}

static bool Exec_WcsEndsWithI(const wchar_t* s, u32 sLen, const wchar_t* suffix) {
  u32 sufLen = (u32)wcslen(suffix);
  if (sLen < sufLen) return false;
  return CompareStringOrdinal(s + (sLen - sufLen), (int)sufLen, suffix,
                              (int)sufLen, TRUE) == CSTR_EQUAL;
}

static bool Exec_WcsContainsI(const wchar_t* s, u32 sLen, const wchar_t* sub) {
  u32 subLen = (u32)wcslen(sub);
  if (!subLen || sLen < subLen) return false;
  for (u32 i = 0; i + subLen <= sLen; i++) {
    if (CompareStringOrdinal(s + i, (int)subLen, sub, (int)subLen, TRUE) ==
        CSTR_EQUAL)
      return true;
  }
  return false;
}

static wchar_t* Exec_JoinW(Arena* arena, const wchar_t* base, u32 baseLen,
                           const wchar_t* suffix) {
  u32 sufLen = (u32)wcslen(suffix);
  wchar_t* out = ArenaPushArray(arena, wchar_t, baseLen + sufLen + 1);
  if (baseLen) memcpy(out, base, baseLen * sizeof(wchar_t));
  memcpy(out + baseLen, suffix, (sufLen + 1) * sizeof(wchar_t));
  return out;
}

static bool Exec_IsWslBashPath(const wchar_t* path, u32 len) {
  return Exec_WcsContainsI(path, len, L"\\System32\\") ||
         Exec_WcsContainsI(path, len, L"\\SysWOW64\\") ||
         Exec_WcsContainsI(path, len, L"\\WindowsApps\\") ||
         Exec_WcsContainsI(path, len, L"/System32/") ||
         Exec_WcsContainsI(path, len, L"/SysWOW64/") ||
         Exec_WcsContainsI(path, len, L"/WindowsApps/");
}

static bool Exec_TryGitRoot(Arena* arena, const wchar_t* root, u32 rootLen,
                            WinShellSpec* out) {
  while (rootLen && (root[rootLen - 1] == L'\\' || root[rootLen - 1] == L'/'))
    rootLen--;
  if (!rootLen) return false;

  wchar_t* usrBash = Exec_JoinW(arena, root, rootLen, L"\\usr\\bin\\bash.exe");
  if (Exec_IsExistingFileW(usrBash)) {
    static const wchar_t* const kSubdirs[] = {
        L"\\mingw64\\bin", L"\\mingw32\\bin", L"\\clangarm64\\bin",
        L"\\usr\\bin"};
    wchar_t* dirs[4] = {};
    u32 lens[4] = {};
    u32 dirCount = 0;
    u32 total = 0;
    for (u32 i = 0; i < 4; i++) {
      wchar_t* d = Exec_JoinW(arena, root, rootLen, kSubdirs[i]);
      if (Exec_IsDirW(d)) {
        dirs[dirCount] = d;
        lens[dirCount] = (u32)wcslen(d);
        total += lens[dirCount] + 1;
        dirCount++;
      }
    }
    wchar_t* prefix = nullptr;
    if (dirCount) {
      prefix = ArenaPushArray(arena, wchar_t, total + 1);
      u32 at = 0;
      for (u32 i = 0; i < dirCount; i++) {
        memcpy(prefix + at, dirs[i], lens[i] * sizeof(wchar_t));
        at += lens[i];
        prefix[at++] = L';';
      }
      prefix[at] = 0;
    }
    out->Kind = WinShellKind::GitBash;
    out->Path = usrBash;
    out->PathPrefix = prefix;
    return true;
  }

  wchar_t* binBash = Exec_JoinW(arena, root, rootLen, L"\\bin\\bash.exe");
  if (Exec_IsExistingFileW(binBash)) {
    out->Kind = WinShellKind::GitBash;
    out->Path = binBash;
    out->PathPrefix = nullptr;
    return true;
  }
  return false;
}

static bool Exec_TryGitSubdir(Arena* arena, const wchar_t* dir, u32 len,
                              WinShellSpec* out) {
  static const wchar_t* const kSuffixes[] = {
      L"\\cmd",         L"\\bin",         L"\\usr\\bin",
      L"\\mingw64\\bin", L"\\mingw32\\bin", L"\\clangarm64\\bin"};
  for (u32 i = 0; i < sizeof(kSuffixes) / sizeof(kSuffixes[0]); i++) {
    u32 sufLen = (u32)wcslen(kSuffixes[i]);
    if (len > sufLen && Exec_WcsEndsWithI(dir, len, kSuffixes[i])) {
      if (Exec_TryGitRoot(arena, dir, len - sufLen, out)) return true;
    }
  }
  return Exec_TryGitRoot(arena, dir, len, out);
}

static bool Exec_ForEachPathDir(Arena* arena,
                                bool (*visit)(Arena*, const wchar_t*, u32,
                                              void*),
                                void* user) {
  DWORD pathLen = GetEnvironmentVariableW(L"PATH", nullptr, 0);
  if (pathLen <= 1 || pathLen >= 32768) return false;
  wchar_t* pathEnv = ArenaPushArray(arena, wchar_t, pathLen);
  DWORD got = GetEnvironmentVariableW(L"PATH", pathEnv, pathLen);
  if (!got || got >= pathLen) return false;
  wchar_t* p = pathEnv;
  while (*p) {
    wchar_t* start = p;
    while (*p && *p != L';') p++;
    u32 len = (u32)(p - start);
    if (*p == L';') p++;
    while (len && (start[0] == L' ' || start[0] == L'"')) {
      start++;
      len--;
    }
    while (len && (start[len - 1] == L' ' || start[len - 1] == L'"' ||
                   start[len - 1] == L'\\' || start[len - 1] == L'/'))
      len--;
    if (!len) continue;
    bool absolute = (len >= 2 && start[1] == L':') ||
                    (len >= 2 && start[0] == L'\\' && start[1] == L'\\');
    if (absolute && visit(arena, start, len, user)) return true;
  }
  return false;
}

static bool Exec_VisitGitBashDir(Arena* arena, const wchar_t* dir, u32 len,
                                 void* user) {
  WinShellSpec* out = (WinShellSpec*)user;
  wchar_t* gitExe = Exec_JoinW(arena, dir, len, L"\\git.exe");
  if (Exec_IsExistingFileW(gitExe) && Exec_TryGitSubdir(arena, dir, len, out))
    return true;
  wchar_t* bashExe = Exec_JoinW(arena, dir, len, L"\\bash.exe");
  if (Exec_IsExistingFileW(bashExe) && !Exec_IsWslBashPath(bashExe, len + 9)) {
    if (Exec_TryGitSubdir(arena, dir, len, out)) return true;
    out->Kind = WinShellKind::GitBash;
    out->Path = bashExe;
    out->PathPrefix = nullptr;
    return true;
  }
  return false;
}

static bool Exec_ResolveGitBash(Arena* arena, WinShellSpec* out) {
  if (Exec_ForEachPathDir(arena, Exec_VisitGitBashDir, out)) return true;

  static const struct {
    const wchar_t* EnvVar;
    const wchar_t* Suffix;
  } kDefaults[] = {
      {L"ProgramFiles", L"\\Git"},
      {L"ProgramFiles(x86)", L"\\Git"},
      {L"LocalAppData", L"\\Programs\\Git"},
  };
  wchar_t base[MAX_PATH];
  for (u32 i = 0; i < sizeof(kDefaults) / sizeof(kDefaults[0]); i++) {
    DWORD got = GetEnvironmentVariableW(kDefaults[i].EnvVar, base, MAX_PATH);
    if (got > 0 && got < MAX_PATH) {
      wchar_t* root = Exec_JoinW(arena, base, (u32)got, kDefaults[i].Suffix);
      if (Exec_TryGitRoot(arena, root, (u32)wcslen(root), out)) return true;
    }
  }
  return false;
}

static bool Exec_VisitPwshDir(Arena* arena, const wchar_t* dir, u32 len,
                              void* user) {
  wchar_t* candidate = Exec_JoinW(arena, dir, len, L"\\pwsh.exe");
  if (!Exec_IsExistingFileW(candidate)) return false;
  *(wchar_t**)user = candidate;
  return true;
}

static wchar_t* Exec_ResolvePowerShell(Arena* arena) {
  wchar_t* found = nullptr;
  if (Exec_ForEachPathDir(arena, Exec_VisitPwshDir, &found)) return found;
  wchar_t* fallback = ArenaPushArray(arena, wchar_t, MAX_PATH);
  if (!Exec_SystemPowerShellPath(fallback, MAX_PATH)) return nullptr;
  return fallback;
}

static bool Exec_ResolveWindowsShell(Arena* arena, WinShellSpec* out) {
  *out = {};
  wchar_t overrideBuf[MAX_PATH];
  DWORD overrideLen =
      GetEnvironmentVariableW(L"CLIPPI_SHELL", overrideBuf, MAX_PATH);
  if (overrideLen > 0 && overrideLen < MAX_PATH) {
    const wchar_t* s = overrideBuf;
    u32 len = (u32)overrideLen;
    while (len && (s[0] == L' ' || s[0] == L'"')) {
      s++;
      len--;
    }
    while (len && (s[len - 1] == L' ' || s[len - 1] == L'"')) len--;
    if (len) {
      if (Exec_WcsEqI(s, len, L"powershell") || Exec_WcsEqI(s, len, L"pwsh")) {
        out->Kind = WinShellKind::PowerShell;
        out->Path = Exec_ResolvePowerShell(arena);
        return out->Path != nullptr;
      }
      if (Exec_WcsEqI(s, len, L"bash") || Exec_WcsEqI(s, len, L"git-bash") ||
          Exec_WcsEqI(s, len, L"gitbash")) {
        if (Exec_ResolveGitBash(arena, out)) return true;
        out->Kind = WinShellKind::PowerShell;
        out->Path = Exec_ResolvePowerShell(arena);
        return out->Path != nullptr;
      }
      wchar_t* explicitPath = Exec_JoinW(arena, s, len, L"");
      if (Exec_IsExistingFileW(explicitPath)) {
        if (Exec_WcsEndsWithI(s, len, L"powershell.exe") ||
            Exec_WcsEndsWithI(s, len, L"pwsh.exe")) {
          out->Kind = WinShellKind::PowerShell;
          out->Path = explicitPath;
          return true;
        }
        if (Exec_WcsEndsWithI(s, len, L"\\usr\\bin\\bash.exe") ||
            Exec_WcsEndsWithI(s, len, L"/usr/bin/bash.exe")) {
          if (Exec_TryGitRoot(arena, s, len - 17, out)) return true;
        }
        out->Kind = WinShellKind::GitBash;
        out->Path = explicitPath;
        out->PathPrefix = nullptr;
        return true;
      }
    }
  }

  if (Exec_ResolveGitBash(arena, out)) return true;
  out->Kind = WinShellKind::PowerShell;
  out->Path = Exec_ResolvePowerShell(arena);
  return out->Path != nullptr;
}

bool Exec_UsesPowerShell() {
  Arena scratch = ArenaCreate((usize)16 << 10);
  WinShellSpec spec = {};
  bool resolved = Exec_ResolveWindowsShell(&scratch, &spec);
  bool powerShell = !resolved || spec.Kind == WinShellKind::PowerShell;
  ArenaRelease(&scratch);
  return powerShell;
}

StrView Exec_ShellLabel() {
  return Exec_UsesPowerShell() ? SVL("Windows (PowerShell)") : SVL("Windows (Git Bash)");
}

static bool Exec_WriteAllWin32(HANDLE h, const char* data, u32 length) {
  for (u32 off = 0; off < length;) {
    DWORD written = 0;
    if (!WriteFile(h, data + off, length - off, &written, nullptr) || !written)
      return false;
    off += (u32)written;
  }
  return true;
}

static wchar_t* Exec_WriteTempScript(Arena* arena, const wchar_t* prefix,
                                     const wchar_t* ext, StrView prologue,
                                     StrView body, StrView epilogue,
                                     StrView* outUtf8Path) {
  wchar_t tempDir[MAX_PATH + 1];
  DWORD tempLen = GetTempPathW(MAX_PATH + 1, tempDir);
  if (!tempLen || tempLen > MAX_PATH) return nullptr;
  static const wchar_t kHex[] = L"0123456789abcdef";
  u32 prefixLen = (u32)wcslen(prefix);
  u32 extLen = (u32)wcslen(ext);

  for (u32 attempt = 0; attempt < 8; attempt++) {
    u64 unique = 0;
    RandomBytes((byte*)&unique, sizeof(unique));
    wchar_t* path =
        ArenaPushArray(arena, wchar_t, tempLen + prefixLen + 16 + extLen + 2);
    u32 at = 0;
    memcpy(path, tempDir, tempLen * sizeof(wchar_t));
    at += tempLen;
    if (at && path[at - 1] != L'\\' && path[at - 1] != L'/') path[at++] = L'\\';
    memcpy(path + at, prefix, prefixLen * sizeof(wchar_t));
    at += prefixLen;
    for (i32 i = 15; i >= 0; --i)
      path[at++] = kHex[(unique >> ((u32)i * 4u)) & 0xFu];
    memcpy(path + at, ext, (extLen + 1) * sizeof(wchar_t));
    at += extLen;

    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) continue;
    bool ok =
        (!prologue.Length || Exec_WriteAllWin32(h, prologue.Data, prologue.Length)) &&
        (!body.Length || Exec_WriteAllWin32(h, body.Data, body.Length)) &&
        (!epilogue.Length || Exec_WriteAllWin32(h, epilogue.Data, epilogue.Length));
    CloseHandle(h);
    if (!ok || !Win32_Utf8(arena, path, at, outUtf8Path)) {
      DeleteFileW(path);
      return nullptr;
    }
    return path;
  }
  return nullptr;
}

static wchar_t* Exec_WritePowerShellTempScript(Arena* arena, StrView command,
                                               StrView* outUtf8Path) {
  static const StrView kPrologue = SVL(
      "\xEF\xBB\xBF"
      "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)\r\n"
      "$OutputEncoding = [System.Text.UTF8Encoding]::new($false)\r\n"
      "$LASTEXITCODE = 0\r\n");
  static const StrView kEpilogue = SVL(
      "\r\n$__clippi_ok = $?\r\n"
      "if (-not $__clippi_ok) { if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) { "
      "exit $LASTEXITCODE }; exit 1 }\r\n");
  return Exec_WriteTempScript(arena, L"clippi-ps-", L".ps1", kPrologue, command,
                              kEpilogue, outUtf8Path);
}

static bool Exec_TokenCanAccessUserObject(Arena* scratch, HANDLE obj,
                                          HANDLE impToken, DWORD desiredAccess) {
  if (!obj) return false;
  SECURITY_INFORMATION info = OWNER_SECURITY_INFORMATION |
                              GROUP_SECURITY_INFORMATION |
                              DACL_SECURITY_INFORMATION |
                              LABEL_SECURITY_INFORMATION;
  DWORD needed = 0;
  GetUserObjectSecurity(obj, &info, nullptr, 0, &needed);
  if (!needed || needed > 65536) return false;
  byte* sd = ArenaPushArray(scratch, byte, needed);
  if (!GetUserObjectSecurity(obj, &info, sd, needed, &needed)) return false;
  GENERIC_MAPPING mapping = {STANDARD_RIGHTS_READ, STANDARD_RIGHTS_WRITE,
                             STANDARD_RIGHTS_EXECUTE, STANDARD_RIGHTS_ALL};
  byte privBuf[256] = {};
  DWORD privLen = sizeof(privBuf);
  DWORD granted = 0;
  BOOL allowed = FALSE;
  return AccessCheck(sd, impToken, desiredAccess, &mapping,
                     (PPRIVILEGE_SET)privBuf, &privLen, &granted, &allowed) &&
         allowed;
}

static bool Exec_TokenCanAccessDesktop(Arena* scratch, HANDLE primaryToken) {
  HANDLE impToken = nullptr;
  if (!DuplicateToken(primaryToken, SecurityImpersonation, &impToken))
    return false;
  bool ok =
      Exec_TokenCanAccessUserObject(
          scratch, GetProcessWindowStation(), impToken,
          WINSTA_READATTRIBUTES | WINSTA_ACCESSGLOBALATOMS) &&
      Exec_TokenCanAccessUserObject(
          scratch, GetThreadDesktop(GetCurrentThreadId()), impToken,
          DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
  CloseHandle(impToken);
  return ok;
}

static HANDLE Exec_CreateRestrictedToken(Arena* scratch) {
  HANDLE selfToken = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY |
                            TOKEN_ADJUST_DEFAULT,
                        &selfToken))
    return nullptr;
  HANDLE restricted = nullptr;
  BOOL ok = CreateRestrictedToken(selfToken, DISABLE_MAX_PRIVILEGE, 0, nullptr,
                                  0, nullptr, 0, nullptr, &restricted);
  CloseHandle(selfToken);
  if (!ok) return nullptr;
  if (!Exec_TokenCanAccessDesktop(scratch, restricted)) {
    CloseHandle(restricted);
    return nullptr;
  }
  return restricted;
}

static bool Exec_CanStartRestricted() {
  Arena scratch = ArenaCreate();
  HANDLE token = Exec_CreateRestrictedToken(&scratch);
  bool ok = false;
  if (token) {
    wchar_t* program = ArenaPushArray(&scratch, wchar_t, MAX_PATH);
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process = {};
    ok = Exec_SystemCmdPath(program, MAX_PATH) &&
         CreateProcessAsUserW(token, program, nullptr, nullptr, nullptr, FALSE,
                              CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                              nullptr, &startup, &process);
    if (ok) {
      TerminateProcess(process.hProcess, 0);
      CloseHandle(process.hThread);
      CloseHandle(process.hProcess);
    }
    CloseHandle(token);
  }
  ArenaRelease(&scratch);
  return ok;
}

bool Exec_SandboxLimitsNetwork() { return false; }

StrView Exec_SandboxWarning() {
  return Exec_CanStartRestricted()
             ? SVL("Shell commands have no file or network limits on Windows.")
             : SVL("Shell commands have no file or network limits on Windows, and "
                   "here they also keep all of your account's privileges.");
}

static bool Exec_StartProcess(StrView application, StrView commandLine,
                              StrView workingDirectory,
                              STARTUPINFOW* startup, PROCESS_INFORMATION* out,
                              bool useShellEnv = false, bool sandboxed = false,
                              bool gitBash = false,
                              const wchar_t* pathPrefix = nullptr) {
  if (workingDirectory.Length && memchr(workingDirectory.Data, 0, workingDirectory.Length))
    return false;
  Arena scratch = ArenaCreate();
  wchar_t* cwd = workingDirectory.Length ? Exec_Wide(&scratch, workingDirectory) : nullptr;
  wchar_t* command = Exec_Wide(&scratch, commandLine);
  wchar_t* program = nullptr;
  wchar_t* environment = nullptr;
  if (application.Length) {
    program = Exec_Wide(&scratch, application);
    if (useShellEnv)
      environment =
          Exec_ShellEnvironment(&scratch, sandboxed, gitBash, pathPrefix);
  } else {
    program = ArenaPushArray(&scratch, wchar_t, MAX_PATH);
    if (!Exec_SystemCmdPath(program, MAX_PATH)) program = nullptr;
    environment = Exec_ShellEnvironment(&scratch, sandboxed);
  }
  bool ok = false;
  if (command && program && (!workingDirectory.Length || cwd) &&
      ((application.Length && !useShellEnv) || environment)) {
    DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED |
                  (environment ? CREATE_UNICODE_ENVIRONMENT : 0);
    if (sandboxed) {
      HANDLE token = Exec_CreateRestrictedToken(&scratch);
      if (token) {
        ok = CreateProcessAsUserW(token, program, command, nullptr, nullptr, TRUE,
                                  flags, environment, cwd, startup, out) != 0;
        CloseHandle(token);
      }
    }
    if (!ok) {
      ok = CreateProcessW(program, command, nullptr, nullptr, TRUE, flags,
                          environment, cwd, startup, out) != 0;
    }
  }
  ArenaRelease(&scratch);
  return ok;
}

static bool Exec_WindowsArgNeedsQuotes(StrView arg) {
  if (arg.Length == 0) return true;
  for (u32 i = 0; i < arg.Length; i++) {
    char c = arg.Data[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '"') return true;
  }
  return false;
}

static void Exec_AppendWindowsArg(StrBuf* commandLine, StrView arg) {
  if (!Exec_WindowsArgNeedsQuotes(arg)) {
    StrBuf_Append(commandLine, arg);
    return;
  }

  StrBuf_AppendChar(commandLine, '"');
  u32 slashes = 0;
  for (u32 i = 0; i < arg.Length; i++) {
    char c = arg.Data[i];
    if (c == '\\') {
      slashes++;
      continue;
    }
    if (c == '"') {
      for (u32 j = 0; j < slashes * 2u + 1u; j++) StrBuf_AppendChar(commandLine, '\\');
      StrBuf_AppendChar(commandLine, '"');
      slashes = 0;
      continue;
    }
    for (u32 j = 0; j < slashes; j++) StrBuf_AppendChar(commandLine, '\\');
    slashes = 0;
    StrBuf_AppendChar(commandLine, c);
  }
  for (u32 j = 0; j < slashes * 2u; j++) StrBuf_AppendChar(commandLine, '\\');
  StrBuf_AppendChar(commandLine, '"');
}

static HANDLE Exec_CreateKillOnCloseJob(bool sandboxed = false) {
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (!job) return nullptr;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (sandboxed) {
    limits.BasicLimitInformation.LimitFlags |=
        JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION |
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 64;
  }
  if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                               sizeof(limits))) {
    CloseHandle(job);
    return nullptr;
  }
  if (sandboxed) {
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui = {};
    ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP |
                             JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                             JOB_OBJECT_UILIMIT_EXITWINDOWS |
                             JOB_OBJECT_UILIMIT_GLOBALATOMS |
                             JOB_OBJECT_UILIMIT_HANDLES |
                             JOB_OBJECT_UILIMIT_READCLIPBOARD |
                             JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
                             JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
    if (!SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui,
                                 sizeof(ui))) {
      CloseHandle(job);
      return nullptr;
    }
  }
  return job;
}

static void Exec_DrainWindowsPipeToBuf(HANDLE pipe, StrBuf* out, u32 limit, u32 budget) {
  char buf[4096];
  for (u32 consumed = 0; !budget || consumed < budget;) {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) return;
    DWORD toRead = available > sizeof(buf) ? (DWORD)sizeof(buf) : available;
    DWORD read = 0;
    if (!ReadFile(pipe, buf, toRead, &read, nullptr) || read == 0) return;
    consumed += read;
    if (!limit || out->Length < limit) {
      u32 keep = read;
      if (limit && out->Length + keep > limit) keep = limit - out->Length;
      StrBuf_Append(out, StrView{buf, keep});
    }
  }
}

struct WinShellLaunch {
  WinShellSpec Shell;
  StrView ShellPath;
  StrView CommandLine;
  wchar_t* ScriptWide;
};

static bool Exec_PrepareWindowsShellCommand(Arena* arena, StrView command,
                                            bool allowInteractive,
                                            WinShellLaunch* out, StrView* err) {
  *out = {};
  if (!Exec_ResolveWindowsShell(arena, &out->Shell) ||
      !Win32_Utf8(arena, out->Shell.Path, (u32)wcslen(out->Shell.Path),
                  &out->ShellPath)) {
    *err = SV("failed to resolve shell executable");
    return false;
  }

  bool isGitBash = out->Shell.Kind == WinShellKind::GitBash;
  StrView scriptUtf8 = {};
  if (!allowInteractive || command.Length) {
    if (isGitBash) {
      if (command.Length > 8192) {
        out->ScriptWide = Exec_WriteTempScript(
            arena, L"clippi-sh-", L".sh", {}, command, {}, &scriptUtf8);
        if (!out->ScriptWide) {
          *err = SV("failed to create temporary shell script");
          return false;
        }
      }
    } else {
      out->ScriptWide =
          Exec_WritePowerShellTempScript(arena, command, &scriptUtf8);
      if (!out->ScriptWide) {
        *err = SV("failed to create temporary PowerShell script");
        return false;
      }
    }
  }

  StrBuf cmd = StrBuf_Make(
      arena, out->ShellPath.Length +
                 (out->ScriptWide ? scriptUtf8.Length : command.Length) + 128);
  Exec_AppendWindowsArg(&cmd, out->ShellPath);
  if (isGitBash) {
    if (out->ScriptWide) {
      StrBuf_AppendChar(&cmd, ' ');
      Exec_AppendWindowsArg(&cmd, scriptUtf8);
    } else if (!allowInteractive || command.Length) {
      StrBuf_AppendCStr(&cmd, " -c ");
      Exec_AppendWindowsArg(&cmd, command);
    } else {
      StrBuf_AppendCStr(&cmd, " -s");
    }
  } else if (out->ScriptWide) {
    StrBuf_AppendCStr(
        &cmd, " -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File ");
    Exec_AppendWindowsArg(&cmd, scriptUtf8);
  } else {
    StrBuf_AppendCStr(
        &cmd, " -NoLogo -NoProfile -ExecutionPolicy Bypass -Command -");
  }
  out->CommandLine = StrBuf_View(&cmd);
  return true;
}

ExecResult Exec_RunStreaming(Arena* arena, StrView workingDirectory, StrView command, u32 timeoutMs,
                             volatile i32* abort, ExecChunkFn onData,
                             void* user, const ExecSandbox* sandbox) {
  ExecResult res = {};
  res.ExitCode = -1;
  bool sandboxed = sandbox && sandbox->Enabled;

  WinShellLaunch launch = {};
  if (!Exec_PrepareWindowsShellCommand(arena, command, false, &launch,
                                       &res.Output))
    return res;

  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE rd = nullptr, wr = nullptr;
  ExecSpawnGuard spawning;
  if (!CreatePipe(&rd, &wr, &sa, 0)) {
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    res.Output = SV("failed to create pipe");
    return res;
  }
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           OPEN_EXISTING, 0, nullptr);
  if (nul == INVALID_HANDLE_VALUE) {
    CloseHandle(rd);
    CloseHandle(wr);
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    res.Output = SV("failed to open the null device");
    return res;
  }

  HANDLE job = Exec_CreateKillOnCloseJob(sandboxed);
  if (!job) {
    CloseHandle(nul);
    CloseHandle(rd);
    CloseHandle(wr);
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    res.Output = SV("failed to configure job object");
    return res;
  }

  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = wr;
  si.hStdError = wr;
  si.hStdInput = nul;

  PROCESS_INFORMATION pinfo = {};
  bool ok = Exec_StartProcess(launch.ShellPath, launch.CommandLine, workingDirectory,
                              &si, &pinfo, true, sandboxed,
                              launch.Shell.Kind == WinShellKind::GitBash,
                              launch.Shell.PathPrefix);
  CloseHandle(nul);
  CloseHandle(wr);
  spawning.Release();
  if (!ok) {
    CloseHandle(job);
    CloseHandle(rd);
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    res.Output = SV("failed to start process");
    return res;
  }
  if (!AssignProcessToJobObject(job, pinfo.hProcess) || ResumeThread(pinfo.hThread) == (DWORD)-1) {
    TerminateProcess(pinfo.hProcess, 1);
    CloseHandle(pinfo.hProcess);
    CloseHandle(pinfo.hThread);
    CloseHandle(job);
    CloseHandle(rd);
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    res.Output = SV("failed to start process in job object");
    return res;
  }
  res.Spawned = true;

  DWORD start = GetTickCount();
  char buf[4096];
  for (;;) {
    if ((abort && Atomic_LoadI32(abort)) || (timeoutMs && (GetTickCount() - start) > timeoutMs)) {
      TerminateJobObject(job, 1);
      res.TimedOut = !(abort && Atomic_LoadI32(abort));
      break;
    }
    DWORD avail = 0;
    BOOL peeked = PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr);
    if (!peeked && GetLastError() != ERROR_BROKEN_PIPE) {
      res.Output = SVL("failed to read process output");
      TerminateJobObject(job, 1);
      break;
    }
    if (peeked && avail > 0) {
      DWORD toRead = avail > sizeof(buf) ? (DWORD)sizeof(buf) : avail;
      DWORD n = 0;
      if (ReadFile(rd, buf, toRead, &n, nullptr) && n > 0) {
        if (onData && !onData(user, StrView{buf, (u32)n})) {
          TerminateJobObject(job, 1);
          break;
        }
      } else {
        res.Output = SVL("failed to read process output");
        TerminateJobObject(job, 1);
        break;
      }
    } else if (WaitForSingleObject(pinfo.hProcess, 10) == WAIT_OBJECT_0) {
      for (;;) {
        if ((abort && Atomic_LoadI32(abort)) ||
            (timeoutMs && GetTickCount() - start > timeoutMs)) {
          TerminateJobObject(job, 1);
          res.TimedOut = !(abort && Atomic_LoadI32(abort));
          break;
        }
        DWORD a2 = 0;
        BOOL drainPeeked = PeekNamedPipe(rd, nullptr, 0, nullptr, &a2, nullptr);
        if (!drainPeeked && GetLastError() != ERROR_BROKEN_PIPE) {
          res.Output = SVL("failed to read process output");
          TerminateJobObject(job, 1);
          break;
        }
        if (!drainPeeked || !a2) break;
        DWORD toRead = a2 > sizeof(buf) ? (DWORD)sizeof(buf) : a2;
        DWORD n = 0;
        if (ReadFile(rd, buf, toRead, &n, nullptr) && n > 0) {
          if (onData && !onData(user, StrView{buf, (u32)n})) {
            TerminateJobObject(job, 1);
            break;
          }
        } else {
          res.Output = SVL("failed to read process output");
          TerminateJobObject(job, 1);
          break;
        }
      }
      break;
    }
  }

  WaitForSingleObject(pinfo.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(pinfo.hProcess, &code);
  res.ExitCode = (i32)code;
  CloseHandle(rd);
  CloseHandle(pinfo.hProcess);
  CloseHandle(pinfo.hThread);
  CloseHandle(job);
  if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
  return res;
}

ExecResult Exec_RunShellInput(Arena* arena, StrView workingDirectory, StrView command, StrView input,
                              u32 timeoutMs, volatile i32* abort, StrBuf* output,
                              u32 outputLimit) {
  ExecResult res = {};
  res.ExitCode = -1;
  res.Output = StrView{"", 0};
  if (input.Length >= EXEC_INPUT_PIPE_BYTES) {
    res.Output = SV("hook payload is too large for the stdin pipe");
    return res;
  }

  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE inRead = nullptr, inWrite = nullptr;
  ExecSpawnGuard spawning;
  if (!CreatePipe(&inRead, &inWrite, &sa, EXEC_INPUT_PIPE_BYTES)) {
    res.Output = SV("failed to create stdin pipe");
    return res;
  }
  SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);

  HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           &sa, OPEN_EXISTING, 0, nullptr);
  if (nul == INVALID_HANDLE_VALUE) {
    CloseHandle(inRead);
    CloseHandle(inWrite);
    res.Output = SV("failed to open the null device");
    return res;
  }

  HANDLE outRead = nullptr, outWrite = nullptr;
  if (output && !CreatePipe(&outRead, &outWrite, &sa, 0)) {
    CloseHandle(nul);
    CloseHandle(inRead);
    CloseHandle(inWrite);
    res.Output = SV("failed to create stdout pipe");
    return res;
  }
  if (outRead) SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

  StrBuf cmd = StrBuf_Make(arena, command.Length + 16);
  StrBuf_AppendCStr(&cmd, "cmd.exe /c \"");
  StrBuf_Append(&cmd, command);
  StrBuf_AppendChar(&cmd, '"');

  HANDLE job = Exec_CreateKillOnCloseJob();
  if (!job) {
    CloseHandle(nul);
    CloseHandle(inRead);
    CloseHandle(inWrite);
    if (outRead) CloseHandle(outRead);
    if (outWrite) CloseHandle(outWrite);
    res.Output = SV("failed to configure job object");
    return res;
  }

  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = inRead;
  si.hStdOutput = outWrite ? outWrite : nul;
  si.hStdError = nul;

  PROCESS_INFORMATION pinfo = {};
  bool ok = Exec_StartProcess(StrView{}, StrBuf_View(&cmd), workingDirectory, &si, &pinfo);
  CloseHandle(inRead);
  CloseHandle(nul);
  if (outWrite) CloseHandle(outWrite);
  spawning.Release();
  if (!ok) {
    CloseHandle(job);
    CloseHandle(inWrite);
    if (outRead) CloseHandle(outRead);
    res.Output = SV("failed to start process");
    return res;
  }
  if (!AssignProcessToJobObject(job, pinfo.hProcess) ||
      ResumeThread(pinfo.hThread) == (DWORD)-1) {
    TerminateProcess(pinfo.hProcess, 1);
    CloseHandle(pinfo.hProcess);
    CloseHandle(pinfo.hThread);
    CloseHandle(job);
    CloseHandle(inWrite);
    if (outRead) CloseHandle(outRead);
    res.Output = SV("failed to start process in job object");
    return res;
  }
  res.Spawned = true;

  for (u32 written = 0; written < input.Length;) {
    DWORD chunk = 0;
    if (!WriteFile(inWrite, input.Data + written, input.Length - written, &chunk, nullptr) ||
        chunk == 0) {
      break;
    }
    written += (u32)chunk;
  }
  CloseHandle(inWrite);

  DWORD start = GetTickCount();
  for (;;) {
    if (outRead) Exec_DrainWindowsPipeToBuf(outRead, output, outputLimit, 1u << 16);
    if (WaitForSingleObject(pinfo.hProcess, 10) == WAIT_OBJECT_0) break;
    if (abort && Atomic_LoadI32(abort)) {
      TerminateJobObject(job, 1);
      break;
    }
    if (timeoutMs && (GetTickCount() - start) > timeoutMs) {
      res.TimedOut = true;
      TerminateJobObject(job, 1);
      break;
    }
  }

  WaitForSingleObject(pinfo.hProcess, INFINITE);
  if (outRead) {
    Exec_DrainWindowsPipeToBuf(outRead, output, outputLimit, 0);
    CloseHandle(outRead);
    res.Output = StrBuf_View(output);
  }
  DWORD code = 0;
  GetExitCodeProcess(pinfo.hProcess, &code);
  res.ExitCode = (i32)code;
  CloseHandle(pinfo.hProcess);
  CloseHandle(pinfo.hThread);
  CloseHandle(job);
  return res;
}

bool Exec_SpawnDetached(Arena* arena, StrView program, const StrView* args,
                        u32 argCount, StrView workingDirectory) {
  if (!program.Length || (argCount && !args)) return false;
  StrBuf cmd = StrBuf_Make(arena, program.Length + 64);
  Exec_AppendWindowsArg(&cmd, program);
  for (u32 i = 0; i < argCount; i++) {
    StrBuf_AppendChar(&cmd, ' ');
    Exec_AppendWindowsArg(&cmd, args[i]);
  }
  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  ExecSpawnGuard spawning;
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                           0, nullptr);
  if (nul == INVALID_HANDLE_VALUE) return false;
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = nul;
  si.hStdOutput = nul;
  si.hStdError = nul;
  wchar_t* command = Exec_Wide(arena, StrBuf_View(&cmd));
  wchar_t* cwd = workingDirectory.Length ? Exec_Wide(arena, workingDirectory) : nullptr;
  if (!command || (workingDirectory.Length && !cwd)) {
    CloseHandle(nul);
    return false;
  }
  PROCESS_INFORMATION pinfo = {};
  DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
  BOOL ok = CreateProcessW(nullptr, command, nullptr, nullptr, TRUE,
                           flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, cwd, &si, &pinfo);
  if (!ok)
    ok = CreateProcessW(nullptr, command, nullptr, nullptr, TRUE, flags, nullptr, cwd, &si,
                        &pinfo);
  CloseHandle(nul);
  spawning.Release();
  if (!ok) return false;
  CloseHandle(pinfo.hProcess);
  CloseHandle(pinfo.hThread);
  return true;
}

struct ExecProcess {
  Arena Mem;
  Mutex InLock;
  HANDLE Process;
  HANDLE Thread;
  HANDLE Job;
  HANDLE InWrite;
  HANDLE OutRead;
  wchar_t* TempScript;
  volatile i32 Killed;
  bool InClosed;
  bool Waited;
  i32 ExitCode;
};

static bool Exec_ProcessCreated(HANDLE process, u64* created) {
  FILETIME creation, exited, kernel, user;
  if (!GetProcessTimes(process, &creation, &exited, &kernel, &user)) return false;
  *created = ((u64)creation.dwHighDateTime << 32) | creation.dwLowDateTime;
  return true;
}

static void Exec_TerminateDescendants(HANDLE root) {
  struct ProcEntry {
    DWORD Pid;
    DWORD ParentPid;
  };
  struct ProcNode {
    HANDLE Process;
    DWORD Pid;
    u64 Created;
  };
  ProcNode nodes[256];
  nodes[0] = ProcNode{root, GetProcessId(root), 0};
  if (!Exec_ProcessCreated(root, &nodes[0].Created)) return;

  FILETIME now;
  GetSystemTimePreciseAsFileTime(&now);
  u64 snapshotTime = ((u64)now.dwHighDateTime << 32) | now.dwLowDateTime;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return;
  ProcEntry all[2048];
  u32 allCount = 0;
  PROCESSENTRY32W pe = {};
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      if (allCount < 2048) {
        all[allCount++] = ProcEntry{pe.th32ProcessID, pe.th32ParentProcessID};
      }
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);

  // Windows reuses PIDs and never clears a dead parent's, so a matching ParentPid
  // can belong to an unrelated process. Only one created no earlier than its parent is a child.
  u32 count = 1;
  for (u32 head = 0; head < count; head++) {
    for (u32 i = 0; i < allCount && count < 256; i++) {
      if (all[i].ParentPid != nodes[head].Pid) continue;
      HANDLE child = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
                                 FALSE, all[i].Pid);
      if (!child) continue;
      u64 created = 0;
      if (Exec_ProcessCreated(child, &created) && created >= nodes[head].Created &&
          created <= snapshotTime) {
        nodes[count++] = ProcNode{child, all[i].Pid, created};
      } else {
        CloseHandle(child);
      }
    }
  }
  for (u32 i = count; i > 1; i--) {
    TerminateProcess(nodes[i - 1].Process, 1);
    CloseHandle(nodes[i - 1].Process);
  }
}

ExecProcess* Exec_ProcessStart(StrView workingDirectory, StrView command,
                               const ExecSandbox* sandbox, StrBuf* err) {
  bool sandboxed = sandbox && sandbox->Enabled;
  Arena mem = ArenaCreate((usize)16 << 10);

  WinShellLaunch launch = {};
  StrView prepErr = {};
  if (!Exec_PrepareWindowsShellCommand(&mem, command, true, &launch, &prepErr)) {
    if (err) StrBuf_Append(err, prepErr);
    ArenaRelease(&mem);
    return nullptr;
  }

  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE inRead = nullptr, inWrite = nullptr;
  HANDLE outRead = nullptr, outWrite = nullptr;
  ExecSpawnGuard spawning;
  if (!CreatePipe(&inRead, &inWrite, &sa, 0) ||
      !CreatePipe(&outRead, &outWrite, &sa, 0)) {
    if (inRead) CloseHandle(inRead);
    if (inWrite) CloseHandle(inWrite);
    if (outRead) CloseHandle(outRead);
    if (outWrite) CloseHandle(outWrite);
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    if (err) StrBuf_AppendCStr(err, "failed to create pipes");
    ArenaRelease(&mem);
    return nullptr;
  }
  SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

  HANDLE job = Exec_CreateKillOnCloseJob(sandboxed);
  if (!job) {
    CloseHandle(inRead);
    CloseHandle(inWrite);
    CloseHandle(outRead);
    CloseHandle(outWrite);
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    if (err) StrBuf_AppendCStr(err, "failed to configure job object");
    ArenaRelease(&mem);
    return nullptr;
  }

  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = inRead;
  si.hStdOutput = outWrite;
  si.hStdError = outWrite;

  PROCESS_INFORMATION pinfo = {};
  bool ok = Exec_StartProcess(launch.ShellPath, launch.CommandLine, workingDirectory,
                              &si, &pinfo, true, sandboxed,
                              launch.Shell.Kind == WinShellKind::GitBash,
                              launch.Shell.PathPrefix);
  CloseHandle(inRead);
  CloseHandle(outWrite);
  spawning.Release();
  if (!ok) {
    CloseHandle(job);
    CloseHandle(inWrite);
    CloseHandle(outRead);
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    if (err) StrBuf_AppendCStr(err, "failed to start process");
    ArenaRelease(&mem);
    return nullptr;
  }
  if (!AssignProcessToJobObject(job, pinfo.hProcess) ||
      ResumeThread(pinfo.hThread) == (DWORD)-1) {
    TerminateProcess(pinfo.hProcess, 1);
    CloseHandle(pinfo.hProcess);
    CloseHandle(pinfo.hThread);
    CloseHandle(job);
    CloseHandle(inWrite);
    CloseHandle(outRead);
    if (launch.ScriptWide) DeleteFileW(launch.ScriptWide);
    if (err) StrBuf_AppendCStr(err, "failed to start process in job object");
    ArenaRelease(&mem);
    return nullptr;
  }

  ExecProcess* proc = ArenaPushStruct(&mem, ExecProcess);
  *proc = {};
  proc->Mem = mem;
  Mutex_Init(&proc->InLock);
  proc->Process = pinfo.hProcess;
  proc->Thread = pinfo.hThread;
  proc->Job = job;
  proc->InWrite = inWrite;
  proc->OutRead = outRead;
  proc->TempScript = launch.ScriptWide;
  proc->ExitCode = -1;
  return proc;
}

bool Exec_ProcessWrite(ExecProcess* proc, StrView data, volatile i32* abort) {
  if (!proc) return false;
  ScopedLock guard(&proc->InLock);
  if (proc->InClosed || !proc->InWrite) return false;
  for (u32 off = 0; off < data.Length;) {
    if (abort && Atomic_LoadI32(abort)) return false;
    DWORD written = 0;
    if (!WriteFile(proc->InWrite, data.Data + off, data.Length - off, &written,
                   nullptr) ||
        written == 0) {
      return false;
    }
    off += (u32)written;
  }
  return true;
}

void Exec_ProcessCloseStdin(ExecProcess* proc) {
  if (!proc) return;
  ScopedLock guard(&proc->InLock);
  if (!proc->InClosed && proc->InWrite) {
    CloseHandle(proc->InWrite);
    proc->InWrite = nullptr;
    proc->InClosed = true;
  }
}

i32 Exec_ProcessRead(ExecProcess* proc, char* buf, u32 cap) {
  if (!proc || !proc->OutRead || !buf || !cap) return -1;
  if (Atomic_LoadI32(&proc->Killed)) return 0;
  DWORD read = 0;
  BOOL ok = ReadFile(proc->OutRead, buf, (DWORD)cap, &read, nullptr);
  if (ok && read > 0) return (i32)read;
  DWORD err = ok ? 0 : GetLastError();
  if (!ok && (err == ERROR_BROKEN_PIPE || err == ERROR_OPERATION_ABORTED))
    return 0;
  return ok ? 0 : -1;
}

void Exec_ProcessKill(ExecProcess* proc) {
  if (!proc) return;
  Atomic_StoreI32(&proc->Killed, 1);
  Exec_ProcessCloseStdin(proc);
  if (proc->Process) Exec_TerminateDescendants(proc->Process);
  if (proc->Job) TerminateJobObject(proc->Job, 1);
  if (proc->Process) TerminateProcess(proc->Process, 1);
  if (proc->OutRead) CancelIoEx(proc->OutRead, nullptr);
}

i32 Exec_ProcessWait(ExecProcess* proc) {
  if (!proc) return -1;
  if (!proc->Waited && proc->Process) {
    WaitForSingleObject(proc->Process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(proc->Process, &code);
    proc->ExitCode = (i32)code;
    proc->Waited = true;
  }
  return proc->ExitCode;
}

void Exec_ProcessDestroy(ExecProcess* proc) {
  if (!proc) return;
  Exec_ProcessCloseStdin(proc);
  if (proc->OutRead) CloseHandle(proc->OutRead);
  if (proc->Process) CloseHandle(proc->Process);
  if (proc->Thread) CloseHandle(proc->Thread);
  if (proc->Job) CloseHandle(proc->Job);
  if (proc->TempScript) DeleteFileW(proc->TempScript);
  Mutex_Destroy(&proc->InLock);
  Arena mem = proc->Mem;
  ArenaRelease(&mem);
}

#else
#include <poll.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#endif
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

bool Exec_UsesPowerShell() { return false; }

StrView Exec_ShellLabel() {
#if defined(__APPLE__)
  return SVL("macOS (bash)");
#else
  return SVL("Linux (bash)");
#endif
}

static pthread_mutex_t g_execSpawnLock = PTHREAD_MUTEX_INITIALIZER;

struct ExecSpawnGuard {
  bool Held;
  ExecSpawnGuard() : Held(true) { pthread_mutex_lock(&g_execSpawnLock); }
  ~ExecSpawnGuard() { Release(); }
  void Release() {
    if (Held) pthread_mutex_unlock(&g_execSpawnLock);
    Held = false;
  }
  ExecSpawnGuard(const ExecSpawnGuard&) = delete;
  ExecSpawnGuard& operator=(const ExecSpawnGuard&) = delete;
};

static int Exec_Pipe(int fds[2]) {
  if (pipe(fds) != 0) return -1;
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(fds[1], F_SETFD, FD_CLOEXEC);
  return 0;
}

static pid_t Exec_Fork(Arena* arena, StrView workingDirectory, StrView* error) {
  const char* cwd = nullptr;
  int ready[2] = {-1, -1};
  if (workingDirectory.Length) {
    if (memchr(workingDirectory.Data, 0, workingDirectory.Length)) {
      *error = SVL("invalid working directory");
      return -1;
    }
    cwd = StrView_DupCStr(arena, workingDirectory);
    if (Exec_Pipe(ready) != 0) {
      *error = SVL("pipe failed");
      return -1;
    }
  }

  pid_t pid = fork();
  if (pid < 0) *error = SVL("fork failed");
  if (!cwd) return pid;
  if (pid == 0) {
    close(ready[0]);
    if (chdir(cwd) != 0) _exit(127);
    ssize_t n;
    do {
      n = write(ready[1], "1", 1);
    } while (n < 0 && errno == EINTR);
    if (n != 1) _exit(127);
    close(ready[1]);
    return 0;
  }
  close(ready[1]);
  if (pid < 0) {
    close(ready[0]);
    return -1;
  }
  char byteRead;
  ssize_t n;
  do {
    n = read(ready[0], &byteRead, 1);
  } while (n < 0 && errno == EINTR);
  close(ready[0]);
  if (n == 1) return pid;
  if (n < 0) kill(pid, SIGKILL);
  while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
  *error = SVL("failed to enter working directory");
  return -1;
}

static pthread_once_t g_execSigPipeOnce = PTHREAD_ONCE_INIT;

static void Exec_SetSigPipeIgnored() { signal(SIGPIPE, SIG_IGN); }

static void Exec_IgnoreSigPipeOnce() {
  pthread_once(&g_execSigPipeOnce, Exec_SetSigPipeIgnored);
}

static u64 Exec_ElapsedMillis(const struct timespec* from, const struct timespec* to) {
  i64 ns = (i64)(to->tv_sec - from->tv_sec) * 1000000000ll +
           ((i64)to->tv_nsec - (i64)from->tv_nsec);
  return ns > 0 ? (u64)(ns / 1000000ll) : 0;
}

static char* Exec_DupPosixArg(Arena* arena, StrView arg) {
  char* result = (char*)ArenaAlloc(arena, arg.Length + 1u, 1);
  if (arg.Length) memcpy(result, arg.Data, arg.Length);
  result[arg.Length] = '\0';
  return result;
}

static void Exec_DrainPosixPipeToBuf(int fd, StrBuf* out, u32 limit, u32 budget) {
  char buf[4096];
  for (u32 consumed = 0; !budget || consumed < budget;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n > 0) {
      consumed += (u32)n;
      if (!limit || out->Length < limit) {
        u32 keep = (u32)n;
        if (limit && out->Length + keep > limit) keep = limit - out->Length;
        StrBuf_Append(out, StrView{buf, keep});
      }
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    return;
  }
}

#if defined(__linux__)
static long Exec_LandlockAbi() {
#if defined(__NR_landlock_create_ruleset) && defined(__NR_landlock_add_rule) && \
    defined(__NR_landlock_restrict_self)
  return syscall(__NR_landlock_create_ruleset, nullptr, 0, 1u);
#else
  return 0;
#endif
}

bool Exec_SandboxLimitsNetwork() { return Exec_LandlockAbi() >= 4; }

StrView Exec_SandboxWarning() {
  long abi = Exec_LandlockAbi();
  if (abi < 1)
    return SVL("Shell commands have no file or network limits because Landlock is "
               "not available on this system.");
  if (abi < 4)
    return SVL("Shell commands can always use the network because this kernel's "
               "Landlock is too old to block it.");
  return {};
}
#else
bool Exec_SandboxLimitsNetwork() { return true; }
StrView Exec_SandboxWarning() { return {}; }
#endif

#if defined(__linux__) && defined(__NR_landlock_create_ruleset) && \
    defined(__NR_landlock_add_rule) && defined(__NR_landlock_restrict_self)
struct ClippiLandlockRulesetAttr {
  u64 HandledAccessFs;
  u64 HandledAccessNet;
};

struct ClippiLandlockPathBeneathAttr {
  u64 AllowedAccess;
  i32 ParentFd;
} __attribute__((packed));

static void Exec_AddLandlockPath(int rulesetFd, const char* path, u64 dirAccess,
                                 u64 fileAccess) {
  if (!path || !path[0]) return;
  int fd = open(path, O_PATH | O_CLOEXEC);
  if (fd < 0) return;
  struct stat st = {};
  if (fstat(fd, &st) == 0) {
    ClippiLandlockPathBeneathAttr rule = {};
    rule.AllowedAccess = S_ISDIR(st.st_mode) ? dirAccess : fileAccess;
    rule.ParentFd = fd;
    (void)syscall(__NR_landlock_add_rule, rulesetFd, 1 ,
                  &rule, 0);
  }
  close(fd);
}

static void Exec_ApplyLinuxLandlock(const char* const* writableRoots,
                                    u32 writableRootCount, bool allowNetwork) {
  long abi = Exec_LandlockAbi();
  if (abi < 1) return;

  u64 writeFs = (1ull << 1) | (1ull << 4) | (1ull << 5) | (1ull << 6) |
                (1ull << 7) | (1ull << 8) | (1ull << 9) | (1ull << 10) |
                (1ull << 11) | (1ull << 12);
  u64 fileFs = (1ull << 1);
  if (abi >= 2) writeFs |= (1ull << 13);
  if (abi >= 3) {
    writeFs |= (1ull << 14);
    fileFs |= (1ull << 14);
  }

  ClippiLandlockRulesetAttr attr = {};
  attr.HandledAccessFs = writeFs;
  size_t attrSize = sizeof(attr.HandledAccessFs);
  if (abi >= 4 && !allowNetwork) {
    attr.HandledAccessNet = (1ull << 0) | (1ull << 1);
    attrSize = sizeof(attr);
  }

  int rulesetFd = (int)syscall(__NR_landlock_create_ruleset, &attr, attrSize, 0);
  if (rulesetFd < 0) return;

  static const char* const kDefaultWritable[] = {
      "/tmp",      "/var/tmp", "/dev/null", "/dev/zero",
      "/dev/full", "/dev/tty", "/dev/pts",  "/dev/shm",
  };
  for (u32 i = 0; i < (u32)(sizeof(kDefaultWritable) / sizeof(kDefaultWritable[0]));
       i++) {
    Exec_AddLandlockPath(rulesetFd, kDefaultWritable[i], writeFs, fileFs);
  }
  for (u32 i = 0; i < writableRootCount; i++) {
    Exec_AddLandlockPath(rulesetFd, writableRoots[i], writeFs, fileFs);
  }

  (void)syscall(__NR_landlock_restrict_self, rulesetFd, 0);
  close(rulesetFd);
}
#endif

ExecResult Exec_RunStreaming(Arena* arena, StrView workingDirectory, StrView command, u32 timeoutMs,
                             volatile i32* abort, ExecChunkFn onData,
                             void* user, const ExecSandbox* sandbox) {
  ExecResult res = {};
  res.ExitCode = -1;

  int fds[2];
  ExecSpawnGuard spawning;
  if (Exec_Pipe(fds) != 0) {
    res.Output = SV("pipe failed");
    return res;
  }

  const char* cmd = StrView_DupCStr(arena, command);
  bool sandboxed = sandbox && sandbox->Enabled;
#if defined(__APPLE__)
  const char* sbpl = nullptr;
  if (sandboxed) {
    StrView profile = Exec_BuildMacOSSandboxProfile(arena, sandbox);
    sbpl = StrView_DupCStr(arena, profile);
  }
#elif defined(__linux__)
  const char** writableRoots = nullptr;
  u32 writableRootCount = 0;
  bool allowNetwork = sandbox ? sandbox->AllowNetwork : false;
  if (sandboxed) {
    const char* tmp = getenv("TMPDIR");
    u32 maxRoots = sandbox->WritableRootCount + (tmp && tmp[0] ? 1u : 0u);
    if (maxRoots) {
      writableRoots = ArenaPushArray(arena, const char*, maxRoots);
      if (tmp && tmp[0]) writableRoots[writableRootCount++] = tmp;
      for (u32 i = 0; i < sandbox->WritableRootCount; i++) {
        if (sandbox->WritableRoots[i].Length) {
          writableRoots[writableRootCount++] =
              StrView_DupCStr(arena, sandbox->WritableRoots[i]);
        }
      }
    }
  }
#endif

  const char* scrubEnv[96];
  u32 scrubEnvCount = SecretRegistry_CopyScrubbedEnvNames(arena, scrubEnv, 96);

  pid_t pid = Exec_Fork(arena, workingDirectory, &res.Output);
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return res;
  }
  if (pid == 0) {
    setpgid(0, 0);
    for (u32 i = 0; i < scrubEnvCount; i++) unsetenv(scrubEnv[i]);
    int nullFd = open("/dev/null", O_RDONLY);
    if (nullFd >= 0) {
      dup2(nullFd, STDIN_FILENO);
      close(nullFd);
    }
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[0]);
    close(fds[1]);
#if defined(__APPLE__)
    if (sandboxed && sbpl) {
      setenv("CLIPPI_SANDBOX", "1", 1);
      execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p", sbpl, "/bin/bash",
            "-lc", cmd, (char*)nullptr);
      _exit(127);
    }
#elif defined(__linux__)
    if (sandboxed) {
      setenv("CLIPPI_SANDBOX", "1", 1);
      prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
      struct rlimit rl = {0, 0};
      setrlimit(RLIMIT_CORE, &rl);
#if defined(__NR_landlock_create_ruleset) && defined(__NR_landlock_add_rule) && \
    defined(__NR_landlock_restrict_self)
      Exec_ApplyLinuxLandlock(writableRoots, writableRootCount, allowNetwork);
#endif
    }
#endif
    execl("/bin/bash", "bash", "-lc", cmd, (char*)nullptr);
    execl("/bin/sh", "sh", "-c", cmd, (char*)nullptr);
    _exit(127);
  }
  close(fds[1]);
  spawning.Release();
  setpgid(pid, pid);
  res.Spawned = true;

  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  char buf[4096];
  bool childExited = false;
  int status = 0;
  for (;;) {
    struct pollfd p = {fds[0], POLLIN, 0};
    int pr = poll(&p, 1, 50);
    if ((pr < 0 && errno != EINTR) || (pr > 0 && (p.revents & (POLLERR | POLLNVAL)))) {
      res.Output = SVL("failed to read process output");
      kill(-pid, SIGKILL);
      break;
    }
    if (pr > 0 && (p.revents & (POLLIN | POLLHUP))) {
      ssize_t n = read(fds[0], buf, sizeof(buf));
      if (n > 0) {
        if (onData && !onData(user, StrView{buf, (u32)n})) {
          kill(-pid, SIGKILL);
          break;
        }
      } else if (n == 0)
        break;
      else if (errno != EINTR) {
        res.Output = SVL("failed to read process output");
        kill(-pid, SIGKILL);
        break;
      }
    }
    pid_t waited = waitpid(pid, &status, WNOHANG);
    if (waited == pid) {
      childExited = true;
      for (u32 drained = 0; drained < (256u << 10);) {
        struct pollfd dp = {fds[0], POLLIN, 0};
        int dr = poll(&dp, 1, 0);
        if (dr <= 0 || !(dp.revents & POLLIN)) break;
        ssize_t n = read(fds[0], buf, sizeof(buf));
        if (n > 0) {
          drained += (u32)n;
          if (onData && !onData(user, StrView{buf, (u32)n})) break;
        } else if (n < 0 && errno == EINTR) {
          continue;
        } else {
          break;
        }
      }
      break;
    }
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    u64 elapsed = Exec_ElapsedMillis(&t0, &t1);
    if ((abort && Atomic_LoadI32(abort)) || (timeoutMs && elapsed > timeoutMs)) {
      kill(-pid, SIGKILL);
      res.TimedOut = !(abort && Atomic_LoadI32(abort));
      break;
    }
  }
  close(fds[0]);
  if (!childExited) {
    for (;;) {
      pid_t waited = waitpid(pid, &status, WNOHANG);
      if (waited == pid) break;
      if (waited < 0) {
        if (errno == EINTR) continue;
        res.Output = SVL("failed to wait for process");
        return res;
      }
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      bool cancelled = abort && Atomic_LoadI32(abort);
      if (cancelled || (timeoutMs && Exec_ElapsedMillis(&t0, &now) > timeoutMs)) {
        kill(-pid, SIGKILL);
        res.TimedOut = !cancelled;
      }
      Sleep_Ms(10);
    }
  }
  res.ExitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return res;
}

ExecResult Exec_RunShellInput(Arena* arena, StrView workingDirectory, StrView command, StrView input,
                              u32 timeoutMs, volatile i32* abort, StrBuf* output,
                              u32 outputLimit) {
  ExecResult res = {};
  res.ExitCode = -1;
  res.Output = StrView{"", 0};
  if (input.Length >= EXEC_INPUT_PIPE_BYTES) {
    res.Output = SV("hook payload is too large for the stdin pipe");
    return res;
  }

  int fds[2];
  ExecSpawnGuard spawning;
  if (Exec_Pipe(fds) != 0) {
    res.Output = SV("pipe failed");
    return res;
  }

  int outFds[2] = {-1, -1};
  if (output && Exec_Pipe(outFds) != 0) {
    close(fds[0]);
    close(fds[1]);
    res.Output = SV("pipe failed");
    return res;
  }

  const char* cmd = StrView_DupCStr(arena, command);

  pid_t pid = Exec_Fork(arena, workingDirectory, &res.Output);
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    if (outFds[0] >= 0) {
      close(outFds[0]);
      close(outFds[1]);
    }
    return res;
  }
  if (pid == 0) {
    setpgid(0, 0);
    dup2(fds[0], STDIN_FILENO);
    close(fds[0]);
    close(fds[1]);
    if (outFds[0] >= 0) close(outFds[0]);
    int nul = open("/dev/null", O_WRONLY);
    if (outFds[1] >= 0) {
      dup2(outFds[1], STDOUT_FILENO);
    } else if (nul >= 0) {
      dup2(nul, STDOUT_FILENO);
    }
    if (nul >= 0) {
      dup2(nul, STDERR_FILENO);
      close(nul);
    }
    if (outFds[1] >= 0) close(outFds[1]);
    execl("/bin/sh", "sh", "-c", cmd, (char*)nullptr);
    _exit(127);
  }
  close(fds[0]);
  if (outFds[1] >= 0) close(outFds[1]);
  spawning.Release();
  setpgid(pid, pid);
  res.Spawned = true;

  Exec_IgnoreSigPipeOnce();
  for (u32 written = 0; written < input.Length;) {
    ssize_t n = write(fds[1], input.Data + written, input.Length - written);
    if (n > 0) {
      written += (u32)n;
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  close(fds[1]);

  if (outFds[0] >= 0) {
    int flags = fcntl(outFds[0], F_GETFL, 0);
    if (flags >= 0) fcntl(outFds[0], F_SETFL, flags | O_NONBLOCK);
  }

  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  int status = 0;
  for (;;) {
    if (outFds[0] >= 0) Exec_DrainPosixPipeToBuf(outFds[0], output, outputLimit, 1u << 16);
    pid_t done = waitpid(pid, &status, WNOHANG);
    if (done == pid) break;
    if (done < 0 && errno != EINTR) break;

    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    u64 elapsed = Exec_ElapsedMillis(&t0, &t1);
    if ((abort && Atomic_LoadI32(abort)) || (timeoutMs && elapsed > timeoutMs)) {
      res.TimedOut = !(abort && Atomic_LoadI32(abort));
      kill(-pid, SIGKILL);
      waitpid(pid, &status, 0);
      break;
    }
    struct timespec nap = {0, 5 * 1000 * 1000};
    nanosleep(&nap, nullptr);
  }
  if (outFds[0] >= 0) {
    Exec_DrainPosixPipeToBuf(outFds[0], output, outputLimit, 0);
    close(outFds[0]);
    res.Output = StrBuf_View(output);
  }
  res.ExitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return res;
}

bool Exec_SpawnDetached(Arena* arena, StrView program, const StrView* args,
                        u32 argCount, StrView workingDirectory) {
  if (!program.Length || (argCount && !args)) return false;
  char** argv = ArenaPushArray(arena, char*, argCount + 2);
  argv[0] = Exec_DupPosixArg(arena, program);
  for (u32 i = 0; i < argCount; i++) argv[i + 1] = Exec_DupPosixArg(arena, args[i]);
  argv[argCount + 1] = nullptr;
  const char* cwd = workingDirectory.Length
                        ? StrView_DupCStr(arena, workingDirectory)
                        : nullptr;
  ExecSpawnGuard spawning;
  pid_t pid = fork();
  if (pid != 0) spawning.Release();
  if (pid < 0) return false;
  if (pid == 0) {
    setsid();
    pid_t grandchild = fork();
    if (grandchild != 0) _exit(grandchild < 0 ? 1 : 0);
    int nul = open("/dev/null", O_RDWR);
    if (nul >= 0) {
      dup2(nul, STDIN_FILENO);
      dup2(nul, STDOUT_FILENO);
      dup2(nul, STDERR_FILENO);
      if (nul > STDERR_FILENO) close(nul);
    }
    if (cwd && chdir(cwd) != 0) _exit(127);
    execv(argv[0], argv);
    _exit(127);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) return false;
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

struct ExecProcess {
  Arena Mem;
  Mutex InLock;
  pid_t Pid;
  int InWrite;
  int OutRead;
  bool InClosed;
  bool Waited;
  i32 ExitCode;
};

ExecProcess* Exec_ProcessStart(StrView workingDirectory, StrView command,
                               const ExecSandbox* sandbox, StrBuf* err) {
  Exec_IgnoreSigPipeOnce();
  Arena mem = ArenaCreate((usize)16 << 10);

  const char* cmd = command.Length ? StrView_DupCStr(&mem, command) : nullptr;
  bool sandboxed = sandbox && sandbox->Enabled;
#if defined(__APPLE__)
  const char* sbpl = nullptr;
  if (sandboxed) {
    StrView profile = Exec_BuildMacOSSandboxProfile(&mem, sandbox);
    sbpl = StrView_DupCStr(&mem, profile);
  }
#elif defined(__linux__)
  const char** writableRoots = nullptr;
  u32 writableRootCount = 0;
  bool allowNetwork = sandbox ? sandbox->AllowNetwork : false;
  if (sandboxed) {
    const char* tmp = getenv("TMPDIR");
    u32 maxRoots = sandbox->WritableRootCount + (tmp && tmp[0] ? 1u : 0u);
    if (maxRoots) {
      writableRoots = ArenaPushArray(&mem, const char*, maxRoots);
      if (tmp && tmp[0]) writableRoots[writableRootCount++] = tmp;
      for (u32 i = 0; i < sandbox->WritableRootCount; i++) {
        if (sandbox->WritableRoots[i].Length) {
          writableRoots[writableRootCount++] =
              StrView_DupCStr(&mem, sandbox->WritableRoots[i]);
        }
      }
    }
  }
#endif

  int inPipe[2] = {-1, -1};
  int outPipe[2] = {-1, -1};
  ExecSpawnGuard spawning;
  if (Exec_Pipe(inPipe) != 0) {
    if (err) StrBuf_AppendCStr(err, "pipe failed");
    ArenaRelease(&mem);
    return nullptr;
  }
  if (Exec_Pipe(outPipe) != 0) {
    close(inPipe[0]);
    close(inPipe[1]);
    if (err) StrBuf_AppendCStr(err, "pipe failed");
    ArenaRelease(&mem);
    return nullptr;
  }

  const char* scrubEnv[96];
  u32 scrubEnvCount = SecretRegistry_CopyScrubbedEnvNames(&mem, scrubEnv, 96);

  StrView spawnError = {};
  pid_t pid = Exec_Fork(&mem, workingDirectory, &spawnError);
  if (pid < 0) {
    close(inPipe[0]);
    close(inPipe[1]);
    close(outPipe[0]);
    close(outPipe[1]);
    if (err) StrBuf_Append(err, spawnError);
    ArenaRelease(&mem);
    return nullptr;
  }
  if (pid == 0) {
    setpgid(0, 0);
    for (u32 i = 0; i < scrubEnvCount; i++) unsetenv(scrubEnv[i]);
    dup2(inPipe[0], STDIN_FILENO);
    dup2(outPipe[1], STDOUT_FILENO);
    dup2(outPipe[1], STDERR_FILENO);
    close(inPipe[0]);
    close(inPipe[1]);
    close(outPipe[0]);
    close(outPipe[1]);
#if defined(__APPLE__)
    if (sandboxed && sbpl) {
      setenv("CLIPPI_SANDBOX", "1", 1);
      if (cmd) {
        execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p", sbpl, "/bin/bash",
              "-lc", cmd, (char*)nullptr);
      } else {
        execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p", sbpl, "/bin/bash",
              "-l", (char*)nullptr);
      }
      _exit(127);
    }
#elif defined(__linux__)
    if (sandboxed) {
      setenv("CLIPPI_SANDBOX", "1", 1);
      prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
      struct rlimit rl = {0, 0};
      setrlimit(RLIMIT_CORE, &rl);
#if defined(__NR_landlock_create_ruleset) && defined(__NR_landlock_add_rule) && \
    defined(__NR_landlock_restrict_self)
      Exec_ApplyLinuxLandlock(writableRoots, writableRootCount, allowNetwork);
#endif
    }
#endif
    if (cmd) {
      execl("/bin/bash", "bash", "-lc", cmd, (char*)nullptr);
      execl("/bin/sh", "sh", "-c", cmd, (char*)nullptr);
    } else {
      execl("/bin/bash", "bash", "-l", (char*)nullptr);
      execl("/bin/sh", "sh", (char*)nullptr);
    }
    _exit(127);
  }

  close(inPipe[0]);
  close(outPipe[1]);
  spawning.Release();
  setpgid(pid, pid);

  int inFlags = fcntl(inPipe[1], F_GETFL, 0);
  if (inFlags >= 0) fcntl(inPipe[1], F_SETFL, inFlags | O_NONBLOCK);

  ExecProcess* proc = ArenaPushStruct(&mem, ExecProcess);
  *proc = {};
  proc->Mem = mem;
  Mutex_Init(&proc->InLock);
  proc->Pid = pid;
  proc->InWrite = inPipe[1];
  proc->OutRead = outPipe[0];
  proc->ExitCode = -1;
  return proc;
}

bool Exec_ProcessWrite(ExecProcess* proc, StrView data, volatile i32* abort) {
  if (!proc) return false;
  ScopedLock guard(&proc->InLock);
  if (proc->InClosed || proc->InWrite < 0) return false;
  for (u32 off = 0; off < data.Length;) {
    if (abort && Atomic_LoadI32(abort)) return false;
    ssize_t n = write(proc->InWrite, data.Data + off, data.Length - off);
    if (n > 0) {
      off += (u32)n;
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      struct pollfd p = {proc->InWrite, POLLOUT, 0};
      int pr = poll(&p, 1, 50);
      if (pr < 0 && errno != EINTR) return false;
      if (pr > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
      continue;
    }
    return false;
  }
  return true;
}

void Exec_ProcessCloseStdin(ExecProcess* proc) {
  if (!proc) return;
  ScopedLock guard(&proc->InLock);
  if (!proc->InClosed && proc->InWrite >= 0) {
    close(proc->InWrite);
    proc->InWrite = -1;
    proc->InClosed = true;
  }
}

i32 Exec_ProcessRead(ExecProcess* proc, char* buf, u32 cap) {
  if (!proc || proc->OutRead < 0 || !buf || !cap) return -1;
  for (;;) {
    ssize_t n = read(proc->OutRead, buf, cap);
    if (n > 0) return (i32)n;
    if (n == 0) return 0;
    if (errno == EINTR) continue;
    return -1;
  }
}

void Exec_ProcessKill(ExecProcess* proc) {
  if (!proc) return;
  Exec_ProcessCloseStdin(proc);
  if (proc->Pid > 0) kill(-proc->Pid, SIGKILL);
}

i32 Exec_ProcessWait(ExecProcess* proc) {
  if (!proc) return -1;
  if (!proc->Waited && proc->Pid > 0) {
    int status = 0;
    for (;;) {
      pid_t r = waitpid(proc->Pid, &status, 0);
      if (r == proc->Pid) break;
      if (r < 0 && errno == EINTR) continue;
      proc->ExitCode = -1;
      proc->Waited = true;
      return proc->ExitCode;
    }
    proc->ExitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    proc->Waited = true;
  }
  return proc->ExitCode;
}

void Exec_ProcessDestroy(ExecProcess* proc) {
  if (!proc) return;
  Exec_ProcessCloseStdin(proc);
  if (proc->OutRead >= 0) close(proc->OutRead);
  Mutex_Destroy(&proc->InLock);
  Arena mem = proc->Mem;
  ArenaRelease(&mem);
}

#endif
