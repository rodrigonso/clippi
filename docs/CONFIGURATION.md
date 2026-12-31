# Configuration

## Files

| Path | Purpose |
| --- | --- |
| `~/.clippi/settings.json` | Provider, model, effort, trust default, permissions, retries, memory, UI |
| `~/.clippi/auth.json` | Credentials that could not be stored in the OS keychain (atomic writes, restricted perms) |
| `~/.clippi/trust.json` | Hierarchical project trust decisions (nearest ancestor wins) |
| `~/.clippi/hooks.json` | External lifecycle hooks |
| `~/.clippi/models/<provider>.json` | Cached live model catalog |
| `~/.clippi/models/catalog.json` | models.dev data from `clippi models sync`. Only adds models to built-in hosted providers; it can't change providers or built-in models. Safe to delete |
| `~/.clippi/sessions/v2/<project-key>/` | JSONL logs, `.lock` sentinels, artifact dirs (`context.json`, `trimmed.jsonl`, `shell-*.log`) |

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

Built-in providers, by wire protocol. OpenRouter, OpenAI, and ChatGPT use
OpenAI's Responses API (`POST <base>/responses`, `store: false`, encrypted
reasoning replay); Anthropic uses Messages, Google uses Gemini, and the rest use
OpenAI-compatible Chat Completions (`POST <base>/chat/completions`):

| Provider | Default base URL | Key / URL env | Default model |
| --- | --- | --- | --- |
| `openrouter` | `https://openrouter.ai/api/v1` | `OPENROUTER_API_KEY`, `OPENROUTER_BASE_URL` | `openrouter/auto` |
| `openai` | `https://api.openai.com/v1` | `OPENAI_API_KEY`, `OPENAI_BASE_URL` | `gpt-5.4` |
| `openai-codex` | `https://chatgpt.com/backend-api` | sign-in only | `gpt-5.4` |
| `anthropic` | `https://api.anthropic.com` | `ANTHROPIC_API_KEY`, `ANTHROPIC_BASE_URL` | `claude-sonnet-4-6` |
| `google` | `https://generativelanguage.googleapis.com/v1beta` | `GEMINI_API_KEY`, `GOOGLE_GENERATIVE_AI_API_KEY`, or `GOOGLE_API_KEY`; `GEMINI_BASE_URL` | `gemini-2.5-pro` |
| `deepseek` | `https://api.deepseek.com/v1` | `DEEPSEEK_API_KEY`, `DEEPSEEK_BASE_URL` | `deepseek-chat` |
| `xai` | `https://api.x.ai/v1` | `XAI_API_KEY`, `XAI_BASE_URL` | `grok-4` |
| `groq` | `https://api.groq.com/openai/v1` | `GROQ_API_KEY`, `GROQ_BASE_URL` | `llama-3.3-70b-versatile` |
| `mistral` | `https://api.mistral.ai/v1` | `MISTRAL_API_KEY`, `MISTRAL_BASE_URL` | `mistral-large-latest` |
| `together` | `https://api.together.ai/v1` | `TOGETHER_API_KEY`, `TOGETHER_BASE_URL` | `zai-org/GLM-5.3` |
| `fireworks` | `https://api.fireworks.ai/inference/v1` | `FIREWORKS_API_KEY`, `FIREWORKS_BASE_URL` | `accounts/fireworks/models/glm-5p3` |
| `deepinfra` | `https://api.deepinfra.com/v1/openai` | `DEEPINFRA_API_KEY`, `DEEPINFRA_BASE_URL` | `zai-org/GLM-5.3` |
| `cerebras` | `https://api.cerebras.ai/v1` | `CEREBRAS_API_KEY`, `CEREBRAS_BASE_URL` | `qwen-3.8-27b` |
| `perplexity` | `https://api.perplexity.ai/orchestrator/v1` | `PERPLEXITY_API_KEY`, `PERPLEXITY_BASE_URL` | `perplexity/glm-5.3` |
| `ollama` | `http://127.0.0.1:11434/v1` | no key, `OLLAMA_HOST` | `qwen3:32b` |
| `lmstudio` | `http://127.0.0.1:1234/v1` | no key, `LMSTUDIO_BASE_URL` | `local-model` |

Run `/auth` to sign in, update, or remove provider credentials (or set
the provider's key variable), `/model` to switch providers and
select from the live catalog (prompting to sign in if needed), and
`--logout <provider>` to clear stored credentials from the CLI.

Clippi uses the first credential it finds:
1. The provider's `apiKey` reference in `settings.json` (`{"env": ...}` or
   `{"keychain": ...}`). If one is set, the sources below are not tried.
2. The provider's environment variables
3. The OS keychain
4. `~/.clippi/auth.json`

Local providers that need no key work without one.

## Model handoff

