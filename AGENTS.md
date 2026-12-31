# Clippi agent rules

A lightweight, native C++23 coding agent harness for Windows, macOS,
and Linux with no JavaScript runtime. Footprint and high model agency are the
point: prefer the change that allocates less, copies less, and avoids
unnecessary harness scaffolding.

## Commands

Build and test through the repo scripts. They are thin wrappers around CMake:

```powershell
.\tools\build.ps1                                 # build clippi (Release)
.\tools\build.ps1 -Config Debug                   # debug build
.\tools\build.ps1 -Test -TestArgs session,tools    # build + run named suites
.\tools\build.ps1 -Test                           # full offline sweep
.\tools\build.ps1 -CoreOnly -Examples -Test        # no networking dependencies
.\tools\build.ps1 -BuildDir out\asan -Sanitize address -Config RelWithDebInfo -Test
.\build\clippi.exe -p "summarize README.md"       # run the built CLI
```

Windows, macOS, and Linux are supported. On macOS or Linux use
`bash tools/build.sh --test`,
`bash tools/build.sh --core-only --examples --test` for the core SDK, or
`bash tools/build.sh --build-dir out/asan --sanitize address --config RelWithDebInfo --test`
(`--sanitize thread` for TSan on Unix).
Core-only builds default to `out/core`; use distinct build directories when
sharing a checkout between operating systems. `-InstallPrefix` /
`--install-prefix` installs the SDK and enabled CLI; `-Package` / `--package`
creates a CLI archive.

Public-alpha release policy is in `docs/RELEASING.md`. Keep `LICENSE` and
`THIRD_PARTY_NOTICES.md` (plus bundled dependency notices such as libcurl's
`COPYING`) in runtime and SDK distributions. Release automation must create
drafts only; native CI does not replace history review, interactive
qualification, or signing.

Targets and sources are defined in the root `CMakeLists.txt`; pinned CLI
dependency policy lives in `cmake/curl.cmake`. HTTPS uses native Schannel on
Windows, SecureTransport on macOS, and system OpenSSL on Linux. Suites are registered in `tests/suites.txt`
(`session`, `harness`, `tools`, `infra`, `prompt_context`,
`working_context`, `memory`, ...). Run the narrowest suite that covers your
change; use `.\tools\build.ps1 -Test` before declaring a change finished.
Network-tagged suites only run with `--all` and are not part of a normal pass.

For ad-hoc scripts, write them to a temp file (e.g. the OS temp directory or
`/tmp`), run them, edit if needed, and remove them when done. Do not embed
multi-line scripts in `shell` commands, and do not leave scratch scripts,
scratch notes, or generated sample data in the repository tree. Nothing outside
`build/`, `build-rel/`, and `out/` is expected to be disposable, and those are
already ignored.

Never commit anything under `~/.clippi` or a session log; those are user data.

## Extending the agent

Features that attach to the agent are app extensions (`src/app/extensions.h`):
their harness hooks are composed by `AgentHookChain`, and the registry tells
them about session changes, the ordered event stream, and exit. Add a feature
as an extension rather than a new global or a hand-written re-point in the
session switch.

## Code conventions

- **No C++ standard library**, no exceptions, no RTTI. Only the C runtime and
  platform/libcurl C APIs. Builds run with warnings as errors (`/GR- /EHs-c- /W4 /WX`
  on MSVC; `-nostdinc++ -Wall -Wextra -Werror` on GCC/Clang) and must stay warning-clean.
- Use the house types: `Arena` for all allocation, `Array<T>`, `StrView` /
  `StrBuf` for UTF-8 text. Fields are PascalCase; `FFI(cond)` is the fastfail.
- Arenas are the memory model. A function that needs temporary space creates a
  scratch arena and releases it on every exit path, including error paths.
  "Scratch" in this codebase means arena memory, not a file on disk.
- Prefer explicit parameters over hidden state. Ownership of a string or array
  is always the arena it was allocated from.
- Comments are rare. Write one only when removing it would let a reader
  introduce a bug: a non-obvious ownership/lifetime contract, a threading or
  ordering constraint, a platform/protocol quirk, or why code that looks
  removable is not. Keep it to one or two lines. No API docs that restate a
  signature, no section banners, no `// namespace` closers, no trailing labels.
  Tests carry intent in names and checks, not comments.

## Harness design

Prompt prose lives in `prompts/*.md`, embedded at build time as
`PROMPT_<STEM>` (`prompts/prompt_text.h`); code fills in `{{placeholders}}`.
The agent exposes `shell` (Git Bash on Windows with PowerShell fallback and
`CLIPPI_SHELL` override; `/bin/bash -lc` on macOS/Linux), `persistent_shell`
(piped cross-turn sessions), and `ask_user`, keeping the system prompt short and
unconstrained.

