# Usage

## CLI

```sh
clippi                                      # TUI (falls back to plain text off-TTY)
clippi -p "summarize README.md"             # single prompt (-p @FILE or -p - for stdin)
clippi --provider openai -m gpt-6.1-sol -p "explain main" # provider / model override
clippi --effort high -p "refactor parser"   # reasoning effort (none|minimal|low|medium|high|xhigh|default)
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
```

Set `CLIPPI_PRINT_MEM=1` to print peak RSS on exit. Honors `NO_COLOR`.

## Tools

Built-in tools: `shell`, `persistent_shell`, and `ask_user`.

- **`shell`:** Runs Git Bash on Windows (falling back to PowerShell, or
  overridable via `CLIPPI_SHELL=powershell|bash|<path>`) and `/bin/bash -lc` on
  macOS/Linux.
  Keeps the tail up to **2,000 lines / 50 KiB**; overflow spills to
  `shell-<hex>.log` in the session artifact directory (or OS temp under
  `--no-session`). Optional `timeout_ms` per call (max 3,600,000 ms; no default timeout).
- **`persistent_shell`:** Manages up to 8 long-lived piped shell sessions
  across turns (`start`, `write`, `read`, `kill`, `list`) with a 256 KiB
  background output ring buffer per session. Sessions are automatically
  terminated on session switch and exit.
- **`ask_user`:** Free-form or multiple-choice user prompt (runs alone; errors
  in non-interactive `-p` / `--mode json` runs).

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

Type `/` to search commands. While busy, only `/debug`, `/exit`, and `/clear`
act immediately.

- `/auth`, `/model`, `/permissions [ask|auto|yolo|reset|model <id>]`
- `/session`, `/name [title|--clear]`, `/sessions [all]`, `/resume [id]`
- `/tree`, `/checkout <entry-id>`, `/fork [entry-id]`
- `/memory [on|off|restore]`, `/dream [watch]`
- `/skill:<name>`, `/<template>`
- `/trust`, `/reload`, `/debug [on|off]`, `/theme [auto|dark|light]`, `/clear`, `/exit`

After `/model` changes the model or provider, Clippi keeps recent shell output
and moves older large results into [one indexed local file](FREEHAND.md#switching-models-or-providers).
Each replaced result includes a command to retrieve it using the active shell.
The transcript stays intact. Under `--no-session`, Clippi removes these files
when the session closes.

## JSON mode

`--mode json` (with `-p`) writes one flushed JSON object per line to stdout and
diagnostics to stderr:

- Events: `agent_start`, `agent_end`, `turn_start`, `turn_end`, `text_delta`,
  `thinking_delta`, `tool_call_delta`, `tool_start`, `tool_update`, `tool_end`,
  `retry_start`, `retry_end`, `permission_review_start`,
  `permission_review_end`, `queue_update`, `cancel_requested`, `record`, and
  final `result` (`ok` matches exit code).
