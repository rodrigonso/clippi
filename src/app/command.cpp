#include "app/command.h"

namespace {

#define SUBCMDS(arr) (arr), (u32)(sizeof(arr) / sizeof((arr)[0]))
#define NO_SUBCMDS nullptr, 0

const AppSubcommandSpec kThemeSubcommands[] = {
    {SVL("auto"), AppCommandConcurrency::Immediate},
    {SVL("dark"), AppCommandConcurrency::Immediate},
    {SVL("light"), AppCommandConcurrency::Immediate},
};

const AppSubcommandSpec kPermissionsSubcommands[] = {
    {SVL("ask"), AppCommandConcurrency::Immediate},
    {SVL("auto"), AppCommandConcurrency::Immediate},
    {SVL("yolo"), AppCommandConcurrency::Immediate},
    {SVL("reset"), AppCommandConcurrency::Immediate},
    {SVL("model"), AppCommandConcurrency::IdleOnly},
};

const AppSubcommandSpec kMemorySubcommands[] = {
    {SVL("on"), AppCommandConcurrency::QueueAfterTurn},
    {SVL("off"), AppCommandConcurrency::QueueAfterTurn},
    {SVL("restore"), AppCommandConcurrency::QueueAfterTurn},
};

const AppSubcommandSpec kDreamSubcommands[] = {
    {SVL("watch"), AppCommandConcurrency::IdleOnly},
};

const AppSubcommandSpec kSessionsSubcommands[] = {
    {SVL("all"), AppCommandConcurrency::IdleOnly},
};

const AppSubcommandSpec kDebugSubcommands[] = {
    {SVL("on"), AppCommandConcurrency::Immediate},
    {SVL("off"), AppCommandConcurrency::Immediate},
};

const AppSubcommandSpec kHandoffSubcommands[] = {
    {SVL("on"), AppCommandConcurrency::QueueAfterTurn},
    {SVL("off"), AppCommandConcurrency::QueueAfterTurn},
};

const AppSubcommandSpec kNameSubcommands[] = {
    {SVL("--clear"), AppCommandConcurrency::QueueAfterTurn},
};

const AppCommandSpec kCommands[] = {
    {AppCommandKind::Auth, SVL("auth"), {},
     SVL("Manage provider credentials (sign in or sign out)"),
     SVL("Usage: /auth"),
     AppCommandArgumentPolicy::None, AppCommandConcurrency::IdleOnly,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Model, SVL("model"), {},
     SVL("Switch provider, model, effort, and context"), SVL("Usage: /model"),
     AppCommandArgumentPolicy::None, AppCommandConcurrency::IdleOnly,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Clear, SVL("clear"), {}, SVL("Start a new session"),
     SVL("Usage: /clear"), AppCommandArgumentPolicy::None,
     AppCommandConcurrency::CancelThenRun, NO_SUBCMDS, false, false},
    {AppCommandKind::Session, SVL("session"), {},
     SVL("Show the current session"), SVL("Usage: /session"),
     AppCommandArgumentPolicy::None, AppCommandConcurrency::IdleOnly,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Name, SVL("name"), {},
     SVL("Set or clear the session name"),
     SVL("Usage: /name <title|--clear>"), AppCommandArgumentPolicy::Optional,
     AppCommandConcurrency::QueueAfterTurn, SUBCMDS(kNameSubcommands), true, true},
    {AppCommandKind::Sessions, SVL("sessions"), {},
     SVL("List current or all sessions"), SVL("Usage: /sessions [all]"),
     AppCommandArgumentPolicy::Optional, AppCommandConcurrency::IdleOnly,
     SUBCMDS(kSessionsSubcommands), false, false},
    {AppCommandKind::Resume, SVL("resume"), {},
     SVL("Choose a session to resume"), SVL("Usage: /resume [session-id]"),
     AppCommandArgumentPolicy::Optional, AppCommandConcurrency::IdleOnly,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Tree, SVL("tree"), {},
     SVL("Show the conversation tree"), SVL("Usage: /tree"),
     AppCommandArgumentPolicy::None, AppCommandConcurrency::IdleOnly,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Checkout, SVL("checkout"), {},
     SVL("Move to a tree entry"), SVL("Usage: /checkout <entry-id>"),
     AppCommandArgumentPolicy::Required, AppCommandConcurrency::IdleOnly,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Fork, SVL("fork"), {},
     SVL("Fork the current or selected entry"), SVL("Usage: /fork [entry-id]"),
     AppCommandArgumentPolicy::Optional, AppCommandConcurrency::IdleOnly,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Trust, SVL("trust"), {},
     SVL("Change saved project trust"), SVL("Usage: /trust"),
     AppCommandArgumentPolicy::None, AppCommandConcurrency::IdleOnly,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Permissions, SVL("permissions"), {},
     SVL("Configure permission mode and reviewer model"),
     SVL("Usage: /permissions [ask|auto|yolo|reset|model [<model id>|default]]"),
     AppCommandArgumentPolicy::Optional, AppCommandConcurrency::Immediate,
     SUBCMDS(kPermissionsSubcommands), true, false},
    {AppCommandKind::Reload, SVL("reload"), {},
     SVL("Reload settings and prompt context"), SVL("Usage: /reload"),
     AppCommandArgumentPolicy::None, AppCommandConcurrency::QueueAfterTurn,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Memory, SVL("memory"), {},
     SVL("Show, lint, restore, or turn the memory wiki on and off"),
     SVL("Usage: /memory [on|off|restore]"),
     AppCommandArgumentPolicy::Optional, AppCommandConcurrency::Immediate,
     SUBCMDS(kMemorySubcommands), false, false},
    {AppCommandKind::Dream, SVL("dream"), {},
     SVL("Consolidate the memory wiki in the background, or watch it happen"),
     SVL("Usage: /dream [watch]"),
     AppCommandArgumentPolicy::Optional, AppCommandConcurrency::Immediate,
     SUBCMDS(kDreamSubcommands), false, false},
    {AppCommandKind::Debug, SVL("debug"), {},
     SVL("Toggle the performance overlay"), SVL("Usage: /debug [on|off]"),
     AppCommandArgumentPolicy::Optional, AppCommandConcurrency::Immediate,
     SUBCMDS(kDebugSubcommands), false, false},
    {AppCommandKind::Theme, SVL("theme"), {},
     SVL("Switch TUI color theme (auto, dark, light)"),
     SVL("Usage: /theme [auto|dark|light]"), AppCommandArgumentPolicy::Optional,
     AppCommandConcurrency::Immediate, SUBCMDS(kThemeSubcommands), false, false},
    {AppCommandKind::Handoff, SVL("handoff"), {},
     SVL("Toggle masking older shell output on model or provider switches"),
     SVL("Usage: /handoff [on|off]"), AppCommandArgumentPolicy::Optional,
     AppCommandConcurrency::QueueAfterTurn, SUBCMDS(kHandoffSubcommands), false, false},
    {AppCommandKind::Skill, SVL("skill"), {},
     SVL("Run a loaded skill by name"),
     SVL("Usage: /skill:<name> [instructions]"),
     AppCommandArgumentPolicy::Optional, AppCommandConcurrency::QueueAfterTurn,
     NO_SUBCMDS, false, false},
    {AppCommandKind::Exit, SVL("exit"), SVL("quit"),
     SVL("Exit Clippi and return to the shell (alias: /quit)"),
     SVL("Usage: /exit (alias: /quit)"), AppCommandArgumentPolicy::None,
     AppCommandConcurrency::Stop, NO_SUBCMDS, false, false},
};

#undef SUBCMDS
#undef NO_SUBCMDS

StrView FirstToken(StrView text) {
  u32 len = 0;
  while (len < text.Length && !Ascii_IsSpace(text.Data[len])) len++;
  return StrView{text.Data, len};
}

void Notice(const AppCommandUx* ux, StrView message) {
  if (message.Length && ux && ux->Notice) ux->Notice(ux->User, message);
}

void Error(const AppCommandUx* ux, StrView message) {
  if (message.Length && ux && ux->Error) ux->Error(ux->User, message);
}

const AppCommandSpec* FindSpec(AppCommandKind kind) {
  for (u32 i = 0; i < AppCommandSpec_Count(); i++)
    if (kCommands[i].Kind == kind) return &kCommands[i];
  return nullptr;
}

AppCommandHandlerResult RunHandler(AppCommandHandlerFn fn, void* user, const AppCommandUx* ux,
                                   StrView unsupported) {
  if (!fn) return AppCommandHandlerResult{AppCommandHandlerStatus::Unsupported, unsupported};
  return fn(user, ux);
}

AppCommandHandlerResult RunArgHandler(AppCommandArgHandlerFn fn, void* user,
                                     const AppCommandUx* ux,
                                     StrView arguments) {
  if (!fn)
    return AppCommandHandlerResult{AppCommandHandlerStatus::Unsupported,
                                   SVL("This command is unavailable in this mode.")};
  return fn(user, ux, arguments);
}

void ReportHandlerResult(const AppCommandUx* ux, AppCommandKind kind, AppCommandHandlerResult result) {
  if (result.Message.Length) {
    if (result.Status == AppCommandHandlerStatus::Success ||
        result.Status == AppCommandHandlerStatus::Cancelled)
      Notice(ux, result.Message);
    else
      Error(ux, result.Message);
    return;
  }

  if (result.Status == AppCommandHandlerStatus::Cancelled) {
    Notice(ux, kind == AppCommandKind::Auth ? SVL("Authentication cancelled.") : SVL("Model selection cancelled."));
  } else if (result.Status == AppCommandHandlerStatus::Unsupported) {
    Error(ux, kind == AppCommandKind::Auth ? SVL("/auth is unavailable in this mode.")
                                            : SVL("/model is unavailable in this mode."));
  } else if (result.Status == AppCommandHandlerStatus::Failed) {
    Error(ux, kind == AppCommandKind::Auth ? SVL("Authentication failed.") : SVL("Model selection failed."));
  }
}

}

