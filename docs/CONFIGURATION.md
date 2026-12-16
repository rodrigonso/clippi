# Configuration

## Files

| Path | Purpose |
| --- | --- |
| `~/.clippi/settings.json` | Provider, model, effort, trust default, permissions, retries, memory, UI |
| `~/.clippi/auth.json` | Credentials (atomic writes, restricted perms) |
| `~/.clippi/trust.json` | Hierarchical project trust decisions (nearest ancestor wins) |
| `~/.clippi/hooks.json` | External lifecycle hooks |
| `~/.clippi/models/<provider>.json` | Cached live model catalog |
| `~/.clippi/sessions/v2/<project-key>/` | JSONL logs, `.lock` sentinels, artifact dirs (`context.json`, `shell-*.log`) |

## Project context, prompts, and trust

Loads the first of `AGENTS.override.md`, `AGENTS.md`, `AGENTS.MD`, `CLAUDE.md`,
`CLAUDE.MD` from `~/.clippi` and each directory from root to cwd.

System prompt precedence (highest last):
1. Built-in prompt (or `~/.clippi/SYSTEM.md` / `APPEND_SYSTEM.md`)
2. Trusted `<cwd>/.clippi/SYSTEM.md` / `APPEND_SYSTEM.md`
3. `--system-prompt` / `--append-system-prompt`

Project prompt overrides, skills, and templates require trust
(`defaultProjectTrust`: `ask` | `always` | `never`; override with `--approve` /
`--no-approve`).

## Providers

All use OpenAI's Responses API (`POST <base>/responses`, `store: false`,
encrypted reasoning replay):

| Provider | Default base URL | Key / URL env | Default model |
| --- | --- | --- | --- |
| `openrouter` | `https://openrouter.ai/api/v1` | `OPENROUTER_API_KEY`, `OPENROUTER_BASE_URL` | `openrouter/auto` |
| `openai` | `https://api.openai.com/v1` | `OPENAI_API_KEY`, `OPENAI_BASE_URL` | `gpt-6.1-sol` |
| `openai-codex` | `https://chatgpt.com/backend-api` | sign-in only, `OPENAI_CODEX_BASE_URL` | `gpt-6.1-sol` |

Run `/auth` to sign in, update, or remove provider credentials (or set
`OPENROUTER_API_KEY` / `OPENAI_API_KEY`), `/model` to switch providers and
select from the live catalog (prompting to sign in if needed), and
`--logout <provider>` to clear stored credentials from the CLI.

## Model handoff

`modelHandoff` defaults to `true`. Set it to `false` in `~/.clippi/settings.json`
and run `/reload`, or use `/handoff off` to save the change directly.
Future model switches keep shell output inline. Existing [references](FREEHAND.md#switching-models-or-providers)
and manual context edits stay in place.

## Retries and turn limit

- **Retries:** `maxRetries: 5`, `2s → 4s → 8s → 16s → 16s` backoff.
- **Turn limit:** `maxTurns: 100` (`0` for unlimited); user steering resets.
- **Idle dreaming:** launches `/dream` in the TUI after `cacheIdleMinutes`
  (default `10`, `0` disables) when memory is enabled.

## Permissions

Select via `--permission-mode`, `/permissions`, or `Shift+Tab`:

- **Ask:** prompts before shell actions.
- **Auto** *(default)*: admits a narrow reversible shell allowlist; other
  bounded actions go to a reviewer model (`permissionReviewerModels`) which
  fails closed to human approval (or deny in headless mode).
- **Yolo:** skips prompts, reviewer, and OS sandbox (`PreToolUse` hooks still run).

## Lifecycle hooks

Configured in `~/.clippi/hooks.json`:

```json
{
  "hooks": {
    "PreToolUse": [{ "matcher": "shell", "hooks": [{ "type": "command", "command": "audit", "timeout": 10 }] }]
  }
}
```

- **Events:** `SessionStart`, `UserPromptSubmit`, `PreToolUse`, `PostToolUse`,
  `Stop`, `StopFailure`, `SessionEnd`. `matcher` is a `|`-separated tool list
  or `*`.
- **Stdin JSON:** `hook_event_name`, `session_id`, `cwd`, `transcript_path`,
  plus `tool_name`, `tool_call_id`, `tool_input` (omitted if > 16 KiB), and
  `interactive` (`PreToolUse`).
- **`PreToolUse`** runs synchronously before tool execution and fails closed on
  errors. Stdout JSON `{"block": true, "reason": "...", "terminate": true}`
  outranks the exit code (`0` allow, non-zero block). Other events run async
  and ignore output.

## Memory and dreaming

Per-repo memory keyed by the git common directory (shared across worktrees):

```text
~/.clippi/memory/<repo-key>/
  pages/INDEX.md    # <= 4 KiB, inlined into <memory path="..."> at session start
  pages/*.md        # plain Markdown topic notes read/edited via shell
  journal.jsonl     # append-only journal
  .dream/           # state, progress, snapshots (last 3), lock
```

`/dream` (or `clippi --dream`) runs a `shell`-only consolidation pass over new
session transcripts into `pages/`, snapshotting first (`/memory restore` rolls
back). Customize via `~/.clippi/DREAM.md` or trusted `<repo>/.clippi/DREAM.md`
(`{{pages}}`, `{{repo}}`). Disable with `"memory": false`, `--no-memory`, or
`CLIPPI_NO_MEMORY=1`.

## Skills and prompt templates

- **Skills:** `SKILL.md` (`name`, `description`, optional
  `disable-model-invocation: true`), first name wins across `~/.clippi/skills/`,
  `~/.agents/skills/`, trusted `.agents/skills/`, trusted `<cwd>/.clippi/skills/`,
  `settings.json` `skills`, `--skill`. Invoked via `/skill:<name>`.
- **Prompt templates:** non-recursive `.md` files becoming `/<filename>` across
  `~/.clippi/prompts/`, trusted `<cwd>/.clippi/prompts/`, `settings.json`
  `promptTemplates`, `--prompt-template`. Placeholders: `$1`, `$ARGUMENTS`/`$@`,
  `${1:-default}`, `${@:2:3}`.
