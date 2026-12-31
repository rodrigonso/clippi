#include "app/commands.h"

#include "app/auth_flow.h"
#include "app/permission_reviewer.h"
#include "app/session_switch.h"
#include "app/settings.h"
#include "app/tui_bridge.h"
#include "app/working_context.h"
#include "base/file_io.h"
#include "base/sysinfo.h"
#include "session/entry.h"
#include "term/term.h"

static AppCommandHandlerResult HandleSessionCommand(void* user, const AppCommandUx*, StrView) {
  Frontend* rt = (Frontend*)user;
  Arena scratch = ArenaCreate();
  SessionInfo info = {};
  SessionResult metadata = AgentHarness_DescribeSession(&scratch, rt->Session->Harness, &info);
  if (!SessionResult_IsOk(metadata)) {
    ArenaRelease(&scratch);
    return CommandResult(metadata, {});
  }
  StrView status = rt->Session->Harness->Faulted   ? SVL("faulted")
                   : rt->Session->Harness->Running ? SVL("running")
                                                   : SVL("idle");
  Array<StrView> lines = SessionDetailLines(
      &scratch, &info, !rt->App->JsonlSessions ? SVL("memory") : SVL("jsonl"), status);
  if (rt->TuiView) {
    u32 selected = 0;
    FrontendInputResult result =
        Frontend_Select(rt, SVL("Current session"), lines.Data, lines.Count, &selected);
    ArenaRelease(&scratch);
    if (result == FrontendInputResult::Back) return ReturnToCommandPalette(rt);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Success, {}};
  }
  StrBuf text = StrBuf_Make(&rt->CommandMem, 768);
  for (u32 i = 0; i < lines.Count; i++) {
    StrBuf_Append(&text, lines.Data[i]);
    if (i + 1 < lines.Count) StrBuf_AppendChar(&text, '\n');
  }
  ArenaRelease(&scratch);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrBuf_View(&text)};
}

static AppCommandHandlerResult HandleNameCommand(void* user, const AppCommandUx*,
                                                 StrView arguments) {
  Frontend* rt = (Frontend*)user;
  Arena scratch = ArenaCreate();
  StrView name = arguments;
  if (!arguments.Length) {
    if (!rt->TuiView) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                     AppCommand_Usage(AppCommandKind::Name)};
    }
    SessionInfo info = {};
    SessionResult metadata =
        AgentHarness_DescribeSession(&scratch, rt->Session->Harness, &info);
    if (!SessionResult_IsOk(metadata)) {
      ArenaRelease(&scratch);
      return CommandResult(metadata, {});
    }
    StrView entered = {};
    FrontendInputResult result =
        Frontend_ReadText(rt, &scratch, SVL("Session name"), SVL("Name (empty clears)"),
                          info.ExplicitName, &entered);
    if (result != FrontendInputResult::Confirmed) {
      ArenaRelease(&scratch);
      if (result == FrontendInputResult::Back) return ReturnToCommandPalette(rt);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled,
                                     SVL("Session name unchanged.")};
    }
    name = StrView_Trim(entered);
  } else if (StrView_Eq(arguments, SVL("--clear"))) {
    name = {};
  }
  SessionResult named = AgentHarness_SetName(rt->Session->Harness, name);
  if (SessionResult_IsOk(named)) Frontend_SyncSessionTitle(rt);
  ArenaRelease(&scratch);
  return CommandResult(named,
                       name.Length ? SVL("session name updated") : SVL("session name cleared"));
}

static SessionResult ListSessions(Frontend* rt, Arena* arena, SessionListScope scope,
                                  Array<SessionInfo>* out, u32* skippedCount = nullptr) {
  SessionListOptions options = {};
  options.Scope = scope;
  options.ProjectKey = rt->Session->Project->ProjectKey;
  options.SkippedCount = skippedCount;
  return rt->App->Sessions->List(rt->App->Sessions->Ctx, arena, &options, out);
}

static void ReportSkippedSessions(const AppCommandUx* ux, Arena* arena, u32 skippedCount) {
  if (!skippedCount) return;
  StrBuf warning = StrBuf_Make(arena, 96);
  StrBuf_AppendCStr(&warning, "Skipped ");
  StrBuf_AppendU64(&warning, skippedCount);
  StrBuf_AppendCStr(&warning, skippedCount == 1 ? " unreadable session file."
                                                : " unreadable session files.");
  EmitCommandNotice(ux, StrBuf_View(&warning));
}

static AppCommandHandlerResult HandleSessionsCommand(void* user, const AppCommandUx* ux,
                                                     StrView arguments) {
  Frontend* rt = (Frontend*)user;
  Arena scratch = ArenaCreate((usize)32 << 20);
  SessionListScope scope = SessionListScope::CurrentProject;
  if (arguments.Length) {
    if (!StrView_Eq(arguments, SVL("all"))) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                     AppCommand_Usage(AppCommandKind::Sessions)};
    }
    scope = SessionListScope::AllProjects;
  }
