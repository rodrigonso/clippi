# Clippi Harbor Adapter

`clippi.py` implements Harbor's `BaseInstalledAgent` for Clippi using:

- Static Linux `x86_64` musl release binaries via `tools/install/install.sh` (`CLIPPI_INSTALL_VERSION` supported)
- Native incremental ATIF v1.6 export via `--trajectory /logs/agent/trajectory.json`
- All four wire protocols (`openai-completions`, `openai-responses`, `anthropic-messages`, `google-gemini`)
- Full benchmark configuration (`base_url`, `reasoning_effort`, `context_window`, `max_tokens`, `supports_vision`, `max_turns=0`, `skills`)

## Local usage with Harbor

```sh
harbor run \
  --agent-import-path tools.harbor.clippi:Clippi \
  --model openai/gpt-5.4 \
  --ak reasoning_effort=high \
  --dataset terminal-bench@2.0
```

Against a custom OpenAI-compatible router / HF metering proxy:

```sh
harbor run \
  --agent-import-path tools.harbor.clippi:Clippi \
  --model huggingface/zai-org/GLM-5.3-Flash:zai-org \
  --base-url http://127.0.0.1:41234/v1 \
  --ak context_window=1048576 \
  --ak max_tokens=131072 \
  --ak supports_vision=true \
  --ak reasoning_effort=high \
  --dataset terminal-bench@2.0
```

## Upstreaming to Harbor & HF Harness Leaderboard

1. Publish a Clippi release tag (`vX.Y.Z` >= `v0.6.10` containing `--trajectory`) so `install.sh` serves the static Linux `x86_64` archive with ATIF support.
2. Copy `tools/harbor/clippi.py` to `laude-institute/harbor` at `src/harbor/agents/installed/clippi.py`, add `CLIPPI = "clippi"` to `AgentName`, and register it in Harbor's agent factory.
3. Smoke-test one task with `harbor run` and confirm `/logs/agent/trajectory.json` passes Harbor's Pydantic ATIF validator and `atif-scan`.
4. Submit Clippi to `harness-hub/harness-leaderboard` with the pinned release version and model-limit kwargs (`context_window`, `max_tokens`, `supports_vision`, `reasoning_effort`).
