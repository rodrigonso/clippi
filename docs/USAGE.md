# Usage

## CLI

```sh
clippi                                      # TUI (falls back to plain text off-TTY)
clippi -p "summarize README.md"             # single prompt (-p @FILE or -p - for stdin)
clippi --provider openai -m gpt-5.4 -p "explain main" # provider / model override
clippi --effort high -p "refactor parser"   # reasoning effort (none|low|medium|high|xhigh|max|ultra; varies by model)
clippi --permission-mode ask -p "review"    # ask | auto | yolo
clippi --mode json -p "list TODOs"          # NDJSON events (requires -p)
clippi --continue | --resume SESSION_ID     # resume latest or exact session
clippi --no-session                         # in-memory only
clippi --system-prompt FILE_OR_TEXT         # replace system prompt
clippi --append-system-prompt TEXT          # append to system prompt (repeatable)
clippi --no-context-files                   # skip AGENTS.md / CLAUDE.md
clippi --no-skills | --skill PATH           # control SKILL.md loading
clippi --no-prompt-templates | --prompt-template PATH
clippi -t shell | -xt ask_user | --no-tools # tool selection (-nt wins)
clippi --max-turns 25                       # prompt to continue every N turns (0: unlimited)
clippi --approve | --no-approve             # one-run project trust override
clippi --no-memory | --dream                # disable memory or run consolidation
clippi --trajectory PATH                    # write incremental ATIF v1.6 trajectory JSON
clippi --logout PROVIDER | upgrade          # remove credentials or self-update
clippi models sync                          # download model limits from models.dev
```

`models sync` tells Clippi the context window, output limit, effort levels, and
image support of models it doesn't have built in. It needs no API key and runs
only when you ask; run it again to refresh. If the download fails or isn't a valid
catalog, the previous one is kept.

Set `CLIPPI_PRINT_MEM=1` to print peak RSS on exit. Honors `NO_COLOR`.

## Tools

Built-in tools: `shell`, `persistent_shell`, and `ask_user`.

- **`shell`:** Runs Git Bash on Windows (falling back to PowerShell, or
  overridable via `CLIPPI_SHELL=powershell|bash|<path>`) and `/bin/bash -lc` on
  macOS/Linux.
  Keeps the tail up to **2,000 lines / 50 KiB**; overflow spills to
  `shell-<hex>.log` in the session artifact directory (or OS temp under
  `--no-session`). Optional `timeout_ms` per call (default
  120,000 ms, max 3,600,000 ms, `0` for no timeout).
- **`persistent_shell`:** Manages up to 8 long-lived piped shell sessions
  across turns (`start`, `write`, `read`, `wait_any`, `kill`, `list`) with a
  256 KiB background output ring buffer per session. `wait_any` watches several
  sessions and returns when one exits or prints an `until` substring, or on any
  unread output with `on_output: true`. Sessions are terminated on session
  switch and exit.
- **`ask_user`:** Free-form or multiple-choice user prompt. Other calls in the
  same turn run one at a time. Not offered in `-p` runs.

## TUI shortcuts

| Key / Mouse | Action |
| --- | --- |
| `Enter` | Send prompt (or steer mid-turn) |
| `Shift+Enter` / `Ctrl+J` / `Alt+Enter` | Insert newline |
| `↑` / `↓`, `Ctrl+←/→`, `Home` / `End` | Cursor / history; `Shift` selects |
| `Ctrl+W` / `Ctrl+U` / `Ctrl+K` | Delete word / to start / to end |
| `Shift+Tab` | Cycle permission mode (`ask → auto → yolo`) |
| `Ctrl+C` | Copy selection (OSC 52), or interrupt / clear / quit |
| `Esc` × 2 | Clear idle composer or interrupt turn |
| `Ctrl+O` / `Ctrl+L` / `Ctrl+D` | Toggle collapsed tools / repaint / quit |
| Mouse | Wheel scroll, drag select, click turn header to collapse |

## Slash commands

Type `/` to search commands. While the agent is busy:

- `/debug`, `/theme`, `/permissions` (except `model`), and bare `/memory` or
  `/dream` run immediately.
- `/clear` and `/exit` cancel the turn first.
- `/name <title>`, `/reload`, `/handoff`, `/memory on|off|restore`, skills, and
  templates wait for the turn to end.
- Everything else is refused until the agent is idle.

Commands:

- `/auth`, `/model`, `/handoff [on|off]`, `/permissions [ask|auto|yolo|reset|model <id>]`
- `/session`, `/name [title|--clear]`, `/sessions [all]`, `/resume [id]`
- `/tree`, `/checkout <entry-id>`, `/fork [entry-id]`
- `/memory [on|off|restore]`, `/dream [watch]`
- `/skill:<name>`, `/<template>`
- `/trust`, `/reload`, `/debug [on|off]`, `/theme [auto|dark|light]`, `/clear`, `/exit`

When you switch models or providers, Clippi keeps recent shell output inline
and replaces older large results with [retrieval commands](HARNESS.md#switching-models-or-providers).
Use `/handoff off` to opt out, `/handoff on` to opt back in, or `/handoff` to
toggle. Clippi remembers your choice across sessions.

## JSON mode

`--mode json` (with `-p`) writes one flushed JSON object per line to stdout and
diagnostics to stderr:

- Events: `agent_start`, `agent_end`, `turn_start`, `turn_end`, `text_delta`,
  `thinking_delta`, `tool_call_delta`, `tool_start`, `tool_update`, `tool_end`,
  `retry_start`, `retry_end`, `permission_review_start`,
  `permission_review_end`, `queue_update`, `cancel_requested`,
  `events_dropped`, `record`, and final `result` (`ok` matches exit code).
  Shell `tool_end` events and tool-result records may carry a `process` object
  with `state` (`running`, `exited`, `killed`), plus `exitCode` when known and
  `sessionId` for `persistent_shell`.
