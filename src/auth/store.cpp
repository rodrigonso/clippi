#include "auth/store.h"

#include <stdlib.h>

#if defined(_WIN32)
#include <windows.h>
#include <aclapi.h>
#include <wincred.h>
#include "base/win32_utf8.h"
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "base/array.h"
#include "base/config_file.h"
#include "base/sysinfo.h"
#include "base/thread.h"
#include "json/json.h"

namespace {

struct Entry {
  StrView Id;
  Credential Cred;
};

bool CompleteStoreDocument(StrView content) {
  char stack[16] = {};
  u32 depth = 0;
  bool quoted = false;
  for (u32 i = 0; i < content.Length; i++) {
    char c = content.Data[i];
    if (quoted) {
      if ((u8)c < 0x20) return false;
      if (c == '\\') {
        if (++i == content.Length) return false;
      } else if (c == '"') {
        quoted = false;
      }
    } else if (c == '"') {
      quoted = true;
    } else if (c == '{' || c == '[') {
      if (depth == sizeof(stack)) return false;
      stack[depth++] = c;
    } else if (c == '}' || c == ']') {
      if (!depth || stack[--depth] != (c == '}' ? '{' : '[')) return false;
    } else if ((u8)c < 0x20 && c != '\t' && c != '\r' && c != '\n') {
      return false;
    }
  }
  return !quoted && depth == 0;
}

constexpr f64 MAX_EXACT_TIMESTAMP_MS = 9007199254740992.0;

bool IsTimestamp(JsonValue* v) {
  return v && v->Kind == JsonKind::Number && v->Number >= 0 &&
         v->Number <= MAX_EXACT_TIMESTAMP_MS && (f64)(u64)v->Number == v->Number;
}

bool ParseCred(JsonValue* v, Credential* out) {
  *out = {};
  if (!Json_IsObject(v)) return false;
  for (u32 i = 0; i < v->MemberCount; i++)
    for (u32 j = 0; j < i; j++)
      if (StrView_Eq(v->Members[i].Key, v->Members[j].Key)) return false;
  StrView type = Json_GetStr(v, "type");
  if (StrView_EqCStr(type, "api_key")) {
    JsonValue* key = Json_Get(v, "key");
    if (!key || key->Kind != JsonKind::String) return false;
    out->Kind = CredentialKind::ApiKey;
    out->ApiKey = key->Str;
    return true;
  }
  if (!StrView_EqCStr(type, "oauth")) return false;
  JsonValue* access = Json_Get(v, "access");
  JsonValue* refresh = Json_Get(v, "refresh");
  JsonValue* expires = Json_Get(v, "expires");
  JsonValue* account = Json_Get(v, "accountId");
  if (!Json_IsString(access) || !access->Str.Length || !Json_IsString(refresh) ||
      !refresh->Str.Length || !IsTimestamp(expires) ||
      (account && !Json_IsString(account)))
    return false;
  out->Kind = CredentialKind::OAuth;
  out->AccessToken = access->Str;
  out->RefreshToken = refresh->Str;
  out->ExpiresAtMs = (u64)expires->Number;
  if (account) out->AccountId = account->Str;
  return true;
}

u32 SchemaMemberCount(JsonValue* v, const Credential* c) {
  if (c->Kind == CredentialKind::ApiKey) return 2;
  return Json_Get(v, "accountId") ? 5 : 4;
}

bool CredIsWritable(const Credential* c) {
  if (c->Kind == CredentialKind::ApiKey) return true;
  return c->Kind == CredentialKind::OAuth && c->AccessToken.Length &&
         c->RefreshToken.Length && c->ExpiresAtMs <= (u64)MAX_EXACT_TIMESTAMP_MS;
}

void WriteCred(StrBuf* b, const Credential* c) {
  if (c->Kind == CredentialKind::OAuth) {
    StrBuf_AppendCStr(b, "{\"type\":\"oauth\",\"access\":");
    Json_WriteString(b, c->AccessToken);
    StrBuf_AppendCStr(b, ",\"refresh\":");
    Json_WriteString(b, c->RefreshToken);
    StrBuf_AppendCStr(b, ",\"expires\":");
    StrBuf_AppendU64(b, c->ExpiresAtMs);
    if (c->AccountId.Length) {
      StrBuf_AppendCStr(b, ",\"accountId\":");
      Json_WriteString(b, c->AccountId);
    }
    StrBuf_AppendChar(b, '}');
    return;
  }
  StrBuf_AppendCStr(b, "{\"type\":\"api_key\",\"key\":");
  Json_WriteString(b, c->ApiKey);
  StrBuf_AppendChar(b, '}');
}

bool LoadEntries(Arena* a, StrView path, Array<Entry>* entries) {
  *entries = Array_Make<Entry>(a, 8);
  StrView content = {};
  ConfigFileReadResult loaded = ConfigFile_ReadAll(a, path, &content);
  if (loaded == ConfigFileReadResult::Missing) return true;
  if (loaded != ConfigFileReadResult::Success || !CompleteStoreDocument(content))
    return false;
  JsonValue* root = Json_Parse(a, content);
  if (!Json_IsObject(root)) return false;
  for (u32 i = 0; i < root->MemberCount; i++) {
    Entry e = {};
    e.Id = root->Members[i].Key;
    JsonValue* value = root->Members[i].Value;
    if (!ParseCred(value, &e.Cred) ||
        value->MemberCount != SchemaMemberCount(value, &e.Cred))
      return false;
    for (u32 j = 0; j < entries->Count; j++)
      if (StrView_Eq(entries->Data[j].Id, e.Id)) return false;
    Array_Push(entries, e);
  }
  return true;
}

#if defined(_WIN32)
void RestrictFileToCurrentUser(StrView path) {
  wchar_t native[4096];
  if (!Win32_Path(path, native, 4096)) return;
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return;
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  if (size > 0 && size <= 1024) {
    alignas(TOKEN_USER) byte buffer[1024];
    if (GetTokenInformation(token, TokenUser, buffer, size, &size)) {
      TOKEN_USER* user = (TOKEN_USER*)buffer;
      EXPLICIT_ACCESSW ea = {};
      ea.grfAccessPermissions = GENERIC_ALL;
      ea.grfAccessMode = SET_ACCESS;
      ea.grfInheritance = NO_INHERITANCE;
      ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
      ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
      ea.Trustee.ptstrName = (LPWSTR)user->User.Sid;
      PACL acl = nullptr;
      if (SetEntriesInAclW(1, &ea, nullptr, &acl) == ERROR_SUCCESS && acl) {
        SetNamedSecurityInfoW(native, SE_FILE_OBJECT,
                              DACL_SECURITY_INFORMATION |
                                  PROTECTED_DACL_SECURITY_INFORMATION,
                              nullptr, nullptr, acl, nullptr);
        LocalFree(acl);
      }
    }
  }
  CloseHandle(token);
}
#endif

bool WriteEntries(Arena* a, StrView path, const Array<Entry>* entries) {
  StrBuf out = StrBuf_Make(a, 512);
  StrBuf_AppendChar(&out, '{');
  for (u32 i = 0; i < entries->Count; i++) {
    if (i) StrBuf_AppendChar(&out, ',');
    Json_WriteString(&out, entries->Data[i].Id);
    StrBuf_AppendChar(&out, ':');
    WriteCred(&out, &entries->Data[i].Cred);
  }
  StrBuf_AppendChar(&out, '}');

  if (!ConfigFile_WriteAtomic(a, path, StrBuf_View(&out))) return false;
#if defined(_WIN32)
  RestrictFileToCurrentUser(path);
#endif
  return true;
}

}