u32 AppCommandSpec_Count() { return sizeof(kCommands) / sizeof(kCommands[0]); }

const AppCommandSpec* AppCommandSpec_At(u32 index) {
  return index < AppCommandSpec_Count() ? &kCommands[index] : nullptr;
}

StrView AppCommand_Usage(AppCommandKind kind) {
  const AppCommandSpec* spec = FindSpec(kind);
  return spec ? spec->Usage : StrView{};
}

AppCommand AppCommand_Parse(StrView input) {
  StrView line = StrView_Trim(input);
  if (!line.Length || line.Data[0] != '/')
    return AppCommand{AppCommandKind::NotCommand, StrView{}, StrView{},
                      StrView{}};

  u32 nameEnd = 1;
  while (nameEnd < line.Length && !Ascii_IsSpace(line.Data[nameEnd])) nameEnd++;
  StrView name{line.Data + 1, nameEnd - 1};
  StrView arguments =
      StrView_Trim(StrView{line.Data + nameEnd, line.Length - nameEnd});

  StrView skillPrefix = SVL("skill:");
  if (name.Length >= skillPrefix.Length &&
      memcmp(name.Data, skillPrefix.Data, skillPrefix.Length) == 0) {
    StrView skillName{name.Data + skillPrefix.Length,
                      name.Length - skillPrefix.Length};
    return AppCommand{AppCommandKind::Skill, arguments, skillName, name};
  }

  AppCommandKind kind = AppCommandKind::Unknown;
  for (u32 i = 0; i < AppCommandSpec_Count(); i++) {
    const AppCommandSpec* spec = AppCommandSpec_At(i);
    if (StrView_Eq(name, spec->Name) ||
        (spec->Alias.Length && StrView_Eq(name, spec->Alias))) {
      kind = spec->Kind;
      break;
    }
  }

  return AppCommand{kind, arguments, StrView{}, name};
}

