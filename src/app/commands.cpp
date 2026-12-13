#include "app/commands.h"

#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "app/auth_flow.h"
#include "app/event_pump.h"
#include "app/freehand_context.h"
#include "app/memory.h"
#include "app/plain_select.h"
#include "app/permission_reviewer.h"
#include "app/session_switch.h"
#include "app/settings.h"
#include "app/tui_bridge.h"
#include "auth/store.h"
#include "base/config_file.h"
#include "base/file_io.h"
#include "base/sysinfo.h"
#include "json/json.h"
#include "session/metadata.h"
#include "tools/fs.h"

static AppCommandHandlerResult HandleSessionCommand(
    void* user, const AppCommandUx*, StrView) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  Arena scratch = ArenaCreate();
  SessionInfo info = {};
  SessionResult metadata =
      AgentHarness_DescribeSession(&scratch, rt->Harness, &info);
  if (!SessionResult_IsOk(metadata)) {
    ArenaRelease(&scratch);
    return CommandResult(metadata, {});
  }
  StrView status = rt->Harness->Faulted
                       ? SVL("faulted")
                   : rt->Harness->Running
                       ? SVL("running")
                       : SVL("idle");
  Array<StrView> lines = SessionDetailLines(
      &scratch, &info, rt->NoSession ? SVL("memory") : SVL("jsonl"),
      status);
  if (rt->TuiView) {
    u32 selected = 0;
    RuntimeInputResult result =
        RuntimeSelect(rt, SVL("Current session"), lines.Data, lines.Count,
                      &selected);
    ArenaRelease(&scratch);
    if (result == RuntimeInputResult::Back)
      return ReturnToCommandPalette(rt);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Success, {}};
  }
  StrBuf text = StrBuf_Make(&rt->CommandMem, 768);
  for (u32 i = 0; i < lines.Count; i++) {
    StrBuf_Append(&text, lines.Data[i]);
    if (i + 1 < lines.Count) StrBuf_AppendChar(&text, '\n');
  }
  ArenaRelease(&scratch);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success,
                                 StrBuf_View(&text)};
}

static AppCommandHandlerResult HandleNameCommand(
    void* user, const AppCommandUx*, StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  Arena scratch = ArenaCreate();
  StrView name = arguments;
  if (!arguments.Length) {
    if (!rt->TuiView) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{
          AppCommandHandlerStatus::Failed,
          AppCommand_Usage(AppCommandKind::Name)};
    }
    SessionInfo info = {};
    SessionResult metadata =
        AgentHarness_DescribeSession(&scratch, rt->Harness, &info);
    if (!SessionResult_IsOk(metadata)) {
      ArenaRelease(&scratch);
      return CommandResult(metadata, {});
    }
    StrView entered = {};
    RuntimeInputResult result =
        RuntimeReadText(rt, &scratch, SVL("Session name"),
                        SVL("Name (empty clears)"), info.ExplicitName,
                        &entered);
    if (result != RuntimeInputResult::Confirmed) {
      ArenaRelease(&scratch);
      if (result == RuntimeInputResult::Back)
        return ReturnToCommandPalette(rt);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled,
                                     SVL("Session name unchanged.")};
    }
    name = StrView_Trim(entered);
  } else if (StrView_Eq(arguments, SVL("--clear"))) {
    name = {};
  }
  SessionResult named = AgentHarness_SetName(rt->Harness, name);
  if (SessionResult_IsOk(named)) RuntimeSyncSessionTitle(rt);
  ArenaRelease(&scratch);
  return CommandResult(named, name.Length ? SVL("session name updated")
                                          : SVL("session name cleared"));
}

static SessionResult ListSessions(InteractiveRuntime* rt, Arena* arena,
                                  SessionListScope scope,
                                  Array<SessionInfo>* out,
                                  u32* skippedCount = nullptr) {
  SessionListOptions options = {};
  options.Scope = scope;
  options.ProjectKey = rt->ProjectKey;
  options.SkippedCount = skippedCount;
  return rt->Sessions->List(rt->Sessions->Ctx, arena, &options, out);
}

static void ReportSkippedSessions(const AppCommandUx* ux, Arena* arena,
                                  u32 skippedCount) {
  if (!skippedCount) return;
  StrBuf warning = StrBuf_Make(arena, 96);
  StrBuf_AppendCStr(&warning, "Skipped ");
  StrBuf_AppendU64(&warning, skippedCount);
  StrBuf_AppendCStr(&warning, skippedCount == 1
                                 ? " unreadable session file."
                                 : " unreadable session files.");
  EmitCommandNotice(ux, StrBuf_View(&warning));
}

static AppCommandHandlerResult HandleSessionsCommand(
    void* user, const AppCommandUx* ux, StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  Arena scratch = ArenaCreate((usize)32 << 20);
  SessionListScope scope = SessionListScope::CurrentProject;
  if (arguments.Length) {
    if (!StrView_Eq(arguments, SVL("all"))) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                     AppCommand_Usage(
                                         AppCommandKind::Sessions)};
    }
    scope = SessionListScope::AllProjects;
  }
