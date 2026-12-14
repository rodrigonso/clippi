#pragma once
#include "base/arena.h"
#include "base/thread.h"
#include "llm/types.h"
#include "term/keys.h"
#include "ui/lineedit.h"
#include "tui/linemodel.h"
#include "term/screen.h"
#include "tui/perf.h"
#include "tui/stream_reveal.h"
#include "tui/theme.h"
#include "term/term.h"
#include "ui/widgets.h"

enum class TuiPermissionMode : u8 { Ask, Auto, Yolo };

struct TuiAgentHooks {
  void* User;
  bool (*RequestCancel)(void* user);
  bool (*IsBusy)(void* user);
};

enum class TuiState : u8 {
  Idle,
  Thinking,
  Streaming,
  Tool,
  Retry,
  PermissionReview,
};

enum class TuiModalKind : u8 { None, Select, Text };
enum class TuiModalResult : u8 { None, Pending, Confirmed, Back, Cancelled };

enum class TuiSubmissionKind : u8 {
  Prompt,
  Command,
  CyclePermission,
  PermissionAcknowledged,
  TurnFinished,
};

struct TuiSubmission {
  TuiSubmissionKind Kind;
  StrView Text;
};

enum class TuiDisplayEventKind : u8 {
  Text,
  ThinkingText,
  MessageEnd,
  ToolStart,
  ToolUpdate,
  ToolEnd,
  User,
  Notice,
  Error,
  AgentStart,
  AgentEnd,
};

struct TuiDisplayEvent {
  TuiDisplayEventKind Kind;
  Arena* Mem;
  StrBuf Payload;
  StrView ToolCallId;
  StrView ToolName;
  StrView ToolArgsJson;
  StopReason Stop;
  Usage Use;
  u64 Timestamp;
  u16 ToolUpdateSlot;
  bool IsError;
  bool Steer;
};

struct TuiDisplayBatch {
  Arena Mem;
  TuiDisplayBatch* Next;
  u32 Head;
  u32 Count;
  TuiDisplayEvent Events[32];
};

struct TuiTransientText {
  Arena Mem;
  StrView Text;
};

struct TuiToolUpdateSlot {
  StrView ToolCallId;
  StrBuf Payload;
  bool Active;
  bool Queued;
};

enum { TUI_TOOL_UPDATE_SLOT_COUNT = 64 };

enum class TuiCommandConcurrency : u8 {
  IdleOnly,
  Immediate,
  QueueAfterTurn,
  CancelThenRun,
  Stop,
};

enum class TuiCommandSource : u8 {
  Builtin = 0,
  Skill = 1,
  Template = 2,
};

struct TuiSubcommandSpec {
  StrView Name;
  TuiCommandConcurrency Concurrency = TuiCommandConcurrency::Immediate;
};

struct TuiCommandSpec {
  StrView Name;
  StrView Alias;
  StrView Description;
  TuiCommandConcurrency Concurrency = TuiCommandConcurrency::IdleOnly;
  bool PrivateArguments = false;
  bool RequiresArguments = false;
  TuiCommandSource Source = TuiCommandSource::Builtin;
  StrView ArgumentHint = {};
  const TuiSubcommandSpec* Subcommands = nullptr;
  u32 SubcommandCount = 0;
  bool RequiresArgumentsWhileBusy = false;
  bool FreeformArguments = false;
};

struct TuiSessionStrings {
  StrView ModalTitle;
  StrView ModalCategory;
  StrView ModalPrompt;
  StrView* ModalOptions;
  u32 ModalOptionCount;
};

struct TuiHydratedRun {
  bool Open;
  bool OutcomeReported;
  u64 StartMs;
  u64 LastMs;
  u32 Responses;
  TurnStats Stats;
};

struct TuiOpts {
  volatile i32* Interrupt = nullptr;
  StrView ModelName = {};
  StrView Version = {};
  ModelRequestProfile Profile = {};
  TuiPermissionMode Permission = TuiPermissionMode::Auto;
  bool YoloAcknowledged = false;
  bool Color = true;
  bool TrueColor = true;
  TuiThemeMode Theme = TuiThemeMode::Auto;
  const TuiCommandSpec* Commands = nullptr;
  u32 CommandCount = 0;
  const ToolLabel* ToolLabels = nullptr;
  u32 ToolLabelCount = 0;
};

struct Tui {
  Arena* Mem;
  Arena SessionMem;
  usize SessionMemBaseline;
  Arena CommandMem;
  Arena ModalMem;
  Arena ToolUpdateMem;
  Arena RevealMem;
  Arena ScreenMem;
  TuiAgentHooks Agent;
  ToolLabel* ToolLabels;
  u32 ToolLabelCount;
  Term Trm;
  Screen Scr;
  UiContext Ui;
  UiTextInputState InputUi;
  LineModel Model;
  LineEdit Edit;
  LineEdit ModalEdit;
  KeyDecoder Dec;