StrView AuthStore_DefaultPath(Arena* a) {
  StrView home = Sys_HomeDir(a);
  StrBuf p = StrBuf_Make(a, home.Length + 24);
  StrBuf_Append(&p, home.Length ? home : SVL("."));
  StrBuf_AppendCStr(&p, "/.clippi/auth.json");
  return StrBuf_View(&p);
}

bool AuthStore_Read(Arena* a, StrView path, StrView providerId, Credential* out) {
  *out = {};
  StrView content = {};
  if (ConfigFile_ReadAll(a, path, &content) != ConfigFileReadResult::Success)
    return false;
  if (!CompleteStoreDocument(content)) return false;
  JsonValue* root = Json_Parse(a, content);
  if (!Json_IsObject(root)) return false;
  JsonValue* credential = nullptr;
  for (u32 i = 0; i < root->MemberCount; i++) {
    if (!StrView_Eq(root->Members[i].Key, providerId)) continue;
    if (credential) return false;
    credential = root->Members[i].Value;
  }
  return ParseCred(credential, out);
}

bool AuthStore_Lock(Arena* scratch, StrView path, u64 waitMs, volatile i32* abort,
                    AuthStoreLock* out) {
  *out = {};
  if (!ConfigFile_EnsureParentDir(scratch, path)) return false;
  StrBuf lockPath = StrBuf_Make(scratch, path.Length + 8);
  StrBuf_Append(&lockPath, path);
  StrBuf_AppendCStr(&lockPath, ".lock");
  out->Path = StrBuf_View(&lockPath);
  u64 deadline = MonotonicMillis() + waitMs;
  for (;;) {
    ProcessFileLockStatus status = ProcessFileLock_TryAcquire(scratch, out->Path, &out->Lock);
    if (status == ProcessFileLockStatus::Acquired) return true;
    if (status != ProcessFileLockStatus::Busy || (abort && Atomic_LoadI32(abort)) ||
        MonotonicMillis() >= deadline)
      return false;
    Sleep_Ms(50);
  }
}