list_scope:
  Array<SessionInfo> items = {};
  u32 skippedCount = 0;
  SessionResult listed =
      ListSessions(rt, &scratch, scope, &items, &skippedCount);
  if (!SessionResult_IsOk(listed)) {
    ArenaRelease(&scratch);
    return CommandResult(listed, {});
  }
  ReportSkippedSessions(ux, &scratch, skippedCount);
  DurableId currentSessionId = {};
  SessionResult current =
      CurrentSessionId(&scratch, rt, &currentSessionId);
  if (!SessionResult_IsOk(current)) {
    ArenaRelease(&scratch);
    return CommandResult(current, {});
  }
  bool allProjects = scope == SessionListScope::AllProjects;
  u64 nowMs = NowMillis();
  StrView home = allProjects ? Sys_HomeDir(&scratch) : StrView{};
  SessionOptionList rows = BuildSessionOptions(
      &scratch, &items, currentSessionId, allProjects, !rt->TuiView, false,
      nowMs, home);
  u32 optionCount = rows.Count;
  if (rt->TuiView && !allProjects)
    rows.Options[optionCount++] = SVL("All projects...");
  else if (!optionCount)
    rows.Options[optionCount++] = SVL("No sessions found");

  if (rt->TuiView) {
    u32 selected = 0;
    RuntimeInputResult result =
        RuntimeSelect(rt, allProjects ? SVL("All sessions")
                                      : SVL("Project sessions"),
                      rows.Options, optionCount,
                      &selected);
    if (result == RuntimeInputResult::Back) {
      ArenaRelease(&scratch);
      return ReturnToCommandPalette(rt);
    }
    if (result != RuntimeInputResult::Confirmed) {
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
                             rt->NoSession ? SVL("memory") : SVL("jsonl"),
                             SessionStatusText(rows.Sessions[selected]));
      u32 ignored = 0;
      RuntimeSelect(rt, SVL("Session details"), details.Data, details.Count,
                    &ignored);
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
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success,
                                 StrBuf_View(&text)};
}

static AppCommandHandlerResult HandleResumeCommand(
    void* user, const AppCommandUx* ux, StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  if (rt->Harness->Running)
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("cannot switch sessions while an operation is active")};
  Arena scratch = ArenaCreate((usize)64 << 20);
  DurableId sessionId = {};
  SessionInfo selectedInfo = {};
  DurableId currentSessionId = {};
  SessionResult current =
      CurrentSessionId(&scratch, rt, &currentSessionId);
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
    SessionResult resolved = rt->Sessions->Resolve(
        rt->Sessions->Ctx, &scratch, sessionId, &selectedInfo);
    if (!SessionResult_IsOk(resolved)) {
      ArenaRelease(&scratch);
      return CommandResult(resolved, {});
    }
  } else {
    if (!rt->TuiView) {
      ArenaRelease(&scratch);
      return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                     AppCommand_Usage(
                                         AppCommandKind::Resume)};
    }
    SessionListScope scope = SessionListScope::CurrentProject;
resume_scope:
    Array<SessionInfo> items = {};
    u32 skippedCount = 0;
    SessionResult listed =
        ListSessions(rt, &scratch, scope, &items, &skippedCount);
    if (!SessionResult_IsOk(listed)) {
      ArenaRelease(&scratch);
      return CommandResult(listed, {});
    }
    ReportSkippedSessions(ux, &scratch, skippedCount);
    bool allProjects = scope == SessionListScope::AllProjects;
    u64 nowMs = NowMillis();
    StrView home = allProjects ? Sys_HomeDir(&scratch) : StrView{};
    SessionOptionList rows = BuildSessionOptions(
        &scratch, &items, currentSessionId, allProjects, false, true, nowMs,
        home);
    u32 optionCount = rows.Count;
    if (!allProjects)
      rows.Options[optionCount++] = SVL("All projects...");
    else if (!optionCount)
      rows.Options[optionCount++] = SVL("No other sessions are available");
    u32 selected = 0;
    RuntimeInputResult result =
        RuntimeSelect(rt, allProjects ? SVL("Resume from all projects")
                                      : SVL("Resume session"),
                      rows.Options, optionCount,
                      &selected);
    if (result != RuntimeInputResult::Confirmed) {
      ArenaRelease(&scratch);
      if (result == RuntimeInputResult::Back)
        return ReturnToCommandPalette(rt);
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
      rt->Sessions->Open(rt->Sessions->Ctx, &scratch, &open, &log, &info);
  if (!SessionResult_IsOk(opened)) {
    ArenaRelease(&scratch);
    return CommandResult(opened, {});
  }
  SessionResult switched = RuntimeSwitchToLog(rt, log, &info, ux);
  ArenaRelease(&scratch);
  return CommandResult(switched, SVL("session resumed"));
}

