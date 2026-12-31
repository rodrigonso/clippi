<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/clippi-dark.png">
    <img src="docs/assets/clippi-light.png" alt="Clippi, a pixel-art paper clip with big eyes" width="110">
  </picture>
</p>

<h1 align="center">Clippi</h1>

<p align="center">A tiny, native C++23 coding agent for Windows, macOS, and Linux with a shell-first harness and OS sandboxing.</p>

**#1 on Hugging Face's [Leaderboard Lite](https://huggingface.co/spaces/harness-hub/harness-leaderboard?page=lite)**
for coding agents: 69.3% of tasks solved, at about $0.10 per attempt. [Results](#benchmark)

Clippi is one small executable with no JavaScript or Python runtime. It gives the
model a shell, a working context it can edit, and a usage meter, then stays out
of the way. The design draws on [*Freehand*](https://arxiv.org/abs/2612.02442).

> [!NOTE]
> Public alpha: release builds are unsigned previews.

## Install

**Windows 10+** (PowerShell):

```powershell
irm https://raw.githubusercontent.com/rodrigonso/clippi/main/tools/install/install.ps1 | iex
```

**macOS 15+ / Linux**:

```sh
curl -fsSL https://raw.githubusercontent.com/rodrigonso/clippi/main/tools/install/install.sh | sh
```

Upgrade with `clippi upgrade`. Settings and sessions live in `~/.clippi`.
Credentials go to the OS keychain, or to `~/.clippi/auth.json` if they cannot be
stored there.

## Quick start

```sh
cd path/to/your/project
clippi --permission-mode ask          # /auth to sign in, /model to pick a model
clippi -p "explain the build system"  # single prompt
clippi --continue                     # resume latest session here
clippi --mode json -p "list TODOs"    # NDJSON event stream
```

## Highlights

- **Small:** a 1.7 MB executable on macOS, 1.9 MB on Windows, and 6.8 MB on Linux.
- **Shell-first:** three tools (`shell`, `persistent_shell`, `ask_user`) and a
  short system prompt.
- **Editable context:** the model can prune its own history or attach images, and
  prompt caching keeps working when it doesn't.
- **Sandboxed shell:** macOS and Linux limit file writes, network access, and
  reads of credential files (blocking the network on Linux needs kernel 6.7+).
  Windows doesn't restrict files or network.
  [Details and limits](docs/CONFIGURATION.md#shell-sandbox)
- **Your choice of model:** OpenAI, ChatGPT sign-in, Anthropic, Gemini,
  OpenRouter, DeepSeek, Ollama, LM Studio, [and more](docs/CONFIGURATION.md#providers).
- **Terminal, scripts, or embedded:** a full-screen TUI, JSON output, resumable
  sessions, `AGENTS.md`, skills, hooks, and a dependency-free C++ SDK.

## Benchmark

Hugging Face ran Clippi v0.6.13 on 137 tasks from Terminal-Bench 2.1 and DeepSWE
v1.1, once with each of three models:

| Model | Terminal-Bench 2.1 | DeepSWE v1.1 | Average |
| --- | ---: | ---: | ---: |
| DeepSeek-V4.1-Flash (low) | 78.2% | 70.0% | 74.1% |
| GLM-5.3-Flash (low) | 71.3% | 70.0% | 70.6% |
| Inkling 2 Mini (max) | 62.1% | 64.0% | 63.0% |
| **Overall** | **70.5%** | **68.0%** | **69.3%** |

That is the highest score on Leaderboard Lite as of December 31, 2026. The margin is
small: Hugging Face counts the leading group as a statistical tie.
[Full results and method](docs/HARNESS.md#leaderboard-lite-results)

## Building from source

Requires CMake 3.28+ and a C++23 toolchain (MSVC on Windows, Clang/GCC on
macOS/Linux; `libssl-dev` on Linux for CLI builds).

```powershell
.\tools\build.ps1 -Test      # Windows
```

```sh
bash tools/build.sh --test   # macOS / Linux
```

## Docs

- [Harness Design & Benchmarks](docs/HARNESS.md): how it works and full benchmark results
- [Usage](docs/USAGE.md): CLI flags, tools, TUI shortcuts, slash commands, JSON mode
- [Configuration](docs/CONFIGURATION.md): settings, providers, permissions, hooks, memory, skills
- [Architecture & Core SDK](docs/ARCHITECTURE.md): layout, design, embedding `clippi_core`
- [Development & Releasing](docs/RELEASING.md): build flags, packaging, CI, release checklist

## Safety & License

Clippi runs shell commands with your user permissions and sends context to the
selected provider. Start in `ask` mode to review actions. See
[SECURITY.md](SECURITY.md), [LICENSE](LICENSE) (MIT), and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