  Mutex Lock;
  CondVar SubmitCv;
  CondVar ModalCv;
  CondVar RenderCv;
  Thread InputThread;
  Thread RenderThread;
  bool InputThreadUp;
  bool RenderThreadUp;
  bool SyncUp;
  bool SessionUp;
  bool CommandMemUp;
  bool ToolUpdateUp;
  bool ScreenUp;
  bool UiUp;
  bool TrueColor;
  TuiThemeMode ThemeMode;
  TuiTheme Theme;
  StrView Version;

  TuiSubmission Queue[64];
  u32 QHead, QTail, QCount;
  bool TurnFinishedPending;

  bool Dirty;
  bool InputDirty;
  bool Stop;
  bool Quit;
  bool AgentRunning;
  volatile i32* Interrupt;
  volatile i32 AbortFlag;
  u64 LastEscapeMs;
  bool EscapeArmed;

  TuiState State;
  TuiTransientText StateTool;
  TuiTransientText RetryStatus;
  TuiTransientText OperationLabel;
  TuiTransientText OperationStatus;
  Usage Use;
  u32 ContextTokens;
  u32 Spinner;
  u64 SpinnerStartMs;
  bool MascotActive;
  u64 MascotSinceMs;
  u32 MascotWakeMs;
  StrView ModelName;
  ModelRequestProfile Profile;
  TuiPermissionMode Permission;
  bool YoloAcknowledged;
  bool YoloWarningActive;
  u32 YoloWarningVisibleMs;
  u64 YoloWarningLastFrameMs;
  TuiCommandSpec* Commands;
  u32 CommandCount;
  u32 CommandPaletteSelected;
  u32 CommandPaletteFirst;
  bool CommandPaletteDismissed;
  bool CommandPaletteNavigated;
  bool OperationActive;
  bool OperationYields;
  volatile i32 OperationAbortFlag;

  u64 RunStartMs;
  u32 RunResponses;
  TurnStats RunStats;
  bool RunOutcomeReported;
  bool RunCancelledForCommand;
  u64 ThinkingSinceMs;
  TuiHydratedRun Hydrated;

  TuiModalKind ModalKind;
  TuiModalResult ModalResult;
  TextInputMode ModalInputMode;
  bool ModalInputTooLong;
  bool ModalTextReady;
  u32 ModalSelected;
  u32 ModalFirst;

  TuiSessionStrings Sess;

  StrView Cwd;
  StrView Branch;
  StrView SessionTitle;
  char CwdStorage[4096];
  char BranchStorage[512];
  char SessionTitleStorage[160];

  bool Follow;
  u32 Top;
  u32 LastTop;
  u16 LastPaneH;
  bool ScrollbarVisible;
  bool ScrollbarDragging;
  u16 LastScrollbarThumbTop;
  u16 LastScrollbarThumbH;
  u16 ScrollbarDragOffset;

  u64 HoveredEntryId;
  u64 PressedEntryId;
  u16 MouseX;
  u16 MouseY;
  u16 MouseDownX;
  u16 MouseDownY;
  bool HasMouse;
  bool MouseDragMoved;
  bool TranscriptDragging;

  u32 TranscriptAnchorRow;
  u32 TranscriptFocusRow;
  u16 TranscriptAnchorCell;
  u16 TranscriptFocusCell;
  u64 TranscriptSelectionRevision;
  u64 TranscriptSelectionHash;
  i32 SelectionEdgeDirection;
  u64 NextSelectionScrollMs;

  StrBuf ClipboardRaw;
#if defined(__APPLE__)
  StrBuf ClipboardSend;
#endif
  StrBuf ClipboardOsc;
  StrBuf StatusOsc;
  StrBuf LastTermTitle;
  TermProgressState LastTermProgress;
  bool HasTermStatus;

  u32 CopyNoticeChars;
  u64 CopyNoticeExpiryMs;
  bool CopyNoticeActive;

  StreamReveal Reveal;
  TuiDisplayBatch* DisplayFirst;
  TuiDisplayBatch* DisplayLast;
  TuiDisplayBatch* DisplaySpare;
  TuiDisplayBatch* RevealBatch;
  TuiToolUpdateSlot ToolUpdates[TUI_TOOL_UPDATE_SLOT_COUNT];

  TuiPerf Perf;
};

bool Tui_Start(Tui* t, Arena* mem, TuiOpts opts);
void Tui_Stop(Tui* t);

void Tui_LoadStartupContext(Tui* t, StrView directory);
void Tui_SetStartupContext(Tui* t, StrView cwd, StrView branch);
void Tui_SetSessionTitle(Tui* t, StrView title);

void Tui_InitModel(Tui* t, Arena* mem, TuiOpts opts);

