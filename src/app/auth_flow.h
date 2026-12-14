#pragma once

#include "app/frontend.h"
#include "app/settings.h"
#include "llm/catalog.h"

StrView AuthGuidance(Arena* arena, const ProviderEntry* provider, bool interactive);

bool Frontend_CheckAuth(Frontend* rt, const AppCommandUx* ux, bool asError);

AppCommandHandlerResult Frontend_EnterApiKey(Frontend* rt, StrView credentialId, StrView title,
                                             StrView category, const AppCommandUx* ux,
                                             bool* outBack = nullptr);

bool Frontend_SelectModel(Frontend* rt, const ProviderEntry* providerInfo, const Model& model,
                          ModelRequestProfile preference, const AppCommandUx* ux);

AppCommandHandlerResult HandleModelCommand(void* user, const AppCommandUx* ux);
AppCommandHandlerResult HandleAuthCommand(void* user, const AppCommandUx* ux);

int RunCommandLineLogout(Arena* arena, StrView authPath, const char* providerId);