void AuthStore_Unlock(AuthStoreLock* lock) {
  if (lock->Lock.Held) ProcessFileLock_Release(&lock->Lock, lock->Path);
  *lock = {};
}

bool AuthStore_Write(Arena* a, StrView path, StrView providerId, const Credential* cred) {
  AuthStoreLock lock = {};
  if (!AuthStore_Lock(a, path, AUTH_STORE_LOCK_WAIT_MS, nullptr, &lock)) return false;
  bool ok = AuthStore_WriteLocked(a, &lock, path, providerId, cred);
  AuthStore_Unlock(&lock);
  return ok;
}

bool AuthStore_WriteLocked(Arena* a, const AuthStoreLock* held, StrView path,
                           StrView providerId, const Credential* cred) {
  if (!held || !held->Lock.Held) return false;
  if (!cred || !CredIsWritable(cred)) return false;
  Array<Entry> entries = {};
  if (!LoadEntries(a, path, &entries)) return false;
  bool replaced = false;
  for (u32 i = 0; i < entries.Count; i++) {
    if (StrView_Eq(entries.Data[i].Id, providerId)) {
      entries.Data[i].Cred = *cred;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    Entry e;
    e.Id = StrView_Dup(a, providerId);
    e.Cred = *cred;
    Array_Push(&entries, e);
  }
  return WriteEntries(a, path, &entries);
}

bool AuthStore_Delete(Arena* a, StrView path, StrView providerId) {
  AuthStoreLock lock = {};
  if (!AuthStore_Lock(a, path, AUTH_STORE_LOCK_WAIT_MS, nullptr, &lock)) return false;
  Array<Entry> entries = {};
  bool ok = LoadEntries(a, path, &entries);
  if (ok) {
    Array<Entry> kept = Array_Make<Entry>(a, entries.Count + 1);
    for (u32 i = 0; i < entries.Count; i++) {
      if (!StrView_Eq(entries.Data[i].Id, providerId)) Array_Push(&kept, entries.Data[i]);
    }
    ok = WriteEntries(a, path, &kept);
  }
  AuthStore_Unlock(&lock);
  return ok;
}

namespace {

StrView KeychainFallbackKey(Arena* arena, StrView name) {
  StrBuf key = StrBuf_Make(arena, name.Length + 12);
  StrBuf_AppendCStr(&key, "keychain:");
  StrBuf_Append(&key, name);
  return StrBuf_View(&key);
}

StrView KeychainFileOverride(Arena* arena) {
  const char* env = getenv("CLIPPI_KEYCHAIN_FILE");
  if (!env || !*env) return {};
  return StrView_Dup(arena, SV(env));
}

#if defined(_WIN32)
wchar_t* KeychainTargetWide(Arena* arena, StrView name) {
  StrBuf target = StrBuf_Make(arena, name.Length + 16);
  StrBuf_AppendCStr(&target, "clippi:");
  StrBuf_Append(&target, name);
  StrView view = StrBuf_View(&target);
  int needed = MultiByteToWideChar(CP_UTF8, 0, view.Data, (int)view.Length, nullptr, 0);
  if (needed <= 0) return nullptr;
  wchar_t* wide = ArenaPushArray(arena, wchar_t, (u32)needed + 1);
  if (MultiByteToWideChar(CP_UTF8, 0, view.Data, (int)view.Length, wide, needed) != needed)
    return nullptr;
  wide[needed] = 0;
  return wide;
}
#endif

#if defined(__APPLE__) || defined(__linux__)
void SilenceChildStdio(int keepFd) {
  int nul = open("/dev/null", O_RDWR);
  const int fds[] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
  for (int fd : fds) {
    if (fd == keepFd) continue;
    if (nul >= 0)
      dup2(nul, fd);
    else
      close(fd);
  }
  if (nul > STDERR_FILENO) close(nul);
}

bool WaitForChild(pid_t pid, int* outStatus) {
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return false;
  }
  *outStatus = status;
  return true;
}

bool ReadKeychainCommand(Arena* arena, const char* const* argv,
                         StrView* outSecret) {
  int pipefd[2];
  if (pipe(pipefd) != 0) return false;
  pid_t pid = fork();
  if (pid == 0) {
    close(pipefd[0]);
    if (pipefd[1] != STDOUT_FILENO) {
      dup2(pipefd[1], STDOUT_FILENO);
      close(pipefd[1]);
    }
    SilenceChildStdio(STDOUT_FILENO);
    execvp(argv[0], (char* const*)argv);
    _exit(127);
  }
  close(pipefd[1]);
  if (pid < 0) {
    close(pipefd[0]);
    return false;
  }
  StrBuf buf = StrBuf_Make(arena, 256);
  char tmp[256];
  for (;;) {
    ssize_t n = read(pipefd[0], tmp, sizeof(tmp));
    if (n > 0) {
      StrBuf_Append(&buf, StrView{tmp, (u32)n});
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      break;
    }
  }
  Memory_Zero(tmp, sizeof(tmp));
  close(pipefd[0]);
  int status = 0;
  if (WaitForChild(pid, &status) && WIFEXITED(status) &&
      WEXITSTATUS(status) == 0) {
    StrView trimmed = StrView_Trim(StrBuf_View(&buf));
    if (trimmed.Length) {
      *outSecret = trimmed;
      return true;
    }
  }
  return false;
}

bool RunKeychainCommand(const char* const* argv, StrView input = {}) {
  bool piped = input.Length > 0;
  int pipefd[2] = {-1, -1};
  if (piped) {
    if (pipe(pipefd) != 0) return false;
    // A shell child started meanwhile must not hold the write end open, or the
    // tool never sees EOF; a missing tool must fail the write, not kill us.
    fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
    signal(SIGPIPE, SIG_IGN);
  }
  pid_t pid = fork();
  if (pid == 0) {
    if (piped && pipefd[0] != STDIN_FILENO) {
      dup2(pipefd[0], STDIN_FILENO);
      close(pipefd[0]);
    }
    SilenceChildStdio(piped ? STDIN_FILENO : -1);
    execvp(argv[0], (char* const*)argv);
    _exit(127);
  }
  if (piped) {
    close(pipefd[0]);
    while (pid > 0 && input.Length) {
      ssize_t n = write(pipefd[1], input.Data, input.Length);
      if (n > 0) {
        input.Data += n;
        input.Length -= (u32)n;
      } else if (n == 0 || errno != EINTR) {
        break;
      }
    }
    close(pipefd[1]);
  }
  if (pid < 0) return false;
  int status = 0;
  return WaitForChild(pid, &status) && WIFEXITED(status) &&
         WEXITSTATUS(status) == 0 && !input.Length;
}
#endif

void AppendSecurityQuoted(StrBuf* out, StrView value) {
  StrBuf_AppendChar(out, '"');
  for (u32 i = 0; i < value.Length; i++) {
    if (value.Data[i] == '"' || value.Data[i] == '\\') StrBuf_AppendChar(out, '\\');
    StrBuf_AppendChar(out, value.Data[i]);
  }
  StrBuf_AppendChar(out, '"');
}

}