static AppCommandHandlerResult HandleTreeCommand(
    void* user, const AppCommandUx*, StrView) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  Arena scratch = ArenaCreate();
  SessionReduction state = {};
  SessionResult snapshot =
      AgentHarness_Snapshot(&scratch, rt->Harness, &state);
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
    StrBuf_AppendCStr(&text,
                     DurableId_Eq(record->EntryId, state.HeadId) ? "* " : "  ");
    StrBuf_Append(&text, DurableId_View(&record->EntryId));
    if (record->Kind == SessionRecordKind::Message) {
      if (record->MessageEntry.Value.Kind == Role::User)
        StrBuf_AppendCStr(&text, " user");
      else if (record->MessageEntry.Value.Kind == Role::Assistant)
        StrBuf_AppendCStr(&text, " assistant");
      else
        StrBuf_AppendCStr(&text, " tool");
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
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success,
                                 StrBuf_View(&text)};
}

static AppCommandHandlerResult HandleCheckoutCommand(
    void* user, const AppCommandUx*, StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  DurableId entryId = {};
  if (!DurableId_Parse(arguments, &entryId))
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("invalid entry ID")};
  return CommandResult(AgentHarness_Navigate(rt->Harness, entryId),
                       SVL("branch checked out"));
}

static AppCommandHandlerResult HandleForkCommand(
    void* user, const AppCommandUx* ux, StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  Arena scratch = ArenaCreate();
  AgentHarnessSummary state = {};
  SessionResult snapshot =
      AgentHarness_Summarize(&scratch, rt->Harness, &state);
  if (!SessionResult_IsOk(snapshot)) {
    ArenaRelease(&scratch);
    return CommandResult(snapshot, {});
  }
  DurableId head = state.HeadId;
  if (arguments.Length && !DurableId_Parse(arguments, &head)) {
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("invalid entry ID")};
  }
  SessionLog forkLog = {};
  SessionInfo forkInfo = {};
  SessionResult forked =
      AgentHarness_Fork(&scratch, rt->Harness, rt->Sessions, head, {}, {},
                        &forkLog, &forkInfo);
  if (SessionResult_IsOk(forked))
    forked = RuntimeSwitchToLog(rt, forkLog, &forkInfo, ux);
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

static AppCommandHandlerResult HandlePermissionModel(
    InteractiveRuntime* rt, StrView arguments) {
  if (arguments.Length) {
    bool useDefault = StrView_Eq(arguments, SVL("default"));
    if (!useDefault && !ReviewerModelIdValid(arguments))
      return {AppCommandHandlerStatus::Failed,
              SVL("Usage: /permissions model [<model id>|default]")};
    if (rt->Harness->Running)
      return {AppCommandHandlerStatus::Failed,
              SVL("The permission reviewer model can only be changed while the agent is idle.")};
    if (!rt->ProviderInfo)
      return {AppCommandHandlerStatus::Failed,
              SVL("No provider is active, so there is no reviewer model to change.")};

    Array<ProviderModelChoice> previous = rt->PermissionReviewerModels;
    rt->PermissionReviewerModels = ProviderModelChoice_Set(
        rt->Mem, &previous, rt->ProviderInfo->Id, useDefault ? StrView{} : arguments);
    if (!RuntimePersistSettings(rt)) {
      rt->PermissionReviewerModels = previous;
      StrBuf message = StrBuf_Make(&rt->CommandMem, rt->SettingsPath.Length + 128);
      StrBuf_AppendCStr(&message, "Permission reviewer model was not changed; settings could not be saved to ");
      StrBuf_Append(&message, rt->SettingsPath);
      StrBuf_AppendChar(&message, '.');
      return {AppCommandHandlerStatus::Failed, StrBuf_View(&message)};
    }
    if (!RuntimeRefreshPermissionReviewer(rt))
      return {AppCommandHandlerStatus::Failed,
              SVL("Permission reviewer model was saved, but the reviewer could not be refreshed. Restart Clippi to apply it.")};
  }

  StrView model = rt->Harness->Config.PermissionReviewerModel;
  StrBuf message = StrBuf_Make(&rt->CommandMem, model.Length + 96);
  StrBuf_AppendCStr(&message, arguments.Length
      ? "Permission reviewer model saved and set to "
      : "Permission reviewer model: ");
  StrBuf_Append(&message, model.Length ? model : SVL("(none)"));
  StrBuf_AppendCStr(&message, RuntimeReviewerOverride(rt).Length ? " (configured)"
                                                                 : " (provider default)");
  if (arguments.Length) StrBuf_AppendChar(&message, '.');
  return {AppCommandHandlerStatus::Success, StrBuf_View(&message)};
}

static AppCommandHandlerResult HandlePermissionsCommand(
    void* user, const AppCommandUx* ux, StrView arguments);

