#pragma once
#include "llm/client.h"

// A null fetch uses the network. The message is one line, for success or failure.
bool ModelsSync_Run(Arena* arena, StrView dataRoot, LlmFetchFn fetch,
                    void* fetchUser, volatile i32* abort, StrBuf* message);
