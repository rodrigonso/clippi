#include "tools/landlock.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#include "base/array.h"
#include "tools/exec.h"
#include "tools/fs.h"

#if !defined(__NR_landlock_create_ruleset)
#define __NR_landlock_create_ruleset 444
#define __NR_landlock_add_rule 445
#define __NR_landlock_restrict_self 446
#endif

namespace {

constexpr u64 FS_WRITE_FILE = 1ull << 1;
constexpr u64 FS_READ_FILE = 1ull << 2;
constexpr u64 FS_REMOVE_AND_MAKE = 0x1ff0;
constexpr u64 FS_REFER = 1ull << 13;
constexpr u64 FS_TRUNCATE = 1ull << 14;
constexpr u64 NET_BIND_AND_CONNECT_TCP = 3;

struct RulesetAttr {
  u64 HandledAccessFs;
  u64 HandledAccessNet;
};

struct PathBeneathAttr {
  u64 AllowedAccess;
  i32 ParentFd;
} __attribute__((packed));

struct FileId {
  dev_t Device;
  ino_t Inode;
};

struct Mount {
  StrView Device;
  StrView Root;
  StrView Point;
};

struct DeniedPath {
  StrView Path;
  StrView Name;
};

// Landlock can only allow, and a rule covers everything beneath it. To hide a path, each of its
// parent directories is "split": the children are allowed one by one instead of the directory.
struct ReadPlan {
  Array<StrView> Roots;
  Array<FileId> RootIds;
  Array<DeniedPath> Denied;
  Array<FileId> DeniedIds;
  Array<StrView> Splits;
  Array<FileId> SplitIds;
  StrBuf Readable;
};

struct Builder {
  Arena* Errors;
  StrView Error;
  int Fd;
};

bool Fail(Builder* builder, const char* step, StrView path) {
  builder->Error = Landlock_Error(builder->Errors, step, path, errno);
  return false;
}

FileId IdOf(const struct stat& st) { return {st.st_dev, st.st_ino}; }

bool StatId(Arena* arena, StrView path, FileId* out) {
  struct stat st;
  if (stat(StrView_DupCStr(arena, path), &st) != 0) return false;
  *out = IdOf(st);
  return true;
}

bool HasId(const Array<FileId>& ids, FileId id) {
  for (u32 i = 0; i < ids.Count; i++)
    if (ids.Data[i].Inode == id.Inode && ids.Data[i].Device == id.Device) return true;
  return false;
}

// Unlike Fs_RealPath, this also follows a link whose target does not exist yet.
StrView CanonicalPath(Arena* arena, StrView path) {
  char resolved[4096];
  char link[4096];
  StrView head = path;
  StrView tail = {};
  u32 links = 0;
  while (head.Length) {
    const char* raw = StrView_DupCStr(arena, head);
    if (realpath(raw, resolved)) return Fs_Join(arena, SV(resolved), tail);
    StrView parent = Fs_Parent(head);
    ssize_t length = links < 40 ? readlink(raw, link, sizeof(link)) : -1;
    if (length > 0 && (usize)length < sizeof(link)) {
      links++;
      head = Fs_Join(arena, parent, StrView{link, (u32)length});
      continue;
    }
    tail = Fs_Join(arena, Fs_Base(head), tail);
    head = parent;
  }
  return path;
}

StrView UnescapeMountField(char* field, u32 length) {
  u32 out = 0;
  for (u32 i = 0; i < length; i++) {
    if (field[i] == '\\' && i + 3 < length) {
      field[out++] = (char)((field[i + 1] - '0') * 64 + (field[i + 2] - '0') * 8 +
                            (field[i + 3] - '0'));
      i += 3;
    } else {
      field[out++] = field[i];
    }
  }
  return StrView{field, out};
}

Array<Mount> ReadMounts(Arena* arena) {
  Array<Mount> mounts = Array_Make<Mount>(arena, 64);
  FILE* file = fopen("/proc/self/mountinfo", "re");
  if (!file) return mounts;
  char* line = nullptr;
  size_t capacity = 0;
  ssize_t length;
  while ((length = getline(&line, &capacity, file)) > 0) {
    char* text = (char*)StrView_DupCStr(arena, StrView{line, (u32)length});
    StrView fields[5] = {};
    u32 count = 0;
    for (u32 start = 0, i = 0; i < (u32)length && count < 5; i++) {
      if (text[i] != ' ') continue;
      fields[count++] = StrView{text + start, i - start};
      start = i + 1;
    }
    if (count < 5) continue;
    Array_Push(&mounts, Mount{fields[2],
                              UnescapeMountField((char*)fields[3].Data, fields[3].Length),
                              UnescapeMountField((char*)fields[4].Data, fields[4].Length)});
  }
  free(line);
  fclose(file);
  return mounts;
}

StrView Rebase(Arena* arena, StrView path, StrView from, StrView to) {
  u32 skip = from.Length == 1 ? 0 : from.Length;
  while (skip < path.Length && path.Data[skip] == '/') skip++;
  return Fs_Join(arena, to, StrView{path.Data + skip, path.Length - skip});
}

void AddDenied(Arena* arena, ReadPlan* plan, StrView path, StrView name) {
  Array_Push(&plan->Denied, DeniedPath{path, name});
  FileId id;
  if (StatId(arena, path, &id)) Array_Push(&plan->DeniedIds, id);
}

// A bind mount gives a denied file a second path with different parents, which need splitting too.
// WSL has one by default: the whole root file system again at /mnt/wslg/distro.
void AddMountAliases(Arena* arena, ReadPlan* plan, const Array<Mount>& mounts, StrView path,
                     StrView name) {
  const Mount* home = nullptr;
  for (u32 i = 0; i < mounts.Count; i++) {
    const Mount* mount = &mounts.Data[i];
    if (Fs_PathContained(mount->Point, path) &&
        (!home || mount->Point.Length >= home->Point.Length))
      home = mount;
  }
  if (!home) return;
  StrView inner = Rebase(arena, path, home->Point, home->Root);
  for (u32 i = 0; i < mounts.Count; i++) {
    const Mount* mount = &mounts.Data[i];
    if (mount == home || !StrView_Eq(mount->Device, home->Device)) continue;
    if (Fs_PathContained(mount->Root, inner))
      AddDenied(arena, plan, Rebase(arena, inner, mount->Root, mount->Point), name);
    else if (Fs_PathContained(inner, mount->Root))
      AddDenied(arena, plan, mount->Point, name);
  }
}

// Landlock rules belong to an in-memory inode. These file systems make a new one on each lookup,
// so rules for individual children stop matching and would block ordinary reads.
bool KeepsInodes(Arena* arena, StrView path) {
  struct statfs fs;
  if (statfs(StrView_DupCStr(arena, path), &fs) != 0) return true;
  switch ((u32)fs.f_type) {
    case 0x01021997u:  // 9p
    case 0xff534d42u:  // cifs
    case 0xfe534d42u:  // smb2
    case 0x786f4256u:  // vboxsf
      return false;
    default: return true;
  }
}

// Returns false when the path has to stay readable.
bool SplitParents(Arena* arena, ReadPlan* plan, StrView path) {
  for (u32 i = 0; i < path.Length; i++) {
    if (path.Data[i] != '/') continue;
    StrView parent = {path.Data, i ? i : 1u};
    FileId id;
    if (!StatId(arena, parent, &id) || HasId(plan->DeniedIds, id)) return true;
    // Commands could not read what they create in a split directory, so never split one they can
    // write to.
    if (HasId(plan->RootIds, id) || !KeepsInodes(arena, parent)) return false;
    if (HasId(plan->SplitIds, id)) continue;
    Array_Push(&plan->Splits, parent);
    Array_Push(&plan->SplitIds, id);
  }
  return true;
}

void AddRoot(Arena* arena, ReadPlan* plan, StrView path) {
  if (!path.Length) return;
  Array_Push(&plan->Roots, path);
  FileId id;
  if (StatId(arena, path, &id)) Array_Push(&plan->RootIds, id);
}

ReadPlan PlanReads(Arena* arena, const ExecSandbox* sandbox) {
  ReadPlan plan = {};
  plan.Roots = Array_Make<StrView>(arena, 16);
  plan.RootIds = Array_Make<FileId>(arena, 16);
  plan.Denied = Array_Make<DeniedPath>(arena);
  plan.DeniedIds = Array_Make<FileId>(arena);
  plan.Splits = Array_Make<StrView>(arena);
  plan.SplitIds = Array_Make<FileId>(arena);
  plan.Readable = StrBuf_Make(arena);

  static const char* const kDefaultRoots[] = {
      "/tmp",      "/var/tmp", "/dev/null", "/dev/zero",
      "/dev/full", "/dev/tty", "/dev/pts",  "/dev/shm",
  };
  for (const char* root : kDefaultRoots) AddRoot(arena, &plan, SV(root));
  AddRoot(arena, &plan, SV(getenv("TMPDIR")));
  for (u32 i = 0; i < sandbox->WritableRootCount; i++)
    AddRoot(arena, &plan, sandbox->WritableRoots[i]);

  if (!sandbox->DeniedReadPathCount) return plan;
  Array<Mount> mounts = ReadMounts(arena);
  for (u32 i = 0; i < sandbox->DeniedReadPathCount; i++) {
    StrView name = sandbox->DeniedReadPaths[i];
    if (!name.Length) continue;
    StrView path = CanonicalPath(arena, name);
    AddDenied(arena, &plan, path, name);
    AddMountAliases(arena, &plan, mounts, path, name);
  }
  StrView reported = {};
  for (u32 i = 0; i < plan.Denied.Count; i++) {
    const DeniedPath& denied = plan.Denied.Data[i];
    FileId id;
    if (SplitParents(arena, &plan, denied.Path) || StrView_Eq(reported, denied.Name) ||
        !StatId(arena, denied.Path, &id))
      continue;
    reported = denied.Name;
    if (plan.Readable.Length) StrBuf_AppendCStr(&plan.Readable, ", ");
    StrBuf_Append(&plan.Readable, reported);
  }
  return plan;
}

bool IsResourceError(int error) {
  return error == EMFILE || error == ENFILE || error == ENOMEM;
}

bool Allow(Builder* builder, int fd, u64 access, StrView path) {
  PathBeneathAttr rule = {access, fd};
  // EBADFD: Landlock never restricts this kind of file, such as a bind-mounted namespace.
  if (syscall(__NR_landlock_add_rule, builder->Fd, 1, &rule, 0) == 0 || errno == EBADFD)
    return true;
  return Fail(builder, "adding a rule for ", path);
}

bool AllowRoot(Arena* arena, Builder* builder, const ReadPlan& plan, StrView root, u64 write) {
  int fd = open(StrView_DupCStr(arena, root), O_PATH | O_CLOEXEC);
  if (fd < 0) return !IsResourceError(errno) || Fail(builder, "opening ", root);
  u64 access = write;
  if (plan.Splits.Count) {
    StrView path = CanonicalPath(arena, root);
    bool denied = false;
    for (u32 i = 0; i < plan.Denied.Count && !denied; i++)
      denied = Fs_PathContained(plan.Denied.Data[i].Path, path);
    if (!denied) access |= FS_READ_FILE;
  }
  struct stat st;
  bool ok = true;
  if (fstat(fd, &st) == 0) {
    if (!S_ISDIR(st.st_mode)) access &= FS_WRITE_FILE | FS_READ_FILE | FS_TRUNCATE;
    ok = Allow(builder, fd, access, root);
  }
  close(fd);
  return ok;
}

// ConfigFile_WriteAtomic renames "auth.json.tmp-*" over auth.json. A rule on that file would stay
// with it.
bool IsPendingDenied(const ReadPlan& plan, StrView directory, StrView name) {
  if (!StrView_Contains(name, ".tmp-")) return false;
  for (u32 i = 0; i < plan.Denied.Count; i++) {
    StrView path = plan.Denied.Data[i].Path;
    if (StrView_StartsWith(name, Fs_Base(path)) && StrView_Eq(Fs_Parent(path), directory))
      return true;
  }
  return false;
}

// Skipping an entry only makes the sandbox stricter, so entries that vanish or can't be opened are
// not errors.
bool AllowChildren(Arena* arena, Builder* builder, const ReadPlan& plan, StrView directory) {
  DIR* dir = opendir(StrView_DupCStr(arena, directory));
  if (!dir) return !IsResourceError(errno) || Fail(builder, "listing ", directory);
  bool ok = true;
  while (ok) {
    errno = 0;
    const struct dirent* entry = readdir(dir);
    if (!entry) {
      if (errno) ok = Fail(builder, "listing ", directory);
      break;
    }
    StrView name = SV(entry->d_name);
    if (entry->d_type == DT_LNK || StrView_EqCStr(name, ".") || StrView_EqCStr(name, "..") ||
        IsPendingDenied(plan, directory, name))
      continue;
    int fd = openat(dirfd(dir), entry->d_name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      if (IsResourceError(errno)) ok = Fail(builder, "listing ", directory);
      continue;
    }
    struct stat st;
    if (fstat(fd, &st) == 0 && !S_ISLNK(st.st_mode) && !HasId(plan.DeniedIds, IdOf(st)) &&
        !HasId(plan.SplitIds, IdOf(st)))
      ok = Allow(builder, fd, FS_READ_FILE, directory);
    close(fd);
  }
  closedir(dir);
  return ok;
}

bool AddRules(Arena* arena, Builder* builder, const ReadPlan& plan, u64 write) {
  for (u32 i = 0; i < plan.Roots.Count; i++)
    if (!AllowRoot(arena, builder, plan, plan.Roots.Data[i], write)) return false;
  for (u32 i = 0; i < plan.Splits.Count; i++)
    if (!AllowChildren(arena, builder, plan, plan.Splits.Data[i])) return false;
  return true;
}

}