bool Tui_ClearSession(Tui* t, const TuiAgentHooks* nextAgent = nullptr);
void Tui_ReplaceTranscript(Tui* t, const Message* messages, u32 count,
                           bool follow = false);
void Tui_AppendTranscript(Tui* t, const Message* messages, u32 count);

bool Tui_SessionMemoryWantsCompaction(Tui* t);
bool Tui_CompactSessionMemory(Tui* t, const Message* messages, u32 count);

void Tui_FeedInput(Tui* t, const char* data, u32 n);

bool Tui_WaitForSubmit(Tui* t, TuiSubmission* out);
enum class TuiWaitResult : u8 { Submitted, Deadline, Stopped };
TuiWaitResult Tui_WaitForSubmitUntil(Tui* t, TuiSubmission* out, u64 deadlineMs);

bool Tui_SubmissionPending(Tui* t, u32 waitMs);

bool Tui_AcceptPrompt(Tui* t, StrView text);
void Tui_AcceptSteer(Tui* t, StrView text);
void Tui_NotifyTurnFinished(Tui* t);

void Tui_CommandNotice(Tui* t, StrView text);
void Tui_CommandError(Tui* t, StrView text);
enum class TuiToggleAction : u8 { Disable, Enable, Toggle };
bool Tui_UpdateDebugOverlay(Tui* t, TuiToggleAction action);
TuiThemeKind Tui_SetTheme(Tui* t, TuiThemeMode mode);
void Tui_SetCommands(Tui* t, const TuiCommandSpec* commands, u32 count);
void Tui_SetModelProfile(Tui* t, StrView modelName,
                         ModelRequestProfile profile);
void Tui_SetPermissionMode(Tui* t, TuiPermissionMode mode,
                          bool yoloAcknowledged);
void Tui_BeginOperation(Tui* t, StrView label, bool yieldsToInput = false);
void Tui_SetOperationStatus(Tui* t, StrView status);
bool Tui_EndOperation(Tui* t);
volatile i32* Tui_OperationAbort(Tui* t);

bool Tui_BeginSelection(Tui* t, StrView title, const StrView* options, u32 optionCount,
                        u32 initialSelection = 0,
                        StrView category = SVL("Commands"));
bool Tui_BeginTextEntry(Tui* t, StrView title, StrView prompt, StrView initial = {},
                        StrView category = SVL("Commands"),
                        TextInputMode mode = TextInputMode::Plain);
TuiModalResult Tui_GetModalResult(Tui* t, u32* selected, StrView* text,
                                 Arena* arena = nullptr);

TuiModalResult Tui_Select(Tui* t, StrView title, const StrView* options,
                         u32 optionCount, u32* selected,
                         u32 initialSelection = 0,
                         StrView category = SVL("Commands"));
TuiModalResult Tui_ReadText(Tui* t, Arena* arena, StrView title, StrView prompt,
                           StrView initial, StrView* out,
                           StrView category = SVL("Commands"),
                           TextInputMode mode = TextInputMode::Plain);
void Tui_OpenCommandPalette(Tui* t);

enum class TuiTurnOutcome : u8 {
  Succeeded,
  Aborted,
  Failed,
};

void Tui_TurnStarted(Tui* t);
void Tui_AppendThinkingText(Tui* t, StrView text);
void Tui_AppendAssistantText(Tui* t, StrView text);
void Tui_AssistantMessageEnded(Tui* t, StopReason stop, Usage use,
                               StrView errorMessage);
void Tui_ToolStarted(Tui* t, StrView callId, StrView name, StrView argumentsJson);
void Tui_ToolProgress(Tui* t, StrView callId, StrView preview);
void Tui_ToolEnded(Tui* t, StrView callId, StrView preview, bool isError);
void Tui_TurnEnded(Tui* t, TuiTurnOutcome outcome = TuiTurnOutcome::Succeeded,
                   StrView message = {});
void Tui_NoticeCommandBusy(Tui* t, StrView commandName);
void Tui_RetryStarted(Tui* t, bool providerLevel, u32 delayMs, u32 attempt,
                      u32 maxAttempts);
void Tui_RetryEnded(Tui* t);
void Tui_PermissionReviewStarted(Tui* t, StrView toolName);
void Tui_PermissionReviewEnded(Tui* t);
void Tui_SetContextTokens(Tui* t, u32 tokens);
void Tui_AddContextTokens(Tui* t, u32 tokens);
void Tui_NoticeDroppedEvents(Tui* t, u32 count);

bool Tui_AdvanceStream(Tui* t, u64 nowMs);
bool Tui_HasPendingDisplay(const Tui* t);

void Tui_ComposeFrame(Tui* t, u16 cols, u16 rows, u64 nowMs = 0);
bool Tui_TestDrainShutdown(Tui* t, ScreenWriter write, void* user);
bool Tui_TestPrepareTerminalStatus(Tui* t, StrBuf* out);

volatile i32* Tui_Abort(Tui* t);
