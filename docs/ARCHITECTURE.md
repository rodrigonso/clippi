# Architecture and Core SDK

## Layout

```text
src/
  base/     Arena, Array<T>, StrView/StrBuf, file/config I/O, locks, threads, sysinfo
  json/     arena JSON DOM + JSON Schema validator
  crypto/   base64/base64url, OS CSPRNG, SHA-256
  session/  append-only v2 JSONL/memory session tree + reducer
  agent/    AgentHarness, turn driver, permissions, AgentHookChain, event JSON
  prompts/  {{placeholder}} expansion for embedded prompts/*.md
  llm/      model types, 4-layer catalog, 4 wire adapters (wire/), retry policy, LlmClient
  net/      libcurl streaming/fetch HTTP client
  auth/     OS keychain + auth.json fallback, secret registry, auth resolver, ChatGPT device-code OAuth
  tools/    shell, persistent_shell, ask_user, process exec + per-OS sandbox, fs/glob/truncate
  term/     raw terminal (Win32/POSIX), keys, cells, screen diff, sanitizer
  ui/       immediate-mode arena layout/canvas/widgets/LineEdit
  tui/      LineModel, incremental Markdown, StreamReveal, modals, TUI
  app/      CLI bootstrap, workspaces, sessions, runs, frontends, extensions
prompts/    embedded Markdown prompts (cmake/prompts.cmake)
tests/      offline-by-default test runner (tests/suites.txt)
```

## Core design

- **No C++ standard library, exceptions, or RTTI.** All allocations come from
  bump `Arena`s; `FFI(cond)` traps invariant violations. CLI links static
  libcurl (Schannel on Windows, SecureTransport on macOS, OpenSSL on Linux).
- **Agent harness:** exposes `shell`, `persistent_shell`, and `ask_user`.
  `WorkingContextExtension` appends a `[meter]` footer to each turn and
  materializes `<session-id>/context.json` so the model can prune turns or
  attach images without breaking prompt caching when untouched.
- **Sessions & hooks:** v2 append-only JSONL tree (`--no-session` uses the same
  in-memory repository). Parallel tool execution on isolated worker arenas;
  features attach as app extensions via `AgentHookChain`.
- **Four wire protocols & 4-layer catalog:** `openai-responses` (including
  ChatGPT Codex), `openai-completions`, `anthropic-messages`, and
  `google-gemini` share one `LlmClient` transport. Providers and models come
  from built-ins, models.dev (`~/.clippi/models/catalog.json`, written by
  `clippi models sync`), cached model listings
  (`~/.clippi/models/<provider>.json`), and custom `settings.json` `"providers"`.
  The models.dev file is untrusted: it only adds models the built-ins lack.

## Application runtime

`main.cpp` parses the CLI and wires together five lifetimes:

| Owner | State |
| --- | --- |
| `Application` | Shared settings, provider catalog, auth cache, session repository and update check |
| `Workspace` | Project key, working directory, trust decision and memory location |
| `AppSession` | One log and harness, prompt, tools, persistent shells and extensions |
| `AppRun` | An asynchronous prompt, worker, cancellation and completion notification |
| `Frontend` | Active session and workspace, command scratch space, event delivery and UI |

The harness owns the active model and permission mode. A CLI permission
override stays with the harness across session switches without changing the
saved preference. An explicit permission change updates both.

`Frontend_OpenSession` handles startup, resume, fork and clear. It prepares the
new session before replacing the current one. If setup or TUI handoff fails,
the previous session and event pump remain usable. On success the old pump
stops, the old session closes, and the new extensions activate. Switching
within a workspace reuses its trust decision, not its shell processes.

Prompts and tools use the workspace directory explicitly. Shells, hooks and
Dream set the directory on the child process, never on the host process.
Print mode and the plain REPL call `AgentHarness_Run` synchronously; the TUI
joins its `AppRun` before switching sessions. A caller-supplied interrupt flag
belongs to one run and must stay valid until the call returns.

## Core SDK

`clippi_core` packages `base`, `json`, `crypto`, `session`, `agent`, `prompts`,
`llm` (`types`, `catalog`, `retry`, `sse`, `wire/*`), and `tools` (`fs`, `glob`)
with no third-party or network dependencies.

```powershell
.\tools\build.ps1 -CoreOnly -Examples -Test -InstallPrefix .\out\sdk
```

```sh
bash tools/build.sh --core-only --examples --test --install-prefix "$PWD/out/sdk"
```

Link a consumer (`examples/core/main.cpp`):

```bat
cl /nologo /std:c++latest /MT /GR- /EHs-c- /Iout\sdk\include\clippi ^
  examples\core\main.cpp /Foout\consumer.obj /Feout\consumer.exe ^
  /link out\sdk\lib\clippi_core.lib psapi.lib bcrypt.lib
```

```sh
c++ -std=c++23 -fno-exceptions -fno-rtti -Iout/sdk/include/clippi \
  -c examples/core/main.cpp -o out/consumer.o
cc out/consumer.o out/sdk/lib/libclippi_core.a -pthread -lm -o out/consumer
```

Source-level C++23 API (no stable ABI). Defaults differ from CLI: turn limits
off, permissions in Yolo. Close the harness before its repository and release
arenas afterward.
