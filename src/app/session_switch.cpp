#include "app/session_switch.h"

#include <stdio.h>
#include <string.h>

#include "base/sysinfo.h"
#include "session/metadata.h"
#include "tools/fs.h"

u32 BuildTrustChoices(Arena* arena, StrView parent, bool includeSessionOnly,
                      StrView* outOptions, TrustChoice* outChoices) {
  u32 count = 0;
  outOptions[count] = SVL("Trust this folder");
  outChoices[count++] = TrustChoice::TrustCurrent;
  if (parent.Length) {
    StrBuf parentOption = StrBuf_Make(arena, parent.Length + 32);
    StrBuf_AppendCStr(&parentOption, "Trust parent folder: ");
    StrBuf_Append(&parentOption, parent);
    outOptions[count] = StrBuf_View(&parentOption);
    outChoices[count++] = TrustChoice::TrustParent;
  }
  if (includeSessionOnly) {
    outOptions[count] = SVL("Trust for this session only");
    outChoices[count++] = TrustChoice::TrustSession;
  }
  outOptions[count] = SVL("Do not trust this folder");
  outChoices[count++] = TrustChoice::UntrustCurrent;
  if (includeSessionOnly) {
    outOptions[count] = SVL("Do not trust for this session only");
    outChoices[count++] = TrustChoice::UntrustSession;
  }
  return count;
}

TrustDecision ResolveTrustChoice(TrustChoice choice, StrView cwd, StrView parent) {
  TrustDecision decision = {};
  decision.Trusted = choice == TrustChoice::TrustCurrent ||
                     choice == TrustChoice::TrustParent || choice == TrustChoice::TrustSession;
  decision.Persist =
      choice != TrustChoice::TrustSession && choice != TrustChoice::UntrustSession;
  bool parentScoped = choice == TrustChoice::TrustParent;
  decision.DecisionPath = parentScoped ? parent : cwd;
  decision.RemovePath = parentScoped ? cwd : StrView{};
  return decision;
}

SessionResult ResolveWorkspaceTrust(Frontend* rt, Arena* scratch, StrView workingDirectory,
                                    bool* trusted, bool* hasResources) {
  *hasResources = ProjectTrust_HasGatedResources(scratch, workingDirectory);
  if (!*hasResources) {
    *trusted = true;
    return SessionResult_Ok();
  }
  if (rt->App->TrustOverride != ProjectTrustOverride::Unspecified) {
    *trusted = rt->App->TrustOverride == ProjectTrustOverride::Trusted;
    return SessionResult_Ok();
  }

  ProjectTrustStore store = {};
  ProjectTrustStoreLoadResult loaded =
      ProjectTrustStore_Load(scratch, rt->App->TrustPath, &store);
  if (loaded == ProjectTrustStoreLoadResult::Malformed)
    return SessionResult_Error(SessionStatus::Corrupt,
                               SVL("the project trust store is malformed"));
  if (loaded == ProjectTrustStoreLoadResult::ReadFailure)
    return SessionResult_Error(SessionStatus::IoError,
                               SVL("the project trust store could not be read"));

  StrView cwd = ProjectTrust_CanonicalPath(scratch, workingDirectory);
  ProjectTrustResolution resolution =
      ProjectTrust_Resolve(true, rt->App->TrustOverride, &store, cwd,
                           rt->App->Settings.DefaultTrust, rt->Interactive);
  if (!resolution.NeedsPrompt) {
    *trusted = resolution.Trusted;
    return SessionResult_Ok();
  }

  StrView parent = ProjectTrust_ParentPath(scratch, cwd);
  StrView options[TRUST_CHOICE_CAPACITY] = {};
  TrustChoice actions[TRUST_CHOICE_CAPACITY] = {};
  u32 count = BuildTrustChoices(scratch, parent, true, options, actions);

  StrBuf title = StrBuf_Make(scratch, cwd.Length + 96);
  StrBuf_AppendCStr(
      &title,
      "The selected project contains prompt files that can replace system instructions:\n");
  StrBuf_Append(&title, cwd);
  u32 selected = 0;
  FrontendInputResult input =
      Frontend_Select(rt, StrBuf_View(&title), options, count, &selected);
  if (input != FrontendInputResult::Confirmed) {
    if (!rt->Session) {
      *trusted = false;
      return SessionResult_Ok();
    }
    return SessionResult_Error(SessionStatus::Cancelled,
                               SVL("project trust selection was cancelled"));
  }

  TrustDecision decision = ResolveTrustChoice(actions[selected], cwd, parent);
  *trusted = decision.Trusted;
  if (!decision.Persist) return SessionResult_Ok();

  StrBuf error = StrBuf_Make(scratch, 128);
  if (!ProjectTrustStore_Update(scratch, rt->App->TrustPath, decision.DecisionPath,
                                decision.Trusted, decision.RemovePath, &error))
    return SessionResult_Error(SessionStatus::IoError,
                               StrView_Dup(&rt->CommandMem, StrBuf_View(&error)));
  return SessionResult_Ok();
}

