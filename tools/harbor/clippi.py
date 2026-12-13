"""Clippi coding agent adapter for Harbor.

Installs the static Linux x86_64 Clippi release binary via ``install.sh`` and
runs it headlessly with native incremental ATIF v1.6 trajectory export
(``--trajectory /logs/agent/trajectory.json``).
"""

from __future__ import annotations

import json
import shlex
import uuid
from typing import Any, Literal, override

from pydantic import Field

from harbor.agents.agent_auth_resolution import (
    ModelConnectionSpec,
    ProviderAccess,
    require_api_key_for_default_endpoint,
)
from harbor.agents.capabilities import AgentCapabilities
from harbor.agents.installed.base import BaseInstalledAgent, with_prompt_template
from harbor.agents.options import InstalledAgentOptions
from harbor.environments.base import BaseEnvironment
from harbor.models.agent.context import AgentContext
from harbor.models.model_api_format import ModelApiFormat
from harbor.models.trajectories import Trajectory
from harbor.models.trial.paths import EnvironmentPaths

_CLIPPI_PERMISSION_MODE_CHOICES = ("ask", "auto", "yolo")
_CLIPPI_REASONING_EFFORT_CHOICES = (
    "none",
    "low",
    "medium",
    "high",
    "xhigh",
    "max",
    "ultra",
)
_CLIPPI_ALL_EFFORTS = ["low", "medium", "high", "xhigh", "max", "ultra"]

_API_FORMAT_TO_CLIPPI_WIRE: dict[ModelApiFormat, str] = {
    ModelApiFormat.OPENAI_CHAT_COMPLETIONS: "openai-completions",
    ModelApiFormat.OPENAI_RESPONSES: "openai-responses",
    ModelApiFormat.ANTHROPIC_MESSAGES: "anthropic-messages",
    ModelApiFormat.GOOGLE_GENERATE_CONTENT: "google-gemini",
}

_HARBOR_TO_CLIPPI_BUILTIN_PROVIDER: dict[str, str] = {
    "openrouter": "openrouter",
    "openai": "openai",
    "openai-responses": "openai",
    "anthropic": "anthropic",
    "gemini": "google",
    "google": "google",
    "deepseek": "deepseek",
    "groq": "groq",
    "xai": "xai",
    "mistral": "mistral",
    "together": "together",
    "together_ai": "together",
    "fireworks": "fireworks",
    "fireworks_ai": "fireworks",
    "deepinfra": "deepinfra",
    "cerebras": "cerebras",
    "perplexity": "perplexity",
    "ollama": "ollama",
    "lmstudio": "lmstudio",
}


class ClippiOptions(InstalledAgentOptions):
    reasoning_effort: (
        Literal["none", "low", "medium", "high", "xhigh", "max", "ultra"] | None
    ) = Field(default=None, description="Model reasoning effort passed via --effort.")
    permission_mode: Literal["ask", "auto", "yolo"] = Field(
        default="yolo", description="Permission mode passed via --permission-mode."
    )
    max_turns: int = Field(
        default=0,
        ge=0,
        le=100000,
        description="Maximum agent turns passed via --max-turns (0 = unlimited).",
    )
    context_window: int | None = Field(
        default=None,
        ge=1,
        description="Model context window tokens written into Clippi's provider config.",
    )
    max_tokens: int | None = Field(
        default=None,
        ge=1,
        description="Model max output tokens written into Clippi's provider config.",
    )
    supports_vision: bool | None = Field(
        default=None,
        description="Whether the route model accepts image inputs (vision: true/false).",
    )