list_scope:
  Array<SessionInfo> items = {};
  u32 skippedCount = 0;
  SessionResult listed = ListSessions(rt, &scratch, scope, &items, &skippedCount);
  if (!SessionResult_IsOk(listed)) {
    ArenaRelease(&scratch);
    return CommandResult(listed, {});
  }
  ReportSkippedSessions(ux, &scratch, skippedCount);
  DurableId currentSessionId = {};
  SessionResult current = CurrentSessionId(&scratch, rt, &currentSessionId);
  if (!SessionResult_IsOk(current)) {
    ArenaRelease(&scratch);
    return CommandResult(current, {});
  }
  bool allProjects = scope == SessionListScope::AllProjects;
  u64 nowMs = NowMillis();
  StrView home = allProjects ? Sys_HomeDir(&scratch) : StrView{};
  SessionOptionList rows = BuildSessionOptions(&scratch, &items, currentSessionId, allProjects,
                                               !rt->TuiView, false, nowMs, home);
  u32 optionCount = rows.Count;
  if (rt->TuiView && !allProjects) rows.Options[optionCount++] = SVL("All projects...");
  else if (!optionCount) rows.Options[optionCount++] = SVL("No sessions found");

  if (rt->TuiView) {
    u32 selected = 0;
    FrontendInputResult result =
        Frontend_Select(rt, allProjects ? SVL("All sessions") : SVL("Project sessions"),
                        rows.Options, optionCount, &selected);
    if (result == FrontendInputResult::Back) {
      ArenaRelease(&scratch);
      return ReturnToCommandPalette(rt);
    }
    if (result != FrontendInputResult::Confirmed) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Success, {}};
    }
    if (!allProjects && selected == rows.Count) {
      scope = SessionListScope::AllProjects;
      goto list_scope;
    }
    if (selected < rows.Count) {
      Array<StrView> details =
          SessionDetailLines(&scratch, rows.Sessions[selected],
                             !rt->App->JsonlSessions ? SVL("memory") : SVL("jsonl"),
                             SessionStatusText(rows.Sessions[selected]));
      u32 ignored = 0;
      Frontend_Select(rt, SVL("Session details"), details.Data, details.Count, &ignored);
    }
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Success, {}};
  }

  StrBuf text = StrBuf_Make(&rt->CommandMem, optionCount * 96 + 32);
  for (u32 i = 0; i < optionCount; i++) {
    StrBuf_Append(&text, rows.Options[i]);
    if (i + 1 < optionCount) StrBuf_AppendChar(&text, '\n');
  }
  ArenaRelease(&scratch);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrBuf_View(&text)};
}

static AppCommandHandlerResult HandleResumeCommand(void* user, const AppCommandUx* ux,
                                                   StrView arguments) {
  Frontend* rt = (Frontend*)user;
  if (rt->Session->Harness->Running)
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("cannot switch sessions while an operation is active")};
  Arena scratch = ArenaCreate((usize)64 << 20);
  DurableId sessionId = {};
  SessionInfo selectedInfo = {};
  DurableId currentSessionId = {};
  SessionResult current = CurrentSessionId(&scratch, rt, &currentSessionId);
  if (!SessionResult_IsOk(current)) {
    ArenaRelease(&scratch);
    return CommandResult(current, {});
  }
  if (arguments.Length) {
    if (!DurableId_Parse(arguments, &sessionId)) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                     SVL("invalid session ID")};
    }
    SessionResult resolved =
        rt->App->Sessions->Resolve(rt->App->Sessions->Ctx, &scratch, sessionId, &selectedInfo);
    if (!SessionResult_IsOk(resolved)) {
      ArenaRelease(&scratch);
      return CommandResult(resolved, {});
    }
  } else {
    if (!rt->TuiView) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                     AppCommand_Usage(AppCommandKind::Resume)};
    }
    SessionListScope scope = SessionListScope::CurrentProject;
  resume_scope:
    Array<SessionInfo> items = {};
    u32 skippedCount = 0;
    SessionResult listed = ListSessions(rt, &scratch, scope, &items, &skippedCount);
    if (!SessionResult_IsOk(listed)) {
      ArenaRelease(&scratch);
      return CommandResult(listed, {});
    }
    ReportSkippedSessions(ux, &scratch, skippedCount);
    bool allProjects = scope == SessionListScope::AllProjects;
    u64 nowMs = NowMillis();
    StrView home = allProjects ? Sys_HomeDir(&scratch) : StrView{};
    SessionOptionList rows = BuildSessionOptions(&scratch, &items, currentSessionId,
                                                 allProjects, false, true, nowMs, home);
    u32 optionCount = rows.Count;
    if (!allProjects) rows.Options[optionCount++] = SVL("All projects...");
    else if (!optionCount) rows.Options[optionCount++] = SVL("No other sessions are available");
    u32 selected = 0;
    FrontendInputResult result = Frontend_Select(
        rt, allProjects ? SVL("Resume from all projects") : SVL("Resume session"), rows.Options,
        optionCount, &selected);
    if (result != FrontendInputResult::Confirmed) {
      ArenaRelease(&scratch);
      if (result == FrontendInputResult::Back) return ReturnToCommandPalette(rt);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Success, {}};
    }
    if (!allProjects && selected == rows.Count) {
      scope = SessionListScope::AllProjects;
      goto resume_scope;
    }
    if (selected >= rows.Count) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Success, {}};
    }
    selectedInfo = *rows.Sessions[selected];
    sessionId = selectedInfo.SessionId;
  }
  if (DurableId_Eq(sessionId, currentSessionId)) {
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("that session is already current")};
  }
  if (selectedInfo.Busy) {
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("session already has a writer")};
  }
  SessionOpenOptions open = {};
  open.SessionId = sessionId;
  open.ProjectKey = selectedInfo.ProjectKey;
  open.Writable = true;
  SessionLog log = {};
  SessionInfo info = {};
  SessionResult opened =
      rt->App->Sessions->Open(rt->App->Sessions->Ctx, &scratch, &open, &log, &info);
  if (!SessionResult_IsOk(opened)) {
    ArenaRelease(&scratch);
    return CommandResult(opened, {});
  }
  SessionResult switched = Frontend_SwitchToLog(rt, log, &info, ux);
  ArenaRelease(&scratch);
  return CommandResult(switched, SVL("session resumed"));
}