static AppCommandHandlerResult RunPermissionSettingsMenu(
    InteractiveRuntime* rt, const AppCommandUx* ux) {
  Arena scratch = ArenaCreate((usize)8 << 20);
  u32 selected = 0;
  for (;;) {
    ArenaReset(&scratch);
    StrBuf mode = StrBuf_Make(&scratch, 64);
    StrBuf_AppendCStr(&mode, "Permission mode: ");
    StrBuf_Append(&mode, AgentPermissionMode_Name(AgentHarness_GetPermissionMode(rt->Harness)));
    StrBuf model = StrBuf_Make(&scratch, 160);
    StrBuf_AppendCStr(&model, "Reviewer model: ");
    StrBuf_Append(&model, rt->Harness->Config.PermissionReviewerModel);
    if (!RuntimeReviewerOverride(rt).Length) StrBuf_AppendCStr(&model, " (provider default)");
    StrView options[] = {StrBuf_View(&mode), StrBuf_View(&model),
                         SVL("Reset session grants")};
    RuntimeInputResult choice = RuntimeSelect(rt, SVL("Permission settings"),
        options, (u32)(sizeof(options) / sizeof(options[0])), &selected, selected,
        SVL("Permissions"));
    if (choice != RuntimeInputResult::Confirmed) {
      ArenaRelease(&scratch);
      return choice == RuntimeInputResult::Back
                 ? ReturnToCommandPalette(rt)
                 : AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled, {}};
    }
    AppCommandHandlerResult result = {};
    if (selected == 0) {
      StrView modes[] = {SVL("ask"), SVL("auto"), SVL("yolo")};
      u32 picked = 0;
      AgentPermissionMode current = AgentHarness_GetPermissionMode(rt->Harness);
      u32 initial = current == AgentPermissionMode::Ask ? 0
                    : current == AgentPermissionMode::Auto ? 1 : 2;
      if (RuntimeSelect(rt, SVL("Permission mode"), modes, 3, &picked, initial,
                        SVL("Permissions")) != RuntimeInputResult::Confirmed)
        continue;
      result = HandlePermissionsCommand(rt, ux, modes[picked]);
    } else if (selected == 1) {
      for (;;) {
        StrView value = {};
        RuntimeInputResult entry = RuntimeReadText(
            rt, &scratch, SVL("Permission reviewer model"),
            SVL("Model ID from this provider, or default"),
            rt->Harness->Config.PermissionReviewerModel, &value, SVL("Permissions"));
        if (entry != RuntimeInputResult::Confirmed) break;
        value = StrView_Trim(value);
        if (!StrView_Eq(value, SVL("default")) && !ReviewerModelIdValid(value)) {
          EmitCommandError(ux, SVL("Enter a model ID from this provider's catalog, or default."));
          continue;
        }
        result = HandlePermissionModel(rt, value);
        break;
      }
    } else {
      result = HandlePermissionsCommand(rt, ux, SVL("reset"));
    }
    if (result.Status == AppCommandHandlerStatus::Failed)
      EmitCommandError(ux, result.Message);
    else
      EmitCommandNotice(ux, result.Message);
  }
}

static AppCommandHandlerResult HandlePermissionsCommand(
    void* user, const AppCommandUx* ux, StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  if (!rt->Harness)
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("Permission controls are unavailable.")};

  u32 verbLength = 0;
  while (verbLength < arguments.Length && !Ascii_IsSpace(arguments.Data[verbLength]))
    verbLength++;
  if (StrView_Eq(StrView{arguments.Data, verbLength}, SVL("model")))
    return HandlePermissionModel(
        rt, StrView_Trim(StrView{arguments.Data + verbLength,
                                arguments.Length - verbLength}));

  if (!arguments.Length) {
    if (rt->TuiView) return RunPermissionSettingsMenu(rt, ux);
    AgentPermissionMode mode = AgentHarness_GetPermissionMode(rt->Harness);
    StrView reviewer = rt->Harness->Config.PermissionReviewerModel;
    StrBuf report = StrBuf_Make(&rt->CommandMem, reviewer.Length + 128);
    StrBuf_AppendCStr(&report, "Permission mode: ");
    StrBuf_Append(&report, AgentPermissionMode_Name(mode));
    StrBuf_AppendCStr(&report, "\nPermission reviewer model: ");
    StrBuf_Append(&report, reviewer.Length ? reviewer : SVL("(none)"));
    StrBuf_AppendCStr(&report, RuntimeReviewerOverride(rt).Length ? " (configured)"
                                                                  : " (provider default)");
    StrBuf_AppendCStr(&report, "\nSession grants: ");
    StrBuf_AppendU64(&report, AgentHarness_PermissionGrantCount(rt->Harness));
    return AppCommandHandlerResult{AppCommandHandlerStatus::Success,
                                   StrBuf_View(&report)};
  }

  AgentPermissionMode mode = AgentPermissionMode::Ask;
  bool reset = StrView_Eq(arguments, SVL("reset"));
  if (reset) {
    mode = AgentHarness_ResetPermissions(rt->Harness);
  } else if (AgentPermissionMode_Parse(arguments, &mode)) {
    AgentHarness_SetPermissionMode(rt->Harness, mode);
  } else {
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   AppCommand_Usage(AppCommandKind::Permissions)};
  }

  if (!RuntimeCommitPermissionMode(rt, mode)) {
    StrBuf message =
        StrBuf_Make(&rt->CommandMem, rt->SettingsPath.Length + 96);
    StrBuf_AppendCStr(&message,
                      "Permission mode changed, but settings could not be "
                      "saved to ");
    StrBuf_Append(&message, rt->SettingsPath);
    StrBuf_AppendChar(&message, '.');
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   StrBuf_View(&message)};
  }

  StrBuf message = StrBuf_Make(&rt->CommandMem, 64);
  if (reset) {
    StrBuf_AppendCStr(&message, "Permissions reset; mode is ask.");
  } else {
    StrBuf_AppendCStr(&message, "Permission mode set to ");
    StrBuf_Append(&message, AgentPermissionMode_Name(mode));
    StrBuf_AppendChar(&message, '.');
  }
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success,
                                 StrBuf_View(&message)};
}