SessionResult Frontend_SwitchToLog(Frontend* rt, SessionLog target, const SessionInfo* info,
                                   const AppCommandUx* ux) {
  AppSession* current = rt->Session;
  if (!info || !info->WorkingDirectory.Length || !info->ProjectKey.Length) {
    SessionLog_Close(&target);
    return SessionResult_Invalid("target session metadata is incomplete");
  }
  if (Atomic_LoadI32(&current->Harness->Running)) {
    SessionLog_Close(&target);
    return SessionResult_Error(SessionStatus::Busy, SVL("the current session is running"));
  }
  if (!Fs_IsDir(info->WorkingDirectory)) {
    SessionLog_Close(&target);
    return SessionResult_Error(SessionStatus::NotFound,
                               SVL("the session working directory no longer exists"));
  }

  AppSessionOptions options = {};
  options.ProviderInfo = current->ProviderInfo;
  options.ModelInfo = current->Harness->Config.ModelInfo;
  options.Preference = current->PreferredProfile;
  options.Profile = current->Harness->Config.Stream.Profile;
  options.PersistModel = !info->CurrentProvider.Length || !info->CurrentModel.Length;
  if (!options.PersistModel) {
    if (!rt->App->ModelCatalog ||
        !Catalog_ResolveModel(rt->App->ModelCatalog, &rt->CommandMem, info->CurrentProvider,
                              info->CurrentModel, &options.ProviderInfo, &options.ModelInfo)) {
      SessionLog_Close(&target);
      return SessionResult_Error(SessionStatus::InvalidState,
                                 SVL("the target session uses an unavailable provider"));
    }
    options.Profile = Model_ResolveRequestPreference(&options.ModelInfo, options.Preference);
  }
  Workspace* previous = current->Project;
  Workspace* project = previous;
  if (!StrView_Eq(info->ProjectKey, previous->ProjectKey) ||
      !StrView_Eq(info->WorkingDirectory, previous->WorkingDirectory)) {
    bool trusted = false;
    bool resources = false;
    Arena scratch = ArenaCreate();
    SessionResult trust =
        ResolveWorkspaceTrust(rt, &scratch, info->WorkingDirectory, &trusted, &resources);
    ArenaRelease(&scratch);
    if (!SessionResult_IsOk(trust)) {
      SessionLog_Close(&target);
      return trust;
    }
    project = Workspace_Create(info->ProjectKey, info->WorkingDirectory, previous->MemoryStore,
                               trusted, resources, rt->App->TrustOverride);
  }

  options.PermissionMode = AgentHarness_GetPermissionMode(current->Harness);
  options.Retry = current->Harness->Config.Retry;
  options.TurnLimit = current->Harness->Config.TurnLimit;
  options.Prompt = current->PromptOptions;
  bool changedProject = project != previous;
  SessionResult result = Frontend_OpenSession(rt, project, target, info->SessionId, &options);
  if (SessionResult_IsOk(result)) {
    if (changedProject) EmitPromptDiagnostics(rt->Session->Prompt, ux);
    Frontend_WarnSandbox(rt);
  }
  return result;
}

StrView SessionTitle(const SessionInfo* info) {
  return info->DisplayTitle.Length ? info->DisplayTitle : SVL("(untitled session)");
}

static StrView FormatDuration(Arena* arena, u64 milliseconds) {
  u64 seconds = milliseconds / 1000;
  u64 days = seconds / 86400;
  u64 hours = (seconds / 3600) % 24;
  u64 minutes = (seconds / 60) % 60;
  seconds %= 60;
  StrBuf text = StrBuf_Make(arena, 32);
  if (days) {
    StrBuf_AppendU64(&text, days);
    StrBuf_AppendCStr(&text, "d ");
    StrBuf_AppendU64(&text, hours);
    StrBuf_AppendChar(&text, 'h');
  } else if (hours) {
    StrBuf_AppendU64(&text, hours);
    StrBuf_AppendCStr(&text, "h ");
    StrBuf_AppendU64(&text, minutes);
    StrBuf_AppendChar(&text, 'm');
  } else if (minutes) {
    StrBuf_AppendU64(&text, minutes);
    StrBuf_AppendCStr(&text, "m ");
    StrBuf_AppendU64(&text, seconds);
    StrBuf_AppendChar(&text, 's');
  } else {
    StrBuf_AppendU64(&text, seconds);
    StrBuf_AppendChar(&text, 's');
  }
  return StrBuf_View(&text);
}