static AppCommandHandlerResult HandleTreeCommand(void* user, const AppCommandUx*, StrView) {
  Frontend* rt = (Frontend*)user;
  Arena scratch = ArenaCreate();
  SessionReduction state = {};
  SessionResult snapshot = AgentHarness_Snapshot(&scratch, rt->Session->Harness, &state);
  if (!SessionResult_IsOk(snapshot)) {
    ArenaRelease(&scratch);
    return CommandResult(snapshot, {});
  }
  StrBuf text = StrBuf_Make(&rt->CommandMem, state.RecordCount * 72 + 32);
  u32 treeCount = 0;
  for (u32 i = 0; i < state.RecordCount; i++) {
    const SessionRecord* record = &state.Records[i];
    if (!SessionRecord_IsTreeNode(record->Kind)) continue;
    if (treeCount++) StrBuf_AppendChar(&text, '\n');
    StrBuf_AppendCStr(&text, DurableId_Eq(record->EntryId, state.HeadId) ? "* " : "  ");
    StrBuf_Append(&text, DurableId_View(&record->EntryId));
    if (record->Kind == SessionRecordKind::Message) {
      if (record->MessageEntry.Value.Kind == Role::User) StrBuf_AppendCStr(&text, " user");
      else if (record->MessageEntry.Value.Kind == Role::Assistant)
        StrBuf_AppendCStr(&text, " assistant");
      else StrBuf_AppendCStr(&text, " tool");
    } else if (record->Kind == SessionRecordKind::Model) {
      StrBuf_AppendCStr(&text, " model");
    } else if (record->Kind == SessionRecordKind::BranchLabel) {
      StrBuf_AppendCStr(&text, " label");
    }
    DurableId parentId = SessionRecord_ParentId(record);
    if (DurableId_IsSet(parentId)) {
      StrBuf_AppendCStr(&text, " <- ");
      StrBuf_Append(&text, DurableId_View(&parentId));
    }
  }
  if (!treeCount) StrBuf_AppendCStr(&text, "(empty tree)");
  ArenaRelease(&scratch);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrBuf_View(&text)};
}

static AppCommandHandlerResult HandleCheckoutCommand(void* user, const AppCommandUx*,
                                                     StrView arguments) {
  Frontend* rt = (Frontend*)user;
  DurableId entryId = {};
  if (!DurableId_Parse(arguments, &entryId))
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed, SVL("invalid entry ID")};
  return CommandResult(AgentHarness_Navigate(rt->Session->Harness, entryId),
                       SVL("branch checked out"));
}

static AppCommandHandlerResult HandleForkCommand(void* user, const AppCommandUx* ux,
                                                 StrView arguments) {
  Frontend* rt = (Frontend*)user;
  Arena scratch = ArenaCreate();
  AgentHarnessSummary state = {};
  SessionResult snapshot = AgentHarness_Summarize(&scratch, rt->Session->Harness, &state);
  if (!SessionResult_IsOk(snapshot)) {
    ArenaRelease(&scratch);
    return CommandResult(snapshot, {});
  }
  DurableId head = state.HeadId;
  if (arguments.Length && !DurableId_Parse(arguments, &head)) {
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed, SVL("invalid entry ID")};
  }
  SessionLog forkLog = {};
  SessionInfo forkInfo = {};
  SessionResult forked = AgentHarness_Fork(&scratch, rt->Session->Harness, rt->App->Sessions,
                                           head, {}, {}, &forkLog, &forkInfo);
  if (SessionResult_IsOk(forked)) forked = Frontend_SwitchToLog(rt, forkLog, &forkInfo, ux);
  ArenaRelease(&scratch);
  return CommandResult(forked, SVL("session forked"));
}

static bool ReviewerModelIdValid(StrView model) {
  if (!model.Length || model.Length > 200 || PermissionReviewer_IsRetiredModel(model))
    return false;
  for (u32 i = 0; i < model.Length; i++)
    if ((u8)model.Data[i] <= 0x20 || (u8)model.Data[i] >= 0x7f) return false;
  return true;
}

static AppCommandHandlerResult HandlePermissionModel(Frontend* rt, StrView arguments) {
  if (arguments.Length) {
    bool useDefault = StrView_Eq(arguments, SVL("default"));
    if (!useDefault && !ReviewerModelIdValid(arguments))
      return {AppCommandHandlerStatus::Failed,
              SVL("Usage: /permissions model [<model id>|default]")};
    if (rt->Session->Harness->Running)
      return {
          AppCommandHandlerStatus::Failed,
          SVL("The permission reviewer model can only be changed while the agent is idle.")};
    if (!rt->Session->ProviderInfo)
      return {AppCommandHandlerStatus::Failed,
              SVL("No provider is active, so there is no reviewer model to change.")};

    Array<ProviderModelChoice> previous = rt->App->Settings.PermissionReviewerModels;
    rt->App->Settings.PermissionReviewerModels =
        ProviderModelChoice_Set(rt->App->Mem, &previous, rt->Session->ProviderInfo->Id,
                                useDefault ? StrView{} : arguments);
    if (!Frontend_PersistSettings(rt)) {
      rt->App->Settings.PermissionReviewerModels = previous;
      StrBuf message = StrBuf_Make(&rt->CommandMem, rt->App->SettingsPath.Length + 128);
      StrBuf_AppendCStr(
          &message,
          "Permission reviewer model was not changed; settings could not be saved to ");
      StrBuf_Append(&message, rt->App->SettingsPath);
      StrBuf_AppendChar(&message, '.');
      return {AppCommandHandlerStatus::Failed, StrBuf_View(&message)};
    }
    if (!Frontend_RefreshPermissionReviewer(rt))
      return {
          AppCommandHandlerStatus::Failed,
          SVL("Permission reviewer model was saved, but the reviewer could not be refreshed. Restart Clippi to apply it.")};
  }

  StrView model = rt->Session->Harness->Config.PermissionReviewerModel;
  StrBuf message = StrBuf_Make(&rt->CommandMem, model.Length + 96);
  StrBuf_AppendCStr(&message, arguments.Length ? "Permission reviewer model saved and set to "
                                               : "Permission reviewer model: ");
  StrBuf_Append(&message, model.Length ? model : SVL("(none)"));
  StrBuf_AppendCStr(&message, Frontend_ReviewerOverride(rt).Length ? " (configured)"
                                                                   : " (provider default)");
  if (arguments.Length) StrBuf_AppendChar(&message, '.');
  return {AppCommandHandlerStatus::Success, StrBuf_View(&message)};
}