`WorkingContextExtension` (`src/app/working_context.{h,cpp}`) appends a
per-turn `[meter]` usage footer to the last tool result of each turn and
materializes an editable `<session-id>/context.json` file that the agent can
inspect, prune, or attach native images to via `shell` without breaking prompt
caching when left unmodified.

Shell execution (`src/tools/exec.cpp`) supports OS-level sandboxing via
`ExecSandbox`: Seatbelt (`sandbox-exec` SBPL) on macOS restricting writes to
`WritableRoots`, denying sensitive credential reads, and gating network;
Landlock + `no_new_privs` on Linux (`src/tools/landlock.cpp`) restricting writes,
denying the same reads by allowing every sibling of a denied path, plus TCP from
ABI 4; and hardened Job Objects (`UI_RESTRICTIONS` + `ACTIVE_PROCESS` +
`KILL_ON_JOB_CLOSE`) with `CreateRestrictedToken` on Windows, which limit neither
files nor network (`--permission-mode yolo` bypasses the sandbox).
`ShellSandbox_Resolve` (`src/tools/shell.cpp`) decides the sandbox for both shell
tools: network needs an explicit approval (`ToolArgs::Approved`, never set by
`AutoAllow`) and the `networkOnApproval` setting. `Exec_SandboxWarning` reports
what this machine can't enforce; `Frontend_WarnSandbox` shows it once per session.
Landlock rules are built in the parent before fork. If the kernel has Landlock and a
rule can't be built or enforced, the command must fail instead of running
unsandboxed.

The provider layer separates wire protocols from provider definitions. Four
stateless wire adapters (`src/llm/wire/`) — `openai-responses` (including
ChatGPT Codex dialect), `openai-completions`, `anthropic-messages`, and
`google-gemini` — live in `clippi_core` with no network dependencies and share
a single transport (`src/llm/client.{h,cpp}`). Provider and model metadata come
from a 4-layer `Catalog` (`src/llm/catalog.{h,cpp}`): built-in providers
(OpenRouter, OpenAI, ChatGPT/Codex, Anthropic, Google, Ollama, LM Studio,
Groq, xAI, DeepSeek, Mistral, Together, Fireworks, DeepInfra, Cerebras,
Perplexity), models.dev (`~/.clippi/models/catalog.json`), cached model listings
(`~/.clippi/models/<provider>.json`), and custom `"providers"` in
`settings.json`. The models.dev file is untrusted: it may only add models the
built-ins lack, never providers, URLs, wires, auth, or key variables. Thinking
signatures (`Content::Signature`) are replayed only when the assistant message's wire,
provider, and model match the active request, and effort `ultra` is sent as
`max` outside ChatGPT Codex.

## Sessions and files on disk

- Session logs: `~/.clippi/sessions/v2/<project-key>/<session-id>.jsonl`, with a
  `<session-id>.lock` sentinel that exists only while a writer holds it and a
  `<session-id>/` directory for that session's other artifacts (including
  `context.json`, `trimmed.jsonl` and `shell-<hex>.log`).
- Config: `settings.json`, `auth.json`, `trust.json`, and `hooks.json` in
  `~/.clippi`. All config writes go through
  `ConfigFile_WriteAtomic`, which writes a sibling temp file and removes it on
  every failure path -- use it instead of writing config in place.
- Model catalogs: `~/.clippi/models/<provider>.json` caches live `/models`
  listings, and `clippi models sync` (`src/app/models_sync.{h,cpp}`) writes a
  trimmed models.dev `catalog.json` beside them. Resolve models through
  `Catalog_ResolveModel` so they inherit provider defaults, context windows, and effort tiers.
- Auth & secrets: `src/auth/resolve.{h,cpp}` resolves credentials in order:
  provider `apiKey` ref (`{"env": ...}` / `{"keychain": ...}`) → env vars →
  OS keychain (falling back to `~/.clippi/auth.json` on headless machines) →
  keyless local providers. ChatGPT uses device-code OAuth (`src/auth/openai_codex_oauth.{h,cpp}`).
  Active secrets are registered in `SecretRegistry` (`src/auth/secrets.{h,cpp}`)
  so tool output redacts them and shell child processes scrub secret env vars.
- Cross-session memory: `~/.clippi/memory/<repo-key>/` with plain Markdown files
  under `pages/` (`INDEX.md` capped at 4 KB is inlined into `<memory path="...">`
  at session start), `journal.jsonl`, and `.dream/`, keyed by the git common
  directory so every worktree shares one. `/dream` runs a minimal `shell`-only
  agent over new session transcripts.
- The `shell` tool spills output over the truncation limit to a randomly named
  file in the session's artifact directory (`shell-<hex>.log`) and reports the
  path in the tool result. That file is intentionally left for the user to
  read. Under `--no-session` it falls back to the OS temp directory.

## Git

Stage explicit paths; never `git add -A` from the repo root. Only commit files
you changed for the task at hand.
