# Harness Design & Benchmarks

Clippi is a standalone, native C++23 coding agent for Windows, macOS, and Linux
built around a zero-STL arena runtime (~1.56 MB on Windows, **16.7 MB peak RSS /
3.2 MB private memory** per live session).

Its minimal model-facing loop (**a shell, editable working context, and a usage
meter**) draws on [*Freehand: The Bitter Lesson Comes to Agent
Harnesses*](https://arxiv.org/abs/2612.02442) (Zeng et al., 2026; reference
Python implementation: [microsoft/FreeHand](https://github.com/microsoft/FreeHand)),
combined with Clippi's own systems engineering: native OS sandboxing on all
three platforms, multiplexed persistent shells, SHA-256 cache-preserving context
files with out-of-band reasoning replay, four wire protocols, and first-class
Windows support.

## Core harness primitives

| Primitive | Clippi implementation |
| --- | --- |
| Minimal, non-prescriptive prompt | Short `prompts/system.md` (~10 lines) describing only available tools and mechanics; no rigid step-by-step workflow. |
| Shell as the primary actuator | `shell` (Git Bash on Windows with PowerShell fallback, `/bin/bash -lc` on macOS/Linux) with model-controlled `timeout_ms` (default 120,000 ms, up to 3,600,000 ms; `0` disables timeout) and non-blocking return when detached daemons inherit stdio. Large output keeps the tail (2,000 lines / 50 KiB) and spills the full log to `<session>/shell-<hex>.log`. |
| Long-lived / overlapped shell work | `persistent_shell` manages up to 8 piped cross-turn sessions (`start`, `write`, `read`, `wait_any`, `kill`, `list`) with a 256 KiB ring buffer per session, `until` substring wake triggers, and multi-session multiplexing. |
| Model-editable working context | `FreehandContextExtension` (`src/app/freehand_context.{h,cpp}`) materializes `<session>/context.json` (or `/tmp/clippi-context-<hex>.json` under `--no-session`) with read-only per-message `idx`, `tokens`, `prefix_tokens`, and `cached` metadata plus `[context.json applied: ...]` prefix-preservation feedback on edit. Switching models or providers can replace older shell outputs with local file references. |
| Live usage meter | A one-line `[meter]` footer appended to the last tool result of each turn reporting turn number, context fill (`tokens/window (%)`), per-turn cache hit rate, cumulative tokens/cache/output, and elapsed time. |

## Switching models or providers

Before the first request to a different model or provider, Clippi keeps the
newest 8,000 estimated tokens of successful shell output, including the whole
result crossing that boundary. Older text outputs of at least 1 KiB can be
replaced with byte ranges in a single `shell-*.log` file per handoff. Errors,
user answers, images and tool call IDs stay in place. If there is no shell
tool or the file cannot be saved, the outputs stay inline.

Each reference includes a ready-to-run command for the configured shell.
Bash (including Git Bash) uses `dd if='path' bs=1 skip=1024 count=512 2>/dev/null`
to read just 512 bytes at offset 1024. PowerShell seeks to the byte offset
with a binary reader and writes the requested bytes to standard output.
The last line (`tail -n 1 "$path"` in Bash) is a JSON index
of `tool_call_id`, `offset` and `bytes` for each original result.
The transcript stays intact. Subsequent turns reuse the references without a
summarization request. Under `--no-session`, Clippi removes the handoff files
when the session closes.

## What we learned in practice

Building and benchmarking a Freehand harness surfaced a few engineering details
that matter a lot for real-world reliability and cost:

1. **Preserve prompt caching when `context.json` is untouched.**
   Clippi hashes the JSON it writes (`SHA-256`). If the model does not modify
   `context.json`, the harness skips reloading and sends the exact in-memory
   turn history verbatim, preserving provider prefix caches (`88.1%` cache hit
   rate across the 89-task TB2 sweep). Encrypted reasoning blocks (`Content::Signature`)
   are stored out-of-band behind stable `sig_<id>` placeholders so edits to
   other turns do not corrupt thinking replay.

2. **Editable `context.json` gives vision for free.**
   Because `context.json` supports image entries, frontier models autonomously
   attached local PNG/JPEG files via `shell` to solve visual Terminal-Bench 2.0
   tasks (`chess-best-move`, `code-from-image`, `path-tracing`) with zero
   dedicated image-reading tool.

3. **Explicit `persistent_shell` exit contracts prevent subtle daemon bugs.**
   Early TB2 runs failed 3 daemon tasks (`kv-store-grpc`, `pypi-server`,
   `install-windows-3.11`) because the model started long-lived services inside
   `persistent_shell`, verified them, and exited, and Clippi's cleanup killed
   every active `persistent_shell` child on shutdown. Making the exit lifecycle
   explicit in `prompts/system.md` and the `persistent_shell` tool description
   (instructing the model to detach persistent daemons via `shell` with
   `nohup`/`setsid` and redirected stdio) eliminated the bug without adding
   cross-platform daemon-tracking scaffolding.

4. **Model-controlled `timeout_ms` with a safe 120s default.**
   Letting the model set `timeout_ms` per call (up to 3,600,000 ms, or `0` for
   no timeout) prevents arbitrary cutoffs on long builds and tests, while a
   120,000 ms default when omitted prevents stalled commands from hanging a
   trial indefinitely. Combined with non-blocking POSIX child exit detection
   (so detached background daemons that inherit stdout/stderr pipes do not hang
   `shell`), this recovered 10+ tasks on Terminal-Bench 2.1 (`v0.6.4`).

5. **OS sandboxing fits cleanly underneath a minimal tool surface.**
   Because every file and network action funnels through `shell` /
   `persistent_shell`, enforcing Seatbelt (`sandbox-exec`) on macOS, Landlock +
   `no_new_privs` on Linux, and restricted tokens + hardened Job Objects on
   Windows requires no per-tool policy duplication (`--permission-mode yolo`
   bypasses the sandbox for container benchmarks).

## Live session footprint

Measured locally on Windows x86_64 by running the exact same non-interactive
repo-inspection prompt (*"List the subdirectories under `src/` and read
`src/app/freehand_context.h`. In 2 sentences, summarize the layout and what
`FreehandContextExtension` tracks."*) inside a Win32 Job Object. Main-process
peaks come from `GetProcessMemoryInfo` (`PeakWorkingSetSize` and
`PeakPagefileUsage`), tree private commit comes from `PeakJobMemoryUsed`, and
tree RSS is sampled across all job PIDs every 25 ms:

| CLI | Binary size | Main peak RSS | Main private | Tree peak RSS | Tree private | Max procs |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Clippi 0.5.0** | **1.56 MB** | **16.7 MB** | **3.2 MB** | **25.1 MB** | **5.8 MB** | **2** |
| Codex CLI 0.173.0 | 377.14 MB | 133.9 MB | 68.9 MB | 421.0 MB | 380.4 MB | 16 |
| GitHub Copilot CLI 1.0.122 | 200.06 MB | 272.5 MB | 221.0 MB | 279.9 MB | 263.5 MB | 5 |

- **8–16× lower main-process RSS** and **45–65× lower process-tree private
  memory** per active session than Codex CLI and GitHub Copilot CLI.
- **Binary size** counts the main executable only (`clippi.exe` statically links
  both the MSVC CRT and libcurl 8.11.1 with no companion binaries; Codex also
  ships companion `codex-code-mode-host.exe` and `codex-exec-server.exe`).
- **Release archives (`v0.5.0`):** `689 KB` (`Darwin-arm64.tar.gz`), `829 KB`
  (`Windows-x86_64.zip`), `892 KB` (`Linux-x86_64.tar.gz`).
- **CLI startup (`--help`, median of 10 warm runs):** Clippi `19.8 ms` (`7.6 MB`
  RSS) vs. Codex `35.7 ms` (`15.5 MB`), Copilot `120.4 ms` (`62.7 MB`), Claude
  Code `2.1.335` `122.2 ms` (`92.9 MB`; `402.47 MB` binary).
- Verify Clippi's peak RSS on any run with `CLIPPI_PRINT_MEM=1`.

## Terminal-Bench 2.1 results

Evaluated on `v0.6.4` (`9fbd111`, static musl Linux binary,
`--no-session --permission-mode yolo`) with
`deepseek-ai/DeepSeek-V4.1-Flash` (`effort=high`, DeepInfra) via Harbor
(`k=1`, concurrency 4, 88.42M input tokens at 97.6% cache hit, 2.76M output
tokens, $1.80 total on the 87-task HF subset, 0 harness crashes):

| Harness | Pass rate | Cost / trial | Cost / pass | Tokens / trial | Calls / trial | Agent time / trial |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Clippi** | **86.2%** *(75/87; 87.2% verified)* | **$0.0207** | **$0.0240** | **1.05M** | **25.7** *(med 18)* | **530.9s** *(med 239s)* |
| `copilot-cli` | 78.2% *(68.0/87)* | $0.0298 | $0.0382 | 1.54M | 28.8 | 512.6s |
| `grok-build` | 78.2% *(68.0/87)* | $0.0353 | $0.0452 | 1.80M | 33.6 | 626.2s |
| `kimi-code` | 78.2% *(68.0/87)* | $0.0356 | $0.0455 | 1.98M | 29.4 | 549.9s |
| `openhands-sdk` | 77.4% *(67.3/87)* | $0.0302 | $0.0390 | 1.60M | 31.1 | 526.1s |
| `cline` | 76.6% *(66.7/87)* | $0.0313 | $0.0408 | 1.69M | 31.7 | 481.1s |

*Notes:* Comparison rows come from the
[HF Harness Leaderboard](https://huggingface.co/spaces/harness-hub/harness-leaderboard)
(`DeepSeek-V4.1-Flash`, high effort), which excludes `qemu-startup` and
`qemu-alpine-ssh` (upstream QEMU image fails without KVM). Across all 89
upstream tasks Clippi scored 75/89 (84.3%, 90.48M input tokens, $1.84). HF
averages 3 attempts across 87 tasks on HF cloud infra, whereas Clippi's row is a
single `k=1` pass on local Docker + DeepInfra. Of the 12 non-passing trials in
the 87-task subset, 3 exited early on transient upstream HTTP timeouts
(`Timeout was reached`), 1 hit a verifier timeout (`pytorch-model-recovery`),
and 6 hit the container agent timeout.

## DeepSWE v1.1 results

Evaluated on `v0.6.4` (`9fbd111`, static musl Linux binary,
`--permission-mode yolo`) with `deepseek-ai/DeepSeek-V4.1-Flash`
(`effort=high`, DeepInfra) via Harbor (`k=1`, concurrency 4, 1,400.73M input
tokens at 99.3% cache hit, 12.35M output tokens, $11.31 at HF's CoreWeave rate
card, 0 timeouts or harness crashes, 7h 35m wall time) on the exact 111-task HF
subset with kernel-enforced offline egress isolation (`router.huggingface.co`
SNI allowlist during agent runs, `deny-all` during separate-container
verification):

| Harness | Pass rate | Cost / trial | Cost / pass | Tokens / trial | Calls / trial | Agent time / trial |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `deepseek-harness` | 69.1% *(76.7/111)* | $0.1254 | $0.1815 | 18.60M | 142.3 | 1589.0s |
| **Clippi** | **66.7%** *(74/111)* | **$0.1019** | **$0.1529** | **12.73M** | **111.5** *(med 106)* | **847.3s** *(med 783s)* |
| `grok-build` | 65.8% *(73.0/111)* | $0.1061 | $0.1613 | 15.09M | 127.8 | 1253.0s |
| `openhands-sdk` | 65.8% *(73.0/111)* | $0.1122 | $0.1707 | 13.52M | 140.0 | 1056.0s |
| `codex` | 65.5% *(72.7/111)* | $0.0927 | $0.1417 | 13.55M | 135.8 | 1131.0s |
| `mini-swe-agent` | 65.5% *(72.7/111)* | $0.1359 | $0.2076 | 19.50M | 148.7 | 1816.0s |

*Notes:* Comparison rows come from the
[HF Harness Leaderboard](https://huggingface.co/spaces/harness-hub/harness-leaderboard)
(`DeepSeek-V4.1-Flash`, high effort, `k=3`), which excludes
`helm-unified-manifest-stream` and `vulture-persistent-analysis-cache` (113
upstream tasks -> 111). Clippi's cost uses HF's CoreWeave list rates ($0.13/M
uncached, $0.002/M cached, $0.59/M output; $17.67 total at DeepInfra list
prices). Only 1 of 111 trials hit an exception (`aiomonitor-task-snapshots-diff`,
transient upstream `Transferred a partial file`). Across both HF leaderboard
benchmarks (Terminal-Bench 2.1 + DeepSWE v1.1), Clippi's macro average is
**76.4%** vs. HF leaders `grok-build` (72.0%), `openhands-sdk` (71.6%), and
`deepseek-harness` (71.5%).

## Terminal-Bench 2.0 results

Evaluated with `openai/gpt-6.1-terra` (`effort=medium`) using a static musl
Linux build of Clippi (`--no-session --permission-mode yolo`) driven by Harbor.

### Full 89-task sweep

| Metric | Result |
| --- | --- |
| Overall pass rate | **72 / 89** (80.9%) |
| Scorable pass rate | **72 / 85** (84.7%) |
| Harness timeouts / crashes | **0** |
| Total input tokens (cache hit) | **11.60M** (`88.1%` cached) |
| Total output tokens | **304.9k** |
| Total API cost (89-task run) | **$3.42** |

*Notes:* 4 of the 89 tasks failed outside the harness: 2 provider safety blocks
(`break-filter-js-from-html`, `vulnerable-secret`) and 2 upstream Debian
`bullseye-security` 404 errors in task verifier scripts (`qemu-alpine-ssh`,
`qemu-startup`). The initial 89-task run scored 70/89 before the
`persistent_shell` exit-lifecycle clarification (`f5abd48`), which recovered 2
of the 3 affected daemon tasks (`kv-store-grpc`, `pypi-server`) on retest. An
audit of all 13 remaining misses found 0 harness bugs (`12/13` peaked below
40k context).

### Head-to-head vs. Codex CLI (20 identical TB2 tasks)

Sliced to the exact same 20 Terminal-Bench 2.0 tasks under
`openai/gpt-6.1-terra` (`effort=medium`):

| Metric | Clippi | Codex CLI | Comparison |
| --- | ---: | ---: | --- |
| Pass rate | **17 / 20** (85%) | 17 / 20 (85%) | Exact tie (same 17 passes, same 3 misses) |
| Input tokens | **2.22M** | 10.29M | **4.6× fewer** |
| Uncached input tokens | **301k** | 536k | **44% fewer** |
| Output tokens | **48.3k** | 79.4k | **39% fewer** |
| Est. API cost | **$0.71** | $1.55 | **2.2× cheaper** |
| Container setup time | **34s** | 3,085s | **91× faster** |
| Task execution time | **2,615s** | 2,768s | **5.5% faster** |
| Total wall time | **2,650s** | 5,853s | **2.2× faster** |