static AppCommandHandlerResult HandleTrustCommand(
    void* user, const AppCommandUx*, StrView) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  Arena scratch = ArenaCreate((usize)16 << 20);
  ProjectTrustStore store = {};
  ProjectTrustStoreLoadResult loaded =
      ProjectTrustStore_Load(&scratch, rt->TrustPath, &store);
  if (loaded == ProjectTrustStoreLoadResult::Malformed ||
      loaded == ProjectTrustStoreLoadResult::ReadFailure) {
    StrView message =
        loaded == ProjectTrustStoreLoadResult::Malformed
            ? SVL("The project trust store is malformed.")
            : SVL("The project trust store could not be read.");
    AppCommandHandlerResult result = RuntimeOwnedFailure(rt, message);
    ArenaRelease(&scratch);
    return result;
  }

  StrView cwd = ProjectTrust_CanonicalPath(&scratch, rt->WorkingDirectory);
  StrView parent = ProjectTrust_ParentPath(&scratch, cwd);
  ProjectTrustMatch match = ProjectTrustStore_Find(&store, cwd);
  StrBuf title = StrBuf_Make(&scratch, cwd.Length + match.Path.Length + 160);
  StrBuf_AppendCStr(&title, "Project trust for ");
  StrBuf_Append(&title, cwd);
  StrBuf_AppendCStr(&title, "\nCurrent session: ");
  StrBuf_AppendCStr(&title, rt->ProjectTrusted ? "trusted" : "untrusted");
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
  RuntimeInputResult input =
      RuntimeSelect(rt, StrBuf_View(&title), options, count, &selected);
  if (input != RuntimeInputResult::Confirmed) {
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{AppCommandHandlerStatus::Cancelled,
                                   SVL("Trust unchanged.")};
  }

  TrustDecision decision = ResolveTrustChoice(actions[selected], cwd, parent);
  StrBuf error = StrBuf_Make(&scratch, 128);
  if (!ProjectTrustStore_Update(&scratch, rt->TrustPath, decision.DecisionPath,
                                decision.Trusted, decision.RemovePath, &error)) {
    AppCommandHandlerResult result =
        RuntimeOwnedFailure(rt, StrBuf_View(&error));
    ArenaRelease(&scratch);
    return result;
  }
  ArenaRelease(&scratch);
  return AppCommandHandlerResult{
      AppCommandHandlerStatus::Success,
      SVL("Trust decision saved. Restart Clippi for it to take effect.")};
}