long Landlock_Abi() { return syscall(__NR_landlock_create_ruleset, nullptr, 0, 1u); }

StrView Landlock_Error(Arena* arena, const char* step, StrView path, i32 error) {
  StrBuf text = StrBuf_Make(arena, 320);
  StrBuf_AppendCStr(&text, "the shell sandbox could not be set up (");
  StrBuf_AppendCStr(&text, step);
  StrBuf_Append(&text, path);
  StrBuf_AppendCStr(&text, ": ");
  StrBuf_AppendCStr(&text, strerror(error));
  StrBuf_AppendCStr(&text, "), so the command was not run. Fix the cause and retry, or use yolo "
                           "mode (/permissions yolo or --permission-mode yolo) to run without a "
                           "sandbox.");
  return StrBuf_View(&text);
}

int Landlock_Build(Arena* arena, const ExecSandbox* sandbox, StrView* error) {
  *error = {};
  long abi = Landlock_Abi();
  if (abi < 1) return -1;
  u64 write = FS_WRITE_FILE | FS_REMOVE_AND_MAKE;
  if (abi >= 2) write |= FS_REFER;
  if (abi >= 3) write |= FS_TRUNCATE;

  Arena scratch = ArenaCreate();
  ReadPlan plan = PlanReads(&scratch, sandbox);
  RulesetAttr attr = {};
  attr.HandledAccessFs = write | (plan.Splits.Count ? FS_READ_FILE : 0);
  usize attrSize = sizeof(attr.HandledAccessFs);
  if (abi >= 4 && !sandbox->AllowNetwork) {
    attr.HandledAccessNet = NET_BIND_AND_CONNECT_TCP;
    attrSize = sizeof(attr);
  }
  Builder builder = {};
  builder.Errors = arena;
  builder.Fd = (int)syscall(__NR_landlock_create_ruleset, &attr, attrSize, 0);
  if (builder.Fd < 0) {
    Fail(&builder, "creating Landlock rules", {});
  } else if (!AddRules(&scratch, &builder, plan, write)) {
    close(builder.Fd);
    builder.Fd = -1;
  }
  *error = builder.Error;
  ArenaRelease(&scratch);
  return builder.Fd;
}

i32 Landlock_Enforce(int rulesetFd) {
  return syscall(__NR_landlock_restrict_self, rulesetFd, 0) == 0 ? 0 : errno;
}

StrView Landlock_ReadableDenied(Arena* arena, const ExecSandbox* sandbox) {
  Arena scratch = ArenaCreate();
  ReadPlan plan = PlanReads(&scratch, sandbox);
  StrView readable = StrView_Dup(arena, StrBuf_View(&plan.Readable));
  ArenaRelease(&scratch);
  return readable;
}