class Clippi(BaseInstalledAgent):
    """Clippi native C++23 Freehand coding agent."""

    capabilities = AgentCapabilities(
        base_url=True,
        reasoning_effort=True,
        atif=True,
        skills=True,
    )

    @classmethod
    @override
    def check_model_credentials(cls, connection, *, kwargs, env, explicit_env=None):
        require_api_key_for_default_endpoint(connection, cls.name())

    MODEL_CONNECTION = ModelConnectionSpec(
        inject_default_base_url=True,
        base_url_destination_names={"default": None},
        default_provider="openrouter",
        agent_provider_access=ProviderAccess(
            api_key_candidate_names=[
                "CLIPPI_API_KEY",
                "OPENROUTER_API_KEY",
                "OPENAI_API_KEY",
                "ANTHROPIC_API_KEY",
                "GEMINI_API_KEY",
            ],
            base_url_candidate_names=["CLIPPI_BASE_URL"],
        ),
        api_key_destination_names={"default": "CLIPPI_API_KEY"},
        supported_api_formats=[
            ModelApiFormat.OPENAI_CHAT_COMPLETIONS,
            ModelApiFormat.OPENAI_RESPONSES,
            ModelApiFormat.ANTHROPIC_MESSAGES,
            ModelApiFormat.GOOGLE_GENERATE_CONTENT,
        ],
        default_api_format_by_provider={
            "openai": ModelApiFormat.OPENAI_RESPONSES,
            "openai-responses": ModelApiFormat.OPENAI_RESPONSES,
            "anthropic": ModelApiFormat.ANTHROPIC_MESSAGES,
            "gemini": ModelApiFormat.GOOGLE_GENERATE_CONTENT,
            "openrouter": ModelApiFormat.OPENAI_RESPONSES,
            "default": ModelApiFormat.OPENAI_CHAT_COMPLETIONS,
        },
    )

    _INSTALL_SCRIPT_URL = (
        "https://raw.githubusercontent.com/rodrigonso/clippi/main/tools/install/install.sh"
    )
    _OUTPUT_FILENAME = "clippi.jsonl"
    _TRAJECTORY_FILENAME = "trajectory.json"
    _PATH_EXPORT = 'export PATH="$HOME/.local/bin:$PATH"'

    options_model = ClippiOptions
    options: ClippiOptions

    @staticmethod
    @override
    def name() -> str:
        return "clippi"

    @override
    def get_version_command(self) -> str | None:
        return f"{self._PATH_EXPORT}; clippi --version"

    def _execution_model_name(self) -> str:
        model_name = self.model_name
        if not model_name:
            raise ValueError("Model name is required")
        if self.skip_model_parsing:
            return model_name
        return self._parse_model_name(model_name)[1]

    def _resolved_provider_id(self) -> str:
        access = self.model_connection
        if access.user_supplied_base_url or access.candidate_base_url:
            return "harbor"
        builtin = _HARBOR_TO_CLIPPI_BUILTIN_PROVIDER.get(access.provider or "")
        if builtin:
            return builtin
        raise ValueError(
            f"Clippi requires a base_url for provider '{access.provider}'. "
            "Pass --base-url or set CLIPPI_BASE_URL."
        )

    def _build_settings(self) -> dict[str, Any]:
        model_id = self._execution_model_name()
        access = self.model_connection
        provider_id = self._resolved_provider_id()
        api_format = access.model_api_format or ModelApiFormat.OPENAI_CHAT_COMPLETIONS
        wire_api = _API_FORMAT_TO_CLIPPI_WIRE.get(api_format)
        if not wire_api:
            raise ValueError(
                f"Clippi does not support API format '{api_format}'."
            )

        model_entry: dict[str, Any] = {
            "id": model_id,
            "reasoning": True,
            "efforts": list(_CLIPPI_ALL_EFFORTS),
        }
        if self.options.context_window is not None:
            model_entry["contextWindow"] = self.options.context_window
        if self.options.max_tokens is not None:
            model_entry["maxTokens"] = self.options.max_tokens
        if self.options.supports_vision is not None:
            model_entry["vision"] = self.options.supports_vision

        provider_cfg: dict[str, Any] = {
            "api": wire_api,
            "defaultModel": model_id,
            "models": [model_entry],
        }
        if provider_id == "harbor":
            provider_cfg["name"] = "Harbor"
        if access.candidate_base_url:
            provider_cfg["baseUrl"] = access.candidate_base_url
        if access.api_key:
            provider_cfg["auth"] = "api-key"
            provider_cfg["apiKey"] = {"env": "CLIPPI_API_KEY"}
        else:
            provider_cfg["auth"] = "none"

        settings: dict[str, Any] = {
            "provider": provider_id,
            "model": model_id,
            "memory": False,
            "permissionMode": self.options.permission_mode,
            "turnLimit": {
                "enabled": self.options.max_turns > 0,
                "maxTurns": self.options.max_turns,
            },
            "providers": {provider_id: provider_cfg},
        }
        if self.options.reasoning_effort is not None:
            settings["effort"] = self.options.reasoning_effort
        return settings

    def _build_register_skills_command(self) -> str | None:
        if not self.skills_dir:
            return None
        source = shlex.quote(self.skills_dir)
        return (
            f"if [ -d {source} ]; then "
            'mkdir -p "$HOME/.clippi/skills" && '
            f'cp -R {source}/. "$HOME/.clippi/skills/"; '
            "fi"
        )

    @override
    async def install(self, environment: BaseEnvironment) -> None:
        if await self.is_requested_version_installed(environment):
            return
        await self.ensure_system_dependencies(
            environment,
            ("curl", "bash", "ca_certificates", "tar", "coreutils"),
        )
        env: dict[str, str] = {}
        if self._version:
            env["CLIPPI_INSTALL_VERSION"] = self._version.lstrip("v")
        await self.exec_as_agent(
            environment,
            command=(
                "set -euo pipefail; "
                f"curl -fsSL {self._INSTALL_SCRIPT_URL} | sh && "
                f"{self._PATH_EXPORT} && "
                "clippi --version"
            ),
            env=env or None,
        )

    @override
    async def configure(self, environment: BaseEnvironment) -> None:
        settings = self._build_settings()
        remote_path = f"/tmp/harbor-clippi-settings-{uuid.uuid4().hex}.json"
        await self._upload_config_text(
            environment,
            content=json.dumps(settings, indent=2) + "\n",
            remote_path=remote_path,
            filename="settings.json",
        )
        await self.exec_as_agent(
            environment,
            command=(
                'mkdir -p "$HOME/.clippi" && '
                f'mv {shlex.quote(remote_path)} "$HOME/.clippi/settings.json" && '
                'chmod 600 "$HOME/.clippi/settings.json"'
            ),
        )
        if skills_cmd := self._build_register_skills_command():
            await self.exec_as_agent(environment, command=skills_cmd)

    @override
    @with_prompt_template
    async def run(
        self,
        instruction: str,
        environment: BaseEnvironment,
        context: AgentContext,
    ) -> None:
        model_id = self._execution_model_name()
        provider_id = self._resolved_provider_id()
        access = self.model_connection
        env = {
            **self.resolve_env_vars(),
            **access.env,
            "NO_COLOR": "1",
        }

        trajectory_path = (
            EnvironmentPaths.agent_dir / self._TRAJECTORY_FILENAME
        ).as_posix()
        output_path = (EnvironmentPaths.agent_dir / self._OUTPUT_FILENAME).as_posix()
        prompt_path = f"/tmp/harbor-clippi-prompt-{uuid.uuid4().hex}.txt"

        await self._upload_config_text(
            environment,
            content=instruction,
            remote_path=prompt_path,
            filename="prompt.txt",
        )

        cmd_parts = [
            "clippi",
            "--provider",
            shlex.quote(provider_id),
            "-m",
            shlex.quote(model_id),
            "--permission-mode",
            shlex.quote(self.options.permission_mode),
            "--max-turns",
            str(self.options.max_turns),
            "--no-session",
            "--no-memory",
            "--mode",
            "json",
            "--trajectory",
            shlex.quote(trajectory_path),
            "-p",
            shlex.quote(f"@{prompt_path}"),
        ]
        if self.options.reasoning_effort is not None:
            cmd_parts.extend(["--effort", shlex.quote(self.options.reasoning_effort)])

        try:
            await self.exec_as_agent(
                environment,
                command=(
                    f"{self._PATH_EXPORT}; "
                    f"{' '.join(cmd_parts)} < /dev/null | "
                    f"tee {shlex.quote(output_path)}"
                ),
                env=env,
            )
        finally:
            try:
                await self.exec_as_agent(
                    environment,
                    command=f"rm -f {shlex.quote(prompt_path)}",
                )
            except Exception:
                self.logger.debug("Could not remove temporary prompt file", exc_info=True)

    @override
    def populate_context_post_run(self, context: AgentContext) -> None:
        trajectory_path = self.logs_dir / self._TRAJECTORY_FILENAME
        if not trajectory_path.exists():
            return
        try:
            trajectory = Trajectory.model_validate_json(
                trajectory_path.read_text(encoding="utf-8")
            )
        except Exception:
            self.logger.exception("Failed to validate Clippi ATIF trajectory")
            return

        metrics = trajectory.final_metrics
        if metrics is None:
            return
        if metrics.total_prompt_tokens is not None:
            context.n_input_tokens = metrics.total_prompt_tokens
        if metrics.total_cached_tokens is not None:
            context.n_cache_tokens = metrics.total_cached_tokens
        if metrics.total_completion_tokens is not None:
            context.n_output_tokens = metrics.total_completion_tokens
        if metrics.total_cost_usd is not None:
            context.cost_usd = metrics.total_cost_usd