StrView AuthStore_SecurityAddCommand(Arena* arena, StrView name, StrView secret) {
  // `security -i` splits longer lines into two commands, storing a cut-off secret.
  constexpr u32 MAX_LINE = 4095;
  for (u32 i = 0; i < name.Length; i++)
    if ((u8)name.Data[i] < 0x20) return {};
  // `security find-generic-password -w` prints any other secret as hex.
  for (u32 i = 0; i < secret.Length; i++)
    if ((u8)secret.Data[i] < 0x20 || (u8)secret.Data[i] > 0x7e) return {};
  StrBuf line = StrBuf_Make(arena, MAX_LINE + 1);
  StrBuf_AppendCStr(&line, "add-generic-password -U -s clippi -a ");
  AppendSecurityQuoted(&line, name);
  StrBuf_AppendCStr(&line, " -w ");
  AppendSecurityQuoted(&line, secret);
  StrBuf_AppendChar(&line, '\n');
  return line.Length <= MAX_LINE ? StrBuf_View(&line) : StrView{};
}

bool AuthStore_ReadKeychain(Arena* arena, StrView fallbackAuthPath, StrView name,
                            StrView* outSecret) {
  if (outSecret) *outSecret = {};
  if (!arena || !name.Length || !outSecret) return false;

  StrView overridePath = KeychainFileOverride(arena);
  if (overridePath.Length) {
    Credential c = {};
    if (AuthStore_Read(arena, overridePath, KeychainFallbackKey(arena, name), &c) &&
        c.Kind == CredentialKind::ApiKey && c.ApiKey.Length) {
      *outSecret = c.ApiKey;
      return true;
    }
    return false;
  }

#if defined(_WIN32)
  wchar_t* target = KeychainTargetWide(arena, name);
  if (target) {
    PCREDENTIALW cred = nullptr;
    if (CredReadW(target, CRED_TYPE_GENERIC, 0, &cred) && cred) {
      if (cred->CredentialBlob && cred->CredentialBlobSize > 0) {
        char* copy = ArenaPushArray(arena, char, cred->CredentialBlobSize + 1);
        memcpy(copy, cred->CredentialBlob, cred->CredentialBlobSize);
        copy[cred->CredentialBlobSize] = '\0';
        *outSecret = {copy, cred->CredentialBlobSize};
        CredFree(cred);
        return true;
      }
      CredFree(cred);
    }
  }
#elif defined(__APPLE__)
  const char* acct = StrView_DupCStr(arena, name);
  const char* argv[] = {"security", "find-generic-password", "-s", "clippi",
                        "-a", acct, "-w", nullptr};
  if (ReadKeychainCommand(arena, argv, outSecret)) return true;
#elif defined(__linux__)
  const char* acct = StrView_DupCStr(arena, name);
  const char* argv[] = {"secret-tool", "lookup", "service", "clippi",
                        "account", acct, nullptr};
  if (ReadKeychainCommand(arena, argv, outSecret)) return true;
#endif

  if (fallbackAuthPath.Length) {
    Credential c = {};
    if (AuthStore_Read(arena, fallbackAuthPath, KeychainFallbackKey(arena, name), &c) &&
        c.Kind == CredentialKind::ApiKey && c.ApiKey.Length) {
      *outSecret = c.ApiKey;
      return true;
    }
  }
  return false;
}

