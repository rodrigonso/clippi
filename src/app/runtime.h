#pragma once

#include "agent/ask.h"
#include "agent/harness.h"
#include "app/command.h"
#include "app/extensions.h"
#include "app/project_trust.h"
#include "app/prompt_context.h"
#include "app/settings.h"
#include "auth/resolve.h"
#include "base/str.h"
#include "llm/catalog.h"
#include "session/jsonl_repository.h"
#include "session/repository.h"
#include "tools/tools.h"
#include "tui/tui.h"

struct HarnessEventPump;
struct MemoryExtension;
struct FreehandContextExtension;

struct AppAuth {
  Arena* Mem;
  StrView Path;
  const Catalog* ModelCatalog;
  AuthTokenCache Cache;
};

struct HarnessEventSink {
  void* User;
  void (*OnEvent)(void* user, const AgentHarnessEvent* ev);
};

inline void HarnessEventSink_Emit(const HarnessEventSink& sink,
                                  const AgentHarnessEvent* ev) {
  if (sink.OnEvent) sink.OnEvent(sink.User, ev);
}

struct InteractiveRuntime {
  Arena* Mem;
  Arena CommandMem;
  StrView AuthPath;
  StrView SettingsPath;
  Catalog* ModelCatalog;
  const ProviderEntry* ProviderInfo;
  Model CurrentModel;
  ModelRequestProfile PreferredProfile;
  AgentHarness* Harness;
  SessionRepository* Sessions;
  JsonlRepository* JsonlSessions;
  StrView ProjectKey;
  StrView WorkingDirectory;
  StrView AgentDirectory;
  StrView TrustPath;
  bool NoSession;
  bool Interactive;
  bool ProjectTrusted;
  bool HasProjectResources;
  bool TrustCoversProjectResources;
  ProjectTrustOverride TrustOverride;
  DefaultProjectTrust DefaultTrust;
  AgentPermissionMode PermissionMode = AgentPermissionMode::Auto;
  AgentPermissionMode PersistedPermissionMode = AgentPermissionMode::Auto;
  Array<ProviderModelChoice> PermissionReviewerModels;
  bool YoloAcknowledged = false;
  bool PermissionModeOverridden = false;
  TuiThemeMode Theme = TuiThemeMode::Auto;
  PromptContext* Prompt;
  PromptContextOptions PromptOptions;
  StrView PendingPrompt;
  HarnessEventPump* EventPump;
  HarnessEventSink EventSink;
  Tui* TuiView;
  AppAuth* Auth;
  AppExtensions* Extensions;
  FreehandContextExtension* FreehandContext;
  MemoryExtension* Memory;
  bool MemoryEnabled = true;
  StrView DreamModel;
  StrView ProvidersJson;
  bool HasCacheIdleMinutes = false;
  u32 CacheIdleMinutes = 0;
  u64 SessionGeneration = 0;
};

StrView RuntimeMemoryStore(const InteractiveRuntime* rt, bool enabled);

inline u32 Provider_DefaultCacheIdleMinutes(const ProviderEntry* provider) {
  if (!provider) return 0;
  if (provider->Api == WireApi::AnthropicMessages) return 5;
  if (provider->Api == WireApi::OpenAIResponses) return 10;
  return 0;
}

inline u32 RuntimeCacheIdleMinutes(const InteractiveRuntime* rt) {
  if (rt->HasCacheIdleMinutes) return rt->CacheIdleMinutes;
  return Provider_DefaultCacheIdleMinutes(rt->ProviderInfo);
}

inline StrView RuntimeReviewerOverride(const InteractiveRuntime* rt) {
  return rt->ProviderInfo
             ? ProviderModelChoice_Find(&rt->PermissionReviewerModels,
                                        rt->ProviderInfo->Id)
             : StrView{};
}

bool RuntimeRebuildPrompt(InteractiveRuntime* rt, StrBuf* error);
bool RuntimeCommitPermissionMode(InteractiveRuntime* rt,
                                 AgentPermissionMode mode);

struct ShellDirectoryExtension {
  ShellToolContext* Shell;
  MemoryExtension* Memory;
  Arena Mem;
  StrView WritableRoots[3];
  StrView DeniedReadPaths[3];
};

AppExtension ShellDirectoryExtension_Make(ShellDirectoryExtension* state,
                                          ShellToolContext* shell,
                                          MemoryExtension* memory = nullptr);

void RuntimeAnnounceSession(InteractiveRuntime* rt, StrView projectKey,
                            DurableId sessionId);
void RuntimeSyncSessionTitle(InteractiveRuntime* rt);

extern volatile i32 g_abort;
extern AgentHarness* g_activeHarness;

SessionResult RunHarnessPrompt(AgentHarness* harness, StrView prompt);

void PlainCommandNotice(void* user, StrView message);
void PlainCommandError(void* user, StrView message);
void TuiCommandNotice(void* user, StrView message);
void TuiCommandError(void* user, StrView message);
void EmitCommandNotice(const AppCommandUx* ux, StrView message);
void EmitCommandError(const AppCommandUx* ux, StrView message);

enum class RuntimeInputResult : u8 { Confirmed, Back, Cancelled, Failed };
enum class RuntimeChoiceStatus : u8 { Selected, Back, Cancelled, Failed };

RuntimeInputResult RuntimeSelect(InteractiveRuntime* rt, StrView title,
                                 const StrView* options, u32 optionCount,
                                 u32* selected, u32 initialSelection = 0,
                                 StrView category = SVL("Commands"));
RuntimeInputResult RuntimeReadText(InteractiveRuntime* rt, Arena* arena,
                                   StrView title, StrView prompt,
                                   StrView initial, StrView* out,
                                   StrView category = SVL("Commands"),
                                   TextInputMode mode = TextInputMode::Plain);

AgentAskUser RuntimeAskUser(InteractiveRuntime* rt);

volatile i32* RuntimeBeginOperation(InteractiveRuntime* rt, const AppCommandUx* ux,
                                    StrView label, bool yieldsToInput = false);
void RuntimeSetOperationStatus(InteractiveRuntime* rt, const AppCommandUx* ux,
                               StrView status);
bool RuntimeEndOperation(InteractiveRuntime* rt);

AppCommandHandlerResult CommandResult(SessionResult result, StrView successMessage);
AppCommandHandlerResult RuntimeOwnedFailure(InteractiveRuntime* rt, StrView message);
AppCommandHandlerResult ReturnToCommandPalette(InteractiveRuntime* rt);

void InteractiveRuntime_Init(InteractiveRuntime* rt, Arena* mem);
void InteractiveRuntime_Release(InteractiveRuntime* rt);
void RuntimeSetPromptOptions(InteractiveRuntime* rt,
                             const PromptContextOptions* options);
bool RuntimePersistSettings(InteractiveRuntime* rt);
bool RuntimeRefreshPermissionReviewer(InteractiveRuntime* rt);

AppCommandDispatchResult RuntimeDispatchCommand(InteractiveRuntime* rt, StrView input,
                                                const AppCommandHandlers* handlers,
                                                const AppCommandUx* ux);

StrView PromptContextReport(Arena* arena, const PromptContext* context,
                            bool hasProjectResources, bool projectTrusted,
                            StrView heading);
void EmitPromptDiagnostics(const PromptContext* context, const AppCommandUx* ux);
void PrintPromptDiagnostics(const PromptContext* context);
