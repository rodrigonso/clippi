"""Unit tests for the Clippi Harbor adapter (runs with or without Harbor installed)."""

from __future__ import annotations

import asyncio
import importlib.util
import json
import logging
import sys
import tempfile
import types
import unittest
from contextlib import contextmanager
from dataclasses import dataclass, field
from enum import StrEnum
from pathlib import Path, PurePosixPath
from typing import Any, Iterator
from unittest import mock


def _install_harbor_stubs() -> None:
    """Install lightweight Harbor stubs when harbor is not installed locally."""
    if importlib.util.find_spec("harbor") is not None:
        return

    def _pkg(name: str) -> types.ModuleType:
        mod = types.ModuleType(name)
        sys.modules[name] = mod
        return mod

    if importlib.util.find_spec("pydantic") is None:
        pydantic = _pkg("pydantic")

        def Field(default: Any = None, **_: Any) -> Any:
            return default

        pydantic.Field = Field

    for name in [
        "harbor",
        "harbor.agents",
        "harbor.agents.agent_auth_resolution",
        "harbor.agents.capabilities",
        "harbor.agents.installed",
        "harbor.agents.installed.base",
        "harbor.agents.options",
        "harbor.environments",
        "harbor.environments.base",
        "harbor.models",
        "harbor.models.agent",
        "harbor.models.agent.context",
        "harbor.models.model_api_format",
        "harbor.models.trajectories",
        "harbor.models.trial",
        "harbor.models.trial.paths",
    ]:
        _pkg(name)

    class ModelApiFormat(StrEnum):
        OPENAI_CHAT_COMPLETIONS = "openai_chat_completions"
        OPENAI_RESPONSES = "openai_responses"
        ANTHROPIC_MESSAGES = "anthropic_messages"
        GOOGLE_GENERATE_CONTENT = "google_generate_content"

    sys.modules["harbor.models.model_api_format"].ModelApiFormat = ModelApiFormat

    @dataclass(frozen=True)
    class ProviderAccess:
        api_key_candidate_names: list[str] = field(default_factory=list)
        base_url_candidate_names: list[str] = field(default_factory=list)

    @dataclass(frozen=True)
    class ModelConnectionSpec:
        inject_default_base_url: bool = False
        base_url_destination_names: dict[str, str | None] = field(default_factory=dict)
        default_provider: str | None = None
        agent_provider_access: ProviderAccess = field(default_factory=ProviderAccess)
        api_key_destination_names: dict[str, str] = field(default_factory=dict)
        supported_api_formats: list[ModelApiFormat] = field(default_factory=list)
        default_api_format_by_provider: dict[str, ModelApiFormat] = field(
            default_factory=dict
        )

    def require_api_key_for_default_endpoint(connection: Any, agent_name: str) -> None:
        return None

    auth_mod = sys.modules["harbor.agents.agent_auth_resolution"]
    auth_mod.ProviderAccess = ProviderAccess
    auth_mod.ModelConnectionSpec = ModelConnectionSpec
    auth_mod.require_api_key_for_default_endpoint = require_api_key_for_default_endpoint

    class AgentCapabilities:
        def __init__(self, **kwargs: Any) -> None:
            for k, v in kwargs.items():
                setattr(self, k, v)

    sys.modules["harbor.agents.capabilities"].AgentCapabilities = AgentCapabilities

    class InstalledAgentOptions:
        def __init__(self, **kwargs: Any) -> None:
            for cls in reversed(type(self).__mro__):
                for key, val in cls.__dict__.items():
                    if not key.startswith("_") and not callable(val):
                        setattr(self, key, val)
            for key, val in kwargs.items():
                setattr(self, key, val)

    sys.modules["harbor.agents.options"].InstalledAgentOptions = InstalledAgentOptions

    class BaseEnvironment:
        pass

    sys.modules["harbor.environments.base"].BaseEnvironment = BaseEnvironment

    @dataclass
    class AgentContext:
        n_input_tokens: int | None = None
        n_cache_tokens: int | None = None
        n_output_tokens: int | None = None
        cost_usd: float | None = None

    sys.modules["harbor.models.agent.context"].AgentContext = AgentContext

    class EnvironmentPaths:
        agent_dir = PurePosixPath("/logs/agent")

    sys.modules["harbor.models.trial.paths"].EnvironmentPaths = EnvironmentPaths

    @dataclass
    class FinalMetrics:
        total_prompt_tokens: int | None = None
        total_completion_tokens: int | None = None
        total_cached_tokens: int | None = None
        total_cost_usd: float | None = None
        total_steps: int | None = None

    @dataclass
    class Trajectory:
        schema_version: str
        session_id: str
        agent: dict[str, Any]
        steps: list[dict[str, Any]]
        final_metrics: FinalMetrics | None = None

        @classmethod
        def model_validate_json(cls, raw: str) -> "Trajectory":
            data = json.loads(raw)
            fm = data.get("final_metrics")
            return cls(
                schema_version=data["schema_version"],
                session_id=data["session_id"],
                agent=data["agent"],
                steps=data["steps"],
                final_metrics=FinalMetrics(
                    total_prompt_tokens=fm.get("total_prompt_tokens"),
                    total_completion_tokens=fm.get("total_completion_tokens"),
                    total_cached_tokens=fm.get("total_cached_tokens"),
                    total_cost_usd=fm.get("total_cost_usd"),
                    total_steps=fm.get("total_steps"),
                )
                if isinstance(fm, dict)
                else None,
            )

    sys.modules["harbor.models.trajectories"].Trajectory = Trajectory

    def with_prompt_template(fn: Any) -> Any:
        return fn

    class BaseInstalledAgent:
        def __init__(
            self,
            *,
            logs_dir: Path,
            model_name: str | None = None,
            version: str | None = None,
            skip_model_parsing: bool = False,
            skills_dir: str | None = None,
            model_connection: Any = None,
            **option_kwargs: Any,
        ) -> None:
            self.logs_dir = logs_dir
            self.model_name = model_name
            self._version = version
            self.skip_model_parsing = skip_model_parsing
            self.skills_dir = skills_dir
            self.model_connection = model_connection
            self.logger = logging.getLogger("test.clippi")
            self.options = self.options_model(**option_kwargs)

        def _parse_model_name(self, model_name: str) -> tuple[str | None, str]:
            if "/" in model_name:
                provider, rest = model_name.split("/", 1)
                return provider, rest
            return None, model_name

        def resolve_env_vars(self) -> dict[str, str]:
            return {}

    base_mod = sys.modules["harbor.agents.installed.base"]
    base_mod.BaseInstalledAgent = BaseInstalledAgent
    base_mod.with_prompt_template = with_prompt_template