static AppCommandHandlerResult HandleReloadCommand(
    void* user, const AppCommandUx* ux, StrView) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  if (!rt->Harness || !rt->Prompt || rt->Harness->Running) {
    return AppCommandHandlerResult{
        AppCommandHandlerStatus::Failed,
        SVL("Prompt context can only be reloaded while the agent is idle.")};
  }

  Arena scratch = ArenaCreate((usize)16 << 20);
  DefaultProjectTrust defaultTrust = DefaultProjectTrust::Ask;
  AgentRetryPolicy retry = AgentRetryPolicy_Default();
  AgentTurnLimitPolicy turnLimit = AgentTurnLimitPolicy_Default();
  AgentPermissionMode permissionMode = AgentPermissionMode::Auto;
  Array<ProviderModelChoice> permissionReviewerModels = rt->PermissionReviewerModels;
  bool yoloAcknowledged = false;
  TuiThemeMode theme = rt->Theme;
  bool memory = rt->MemoryEnabled;
  StrView dreamModel = rt->DreamModel;
  bool hasCacheIdleMinutes = rt->HasCacheIdleMinutes;
  u32 cacheIdleMinutes = rt->CacheIdleMinutes;
  AppSettings settings = {};
  AppSettingsLoadResult settingsResult =
      AppSettings_Load(&scratch, rt->SettingsPath, &settings);
  if (settingsResult == AppSettingsLoadResult::Success) {
    defaultTrust = settings.DefaultTrust;
    retry = settings.Retry;
    turnLimit = settings.TurnLimit;
    permissionMode = settings.PermissionMode;
    permissionReviewerModels = settings.PermissionReviewerModels;
    yoloAcknowledged = settings.YoloAcknowledged;
    theme = settings.Theme;
    memory = settings.Memory;
    dreamModel = settings.DreamModel;
    hasCacheIdleMinutes = settings.HasCacheIdleMinutes;
    cacheIdleMinutes = settings.CacheIdleMinutes;
  } else if (settingsResult == AppSettingsLoadResult::Malformed ||
             settingsResult == AppSettingsLoadResult::ReadFailure) {
    StrView message =
        settingsResult == AppSettingsLoadResult::Malformed
            ? SVL("Settings are malformed; prompt context was not reloaded.")
            : SVL("Settings could not be read; prompt context was not reloaded.");
    AppCommandHandlerResult result = RuntimeOwnedFailure(rt, message);
    ArenaRelease(&scratch);
    return result;
  }

  PromptContext next = {};
  bool hasProjectResources =
      ProjectTrust_HasGatedResources(&scratch, rt->WorkingDirectory);
  ProjectTrustReloadResolution trust = ProjectTrust_ResolveReload(
      hasProjectResources, rt->TrustCoversProjectResources,
      rt->TrustOverride, rt->ProjectTrusted);
  if (!trust.CanReload) {
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{
        AppCommandHandlerStatus::Failed,
        SVL("New project prompt files were detected. Restart Clippi to resolve trust.")};
  }
  PromptContextOptions options = rt->PromptOptions;
  options.ProjectTrusted = trust.Trusted;
  options.SettingsSkillPaths = settings.Skills.Data;
  options.SettingsSkillPathCount = settings.Skills.Count;
  options.SettingsPromptTemplatePaths = settings.PromptTemplates.Data;
  options.SettingsPromptTemplatePathCount = settings.PromptTemplates.Count;
  options.MemoryStore = RuntimeMemoryStore(rt, memory);
  options.NoVision = !Model_SupportsVision(&rt->CurrentModel);
  if (rt->FreehandContext) options.ContextPath = rt->FreehandContext->ContextPath;
  StrBuf error = StrBuf_Make(&scratch, 160);
  if (!PromptContext_Build(&options, &next, &error)) {
    AppCommandHandlerResult result =
        RuntimeOwnedFailure(rt, StrBuf_View(&error));
    ArenaRelease(&scratch);
    return result;
  }

  Array<ProviderModelChoice> previousReviewers = rt->PermissionReviewerModels;
  Array<ProviderModelChoice> reviewers = {};
  for (u32 i = 0; i < permissionReviewerModels.Count; i++)
    reviewers = ProviderModelChoice_Set(rt->Mem, &reviewers,
                                        permissionReviewerModels.Data[i].Provider,
                                        permissionReviewerModels.Data[i].Model);
  rt->PermissionReviewerModels = reviewers;
  if (!RuntimeRefreshPermissionReviewer(rt)) {
    rt->PermissionReviewerModels = previousReviewers;
    RuntimeRefreshPermissionReviewer(rt);
    PromptContext_Release(&next);
    ArenaRelease(&scratch);
    return AppCommandHandlerResult{
        AppCommandHandlerStatus::Failed,
        SVL("Permission reviewer could not be configured.")};
  }

  PromptContext previous = *rt->Prompt;
  *rt->Prompt = next;
  RuntimeSetPromptOptions(rt, &options);
  rt->Harness->Config.SystemPrompt = rt->Prompt->SystemPrompt;
  rt->Harness->Config.Retry = retry;
  rt->Harness->Config.TurnLimit = turnLimit;
  AgentHarness_SetPermissionMode(rt->Harness, permissionMode);
  rt->PermissionMode = permissionMode;
  rt->PersistedPermissionMode = permissionMode;
  rt->PermissionModeOverridden = false;
  rt->YoloAcknowledged = yoloAcknowledged;
  rt->DefaultTrust = defaultTrust;
  rt->ProjectTrusted = trust.Trusted;
  rt->HasProjectResources = hasProjectResources;
  rt->Theme = theme;
  rt->MemoryEnabled = memory;
  rt->DreamModel = dreamModel.Length ? StrView_Dup(rt->Mem, dreamModel) : StrView{};
  rt->HasCacheIdleMinutes = hasCacheIdleMinutes;
  rt->CacheIdleMinutes = cacheIdleMinutes;
  MemoryExtension_SetEnabled(rt->Memory, memory);
  if (rt->TuiView) {
    Tui_SetPermissionMode(rt->TuiView,
                          TuiBridge_ToTuiPermissionMode(permissionMode),
                          yoloAcknowledged);
    Tui_SetTheme(rt->TuiView, theme);
    u32 catalogCount = 0;
    TuiCommandSpec* catalog =
        RuntimeCommandCatalog(rt, &scratch, &catalogCount);
    Tui_SetCommands(rt->TuiView, catalog, catalogCount);
  }
  AppAuth_Invalidate(rt->Auth);
  PromptContext_Release(&previous);

  EmitPromptDiagnostics(rt->Prompt, ux);
  StrView report =
      PromptContextReport(rt->Mem, rt->Prompt, rt->HasProjectResources,
                          rt->ProjectTrusted, SVL("Prompt context reloaded."));
  ArenaRelease(&scratch);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, report};
}

static bool ParseToggleAction(StrView arguments, TuiToggleAction* action) {
  if (!arguments.Length)
    *action = TuiToggleAction::Toggle;
  else if (StrView_Eq(arguments, SVL("on")))
    *action = TuiToggleAction::Enable;
  else if (StrView_Eq(arguments, SVL("off")))
    *action = TuiToggleAction::Disable;
  else
    return false;
  return true;
}