AppCommandConcurrency AppCommand_EffectiveConcurrency(const AppCommand* command) {
  if (!command) return AppCommandConcurrency::IdleOnly;
  const AppCommandSpec* spec = FindSpec(command->Kind);
  if (!spec) return AppCommandConcurrency::IdleOnly;
  if (!command->Arguments.Length)
    return spec->BareIdleOnly ? AppCommandConcurrency::IdleOnly : spec->Concurrency;
  if (spec->Arguments == AppCommandArgumentPolicy::None &&
      (spec->Concurrency == AppCommandConcurrency::CancelThenRun ||
       spec->Concurrency == AppCommandConcurrency::Stop))
    return AppCommandConcurrency::Immediate;
  StrView verb = FirstToken(command->Arguments);
  for (u32 i = 0; i < spec->SubcommandCount; i++) {
    if (StrView_Eq(verb, spec->Subcommands[i].Name))
      return spec->Subcommands[i].Concurrency;
  }
  return spec->Concurrency;
}

AppCommandDispatchResult AppCommand_Dispatch(StrView input, const AppCommandHandlers* handlers,
                                             const AppCommandUx* ux) {
  AppCommand command = AppCommand_Parse(input);
  if (command.Kind == AppCommandKind::NotCommand)
    return AppCommandDispatchResult{false, AppLoopAction::Continue};

  if (command.Kind == AppCommandKind::Unknown) {
    AppCommandTemplateHandlerFn fn = handlers ? handlers->PromptTemplate : nullptr;
    AppCommandHandlerResult result = {};
    if (fn && command.Name.Length &&
        fn(handlers->User, ux, command.Name, command.Arguments, &result)) {
      ReportHandlerResult(ux, command.Kind, result);
      return AppCommandDispatchResult{true, AppLoopAction::Continue};
    }
    Error(ux, SVL("Unknown slash command."));
    return AppCommandDispatchResult{true, AppLoopAction::Continue};
  }

  const AppCommandSpec* spec = FindSpec(command.Kind);
  bool invalidArguments =
      !spec ||
      (spec->Arguments == AppCommandArgumentPolicy::None &&
       command.Arguments.Length) ||
      (spec->Arguments == AppCommandArgumentPolicy::Required &&
       !command.Arguments.Length);
  if (invalidArguments) {
    Error(ux, spec ? spec->Usage : StrView{});
    return AppCommandDispatchResult{true, AppLoopAction::Continue};
  }

  if (command.Kind == AppCommandKind::Clear)
    return AppCommandDispatchResult{true, AppLoopAction::ResetSession};
  if (command.Kind == AppCommandKind::Exit)
    return AppCommandDispatchResult{true, AppLoopAction::Exit};

  if (command.Kind == AppCommandKind::Skill) {
    if (!command.SkillName.Length) {
      Error(ux, spec->Usage);
      return AppCommandDispatchResult{true, AppLoopAction::Continue};
    }
    AppCommandSkillHandlerFn fn = handlers ? handlers->Skill : nullptr;
    AppCommandHandlerResult skillResult =
        fn ? fn(handlers->User, ux, command.SkillName, command.Arguments)
           : AppCommandHandlerResult{
                 AppCommandHandlerStatus::Unsupported,
                 SVL("Skills are unavailable in this mode.")};
    ReportHandlerResult(ux, command.Kind, skillResult);
    return AppCommandDispatchResult{true, AppLoopAction::Continue};
  }

  AppCommandHandlerResult result = {};
  if (command.Kind == AppCommandKind::Auth ||
      command.Kind == AppCommandKind::Model) {
    AppCommandHandlerFn fn = nullptr;
    if (handlers)
      fn = command.Kind == AppCommandKind::Auth ? handlers->Auth
                                                 : handlers->Model;
    result = RunHandler(
        fn, handlers ? handlers->User : nullptr, ux,
        command.Kind == AppCommandKind::Auth
            ? SVL("/auth is unavailable in this mode.")
            : SVL("/model is unavailable in this mode."));
  } else {
    AppCommandArgHandlerFn fn = nullptr;
    if (handlers) {
      switch (command.Kind) {
        case AppCommandKind::Session: fn = handlers->Session; break;
        case AppCommandKind::Name: fn = handlers->Name; break;
        case AppCommandKind::Sessions: fn = handlers->Sessions; break;
        case AppCommandKind::Resume: fn = handlers->Resume; break;
        case AppCommandKind::Tree: fn = handlers->Tree; break;
        case AppCommandKind::Checkout: fn = handlers->Checkout; break;
        case AppCommandKind::Fork: fn = handlers->Fork; break;
        case AppCommandKind::Trust: fn = handlers->Trust; break;
        case AppCommandKind::Permissions: fn = handlers->Permissions; break;
        case AppCommandKind::Reload: fn = handlers->Reload; break;
        case AppCommandKind::Memory: fn = handlers->Memory; break;
        case AppCommandKind::Dream: fn = handlers->Dream; break;
        case AppCommandKind::Debug: fn = handlers->Debug; break;
        case AppCommandKind::Theme: fn = handlers->Theme; break;
        case AppCommandKind::Handoff: fn = handlers->Handoff; break;
        default: break;
      }
    }
    result = RunArgHandler(fn, handlers ? handlers->User : nullptr, ux,
                           command.Arguments);
  }
  ReportHandlerResult(ux, command.Kind, result);
  return AppCommandDispatchResult{true, AppLoopAction::Continue};
}
