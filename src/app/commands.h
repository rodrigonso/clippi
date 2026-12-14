#pragma once

#include "app/frontend.h"

AppCommandHandlers Frontend_CommandHandlers(Frontend* rt);

bool Frontend_ResetSession(Frontend* rt, const AppCommandUx* ux);

TuiCommandSpec* Frontend_CommandCatalog(Frontend* rt, Arena* arena, u32* count);
AppCommandConcurrency Frontend_CommandConcurrency(Frontend* rt, const AppCommand* command);

AppCommandHandlerResult HandleMemoryCommand(void* user, const AppCommandUx* ux,
                                            StrView arguments);
AppCommandHandlerResult HandleDreamCommand(void* user, const AppCommandUx* ux,
                                           StrView arguments);
