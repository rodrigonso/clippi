#pragma once

#include "app/command.h"
#include "app/event_pump.h"
#include "app/session.h"
#include "tui/tui.h"

struct Frontend {
  Application* App;
  AppSession* Session;
  Arena CommandMem;
  StrView PendingPrompt;
  bool Interactive;
  volatile i32* Interrupt;
  HarnessEventPump* EventPump;
  Tui* TuiView;
  u64 SessionGeneration;
};

inline u32 Provider_DefaultCacheIdleMinutes(const ProviderEntry* provider) {
  if (!provider) return 0;
  if (provider->Api == WireApi::AnthropicMessages) return 5;
  if (provider->Api == WireApi::OpenAIResponses) return 10;
  return 0;
}

inline u32 Frontend_CacheIdleMinutes(const Frontend* rt) {
  if (rt->App->Settings.HasCacheIdleMinutes) return rt->App->Settings.CacheIdleMinutes;
  return Provider_DefaultCacheIdleMinutes(rt->Session->ProviderInfo);
}

inline StrView Frontend_ReviewerOverride(const Frontend* rt) {
  return rt->Session->ProviderInfo
             ? ProviderModelChoice_Find(&rt->App->Settings.PermissionReviewerModels,
                                        rt->Session->ProviderInfo->Id)
             : StrView{};
}

bool Frontend_CommitPermissionMode(Frontend* rt, AgentPermissionMode mode);
void Frontend_WarnSandbox(Frontend* rt);

void Frontend_SyncSessionTitle(Frontend* rt);

void PlainCommandNotice(void* user, StrView message);
void PlainCommandError(void* user, StrView message);
void TuiCommandNotice(void* user, StrView message);
void TuiCommandError(void* user, StrView message);
void EmitCommandNotice(const AppCommandUx* ux, StrView message);
void EmitCommandError(const AppCommandUx* ux, StrView message);

enum class FrontendInputResult : u8 { Confirmed, Back, Cancelled, Failed };
enum class FrontendChoiceStatus : u8 { Selected, Back, Cancelled, Failed };

FrontendInputResult Frontend_Select(Frontend* rt, StrView title, const StrView* options,
                                    u32 optionCount, u32* selected, u32 initialSelection = 0,
                                    StrView category = SVL("Commands"));
FrontendInputResult Frontend_ReadText(Frontend* rt, Arena* arena, StrView title, StrView prompt,
                                      StrView initial, StrView* out,
                                      StrView category = SVL("Commands"),
                                      TextInputMode mode = TextInputMode::Plain);

AgentAskUser Frontend_AskUser(Frontend* rt);

volatile i32* Frontend_BeginOperation(Frontend* rt, const AppCommandUx* ux, StrView label,
                                      bool yieldsToInput = false);
void Frontend_SetOperationStatus(Frontend* rt, const AppCommandUx* ux, StrView status);
bool Frontend_EndOperation(Frontend* rt);

AppCommandHandlerResult CommandResult(SessionResult result, StrView successMessage);
AppCommandHandlerResult Frontend_OwnedFailure(Frontend* rt, StrView message);
AppCommandHandlerResult ReturnToCommandPalette(Frontend* rt);

void Frontend_Init(Frontend* rt, Application* app, volatile i32* interrupt);
void Frontend_EnableTerminal();
int Frontend_Print(Frontend* rt, StrView prompt, bool jsonMode);
int Frontend_Interact(Frontend* rt);
SessionResult Frontend_OpenSession(Frontend* rt, Workspace* project, SessionLog log,
                                   DurableId id, AppSessionOptions* options);
void Frontend_Release(Frontend* rt);
bool Frontend_PersistSettings(Frontend* rt);
bool Frontend_RefreshPermissionReviewer(Frontend* rt);

AppCommandDispatchResult Frontend_DispatchCommand(Frontend* rt, StrView input,
                                                  const AppCommandHandlers* handlers,
                                                  const AppCommandUx* ux);

StrView PromptContextReport(Arena* arena, const PromptContext* context,
                            bool hasProjectResources, bool projectTrusted, StrView heading);
void EmitPromptDiagnostics(const PromptContext* context, const AppCommandUx* ux);
void PrintPromptDiagnostics(const PromptContext* context);