static AppCommandHandlerResult HandlePermissionsCommand(void* user, const AppCommandUx* ux,
                                                        StrView arguments);

static AppCommandHandlerResult RunPermissionSettingsMenu(Frontend* rt, const AppCommandUx* ux) {
  Arena scratch = ArenaCreate((usize)8 << 20);
  u32 selected = 0;
  for (;;) {
    ArenaReset(&scratch);
    StrBuf mode = StrBuf_Make(&scratch, 64);
    StrBuf_AppendCStr(&mode, "Permission mode: ");
    StrBuf_Append(
        &mode, AgentPermissionMode_Name(AgentHarness_GetPermissionMode(rt->Session->Harness)));
    StrBuf model = StrBuf_Make(&scratch, 160);
    StrBuf_AppendCStr(&model, "Reviewer model: ");
    StrBuf_Append(&model, rt->Session->Harness->Config.PermissionReviewerModel);
    if (!Frontend_ReviewerOverride(rt).Length) StrBuf_AppendCStr(&model, " (provider default)");
    StrView options[] = {StrBuf_View(&mode), StrBuf_View(&model), SVL("Reset session grants")};
    FrontendInputResult choice = Frontend_Select(rt, SVL("Permission settings"), options,
                                                 (u32)(sizeof(options) / sizeof(options[0])),
                                                 &selected, selected, SVL("Permissions"));
    if (choice != FrontendInputResult::Confirmed) {
      ArenaRelease(&scratch);
      return choice == FrontendInputResult::Back
                 ? ReturnToCommandPalette(rt)
                 : AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled, {}};
    }
    AppCommandHandlerResult result = {};
    if (selected == 0) {
      StrView modes[] = {SVL("ask"), SVL("auto"), SVL("yolo")};
      u32 picked = 0;
      AgentPermissionMode current = AgentHarness_GetPermissionMode(rt->Session->Harness);
      u32 initial = current == AgentPermissionMode::Ask    ? 0
                    : current == AgentPermissionMode::Auto ? 1
                                                           : 2;
      if (Frontend_Select(rt, SVL("Permission mode"), modes, 3, &picked, initial,
                          SVL("Permissions")) != FrontendInputResult::Confirmed)
        continue;
      result = HandlePermissionsCommand(rt, ux, modes[picked]);
    } else if (selected == 1) {
      for (;;) {
        StrView value = {};
        FrontendInputResult entry = Frontend_ReadText(
            rt, &scratch, SVL("Permission reviewer model"),
            SVL("Model ID from this provider, or default"),
            rt->Session->Harness->Config.PermissionReviewerModel, &value, SVL("Permissions"));
        if (entry != FrontendInputResult::Confirmed) break;
        value = StrView_Trim(value);
        if (!StrView_Eq(value, SVL("default")) && !ReviewerModelIdValid(value)) {
          EmitCommandError(ux,
                           SVL("Enter a model ID from this provider's catalog, or default."));
          continue;
        }
        result = HandlePermissionModel(rt, value);
        break;
      }
    } else {
      result = HandlePermissionsCommand(rt, ux, SVL("reset"));
    }
    if (result.Status == AppCommandHandlerStatus::Failed) EmitCommandError(ux, result.Message);
    else EmitCommandNotice(ux, result.Message);
  }
}

static AppCommandHandlerResult HandlePermissionsCommand(void* user, const AppCommandUx* ux,
                                                        StrView arguments) {
  Frontend* rt = (Frontend*)user;
  if (!rt->Session->Harness)
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("Permission controls are unavailable.")};

  u32 verbLength = 0;
  while (verbLength < arguments.Length && !Ascii_IsSpace(arguments.Data[verbLength]))
    verbLength++;
  if (StrView_Eq(StrView{arguments.Data, verbLength}, SVL("model")))
    return HandlePermissionModel(
        rt, StrView_Trim(StrView{arguments.Data + verbLength, arguments.Length - verbLength}));

  if (!arguments.Length) {
    if (rt->TuiView) return RunPermissionSettingsMenu(rt, ux);
    AgentPermissionMode mode = AgentHarness_GetPermissionMode(rt->Session->Harness);
    StrView reviewer = rt->Session->Harness->Config.PermissionReviewerModel;
    StrBuf report = StrBuf_Make(&rt->CommandMem, reviewer.Length + 128);
    StrBuf_AppendCStr(&report, "Permission mode: ");
    StrBuf_Append(&report, AgentPermissionMode_Name(mode));
    StrBuf_AppendCStr(&report, "\nPermission reviewer model: ");
    StrBuf_Append(&report, reviewer.Length ? reviewer : SVL("(none)"));
    StrBuf_AppendCStr(&report, Frontend_ReviewerOverride(rt).Length ? " (configured)"
                                                                    : " (provider default)");
    StrBuf_AppendCStr(&report, "\nSession grants: ");
    StrBuf_AppendU64(&report, AgentHarness_PermissionGrantCount(rt->Session->Harness));
    return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrBuf_View(&report)};
  }

  AgentPermissionMode mode = AgentPermissionMode::Ask;
  bool reset = StrView_Eq(arguments, SVL("reset"));
  if (reset) {
    mode = AgentHarness_ResetPermissions(rt->Session->Harness);
  } else if (AgentPermissionMode_Parse(arguments, &mode)) {
    AgentHarness_SetPermissionMode(rt->Session->Harness, mode);
  } else {
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   AppCommand_Usage(AppCommandKind::Permissions)};
  }

  if (!Frontend_CommitPermissionMode(rt, mode)) {
    StrBuf message = StrBuf_Make(&rt->CommandMem, rt->App->SettingsPath.Length + 96);
    StrBuf_AppendCStr(&message, "Permission mode changed, but settings could not be "
                                "saved to ");
    StrBuf_Append(&message, rt->App->SettingsPath);
    StrBuf_AppendChar(&message, '.');
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed, StrBuf_View(&message)};
  }

  StrBuf message = StrBuf_Make(&rt->CommandMem, 64);
  if (reset) {
    StrBuf_AppendCStr(&message, "Permissions reset; mode is ask.");
  } else {
    StrBuf_AppendCStr(&message, "Permission mode set to ");
    StrBuf_Append(&message, AgentPermissionMode_Name(mode));
    StrBuf_AppendChar(&message, '.');
  }
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrBuf_View(&message)};
}