bool AuthStore_WriteKeychain(Arena* arena, StrView fallbackAuthPath, StrView name,
                             StrView secret) {
  if (!arena || !name.Length || !secret.Length) return false;
  StrView overridePath = KeychainFileOverride(arena);
  if (overridePath.Length) {
    Credential c = {};
    c.Kind = CredentialKind::ApiKey;
    c.ApiKey = secret;
    return AuthStore_Write(arena, overridePath, KeychainFallbackKey(arena, name), &c);
  }

#if defined(_WIN32)
  wchar_t* target = KeychainTargetWide(arena, name);
  if (target && secret.Length <= CRED_MAX_CREDENTIAL_BLOB_SIZE) {
    CREDENTIALW cred = {};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = target;
    cred.CredentialBlobSize = secret.Length;
    cred.CredentialBlob = (LPBYTE)secret.Data;
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    cred.UserName = target;
    if (CredWriteW(&cred, 0)) return true;
  }
#elif defined(__APPLE__)
  StrView command = AuthStore_SecurityAddCommand(arena, name, secret);
  const char* argv[] = {"security", "-i", nullptr};
  if (!command.Length || RunKeychainCommand(argv, command)) {
    StrView stored = {};
    if (command.Length && AuthStore_ReadKeychain(arena, StrView{}, name, &stored) &&
        StrView_Eq(stored, secret))
      return true;
    // Reads prefer the keychain, so an old item would hide the fallback copy.
    AuthStore_DeleteKeychain(arena, StrView{}, name);
  }
#elif defined(__linux__)
  const char* acct = StrView_DupCStr(arena, name);
  const char* argv[] = {"secret-tool", "store", "--label", "clippi", "service",
                        "clippi", "account", acct, nullptr};
  if (RunKeychainCommand(argv, secret)) return true;
#endif

  if (fallbackAuthPath.Length) {
    Credential c = {};
    c.Kind = CredentialKind::ApiKey;
    c.ApiKey = secret;
    return AuthStore_Write(arena, fallbackAuthPath, KeychainFallbackKey(arena, name), &c);
  }
  return false;
}

