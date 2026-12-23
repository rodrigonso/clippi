<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/clippi-dark.png">
    <img src="docs/assets/clippi-light.png" alt="Clippi, a pixel-art paper clip with big eyes" width="110">
  </picture>
</p>

<h1 align="center">Clippi</h1>

<p align="center">A tiny, native C++23 coding agent for Windows, macOS, and Linux with a shell-first harness, OS sandboxing, and zero-runtime footprint.</p>

No C++ standard library, no JavaScript or Python runtime: a single native
binary that peaks at **16.7 MB RSS** (**3.2 MB** private memory) during a live
TLS + tool-calling session. Its minimal agent loop (a shell, editable working
context, and a per-turn usage meter) draws on
[*Freehand*](https://arxiv.org/abs/2612.02442) and pairs it with native OS
sandboxing, multiplexed persistent shells, four wire protocols, and first-class
Windows, macOS, and Linux support.

> [!NOTE]
> Public alpha: release builds are unsigned previews.

## Highlights

- **Single native binary:** ~1.5 MB executable with no runtime or companion
  daemons.
- **Minimal shell-first toolset:** `shell` (Git Bash on Windows with PowerShell
  fallback, `/bin/bash -lc` on macOS/Linux, model-controlled `timeout_ms` with a
  120s default), `persistent_shell` (cross-turn piped sessions), and `ask_user`,
  executed in parallel per turn.
- **Self-editable context & `[meter]`:** per-turn usage footer plus editable
  `context.json` so the model can prune history or attach images without
  breaking prompt caches when left untouched.
- **OS shell sandboxing:** Seatbelt on macOS, Landlock + `no_new_privs` on
  Linux, restricted tokens + hardened Job Objects on Windows
  (`--permission-mode yolo` bypasses).
- **Multi-provider, four wire protocols:** OpenAI, Anthropic, Gemini,
  OpenRouter, ChatGPT OAuth, Ollama, LM Studio, DeepSeek, DeepInfra, Groq, xAI,
  Mistral, Together, Fireworks, Cerebras, Perplexity, `models.dev` catalog sync,
  and custom endpoints, with OS keychain storage, secret scrubbing, and
  cross-wire thinking replay.
- **TUI, headless JSON, sessions & SDK:** full-screen TUI, `--mode json` NDJSON
  stream, branchable JSONL sessions, `AGENTS.md`, skills, hooks, per-repo
  `/dream` memory, and a dependency-free `clippi_core` SDK.

## Benchmarks

### Terminal-Bench 2.1

Evaluated on `v0.6.4` with `deepseek-ai/DeepSeek-V4.1-Flash` (`effort=high`,
DeepInfra) via Harbor (`k=1`, **0** harness crashes, **$1.80** total, **97.6%**
prompt cache hit) on the same 87-task subset scored by the
[HF Harness Leaderboard](https://huggingface.co/spaces/harness-hub/harness-leaderboard)
(`k=3`):

| Harness | Pass rate | Cost / trial | Cost / pass | Tokens / trial | Calls / trial | Agent time / trial |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Clippi** | **86.2%** *(75/87)* | **$0.0207** | **$0.0240** | **1.05M** | **25.7** | **530.9s** |
| `copilot-cli` | 78.2% *(68.0/87)* | $0.0298 | $0.0382 | 1.54M | 28.8 | 512.6s |
| `grok-build` | 78.2% *(68.0/87)* | $0.0353 | $0.0452 | 1.80M | 33.6 | 626.2s |
| `kimi-code` | 78.2% *(68.0/87)* | $0.0356 | $0.0455 | 1.98M | 29.4 | 549.9s |
| `openhands-sdk` | 77.4% *(67.3/87)* | $0.0302 | $0.0390 | 1.60M | 31.1 | 526.1s |
| `cline` | 76.6% *(66.7/87)* | $0.0313 | $0.0408 | 1.69M | 31.7 | 481.1s |

*Methodology note:* HF excludes `qemu-startup` and `qemu-alpine-ssh` (KVM
requirement); across all 89 upstream tasks Clippi scored 75/89 (84.3%, $1.84).
Clippi's row is a single `k=1` pass on local Docker + DeepInfra, while HF rows
average 3 attempts on HF cloud infrastructure.

### DeepSWE v1.1

Evaluated on `v0.6.4` with `deepseek-ai/DeepSeek-V4.1-Flash` (`effort=high`,
DeepInfra) via Harbor (`k=1`, **0** timeouts or harness crashes, **99.3%**
prompt cache hit, **$11.31** at HF's CoreWeave rate card) on the exact 111-task
HF subset with kernel-enforced offline egress isolation (`router.huggingface.co`
allowlist during agent runs, `deny-all` during verification):

| Harness | Pass rate | Cost / trial | Cost / pass | Tokens / trial | Calls / trial | Agent time / trial |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `deepseek-harness` | 69.1% *(76.7/111)* | $0.1254 | $0.1815 | 18.60M | 142.3 | 1589.0s |
| **Clippi** | **66.7%** *(74/111)* | **$0.1019** | **$0.1529** | **12.73M** | **111.5** | **847.3s** |
| `grok-build` | 65.8% *(73.0/111)* | $0.1061 | $0.1613 | 15.09M | 127.8 | 1253.0s |
| `openhands-sdk` | 65.8% *(73.0/111)* | $0.1122 | $0.1707 | 13.52M | 140.0 | 1056.0s |
| `codex` | 65.5% *(72.7/111)* | $0.0927 | $0.1417 | 13.55M | 135.8 | 1131.0s |
| `mini-swe-agent` | 65.5% *(72.7/111)* | $0.1359 | $0.2076 | 19.50M | 148.7 | 1816.0s |

*Methodology note:* HF excludes `helm-unified-manifest-stream` and
`vulture-persistent-analysis-cache` (113 upstream tasks -> 111). Clippi's cost
is priced at HF's CoreWeave list rates ($0.13/M uncached, $0.002/M cached,
$0.59/M output; $17.67 at DeepInfra list prices). Combined macro average across
both HF benchmarks (Terminal-Bench 2.1 + DeepSWE v1.1): **Clippi 76.4%** vs. HF
leaders `grok-build` (72.0%), `openhands-sdk` (71.6%), and `deepseek-harness`
(71.5%).

### Live session footprint (Windows x86_64)

Single non-interactive tool-calling session on the same repo-inspection prompt
(Win32 `PeakWorkingSetSize` / `PeakPagefileUsage` and Job Object process-tree
peaks):

| CLI | Binary size | Main peak RSS | Main private | Tree peak RSS | Tree private | Max procs |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Clippi 0.5.0** | **1.56 MB** | **16.7 MB** | **3.2 MB** | **25.1 MB** | **5.8 MB** | **2** |
| Codex CLI 0.173.0 | 377.14 MB | 133.9 MB | 68.9 MB | 421.0 MB | 380.4 MB | 16 |
| GitHub Copilot CLI 1.0.122 | 200.06 MB | 272.5 MB | 221.0 MB | 279.9 MB | 263.5 MB | 5 |

Compressed `v0.5.0` release archives: **689 KB** (macOS arm64), **829 KB**
(Windows x86_64), **892 KB** (Linux x86_64). Verify peak RSS on any run with
`CLIPPI_PRINT_MEM=1`.

See [Harness Design & Benchmarks](docs/HARNESS.md) for architecture notes and
full benchmark breakdowns.

## Install

**Windows 10+** (PowerShell):

```powershell
irm https://raw.githubusercontent.com/rodrigonso/clippi/main/tools/install/install.ps1 | iex
```

**macOS 15+ / Linux**:

```sh
curl -fsSL https://raw.githubusercontent.com/rodrigonso/clippi/main/tools/install/install.sh | sh
```

Upgrade with `clippi upgrade`. Settings, credentials, and sessions live in
`~/.clippi`.

## Quick start

```sh
cd path/to/your/project
clippi --permission-mode ask          # /auth to sign in, /model to pick a model
clippi -p "explain the build system"  # single prompt
clippi --continue                     # resume latest session here
clippi --mode json -p "list TODOs"    # NDJSON event stream
```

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

- [Harness Design & Benchmarks](docs/HARNESS.md): architecture primitives, design inspiration, Terminal-Bench 2.0 & 2.1 results
- [Usage](docs/USAGE.md): CLI flags, tools, TUI shortcuts, slash commands, JSON mode
- [Configuration](docs/CONFIGURATION.md): settings, providers, permissions, hooks, memory, skills
- [Architecture & Core SDK](docs/ARCHITECTURE.md): layout, design, embedding `clippi_core`
- [Development & Releasing](docs/RELEASING.md): build flags, packaging, CI, release checklist

## Safety & License

Clippi runs shell commands with your user permissions and sends context to the
selected provider. Start in `ask` mode to review actions. See
[SECURITY.md](SECURITY.md), [LICENSE](LICENSE) (MIT), and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