static AppCommandHandlerResult HandleTrustCommand(void* user, const AppCommandUx*, StrView) {
  Frontend* rt = (Frontend*)user;
  Arena scratch = ArenaCreate((usize)16 << 20);
  ProjectTrustStore store = {};
  ProjectTrustStoreLoadResult loaded =
      ProjectTrustStore_Load(&scratch, rt->App->TrustPath, &store);
  if (loaded == ProjectTrustStoreLoadResult::Malformed ||
      loaded == ProjectTrustStoreLoadResult::ReadFailure) {
    StrView message = loaded == ProjectTrustStoreLoadResult::Malformed
                          ? SVL("The project trust store is malformed.")
                          : SVL("The project trust store could not be read.");
    AppCommandHandlerResult result = Frontend_OwnedFailure(rt, message);
    ArenaRelease(&scratch);
    return result;
  }

  StrView cwd = ProjectTrust_CanonicalPath(&scratch, rt->Session->Project->WorkingDirectory);
  StrView parent = ProjectTrust_ParentPath(&scratch, cwd);
  ProjectTrustMatch match = ProjectTrustStore_Find(&store, cwd);
  StrBuf title = StrBuf_Make(&scratch, cwd.Length + match.Path.Length + 160);
  StrBuf_AppendCStr(&title, "Project trust for ");
  StrBuf_Append(&title, cwd);
  StrBuf_AppendCStr(&title, "\nCurrent session: ");
  StrBuf_AppendCStr(&title, rt->Session->Project->ProjectTrusted ? "trusted" : "untrusted");
  StrBuf_AppendCStr(&title, "\nSaved decision: ");
  if (match.Found) {
    StrBuf_AppendCStr(&title, match.Trusted ? "trust " : "do not trust ");
    StrBuf_Append(&title, match.Path);
  } else {
    StrBuf_AppendCStr(&title, "none");
  }

  StrView options[TRUST_CHOICE_CAPACITY] = {};
  TrustChoice actions[TRUST_CHOICE_CAPACITY] = {};
  u32 count = BuildTrustChoices(&scratch, parent, false, options, actions);

  u32 selected = 0;
  FrontendInputResult input =
      Frontend_Select(rt, StrBuf_View(&title), options, count, &selected);
  if (input != FrontendInputResult::Confirmed) {
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled, SVL("Trust unchanged.")};
  }

  TrustDecision decision = ResolveTrustChoice(actions[selected], cwd, parent);
  StrBuf error = StrBuf_Make(&scratch, 128);
  if (!ProjectTrustStore_Update(&scratch, rt->App->TrustPath, decision.DecisionPath,
                                decision.Trusted, decision.RemovePath, &error)) {
    AppCommandHandlerResult result = Frontend_OwnedFailure(rt, StrBuf_View(&error));
    ArenaRelease(&scratch);
    return result;
  }
  ArenaRelease(&scratch);
  return AppCommandHandlerResult{
      AppCommandHandlerStatus::Success,
      SVL("Trust decision saved. Restart Clippi for it to take effect.")};
}

static Array<ProviderModelChoice> CopyReviewers(Arena* mem,
                                                const Array<ProviderModelChoice>& choices) {
  if (!choices.Count) return {};
  Array<ProviderModelChoice> copy = Array_Make<ProviderModelChoice>(mem, choices.Count);
  for (u32 i = 0; i < choices.Count; i++) {
    const ProviderModelChoice& choice = choices.Data[i];
    Array_Push(&copy, ProviderModelChoice{StrView_Dup(mem, choice.Provider),
                                          StrView_Dup(mem, choice.Model)});
  }
  return copy;
}

