#pragma once

#include "app/runtime.h"
#include "app/settings.h"
#include "llm/catalog.h"

struct RuntimeSelection {
  const ProviderEntry* ProviderInfo;
  StrView ModelId;
  AppSettings Settings;
};

void AppAuth_Invalidate(AppAuth* auth);

Provider App_CreateProvider(Arena* arena, const ProviderEntry* provider,
                            const Model* model, AppAuth* auth);

bool AppResolveAuth(void* user, Arena* arena, StrView provider,
                    volatile i32* abort, ProviderAuth* out);

bool ResolvePromptAuth(AgentHarness* harness, volatile i32* abort);

StrView AuthGuidance(Arena* arena, const ProviderEntry* provider,
                     bool interactive);

void AppCatalog_Init(Catalog* catalog, Arena* arena, StrView dataRoot,
                     StrView providersJson);

RuntimeSelection LoadRuntimeSelection(Arena* arena, Catalog* catalog,
                                      StrView settingsPath,
                                      const char* modelOverride,
                                      const char* providerOverride = nullptr,
                                      bool* unknownProvider = nullptr);

bool RuntimeCheckAuth(InteractiveRuntime* rt, const AppCommandUx* ux,
                      bool asError);

AppCommandHandlerResult RuntimeEnterApiKey(InteractiveRuntime* rt,
                                           StrView credentialId, StrView title,
                                           StrView category,
                                           const AppCommandUx* ux,
                                           bool* outBack = nullptr);

bool ActivateRuntimeSelection(InteractiveRuntime* rt,
                              const ProviderEntry* providerInfo,
                              const Model& model,
                              ModelRequestProfile preference,
                              const AppCommandUx* ux);

AppCommandHandlerResult HandleModelCommand(void* user, const AppCommandUx* ux);
AppCommandHandlerResult HandleAuthCommand(void* user, const AppCommandUx* ux);

int RunCommandLineLogout(Arena* arena, StrView authPath,
                         const char* providerId);