static StrView FormatRelativeAge(Arena* arena, u64 timestamp, u64 now) {
  if (!timestamp || now < timestamp) return SVL("now");
  u64 seconds = (now - timestamp) / 1000;
  StrBuf text = StrBuf_Make(arena, 32);
  if (seconds < 60) {
    StrBuf_AppendU64(&text, seconds);
    StrBuf_AppendCStr(&text, "s ago");
  } else if (seconds < 3600) {
    StrBuf_AppendU64(&text, seconds / 60);
    StrBuf_AppendCStr(&text, "m ago");
  } else if (seconds < 86400) {
    StrBuf_AppendU64(&text, seconds / 3600);
    StrBuf_AppendCStr(&text, "h ago");
  } else {
    StrBuf_AppendU64(&text, seconds / 86400);
    StrBuf_AppendCStr(&text, "d ago");
  }
  return StrBuf_View(&text);
}

StrView FormatLocalTime(Arena* arena, u64 timestamp) {
  if (!timestamp) return SVL("(unknown)");
  struct tm local = {};
  if (!Sys_LocalTime(timestamp, &local)) return SVL("(unknown)");
  char value[32];
  int length =
      snprintf(value, sizeof(value), "%04d-%02d-%02d %02d:%02d:%02d", local.tm_year + 1900,
               local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
  return length > 0 ? StrView_Dup(arena, StrView{value, (u32)length}) : SVL("(unknown)");
}

static void AddDetail(Array<StrView>* lines, Arena* arena, const char* label, StrView value) {
  StrBuf line = StrBuf_Make(arena, value.Length + 24);
  StrBuf_AppendCStr(&line, label);
  StrBuf_Append(&line, value.Length ? value : SVL("(none)"));
  Array_Push(lines, StrBuf_View(&line));
}

Array<StrView> SessionDetailLines(Arena* arena, const SessionInfo* info, StrView storage,
                                  StrView status) {
  Array<StrView> lines = Array_Make<StrView>(arena, 20);
  AddDetail(&lines, arena, "Title      ", SessionTitle(info));
  AddDetail(&lines, arena, "Name       ", info->ExplicitName);
  AddDetail(&lines, arena, "ID         ", DurableId_View(&info->SessionId));
  AddDetail(&lines, arena, "Project    ", info->ProjectKey);
  AddDetail(&lines, arena, "CWD        ", info->WorkingDirectory);
  AddDetail(&lines, arena, "Storage    ", storage);
  AddDetail(&lines, arena, "Status     ", status);
  AddDetail(&lines, arena, "Created    ", FormatLocalTime(arena, info->CreatedAt));
  AddDetail(&lines, arena, "Activity   ", FormatLocalTime(arena, info->LastActivityAt));
  AddDetail(&lines, arena, "Updated    ", FormatLocalTime(arena, info->StorageUpdatedAt));
  AddDetail(&lines, arena, "Wall span  ", FormatDuration(arena, info->WallSpanMs));

  StrBuf model =
      StrBuf_Make(arena, info->CurrentProvider.Length + info->CurrentModel.Length + 2);
  if (info->CurrentProvider.Length) {
    StrBuf_Append(&model, info->CurrentProvider);
    StrBuf_AppendChar(&model, '/');
  }
  StrBuf_Append(&model, info->CurrentModel);
  AddDetail(&lines, arena, "Model      ", StrBuf_View(&model));

  StrBuf messages = StrBuf_Make(arena, 96);
  StrBuf_AppendU64(&messages, info->MessageCount);
  StrBuf_AppendCStr(&messages, " total (");
  StrBuf_AppendU64(&messages, info->UserMessageCount);
  StrBuf_AppendCStr(&messages, " user, ");
  StrBuf_AppendU64(&messages, info->AssistantMessageCount);
  StrBuf_AppendCStr(&messages, " assistant, ");
  StrBuf_AppendU64(&messages, info->ToolResultMessageCount);
  StrBuf_AppendCStr(&messages, " tool)");
  AddDetail(&lines, arena, "Messages   ", StrBuf_View(&messages));

  StrBuf counts = StrBuf_Make(arena, 64);
  StrBuf_AppendU64(&counts, info->ToolCallCount);
  StrBuf_AppendCStr(&counts, " tool calls");
  AddDetail(&lines, arena, "Counts     ", StrBuf_View(&counts));

  StrBuf tokens = StrBuf_Make(arena, 128);
  StrBuf_AppendU64(&tokens, info->TotalTokens);
  StrBuf_AppendCStr(&tokens, " total (in ");
  StrBuf_AppendU64(&tokens, info->InputTokens);
  StrBuf_AppendCStr(&tokens, ", out ");
  StrBuf_AppendU64(&tokens, info->OutputTokens);
  StrBuf_AppendCStr(&tokens, ", cache read ");
  StrBuf_AppendU64(&tokens, info->CacheReadTokens);
  StrBuf_AppendCStr(&tokens, ", reasoning ");
  StrBuf_AppendU64(&tokens, info->ReasoningTokens);
  StrBuf_AppendChar(&tokens, ')');
  AddDetail(&lines, arena, "Tokens     ", StrBuf_View(&tokens));

  if (DurableId_IsSet(info->ForkedFromSessionId)) {
    StrBuf ancestry = StrBuf_Make(arena, 64);
    StrBuf_Append(&ancestry, DurableId_View(&info->ForkedFromSessionId));
    StrBuf_AppendCStr(&ancestry, " @ ");
    StrBuf_Append(&ancestry, DurableId_View(&info->ForkedFromEntryId));
    AddDetail(&lines, arena, "Forked     ", StrBuf_View(&ancestry));
  }
  if (info->Label.Length) AddDetail(&lines, arena, "Branch     ", info->Label);
  return lines;
}

StrView SessionStatusText(const SessionInfo* info) {
  if (info->Busy) return SVL("busy");
  return SVL("available");
}

StrView FormatSessionOption(Arena* arena, const SessionInfo* info, DurableId currentSessionId,
                            bool allProjects, bool includeFullId, u64 nowMs, StrView home) {
  StrBuf option =
      StrBuf_Make(arena, SessionTitle(info).Length + info->WorkingDirectory.Length + 160);
  StrBuf_Append(&option, SessionTitle(info));
  StrBuf_AppendCStr(&option, "  |  ");
  StrBuf_AppendU64(&option, info->MessageCount);
  StrBuf_AppendCStr(&option, " msg  |  ");
  StrBuf_AppendU64(&option, info->TotalTokens);
  StrBuf_AppendCStr(&option, " tok  |  ");
  StrBuf_Append(&option, FormatRelativeAge(arena, info->LastActivityAt, nowMs));
  StrBuf_AppendCStr(&option, "  |  ");
  StrBuf_Append(&option, FormatDuration(arena, info->WallSpanMs));
  StrBuf_AppendCStr(&option, " span");
  if (allProjects) {
    StrView cwd = Sys_AbbreviatePath(arena, info->WorkingDirectory, home);
    StrBuf_AppendCStr(&option, "  |  ");
    StrBuf_Append(&option, cwd);
  }
  if (includeFullId) {
    StrBuf_AppendCStr(&option, "  |  ");
    StrBuf_Append(&option, DurableId_View(&info->SessionId));
  }
  if (DurableId_Eq(info->SessionId, currentSessionId))
    StrBuf_AppendCStr(&option, "  [current]");
  else if (info->Busy) StrBuf_AppendCStr(&option, "  [busy]");
  return StrBuf_View(&option);
}

SessionOptionList BuildSessionOptions(Arena* arena, Array<SessionInfo>* items,
                                      DurableId currentSessionId, bool allProjects,
                                      bool includeFullId, bool availableOnly, u64 nowMs,
                                      StrView home) {
  SessionOptionList result = {};
  u32 capacity = items->Count + 1;
  result.Sessions = ArenaPushArray(arena, SessionInfo*, capacity);
  result.Options = ArenaPushArray(arena, StrView, capacity);
  for (u32 i = 0; i < items->Count; i++) {
    SessionInfo* info = &items->Data[i];
    if (availableOnly && (DurableId_Eq(info->SessionId, currentSessionId) || info->Busy))
      continue;
    result.Sessions[result.Count] = info;
    result.Options[result.Count] = FormatSessionOption(arena, info, currentSessionId,
                                                       allProjects, includeFullId, nowMs, home);
    result.Count++;
  }
  return result;
}

SessionResult CurrentSessionId(Arena* arena, Frontend* rt, DurableId* out) {
  AgentHarnessSummary summary = {};
  SessionResult described = AgentHarness_Summarize(arena, rt->Session->Harness, &summary);
  if (!SessionResult_IsOk(described)) return described;
  if (!summary.RecordCount)
    return SessionResult_Error(SessionStatus::InvalidState,
                               SVL("current session has no durable root"));
  *out = summary.SessionId;
  return described;
}