static AppCommandHandlerResult HandleReloadCommand(void* user, const AppCommandUx* ux,
                                                   StrView) {
  Frontend* rt = (Frontend*)user;
  AppSession* session = rt->Session;
  AgentHarness* harness = session->Harness;
  if (!harness || !session->Prompt || Atomic_LoadI32(&harness->Running)) {
    return AppCommandHandlerResult{
        AppCommandHandlerStatus::Failed,
        SVL("Prompt context can only be reloaded while the agent is idle.")};
  }

  Arena scratch = ArenaCreate((usize)16 << 20);
  AppSettings& current = rt->App->Settings;
  AppSettings settings = {};
  AppSettingsLoadResult settingsResult =
      AppSettings_Load(&scratch, rt->App->SettingsPath, &settings);
  if (settingsResult == AppSettingsLoadResult::Missing) {
    settings.Theme = current.Theme;
    settings.ModelHandoff = current.ModelHandoff;
    settings.Memory = current.Memory;
    settings.NetworkOnApproval = current.NetworkOnApproval;
    settings.DreamModel = current.DreamModel;
    settings.HasCacheIdleMinutes = current.HasCacheIdleMinutes;
    settings.CacheIdleMinutes = current.CacheIdleMinutes;
  } else if (settingsResult != AppSettingsLoadResult::Success) {
    StrView message = settingsResult == AppSettingsLoadResult::Malformed
                          ? SVL("Settings are malformed; prompt context was not reloaded.")
                          : SVL("Settings could not be read; prompt context was not reloaded.");
    AppCommandHandlerResult result = Frontend_OwnedFailure(rt, message);
    ArenaRelease(&scratch);
    return result;
  }

  Workspace* project = session->Project;
  bool hasProjectResources =
      ProjectTrust_HasGatedResources(&scratch, project->WorkingDirectory);
  ProjectTrustReloadResolution trust =
      ProjectTrust_ResolveReload(hasProjectResources, project->TrustCoversProjectResources,
                                 rt->App->TrustOverride, project->ProjectTrusted);
  if (!trust.CanReload) {
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{
        AppCommandHandlerStatus::Failed,
        SVL("New project prompt files were detected. Restart Clippi to resolve trust.")};
  }
  PromptContextOptions options = session->PromptOptions;
  options.ProjectTrusted = trust.Trusted;
  options.SettingsSkillPaths = settings.Skills.Data;
  options.SettingsSkillPathCount = settings.Skills.Count;
  options.SettingsPromptTemplatePaths = settings.PromptTemplates.Data;
  options.SettingsPromptTemplatePathCount = settings.PromptTemplates.Count;
  options.MemoryStore = settings.Memory ? project->MemoryStore : StrView{};
  options.NoVision = !Model_SupportsVision(&harness->Config.ModelInfo);
  if (session->WorkingContext) options.ContextPath = session->WorkingContext->ContextPath;
  StrBuf error = StrBuf_Make(&scratch, 160);
  PromptContext previous = *session->Prompt;
  if (!PromptContext_Build(&options, session->Prompt, &error)) {
    *session->Prompt = previous;
    AppCommandHandlerResult result = Frontend_OwnedFailure(rt, StrBuf_View(&error));
    ArenaRelease(&scratch);
    return result;
  }

  Array<ProviderModelChoice> previousReviewers = current.PermissionReviewerModels;
  if (settingsResult == AppSettingsLoadResult::Success)
    current.PermissionReviewerModels =
        CopyReviewers(rt->App->Mem, settings.PermissionReviewerModels);
  if (!Frontend_RefreshPermissionReviewer(rt)) {
    current.PermissionReviewerModels = previousReviewers;
    Frontend_RefreshPermissionReviewer(rt);
    PromptContext_Release(session->Prompt);
    *session->Prompt = previous;
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("Permission reviewer could not be configured.")};
  }

  AppSession_CommitPrompt(session, options, &previous);
  harness->Config.Retry = settings.Retry;
  harness->Config.TurnLimit = settings.TurnLimit;
  AgentHarness_SetPermissionMode(harness, settings.PermissionMode);
  current.PermissionMode = settings.PermissionMode;
  current.YoloAcknowledged = settings.YoloAcknowledged;
  current.DefaultTrust = settings.DefaultTrust;
  project->ProjectTrusted = trust.Trusted;
  project->HasProjectResources = hasProjectResources;
  current.Theme = settings.Theme;
  current.ModelHandoff = settings.ModelHandoff;
  current.Memory = settings.Memory;
  current.NetworkOnApproval = settings.NetworkOnApproval;
  session->Shell.NetworkOnApproval = settings.NetworkOnApproval;
  if (!StrView_Eq(current.DreamModel, settings.DreamModel))
    current.DreamModel = StrView_Dup(rt->App->Mem, settings.DreamModel);
  current.HasCacheIdleMinutes = settings.HasCacheIdleMinutes;
  current.CacheIdleMinutes = settings.CacheIdleMinutes;
  AppSession_SetMemoryEnabled(session, settings.Memory);
  if (rt->TuiView) {
    Tui_SetPermissionMode(rt->TuiView, TuiBridge_ToTuiPermissionMode(current.PermissionMode),
                          current.YoloAcknowledged);
    Tui_SetTheme(rt->TuiView, current.Theme);
    u32 catalogCount = 0;
    TuiCommandSpec* catalog = Frontend_CommandCatalog(rt, &scratch, &catalogCount);
    Tui_SetCommands(rt->TuiView, catalog, catalogCount);
  }
  AppAuth_Invalidate(rt->App->Auth);

  EmitPromptDiagnostics(session->Prompt, ux);
  Frontend_WarnSandbox(rt);
  StrView report = PromptContextReport(&rt->CommandMem, session->Prompt, hasProjectResources,
                                       trust.Trusted, SVL("Prompt context reloaded."));
  ArenaRelease(&scratch);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, report};
}

static bool ParseToggleAction(StrView arguments, TuiToggleAction* action) {
  if (!arguments.Length) *action = TuiToggleAction::Toggle;
  else if (StrView_Eq(arguments, SVL("on"))) *action = TuiToggleAction::Enable;
  else if (StrView_Eq(arguments, SVL("off"))) *action = TuiToggleAction::Disable;
  else return false;
  return true;
}

static AppCommandHandlerResult HandleHandoffCommand(void* user, const AppCommandUx*,
                                                    StrView arguments) {
  Frontend* rt = (Frontend*)user;
  TuiToggleAction action;
  if (!ParseToggleAction(arguments, &action))
    return {AppCommandHandlerStatus::Failed, AppCommand_Usage(AppCommandKind::Handoff)};
  if (!rt->Session->Harness || Atomic_LoadI32(&rt->Session->Harness->Running))
    return {AppCommandHandlerStatus::Failed, SVL("Model handoff can only change while idle.")};

  bool& enabled = rt->App->Settings.ModelHandoff;
  bool previous = enabled;
  enabled = action == TuiToggleAction::Toggle ? !previous : action == TuiToggleAction::Enable;
  if (!Frontend_PersistSettings(rt)) {
    enabled = previous;
    return {AppCommandHandlerStatus::Failed,
            SVL("Could not save settings. Model handoff unchanged.")};
  }
  return {AppCommandHandlerStatus::Success, enabled ? SVL("Model handoff on.")
                                                   : SVL("Model handoff off.")};
}

