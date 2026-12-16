#pragma once
#include "base/str.h"

enum class AppCommandKind : u8 {
  NotCommand,
  Auth,
  Model,
  Clear,
  Session,
  Name,
  Sessions,
  Resume,
  Tree,
  Checkout,
  Fork,
  Trust,
  Permissions,
  Reload,
  Memory,
  Dream,
  Debug,
  Theme,
  Handoff,
  Skill,
  Exit,
  Unknown,
};

enum class AppCommandArgumentPolicy : u8 {
  None,
  Optional,
  Required,
};

enum class AppCommandConcurrency : u8 {
  IdleOnly,
  Immediate,
  QueueAfterTurn,
  CancelThenRun,
  Stop,
};

struct AppSubcommandSpec {
  StrView Name;
  AppCommandConcurrency Concurrency;
};

struct AppCommandSpec {
  AppCommandKind Kind;
  StrView Name;
  StrView Alias;
  StrView Description;
  StrView Usage;
  AppCommandArgumentPolicy Arguments;
  AppCommandConcurrency Concurrency;
  const AppSubcommandSpec* Subcommands;
  u32 SubcommandCount;
  bool BareIdleOnly;
  bool FreeformArguments;
};

u32 AppCommandSpec_Count();
const AppCommandSpec* AppCommandSpec_At(u32 index);
StrView AppCommand_Usage(AppCommandKind kind);

struct AppCommand {
  AppCommandKind Kind;
  StrView Arguments;
  StrView SkillName;
  StrView Name;
};

AppCommand AppCommand_Parse(StrView input);
AppCommandConcurrency AppCommand_EffectiveConcurrency(const AppCommand* command);

enum class AppLoopAction : u8 {
  Continue,
  ResetSession,
  Exit,
};

enum class AppCommandHandlerStatus : u8 {
  Success,
  Cancelled,
  Unsupported,
  Failed,
};

struct AppCommandHandlerResult {
  AppCommandHandlerStatus Status;
  StrView Message;
};

struct AppCommandUx {
  void* User;
  void (*Notice)(void* user, StrView message);
  void (*Error)(void* user, StrView message);
};

typedef AppCommandHandlerResult (*AppCommandHandlerFn)(void* user, const AppCommandUx* ux);
typedef AppCommandHandlerResult (*AppCommandArgHandlerFn)(
    void* user, const AppCommandUx* ux, StrView arguments);
typedef AppCommandHandlerResult (*AppCommandSkillHandlerFn)(
    void* user, const AppCommandUx* ux, StrView name, StrView arguments);
typedef bool (*AppCommandTemplateHandlerFn)(void* user, const AppCommandUx* ux,
                                            StrView name, StrView arguments,
                                            AppCommandHandlerResult* out);

struct AppCommandHandlers {
  void* User;
  AppCommandHandlerFn Auth;
  AppCommandHandlerFn Model;
  AppCommandArgHandlerFn Session;
  AppCommandArgHandlerFn Name;
  AppCommandArgHandlerFn Sessions;
  AppCommandArgHandlerFn Resume;
  AppCommandArgHandlerFn Tree;
  AppCommandArgHandlerFn Checkout;
  AppCommandArgHandlerFn Fork;
  AppCommandArgHandlerFn Trust;
  AppCommandArgHandlerFn Permissions;
  AppCommandArgHandlerFn Reload;
  AppCommandArgHandlerFn Memory;
  AppCommandArgHandlerFn Dream;
  AppCommandArgHandlerFn Debug;
  AppCommandArgHandlerFn Theme;
  AppCommandArgHandlerFn Handoff;
  AppCommandSkillHandlerFn Skill;
  AppCommandTemplateHandlerFn PromptTemplate;
};

struct AppCommandDispatchResult {
  bool Handled;
  AppLoopAction Action;
};

AppCommandDispatchResult AppCommand_Dispatch(StrView input, const AppCommandHandlers* handlers,
                                             const AppCommandUx* ux);
