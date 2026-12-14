#pragma once

#include "app/event_pump.h"
#include "tui/tui.h"

HarnessEventSink TuiBridge_Sink(Tui* tui);
void TuiBridge_HarnessEvent(void* user, const AgentHarnessEvent* ev);

TuiPermissionMode TuiBridge_ToTuiPermissionMode(AgentPermissionMode mode);
TuiAgentHooks TuiBridge_AgentHooks(AgentHarness* harness);