static AppCommandHandlerResult HandleDebugCommand(void* user, const AppCommandUx*,
                                                  StrView arguments) {
  Frontend* rt = (Frontend*)user;
  TuiToggleAction action;
  if (!ParseToggleAction(arguments, &action)) {
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   AppCommand_Usage(AppCommandKind::Debug)};
  }

  bool enable = Tui_UpdateDebugOverlay(rt->TuiView, action);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success,
                                 enable ? SVL("performance overlay on")
                                        : SVL("performance overlay off")};
}

static AppCommandHandlerResult HandleThemeCommand(void* user, const AppCommandUx*,
                                                  StrView arguments) {
  Frontend* rt = (Frontend*)user;
  StrView trimmed = StrView_Trim(arguments);
  TuiThemeMode mode = rt->App->Settings.Theme;
  if (!trimmed.Length) {
    TuiThemeKind current =
        rt->TuiView ? rt->TuiView->Theme.Kind : TuiTheme_Resolve(rt->App->Settings.Theme);
    mode = current == TuiThemeKind::Dark ? TuiThemeMode::Light : TuiThemeMode::Dark;
  } else if (!TuiThemeMode_Parse(trimmed, &mode)) {
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   AppCommand_Usage(AppCommandKind::Theme)};
  }

  TuiThemeKind resolved = Tui_SetTheme(rt->TuiView, mode);
  rt->App->Settings.Theme = mode;
  StrView applied = {};
  if (mode == TuiThemeMode::Auto)
    applied = resolved == TuiThemeKind::Light ? SVL("theme: auto (light)")
                                              : SVL("theme: auto (dark)");
  else applied = mode == TuiThemeMode::Light ? SVL("theme: light") : SVL("theme: dark");
  if (!Frontend_PersistSettings(rt)) {
    StrBuf message =
        StrBuf_Make(&rt->CommandMem, applied.Length + rt->App->SettingsPath.Length + 64);
    StrBuf_Append(&message, applied);
    StrBuf_AppendCStr(&message, ", but settings could not be saved to ");
    StrBuf_Append(&message, rt->App->SettingsPath);
    StrBuf_AppendChar(&message, '.');
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed, StrBuf_View(&message)};
  }
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, applied};
}

bool Frontend_ResetSession(Frontend* rt, const AppCommandUx* ux) {
  if (!rt->Session->Harness || !rt->App->Sessions || rt->Session->Harness->Running) {
    EmitCommandError(ux, SVL("Unable to clear the session while the agent is active."));
    return false;
  }

  SessionCreateOptions options = {};
  options.ProjectKey = rt->Session->Project->ProjectKey;
  options.WorkingDirectory = rt->Session->Project->WorkingDirectory;
  SessionLog log = {};
  SessionInfo info = {};
  SessionResult created =
      rt->App->Sessions->Create(rt->App->Sessions->Ctx, &rt->CommandMem, &options, &log, &info);
  if (!SessionResult_IsOk(created)) {
    EmitCommandError(ux, created.Message);
    return false;
  }

  SessionResult switched = Frontend_SwitchToLog(rt, log, &info, ux);
  if (!SessionResult_IsOk(switched)) {
    EmitCommandError(ux, switched.Message);
    return false;
  }
  EmitCommandNotice(ux, SVL("session cleared"));
  return true;
}

static AppCommandHandlerResult HandleSkillCommand(void* user, const AppCommandUx*, StrView name,
                                                  StrView arguments) {
  Frontend* rt = (Frontend*)user;
  if (!rt->Session->Prompt) {
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("No skills are loaded.")};
  }
  const Skill* skill = Skills_Find(&rt->Session->Prompt->Skills, name);
  if (!skill) {
    StrBuf message = StrBuf_Make(&rt->CommandMem, 128);
    StrBuf_AppendCStr(&message, "Unknown skill '");
    StrBuf_Append(&message, name);
    StrBuf_AppendCStr(&message, "'.");
    if (rt->Session->Prompt->Skills.Skills.Count) {
      StrBuf_AppendCStr(&message, " Available:");
      for (u32 i = 0; i < rt->Session->Prompt->Skills.Skills.Count; i++) {
        StrBuf_AppendCStr(&message, i ? ", " : " ");
        StrBuf_Append(&message, rt->Session->Prompt->Skills.Skills.Data[i].Name);
      }
    }
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed, StrBuf_View(&message)};
  }

  StrView content = {};
  if (File_ReadAll(&rt->CommandMem, skill->FilePath, &content, (u64)1 << 20) !=
      FileIoResult::Success) {
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("Skill file could not be read.")};
  }
  rt->PendingPrompt = Skills_FormatInvocation(
      &rt->CommandMem, skill, Skills_ExtractBody(&rt->CommandMem, content), arguments);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrView{}};
}

static bool HandlePromptTemplateCommand(void* user, const AppCommandUx*, StrView name,
                                        StrView arguments, AppCommandHandlerResult* out) {
  Frontend* rt = (Frontend*)user;
  if (!rt->Session->Prompt) return false;
  const PromptTemplate* tmpl = PromptTemplates_Find(&rt->Session->Prompt->Templates, name);
  if (!tmpl) return false;

  StrView expanded = PromptTemplates_Expand(&rt->CommandMem, tmpl, arguments);
  if (!expanded.Length) {
    *out = AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("Prompt template expanded to nothing.")};
    return true;
  }
  rt->PendingPrompt = expanded;
  *out = AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrView{}};
  return true;
}

static TuiCommandConcurrency TuiConcurrencyFor(AppCommandConcurrency policy) {
  switch (policy) {
    case AppCommandConcurrency::IdleOnly:
      return TuiCommandConcurrency::IdleOnly;
    case AppCommandConcurrency::Immediate:
      return TuiCommandConcurrency::Immediate;
    case AppCommandConcurrency::QueueAfterTurn:
      return TuiCommandConcurrency::QueueAfterTurn;
    case AppCommandConcurrency::CancelThenRun:
      return TuiCommandConcurrency::CancelThenRun;
    case AppCommandConcurrency::Stop:
      return TuiCommandConcurrency::Stop;
  }
  return TuiCommandConcurrency::IdleOnly;
}