_install_harbor_stubs()

from harbor.models.agent.context import AgentContext  # noqa: E402
from harbor.models.model_api_format import ModelApiFormat  # noqa: E402

_ADAPTER_PATH = Path(__file__).with_name("clippi.py")
_SPEC = importlib.util.spec_from_file_location("clippi_harbor_adapter", _ADAPTER_PATH)
assert _SPEC and _SPEC.loader
_MOD = importlib.util.module_from_spec(_SPEC)
sys.modules[_SPEC.name] = _MOD
_SPEC.loader.exec_module(_MOD)
Clippi = _MOD.Clippi


@dataclass
class _FakeConnection:
    provider: str | None
    candidate_base_url: str | None
    user_supplied_base_url: str | None
    model_api_format: ModelApiFormat | None
    api_key: str | None
    env: dict[str, str]


@contextmanager
def _with_connection(agent: Any, conn: _FakeConnection) -> Iterator[None]:
    if isinstance(getattr(type(agent), "model_connection", None), property):
        with mock.patch.object(
            type(agent), "model_connection", new_callable=mock.PropertyMock, return_value=conn
        ):
            yield
    else:
        agent.model_connection = conn
        yield


class ClippiHarborAdapterTest(unittest.TestCase):
    def test_settings_for_hf_metering_proxy(self) -> None:
        conn = _FakeConnection(
            provider="huggingface",
            candidate_base_url="http://127.0.0.1:41234/v1",
            user_supplied_base_url="http://127.0.0.1:41234/v1",
            model_api_format=ModelApiFormat.OPENAI_CHAT_COMPLETIONS,
            api_key="hf_test_token",
            env={"CLIPPI_API_KEY": "hf_test_token"},
        )
        with tempfile.TemporaryDirectory() as tmp:
            agent = Clippi(
                logs_dir=Path(tmp),
                model_name="huggingface/zai-org/GLM-5.3-Flash:zai-org",
                base_url="http://127.0.0.1:41234/v1",
                model_api_format=ModelApiFormat.OPENAI_CHAT_COMPLETIONS,
                reasoning_effort="high",
                context_window=1048576,
                max_tokens=131072,
                supports_vision=True,
                max_turns=0,
            )
            with _with_connection(agent, conn):
                settings = agent._build_settings()

        self.assertEqual(settings["provider"], "harbor")
        self.assertEqual(settings["model"], "zai-org/GLM-5.3-Flash:zai-org")
        self.assertEqual(settings["effort"], "high")
        self.assertEqual(settings["memory"], False)
        self.assertEqual(settings["permissionMode"], "yolo")
        self.assertEqual(settings["turnLimit"], {"enabled": False, "maxTurns": 0})
        prov = settings["providers"]["harbor"]
        self.assertEqual(prov["api"], "openai-completions")
        self.assertEqual(prov["baseUrl"], "http://127.0.0.1:41234/v1")
        self.assertEqual(prov["auth"], "api-key")
        self.assertEqual(prov["apiKey"], {"env": "CLIPPI_API_KEY"})
        model_entry = prov["models"][0]
        self.assertEqual(model_entry["id"], "zai-org/GLM-5.3-Flash:zai-org")
        self.assertEqual(model_entry["contextWindow"], 1048576)
        self.assertEqual(model_entry["maxTokens"], 131072)
        self.assertEqual(model_entry["vision"], True)
        self.assertIn("high", model_entry["efforts"])

    def test_builtin_provider_without_base_url(self) -> None:
        conn = _FakeConnection(
            provider="anthropic",
            candidate_base_url=None,
            user_supplied_base_url=None,
            model_api_format=ModelApiFormat.ANTHROPIC_MESSAGES,
            api_key="sk-ant-test",
            env={"CLIPPI_API_KEY": "sk-ant-test"},
        )
        with tempfile.TemporaryDirectory() as tmp:
            agent = Clippi(
                logs_dir=Path(tmp),
                model_name="anthropic/claude-sonnet-4-6",
            )
            with _with_connection(agent, conn):
                settings = agent._build_settings()

        self.assertEqual(settings["provider"], "anthropic")
        self.assertEqual(settings["model"], "claude-sonnet-4-6")
        prov = settings["providers"]["anthropic"]
        self.assertEqual(prov["api"], "anthropic-messages")
        self.assertNotIn("baseUrl", prov)

    def test_run_command_and_populate_context(self) -> None:
        conn = _FakeConnection(
            provider="openai",
            candidate_base_url="http://127.0.0.1:8080/v1",
            user_supplied_base_url="http://127.0.0.1:8080/v1",
            model_api_format=ModelApiFormat.OPENAI_RESPONSES,
            api_key="sk-test",
            env={"CLIPPI_API_KEY": "sk-test"},
        )
        uploaded: list[tuple[str, str]] = []
        commands: list[tuple[str, dict[str, str] | None]] = []

        with tempfile.TemporaryDirectory() as tmp:
            logs_dir = Path(tmp)
            agent = Clippi(
                logs_dir=logs_dir,
                model_name="openai/gpt-5.4",
                base_url="http://127.0.0.1:8080/v1",
                model_api_format=ModelApiFormat.OPENAI_RESPONSES,
                reasoning_effort="medium",
            )

            async def fake_upload(_env: Any, *, content: str, remote_path: str, filename: str) -> None:
                uploaded.append((filename, content))

            async def fake_exec(_env: Any, *, command: str, env: dict[str, str] | None = None) -> None:
                commands.append((command, env))

            agent._upload_config_text = fake_upload  # type: ignore[method-assign]
            agent.exec_as_agent = fake_exec  # type: ignore[method-assign]

            ctx = AgentContext()
            with _with_connection(agent, conn):
                asyncio.run(agent.run("Fix the bug", environment=object(), context=ctx))

            self.assertEqual(uploaded[0], ("prompt.txt", "Fix the bug"))
            run_cmd, run_env = commands[0]
            self.assertIn("--provider harbor", run_cmd)
            self.assertIn("-m gpt-5.4", run_cmd)
            self.assertIn("--permission-mode yolo", run_cmd)
            self.assertIn("--max-turns 0", run_cmd)
            self.assertIn("--no-session", run_cmd)
            self.assertIn("--no-memory", run_cmd)
            self.assertIn("--mode json", run_cmd)
            self.assertIn("--trajectory /logs/agent/trajectory.json", run_cmd)
            self.assertIn("--effort medium", run_cmd)
            self.assertIn("-p @/tmp/harbor-clippi-prompt-", run_cmd)
            assert run_env is not None
            self.assertEqual(run_env["CLIPPI_API_KEY"], "sk-test")

            (logs_dir / "trajectory.json").write_text(
                json.dumps(
                    {
                        "schema_version": "ATIF-v1.6",
                        "session_id": "sess-1",
                        "agent": {
                            "name": "clippi",
                            "version": "0.6.10",
                            "model_name": "gpt-5.4",
                        },
                        "steps": [
                            {"step_id": 1, "source": "user", "message": "Fix the bug"}
                        ],
                        "final_metrics": {
                            "total_prompt_tokens": 1200,
                            "total_completion_tokens": 300,
                            "total_cached_tokens": 800,
                            "total_steps": 1,
                        },
                    }
                ),
                encoding="utf-8",
            )
            agent.populate_context_post_run(ctx)
            self.assertEqual(ctx.n_input_tokens, 1200)
            self.assertEqual(ctx.n_cache_tokens, 800)
            self.assertEqual(ctx.n_output_tokens, 300)


if __name__ == "__main__":
    unittest.main()