bool AuthStore_DeleteKeychain(Arena* arena, StrView fallbackAuthPath, StrView name) {
  if (!arena || !name.Length) return false;
  StrView overridePath = KeychainFileOverride(arena);
  if (overridePath.Length) {
    return AuthStore_Delete(arena, overridePath, KeychainFallbackKey(arena, name));
  }

  bool ok = false;
#if defined(_WIN32)
  wchar_t* target = KeychainTargetWide(arena, name);
  if (target && CredDeleteW(target, CRED_TYPE_GENERIC, 0)) ok = true;
#elif defined(__APPLE__)
  const char* acct = StrView_DupCStr(arena, name);
  const char* argv[] = {"security", "delete-generic-password", "-s", "clippi",
                        "-a", acct, nullptr};
  if (RunKeychainCommand(argv)) ok = true;
#elif defined(__linux__)
  const char* acct = StrView_DupCStr(arena, name);
  const char* argv[] = {"secret-tool", "clear", "service", "clippi",
                        "account", acct, nullptr};
  if (RunKeychainCommand(argv)) ok = true;
#endif
  if (fallbackAuthPath.Length) {
    if (AuthStore_Delete(arena, fallbackAuthPath, KeychainFallbackKey(arena, name)))
      ok = true;
  }
  return ok;
}