static AppCommandHandlerResult HandleDebugCommand(
    void* user, const AppCommandUx*, StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  TuiToggleAction action;
  if (!ParseToggleAction(arguments, &action)) {
    return AppCommandHandlerResult{
        AppCommandHandlerStatus::Failed,
        AppCommand_Usage(AppCommandKind::Debug)};
  }

  bool enable = Tui_UpdateDebugOverlay(rt->TuiView, action);
  return AppCommandHandlerResult{
      AppCommandHandlerStatus::Success,
      enable ? SVL("performance overlay on")
             : SVL("performance overlay off")};
}

static AppCommandHandlerResult HandleThemeCommand(
    void* user, const AppCommandUx*, StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  StrView trimmed = StrView_Trim(arguments);
  TuiThemeMode mode = rt->Theme;
  if (!trimmed.Length) {
    TuiThemeKind current = rt->TuiView ? rt->TuiView->Theme.Kind
                                       : TuiTheme_Resolve(rt->Theme);
    mode = current == TuiThemeKind::Dark ? TuiThemeMode::Light
                                         : TuiThemeMode::Dark;
  } else if (!TuiThemeMode_Parse(trimmed, &mode)) {
    return AppCommandHandlerResult{
        AppCommandHandlerStatus::Failed,
        AppCommand_Usage(AppCommandKind::Theme)};
  }

  TuiThemeKind resolved = Tui_SetTheme(rt->TuiView, mode);
  rt->Theme = mode;
  StrView applied = {};
  if (mode == TuiThemeMode::Auto)
    applied = resolved == TuiThemeKind::Light ? SVL("theme: auto (light)")
                                              : SVL("theme: auto (dark)");
  else
    applied = mode == TuiThemeMode::Light ? SVL("theme: light")
                                          : SVL("theme: dark");
  if (!RuntimePersistSettings(rt)) {
    StrBuf message =
        StrBuf_Make(&rt->CommandMem, applied.Length + rt->SettingsPath.Length + 64);
    StrBuf_Append(&message, applied);
    StrBuf_AppendCStr(&message, ", but settings could not be saved to ");
    StrBuf_Append(&message, rt->SettingsPath);
    StrBuf_AppendChar(&message, '.');
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   StrBuf_View(&message)};
  }
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, applied};
}

bool RuntimeResetSession(InteractiveRuntime* rt, const AppCommandUx* ux) {
  if (!rt->Harness || !rt->Sessions || rt->Harness->Running) {
    EmitCommandError(ux, SVL("Unable to clear the session while the agent is active."));
    return false;
  }

  SessionCreateOptions options = {};
  options.ProjectKey = rt->ProjectKey;
  options.WorkingDirectory = rt->WorkingDirectory;
  SessionLog log = {};
  SessionInfo info = {};
  SessionResult created =
      rt->Sessions->Create(rt->Sessions->Ctx, rt->Mem, &options, &log, &info);
  if (!SessionResult_IsOk(created)) {
    EmitCommandError(ux, created.Message);
    return false;
  }

  SessionResult switched = RuntimeSwitchToLog(rt, log, &info, ux);
  if (!SessionResult_IsOk(switched)) {
    EmitCommandError(ux, switched.Message);
    return false;
  }
  SessionResult selected =
      AgentHarness_SetModel(rt->Harness, rt->CurrentModel,
                            rt->Harness->Config.ProviderImpl,
                            rt->Harness->Config.Stream.Profile);
  if (!SessionResult_IsOk(selected)) {
    EmitCommandError(ux, selected.Message);
    return false;
  }
  EmitCommandNotice(ux, SVL("session cleared"));
  return true;
}

static AppCommandHandlerResult HandleSkillCommand(void* user,
                                                  const AppCommandUx*,
                                                  StrView name,
                                                  StrView arguments) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  if (!rt->Prompt) {
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("No skills are loaded.")};
  }
  const Skill* skill = Skills_Find(&rt->Prompt->Skills, name);
  if (!skill) {
    StrBuf message = StrBuf_Make(&rt->CommandMem, 128);
    StrBuf_AppendCStr(&message, "Unknown skill '");
    StrBuf_Append(&message, name);
    StrBuf_AppendCStr(&message, "'.");
    if (rt->Prompt->Skills.Skills.Count) {
      StrBuf_AppendCStr(&message, " Available:");
      for (u32 i = 0; i < rt->Prompt->Skills.Skills.Count; i++) {
        StrBuf_AppendCStr(&message, i ? ", " : " ");
        StrBuf_Append(&message, rt->Prompt->Skills.Skills.Data[i].Name);
      }
    }
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   StrBuf_View(&message)};
  }

  StrView content = {};
  if (File_ReadAll(&rt->CommandMem, skill->FilePath, &content, (u64)1 << 20) !=
      FileIoResult::Success) {
    return AppCommandHandlerResult{AppCommandHandlerStatus::Failed,
                                   SVL("Skill file could not be read.")};
  }
  rt->PendingPrompt = Skills_FormatInvocation(
      &rt->CommandMem, skill, Skills_ExtractBody(&rt->CommandMem, content),
      arguments);
  return AppCommandHandlerResult{AppCommandHandlerStatus::Success, StrView{}};
}

