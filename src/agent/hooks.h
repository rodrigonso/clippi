#pragma once

#include "agent/tool.h"
#include "session/reducer.h"

struct ToolOutcome {
  ContentArray Content;
  bool IsError;
  bool Terminate;
  ToolProcess Process;
};

struct AgentToolGateDecision {
  bool Block;
  StrView Reason;
  bool Terminate;
};

constexpr StrView AGENT_TOOL_BLOCKED_FALLBACK = SVL("Tool execution was blocked");

enum class AgentTurnKind : u8 { Run };

enum class AgentTurnOutcome : u8 { Succeeded, Failed, Aborted };

struct AgentHarnessProviderInput {
  Model ModelInfo;
  LlmContext Context;
  StreamOptions Options;
};

struct AgentTurnContext {
  AgentTurnKind Turn;
  DurableId HeadId;
  const Message* Assistant;
  Array<Message> ToolResults;
  Array<Message> Context;
  Array<Message> NewMessages;
};

struct AgentNextTurnUpdate {
  bool HasContext;
  Array<Message> Context;
  bool HasModel;
  Model ModelInfo;
  bool HasProfile;
  ModelRequestProfile Profile;
};

constexpr u32 AGENT_CONTEXT_OVERFLOW_RETRIES = 3;

struct AgentHarnessHooks {
  void* User;

  SessionResult (*BeforeRun)(void* user, Arena* arena, Message* ioPrompt);
  SessionResult (*BeforeContext)(void* user, Arena* arena,
                                 AgentTurnKind turn,
                                 DurableId headId,
                                 Array<Message>* ioMessages);
  SessionResult (*ConvertToLlm)(void* user, Arena* arena,
                                AgentTurnKind turn,
                                DurableId headId,
                                Array<Message>* ioMessages);
  SessionResult (*BeforeProvider)(void* user, Arena* arena,
                                  AgentTurnKind turn,
                                  u32 attemptIndex,
                                  AgentHarnessProviderInput* io);
  SessionResult (*AfterProvider)(void* user, Arena* arena,
                                 AgentTurnKind turn,
                                 u32 attemptIndex,
                                 Message* ioAssistant);
  // The provider rejected the request as larger than the context window. Setting
  // out->HasContext retries with that context; otherwise the turn fails with ioAssistant.
  SessionResult (*OnContextOverflow)(void* user, Arena* arena,
                                     const AgentTurnContext* context,
                                     u32 retryIndex, Message* ioAssistant,
                                     AgentNextTurnUpdate* out);
  SessionResult (*RewriteToolArguments)(void* user, Arena* arena,
                                        StrView toolName,
                                        StrView* ioArgumentsJson);
  void (*BeforeTool)(void* user, Arena* arena, StrView toolName,
                     StrView toolCallId, const ToolArgs* args,
                     AgentToolGateDecision* out);
  void (*AfterTool)(void* user, Arena* arena, StrView toolName,
                    StrView toolCallId, const ToolArgs* args, ToolOutcome* io);
  SessionResult (*PrepareNextTurn)(void* user, Arena* arena,
                                   const AgentTurnContext* context,
                                   AgentNextTurnUpdate* out);
  SessionResult (*ShouldStopAfterTurn)(void* user, Arena* arena,
                                       const AgentTurnContext* context,
                                       bool* outStop);
  SessionResult (*GetSteeringMessages)(void* user, Arena* arena,
                                       Array<Message>* outMessages);
  SessionResult (*GetFollowUpMessages)(void* user, Arena* arena,
                                       Array<Message>* outMessages);
  SessionResult (*BeforeNavigation)(void* user, Arena* arena,
                                    DurableId* ioTargetEntryId);
  SessionResult (*AfterTurn)(void* user, Arena* arena,
                             AgentTurnKind turn,
                             AgentTurnOutcome outcome,
                             StrView error);
};