`modelHandoff` defaults to `true`. Set it to `false` in `~/.clippi/settings.json`
and run `/reload`, or use `/handoff off` to save the change directly.
Future model switches keep shell output inline. Existing [references](HARNESS.md#switching-models-or-providers)
and manual context edits stay in place.

## Retries and turn limit

- **Retries:** `maxRetries: 5`, `2s → 4s → 8s → 16s → 16s` backoff.
- **Turn limit:** `maxTurns: 100` (`0` for unlimited); user steering resets.
- **Idle dreaming:** launches `/dream` in the TUI after `cacheIdleMinutes`
  (`0` disables) when memory is enabled. Defaults to `10` for `openai-responses`
  providers, `5` for `anthropic-messages`, and off for the rest.

## Permissions

Select via `--permission-mode`, `/permissions`, or `Shift+Tab`:

- **Ask:** prompts before shell actions.
- **Auto** *(default)*: admits a narrow reversible shell allowlist (read-only
  `git` commands, `--help` and `--version`). `git diff` with two or more paths or
  revisions is not on it, because it can print files outside the repository. Other
  bounded actions go to a reviewer model (`permissionReviewerModels`) which
  fails closed to human approval (or deny in headless mode). The rules are the
  same on every OS.
- **Yolo:** skips prompts, reviewer, and OS sandbox (`PreToolUse` hooks still run).

### Network access

Where the sandbox can block the network, a command is offline unless it was
explicitly approved: by you, by an "Always for this session" grant, or by the Auto
reviewer. Commands admitted by the allowlist stay offline. The approval prompt and
the reviewer are told what approving allows.

`networkOnApproval` defaults to `true`. Set it to `false` in
`~/.clippi/settings.json` and run `/reload` to keep approved commands offline too.
It also applies to grants already given in the session.

A persistent shell keeps the network access it had when it started. Approving a
later `write` never changes it, and that prompt says what the shell can reach.

### Shell sandbox

Applies to `shell` and `persistent_shell` in Ask and Auto modes. `/dream` runs
without it.

- **macOS (Seatbelt):** writes only to the project folder, memory pages, the
  session's artifact folder, and temp folders. Network blocked unless approved.
  Can't read `~/.ssh`, `~/.aws`, or `~/.clippi/auth.json`.
- **Linux (Landlock):** the same write limits. Blocking the network needs Landlock
  ABI 4 (Linux 6.7) and covers TCP only, not UDP or Unix sockets. Can't read the
  same credential files, with the exceptions below. Without Landlock, commands have
  no file or network limits. If Landlock is there but its rules can't be applied,
  the command is refused with an error instead of running unprotected.
- **Windows:** no file or network limits, and credential files stay readable.
  Commands run with most privileges removed, at most 64 processes, no access to
  the clipboard or other desktop state, and are stopped when Clippi exits. If
  Windows refuses the reduced-privilege process, the command runs with your normal
  privileges.

When this machine can't limit writes or the network, or can't hide a credential
file, Clippi says so once per session (on stderr with `-p`).

On macOS and Linux it also warns when the project folder contains `~/.clippi`, as
your home folder does. Commands can then change Clippi's hooks and, in your home
folder, your shell startup files. Those run later without the sandbox.

On macOS and Linux, Git over SSH can't use the keys, config, or known hosts in
`~/.ssh` from a sandboxed command, even an approved one. Use HTTPS remotes or yolo
mode.

#### Credential files on Linux

Landlock can only allow access, so Clippi allows each neighbour of a credential
file instead of the folder around it. This leaves some limits:

- Credential files stay readable when a folder that commands can write to contains
  them, such as your home folder opened as the project. The same goes for files on
  a drive that Landlock can't follow (9p, including WSL's `/mnt/c`, SMB, and
  VirtualBox shares). The session warning names them.
- File names and sizes inside `~/.ssh` and `~/.aws` are visible. Contents are not.
- A symlink inside `~/.ssh` or `~/.aws` doesn't protect the file it points to, and
  a hard link made earlier elsewhere stays readable.
- If something outside the sandbox adds or replaces a file directly in your home
  folder or `~/.clippi`, a persistent shell that is already running can't read it.
  Start a new one. `shell` picks up changes on every command.
- Programs outside the sandbox that a command can reach, such as Docker, can still
  read these files.
- Each command takes slightly longer to start: about 8 ms per 1,000 entries
  directly in your home folder.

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
  plus `tool_name` for tool events. `PreToolUse` also gets `tool_call_id`,
  `interactive`, and `tool_input`, which is replaced by
  `"tool_input_omitted": true` if the payload would reach 16 KiB.
- **`PreToolUse`** runs synchronously before tool execution and fails closed on
  errors. Stdout JSON `{"block": true, "reason": "...", "terminate": true}`
  outranks the exit code (`0` allow, non-zero block). Other events run async,
  ignore output, and do not fire under `--no-session`.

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