static bool HandlePromptTemplateCommand(void* user, const AppCommandUx*,
                                        StrView name, StrView arguments,
                                        AppCommandHandlerResult* out) {
  InteractiveRuntime* rt = (InteractiveRuntime*)user;
  if (!rt->Prompt) return false;
  const PromptTemplate* tmpl =
      PromptTemplates_Find(&rt->Prompt->Templates, name);
  if (!tmpl) return false;

  StrView expanded =
      PromptTemplates_Expand(&rt->CommandMem, tmpl, arguments);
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
    case AppCommandConcurrency::IdleOnly: return TuiCommandConcurrency::IdleOnly;
    case AppCommandConcurrency::Immediate: return TuiCommandConcurrency::Immediate;
    case AppCommandConcurrency::QueueAfterTurn: return TuiCommandConcurrency::QueueAfterTurn;
    case AppCommandConcurrency::CancelThenRun: return TuiCommandConcurrency::CancelThenRun;
    case AppCommandConcurrency::Stop: return TuiCommandConcurrency::Stop;
  }
  return TuiCommandConcurrency::IdleOnly;
}

AppCommandConcurrency RuntimeCommandConcurrency(InteractiveRuntime* rt,
                                                const AppCommand* command) {
  if (!command) return AppCommandConcurrency::IdleOnly;
  if (command->Kind == AppCommandKind::Unknown && rt && rt->Prompt &&
      command->Name.Length &&
      PromptTemplates_Find(&rt->Prompt->Templates, command->Name))
    return AppCommandConcurrency::QueueAfterTurn;
  return AppCommand_EffectiveConcurrency(command);
}

static StrView ArgumentHintFor(const AppCommandSpec* command) {
  if (command->Arguments == AppCommandArgumentPolicy::None) return StrView{};
  if (command->Kind == AppCommandKind::Permissions)
    return SVL("[ask|auto|yolo|reset|model]");
  u32 i = 0;
  while (i < command->Usage.Length && command->Usage.Data[i] != '/') i++;
  while (i < command->Usage.Length && !Ascii_IsSpace(command->Usage.Data[i])) i++;
  while (i < command->Usage.Length && Ascii_IsSpace(command->Usage.Data[i])) i++;
  return i < command->Usage.Length
             ? StrView{command->Usage.Data + i, command->Usage.Length - i}
             : StrView{};
}

TuiCommandSpec* RuntimeCommandCatalog(InteractiveRuntime* rt, Arena* arena,
                                      u32* count) {
  u32 staticCount = AppCommandSpec_Count();
  u32 skillCount = rt->Prompt ? rt->Prompt->Skills.Skills.Count : 0;
  u32 templateCount = rt->Prompt ? rt->Prompt->Templates.Templates.Count : 0;
  TuiCommandSpec* commands = ArenaPushArray(
      arena, TuiCommandSpec, staticCount - 1 + skillCount + templateCount);
  u32 n = 0;
  for (u32 i = 0; i < staticCount; i++) {
    const AppCommandSpec* command = AppCommandSpec_At(i);
    if (command->Kind == AppCommandKind::Skill) continue;
    TuiCommandSpec spec = {command->Name, command->Alias, command->Description,
                           TuiConcurrencyFor(command->Concurrency)};
    spec.PrivateArguments =
        command->Kind == AppCommandKind::Auth ||
        command->Kind == AppCommandKind::Permissions;
    spec.RequiresArguments =
        command->Arguments == AppCommandArgumentPolicy::Required;
    spec.RequiresArgumentsWhileBusy = command->BareIdleOnly;
    spec.FreeformArguments = command->FreeformArguments;
    spec.Source = TuiCommandSource::Builtin;
    spec.ArgumentHint = ArgumentHintFor(command);
    if (command->SubcommandCount) {
      TuiSubcommandSpec* subSpecs =
          ArenaPushArray(arena, TuiSubcommandSpec, command->SubcommandCount);
      for (u32 j = 0; j < command->SubcommandCount; j++) {
        subSpecs[j] = TuiSubcommandSpec{
            command->Subcommands[j].Name,
            TuiConcurrencyFor(command->Subcommands[j].Concurrency)};
      }
      spec.Subcommands = subSpecs;
      spec.SubcommandCount = command->SubcommandCount;
    }
    commands[n++] = spec;
  }
  for (u32 i = 0; i < skillCount; i++) {
    const Skill& skill = rt->Prompt->Skills.Skills.Data[i];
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
    const PromptTemplate& tmpl = rt->Prompt->Templates.Templates.Data[i];
    TuiCommandSpec spec = {tmpl.Name, StrView{}, tmpl.Description,
                           TuiCommandConcurrency::QueueAfterTurn};
    spec.Source = TuiCommandSource::Template;
    spec.ArgumentHint = tmpl.ArgumentHint;
    commands[n++] = spec;
  }
  *count = n;
  return commands;
}

AppCommandHandlers RuntimeCommandHandlers(InteractiveRuntime* rt) {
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
