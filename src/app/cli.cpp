#include "app/cli.h"

#include <stdlib.h>
#include <string.h>

#include "base/file_io.h"
#include "tools/tool_select.h"

namespace {

CliParseStatus FailMsg(StrBuf* error, const char* msg) {
  if (error) StrBuf_AppendCStr(error, msg);
  return CliParseStatus::Error;
}

CliParseStatus FailQuoted(StrBuf* error, const char* prefix, const char* value,
                          const char* suffix) {
  if (error) {
    StrBuf_AppendCStr(error, prefix);
    StrBuf_AppendCStr(error, value);
    StrBuf_AppendCStr(error, suffix);
  }
  return CliParseStatus::Error;
}

}

bool ParseEffortOverride(StrView value, ModelEffort* out) {
  if (!out) return false;
  if (StrView_EqCStr(value, "none")) {
    *out = ModelEffort::None;
    return true;
  }
  return ModelEffort_Parse(value, out);
}

bool ApplyEffortOverride(Model* model, ModelRequestProfile* preference,
                         ModelRequestProfile* profile, ModelEffort effort,
                         StrBuf* error) {
  if (!model || !preference || !profile) return false;
  if (effort == ModelEffort::None) {
    model->DefaultEffort = ModelEffort::None;
    preference->Effort = ModelEffort::None;
    profile->Effort = ModelEffort::None;
    return true;
  }
  if (model->EffortMask == 0) {
    model->Reasoning = true;
    model->EffortMask = ModelEffort_Bit(effort);
  } else if (!Model_SupportsEffort(model, effort)) {
    if (error) {
      StrBuf_AppendCStr(error, "model '");
      StrBuf_Append(error, model->Id);
      StrBuf_AppendCStr(error, "' does not support effort '");
      StrBuf_Append(error, ModelEffort_Name(effort));
      StrBuf_AppendChar(error, '\'');
    }
    return false;
  }
  preference->Effort = effort;
  profile->Effort = effort;
  return true;
}

bool ResolvePromptInput(Arena* arena, StrView raw, FILE* stdinStream,
                        StrView* out, StrBuf* error) {
  constexpr u64 PROMPT_MAX_BYTES = 16u << 20;
  if (!arena || !out) return false;
  *out = {};
  if (StrView_EqCStr(raw, "-")) {
    if (!stdinStream) {
      if (error) StrBuf_AppendCStr(error, "stdin is unavailable for -p -");
      return false;
    }
    StrBuf buf = StrBuf_Make(arena, 4096);
    char chunk[4096];
    for (;;) {
      size_t n = fread(chunk, 1, sizeof(chunk), stdinStream);
      if (n > 0) {
        if ((u64)buf.Length + n > PROMPT_MAX_BYTES) {
          if (error) StrBuf_AppendCStr(error, "prompt from stdin exceeds 16 MiB limit");
          return false;
        }
        StrBuf_Append(&buf, StrView{chunk, (u32)n});
      }
      if (n < sizeof(chunk)) {
        if (ferror(stdinStream)) {
          if (error) StrBuf_AppendCStr(error, "failed to read prompt from stdin");
          return false;
        }
        break;
      }
    }
    if (!buf.Length) {
      if (error) StrBuf_AppendCStr(error, "prompt from stdin is empty");
      return false;
    }
    *out = StrBuf_View(&buf);
    return true;
  }
  if (raw.Length && raw.Data[0] == '@') {
    StrView path = {raw.Data + 1, raw.Length - 1};
    if (!path.Length) {
      if (error) StrBuf_AppendCStr(error, "-p @ requires a file path");
      return false;
    }
    StrView content = {};
    FileIoResult read = File_ReadAll(arena, path, &content, PROMPT_MAX_BYTES);
    if (read != FileIoResult::Success) {
      if (error) {
        StrBuf_AppendCStr(error, "could not read prompt file '");
        StrBuf_Append(error, path);
        StrBuf_AppendCStr(error, read == FileIoResult::TooLarge
                                     ? "': exceeds 16 MiB limit"
                                     : "': file unavailable");
      }
      return false;
    }
    if (!content.Length) {
      if (error) {
        StrBuf_AppendCStr(error, "prompt file '");
        StrBuf_Append(error, path);
        StrBuf_AppendCStr(error, "' is empty");
      }
      return false;
    }
    *out = content;
    return true;
  }
  if (!raw.Length) {
    if (error) StrBuf_AppendCStr(error, "-p prompt must not be empty");
    return false;
  }
  *out = raw;
  return true;
}