namespace {

bool UseKeychainForProvider(Arena* arena, StrView authPath) {
  return !authPath.Length || StrView_Eq(authPath, AuthStore_DefaultPath(arena));
}

StrView OAuthKeychainName(Arena* arena, StrView providerId) {
  StrBuf name = StrBuf_Make(arena, providerId.Length + 8);
  StrBuf_AppendCStr(&name, "login:");
  StrBuf_Append(&name, providerId);
  return StrBuf_View(&name);
}

bool WriteProviderKeychain(Arena* arena, StrView authPath, StrView providerId,
                           const Credential* cred) {
  if (!UseKeychainForProvider(arena, authPath)) return false;
  if (cred->Kind == CredentialKind::OAuth) {
    StrBuf json = StrBuf_Make(arena, 256);
    WriteCred(&json, cred);
    return AuthStore_WriteKeychain(arena, StrView{},
                                   OAuthKeychainName(arena, providerId),
                                   StrBuf_View(&json));
  }
  return cred->ApiKey.Length &&
         AuthStore_WriteKeychain(arena, StrView{}, providerId, cred->ApiKey);
}

}

bool AuthStore_ReadProvider(Arena* arena, StrView authPath, StrView providerId,
                            Credential* out) {
  *out = {};
  if (!arena || !providerId.Length) return false;
  if (UseKeychainForProvider(arena, authPath)) {
    StrView oauthJson = {};
    if (AuthStore_ReadKeychain(arena, StrView{},
                               OAuthKeychainName(arena, providerId),
                               &oauthJson) &&
        CompleteStoreDocument(oauthJson)) {
      JsonValue* parsed = Json_Parse(arena, oauthJson);
      if (ParseCred(parsed, out) && out->Kind == CredentialKind::OAuth)
        return true;
    }
    StrView apiKey = {};
    if (AuthStore_ReadKeychain(arena, StrView{}, providerId, &apiKey) &&
        apiKey.Length) {
      out->Kind = CredentialKind::ApiKey;
      out->ApiKey = apiKey;
      return true;
    }
  }
  return authPath.Length && AuthStore_Read(arena, authPath, providerId, out);
}

bool AuthStore_WriteProvider(Arena* arena, StrView authPath, StrView providerId,
                             const Credential* cred) {
  if (!arena || !providerId.Length || !cred || !CredIsWritable(cred))
    return false;
  if (WriteProviderKeychain(arena, authPath, providerId, cred)) return true;
  return authPath.Length && AuthStore_Write(arena, authPath, providerId, cred);
}

bool AuthStore_WriteProviderLocked(Arena* arena, const AuthStoreLock* held,
                                   StrView authPath, StrView providerId,
                                   const Credential* cred) {
  if (!arena || !providerId.Length || !cred || !CredIsWritable(cred))
    return false;
  if (WriteProviderKeychain(arena, authPath, providerId, cred)) return true;
  return authPath.Length &&
         AuthStore_WriteLocked(arena, held, authPath, providerId, cred);
}

bool AuthStore_DeleteProvider(Arena* arena, StrView authPath,
                              StrView providerId) {
  if (!arena || !providerId.Length) return false;
  bool ok = false;
  if (UseKeychainForProvider(arena, authPath)) {
    if (AuthStore_DeleteKeychain(arena, StrView{},
                                 OAuthKeychainName(arena, providerId)))
      ok = true;
    if (AuthStore_DeleteKeychain(arena, StrView{}, providerId)) ok = true;
  }
  if (authPath.Length && AuthStore_Delete(arena, authPath, providerId))
    ok = true;
  return ok;
}