AppCommandConcurrency Frontend_CommandConcurrency(Frontend* rt, const AppCommand* command) {
  if (!command) return AppCommandConcurrency::IdleOnly;
  if (command->Kind == AppCommandKind::Unknown && rt && rt->Session->Prompt &&
      command->Name.Length &&
      PromptTemplates_Find(&rt->Session->Prompt->Templates, command->Name))
    return AppCommandConcurrency::QueueAfterTurn;
  return AppCommand_EffectiveConcurrency(command);
}

static StrView ArgumentHintFor(const AppCommandSpec* command) {
  if (command->Arguments == AppCommandArgumentPolicy::None) return StrView{};
  if (command->Kind == AppCommandKind::Permissions) return SVL("[ask|auto|yolo|reset|model]");
  u32 i = 0;
  while (i < command->Usage.Length && command->Usage.Data[i] != '/') i++;
  while (i < command->Usage.Length && !Ascii_IsSpace(command->Usage.Data[i])) i++;
  while (i < command->Usage.Length && Ascii_IsSpace(command->Usage.Data[i])) i++;
  return i < command->Usage.Length ? StrView{command->Usage.Data + i, command->Usage.Length - i}
                                   : StrView{};
}

TuiCommandSpec* Frontend_CommandCatalog(Frontend* rt, Arena* arena, u32* count) {
  u32 staticCount = AppCommandSpec_Count();
  u32 skillCount = rt->Session->Prompt ? rt->Session->Prompt->Skills.Skills.Count : 0;
  u32 templateCount = rt->Session->Prompt ? rt->Session->Prompt->Templates.Templates.Count : 0;
  TuiCommandSpec* commands =
      ArenaPushArray(arena, TuiCommandSpec, staticCount - 1 + skillCount + templateCount);
  u32 n = 0;
  for (u32 i = 0; i < staticCount; i++) {
    const AppCommandSpec* command = AppCommandSpec_At(i);
    if (command->Kind == AppCommandKind::Skill) continue;
    TuiCommandSpec spec = {command->Name, command->Alias, command->Description,
                           TuiConcurrencyFor(command->Concurrency)};
    spec.PrivateArguments =
        command->Kind == AppCommandKind::Auth || command->Kind == AppCommandKind::Permissions;
    spec.RequiresArguments = command->Arguments == AppCommandArgumentPolicy::Required;
    spec.RequiresArgumentsWhileBusy = command->BareIdleOnly;
    spec.FreeformArguments = command->FreeformArguments;
    spec.Source = TuiCommandSource::Builtin;
    spec.ArgumentHint = ArgumentHintFor(command);
    if (command->SubcommandCount) {
      TuiSubcommandSpec* subSpecs =
          ArenaPushArray(arena, TuiSubcommandSpec, command->SubcommandCount);
      for (u32 j = 0; j < command->SubcommandCount; j++) {
        subSpecs[j] = TuiSubcommandSpec{command->Subcommands[j].Name,
                                        TuiConcurrencyFor(command->Subcommands[j].Concurrency)};
      }
      spec.Subcommands = subSpecs;
      spec.SubcommandCount = command->SubcommandCount;
    }
    commands[n++] = spec;
  }
  for (u32 i = 0; i < skillCount; i++) {
    const Skill& skill = rt->Session->Prompt->Skills.Skills.Data[i];
    StrBuf name = StrBuf_Make(arena, skill.Name.Length + 8);
    StrBuf_AppendCStr(&name, "skill:");
    StrBuf_Append(&name, skill.Name);
    TuiCommandSpec spec = {StrBuf_View(&name), StrView{}, skill.Description,
                           TuiCommandConcurrency::QueueAfterTurn};
    spec.Source = TuiCommandSource::Skill;
    spec.ArgumentHint = SVL("[instructions]");
    commands[n++] = spec;
  }
  for (u32 i = 0; i < templateCount; i++) {
    const PromptTemplate& tmpl = rt->Session->Prompt->Templates.Templates.Data[i];
    TuiCommandSpec spec = {tmpl.Name, StrView{}, tmpl.Description,
                           TuiCommandConcurrency::QueueAfterTurn};
    spec.Source = TuiCommandSource::Template;
    spec.ArgumentHint = tmpl.ArgumentHint;
    commands[n++] = spec;
  }
  *count = n;
  return commands;
}

AppCommandHandlers Frontend_CommandHandlers(Frontend* rt) {
  AppCommandHandlers handlers = {};
  handlers.User = rt;
  handlers.Session = HandleSessionCommand;
  handlers.Name = HandleNameCommand;
  handlers.Skill = HandleSkillCommand;
  handlers.PromptTemplate = HandlePromptTemplateCommand;
  handlers.Sessions = HandleSessionsCommand;
  handlers.Resume = HandleResumeCommand;
  handlers.Tree = HandleTreeCommand;
  handlers.Checkout = HandleCheckoutCommand;
  handlers.Fork = HandleForkCommand;
  handlers.Permissions = HandlePermissionsCommand;
  handlers.Reload = HandleReloadCommand;
  handlers.Memory = HandleMemoryCommand;
  handlers.Dream = HandleDreamCommand;
  handlers.Handoff = HandleHandoffCommand;
  if (rt->TuiView) handlers.Debug = HandleDebugCommand;
  if (rt->TuiView) handlers.Theme = HandleThemeCommand;
  bool selectorsAvailable = rt->TuiView || Term_IsInteractive();
  if (selectorsAvailable) handlers.Trust = HandleTrustCommand;
  if (selectorsAvailable) {
    handlers.Auth = HandleAuthCommand;
    handlers.Model = HandleModelCommand;
  }
  return handlers;
}