CliParseStatus Cli_ParseArgs(Arena* arena, int argc, char** argv,
                             CliOptions* out, StrBuf* error) {
  if (!arena || !out) return CliParseStatus::Error;
  *out = {};
  out->PermissionModeOverride = AgentPermissionMode::Auto;
  out->TrustOverride = ProjectTrustOverride::Unspecified;
  out->ExplicitAppendPrompts = Array_Make<StrView>(arena, 4);
  out->ExplicitSkills = Array_Make<StrView>(arena, 4);
  out->ExplicitPromptTemplates = Array_Make<StrView>(arena, 4);

  if (argc > 1 && strcmp(argv[1], "upgrade") == 0) {
    if (argc == 4 && strcmp(argv[2], "--version") == 0) {
      out->UpgradeVersion = argv[3];
      return CliParseStatus::Upgrade;
    }
    if (argc == 2) return CliParseStatus::Upgrade;
    return FailMsg(error, "usage: clippi upgrade [--version X.Y.Z]");
  }
  if (argc > 1 && strcmp(argv[1], "models") == 0) {
    if (argc == 3 && strcmp(argv[2], "sync") == 0) return CliParseStatus::ModelsSync;
    if (argc > 2 && strcmp(argv[2], "sync") != 0) {
      return FailQuoted(error, "error: unknown models command '", argv[2],
                        "' (usage: clippi models sync)");
    }
    return FailMsg(error, "usage: clippi models sync");
  }

  for (int i = 1; i < argc; i++) {
    const char* arg = argv[i];
    if (strcmp(arg, "--provider") == 0) {
      if (i + 1 >= argc) return FailMsg(error, "error: --provider requires a provider id");
      out->ProviderOverride = argv[++i];
    } else if (strcmp(arg, "-m") == 0) {
      if (i + 1 >= argc) return FailMsg(error, "error: -m requires a model");
      out->ModelOverride = argv[++i];
    } else if (strcmp(arg, "--effort") == 0) {
      if (i + 1 >= argc) {
        return FailMsg(error,
                       "error: --effort requires none, low, medium, high, xhigh, max, or ultra");
      }
      const char* value = argv[++i];
      if (!ParseEffortOverride(SV(value), &out->EffortOverride)) {
        return FailQuoted(error, "error: unknown effort '", value,
                          "' (expected none, low, medium, high, xhigh, max, or ultra)");
      }
      out->HasEffortOverride = true;
    } else if (strcmp(arg, "--permission-mode") == 0) {
      if (i + 1 >= argc) {
        return FailMsg(error, "error: --permission-mode requires ask, auto, or yolo");
      }
      const char* value = argv[++i];
      if (!AgentPermissionMode_Parse(SV(value), &out->PermissionModeOverride)) {
        return FailQuoted(error, "error: unknown permission mode '", value,
                          "' (expected ask, auto, or yolo)");
      }
      out->HasPermissionModeOverride = true;
    } else if (strcmp(arg, "-p") == 0) {
      if (i + 1 >= argc) return FailMsg(error, "error: -p requires a prompt");
      out->OnePrompt = argv[++i];
    } else if (strcmp(arg, "--max-turns") == 0) {
      if (i + 1 >= argc) {
        return FailMsg(error, "error: --max-turns requires a count (0 for unlimited)");
      }
      const char* value = argv[++i];
      char* end = nullptr;
      unsigned long parsed = strtoul(value, &end, 10);
      if (!*value || !end || *end || parsed > 100000) {
        return FailQuoted(error,
                          "error: --max-turns expects a count from 0 to 100000, got '",
                          value, "'");
      }
      out->HasMaxTurnsOverride = true;
      out->MaxTurnsOverride = (u32)parsed;
    } else if (strcmp(arg, "--mode") == 0) {
      if (i + 1 >= argc) return FailMsg(error, "error: --mode requires text or json");
      const char* value = argv[++i];
      if (strcmp(value, "json") == 0) {
        out->JsonMode = true;
      } else if (strcmp(value, "text") != 0) {
        return FailQuoted(error, "error: unknown mode '", value,
                          "' (expected text or json)");
      }
    } else if (strcmp(arg, "--system-prompt") == 0) {
      if (i + 1 >= argc) return FailMsg(error, "error: --system-prompt requires a value");
      out->HasExplicitSystemPrompt = true;
      out->ExplicitSystemPrompt = SV(argv[++i]);
    } else if (strcmp(arg, "--append-system-prompt") == 0) {
      if (i + 1 >= argc) {
        return FailMsg(error, "error: --append-system-prompt requires a value");
      }
      Array_Push(&out->ExplicitAppendPrompts, SV(argv[++i]));
    } else if (strcmp(arg, "-nc") == 0 || strcmp(arg, "--no-context-files") == 0) {
      out->NoContextFiles = true;
    } else if (strcmp(arg, "--skill") == 0) {
      if (i + 1 >= argc) return FailMsg(error, "error: --skill requires a path");
      Array_Push(&out->ExplicitSkills, SV(argv[++i]));
    } else if (strcmp(arg, "--no-skills") == 0) {
      out->NoSkills = true;
    } else if (strcmp(arg, "--prompt-template") == 0) {
      if (i + 1 >= argc) return FailMsg(error, "error: --prompt-template requires a path");
      Array_Push(&out->ExplicitPromptTemplates, SV(argv[++i]));
    } else if (strcmp(arg, "--no-prompt-templates") == 0) {
      out->NoPromptTemplates = true;
    } else if (strcmp(arg, "-t") == 0 || strcmp(arg, "--tools") == 0) {
      if (i + 1 >= argc) {
        return FailMsg(error, "error: --tools requires a comma-separated list");
      }
      ToolSelect_SplitNames(arena, SV(argv[++i]), &out->ToolAllow);
    } else if (strcmp(arg, "-xt") == 0 || strcmp(arg, "--exclude-tools") == 0) {
      if (i + 1 >= argc) {
        return FailMsg(error, "error: --exclude-tools requires a comma-separated list");
      }
      ToolSelect_SplitNames(arena, SV(argv[++i]), &out->ToolExclude);
    } else if (strcmp(arg, "-nt") == 0 || strcmp(arg, "--no-tools") == 0 ||
               strcmp(arg, "-nbt") == 0 || strcmp(arg, "--no-builtin-tools") == 0) {
      out->NoTools = true;
    } else if (strcmp(arg, "-a") == 0 || strcmp(arg, "--approve") == 0) {
      if (out->TrustOverride == ProjectTrustOverride::Untrusted) {
        return FailMsg(error, "error: choose only one of --approve or --no-approve");
      }
      out->TrustOverride = ProjectTrustOverride::Trusted;
    } else if (strcmp(arg, "-na") == 0 || strcmp(arg, "--no-approve") == 0) {
      if (out->TrustOverride == ProjectTrustOverride::Trusted) {
        return FailMsg(error, "error: choose only one of --approve or --no-approve");
      }
      out->TrustOverride = ProjectTrustOverride::Untrusted;
    } else if (strcmp(arg, "--no-session") == 0) {
      out->NoSession = true;
    } else if (strcmp(arg, "--no-memory") == 0) {
      out->NoMemory = true;
    } else if (strcmp(arg, "--dream") == 0) {
      out->Dream = true;
    } else if (strcmp(arg, "--trajectory") == 0) {
      if (i + 1 >= argc || !argv[i + 1][0])
        return FailMsg(error, "error: --trajectory requires a file path");
      out->TrajectoryPath = argv[++i];
    } else if (strcmp(arg, "-c") == 0 || strcmp(arg, "--continue") == 0) {
      out->ContinueSession = true;
    } else if (strcmp(arg, "-r") == 0 || strcmp(arg, "--resume") == 0) {
      if (i + 1 >= argc) return FailMsg(error, "error: --resume requires a session ID");
      out->ResumeSession = argv[++i];
    } else if (strcmp(arg, "--logout") == 0) {
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        out->LogoutProvider = argv[++i];
      } else {
        return FailMsg(error, "error: --logout requires a provider id");
      }
    } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
      return CliParseStatus::Help;
    } else if (strcmp(arg, "--version") == 0) {
      return CliParseStatus::Version;
    } else {
      return FailQuoted(error, "error: unknown option '", arg, "'");
    }
  }

  if ((out->ContinueSession && out->ResumeSession) ||
      (out->NoSession && (out->ContinueSession || out->ResumeSession))) {
    return FailMsg(error,
                   "error: choose only one of --no-session, --continue, or --resume");
  }

  if (out->JsonMode && !out->OnePrompt) {
    return FailMsg(error, "error: --mode json requires -p <prompt>");
  }

  return CliParseStatus::Ok;
}
