#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(_WIN32)
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "app/settings.h"
#include "base/arena.h"
#include "base/config_file.h"
#include "base/str.h"
#include "check.h"

void TestSettings() {
  Arena a = ArenaCreate();
#if defined(_WIN32)
  const char* dir = "clippi_settings_test";
  const char* path = "clippi_settings_test/settings.json";
#else
  const char* tmp = getenv("TMPDIR");
  if (!tmp || tmp[0] != '/') tmp = "/tmp";
  StrBuf dirBuf = StrBuf_Make(&a, 128);
  StrBuf_AppendCStr(&dirBuf, tmp);
  if (dirBuf.Length && dirBuf.Data[dirBuf.Length - 1] != '/')
    StrBuf_AppendChar(&dirBuf, '/');
  StrBuf_AppendCStr(&dirBuf, "clippi_settings_test_");
  StrBuf_AppendI64(&dirBuf, (i64)getpid());
  const char* dir = StrBuf_CStr(&dirBuf);
  StrBuf pathBuf = StrBuf_Make(&a, dirBuf.Length + 16);
  StrBuf_Append(&pathBuf, StrBuf_View(&dirBuf));
  StrBuf_AppendCStr(&pathBuf, "/settings.json");
  const char* path = StrBuf_CStr(&pathBuf);
#endif
  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif

  AppSettings loaded = {};
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Missing);

  CHECK(ConfigFile_WriteAtomic(&a, SV(path), SVL("{bad")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(&a, SV(path), SVL("{\"provider\":\"anthropic\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path), SVL("{\"model\":\"anthropic/claude-sonnet-4-5\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Success);
  CHECK_ALL(loaded.Provider.Length == 0,
            StrView_EqCStr(loaded.Model, "anthropic/claude-sonnet-4-5"));

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"model\":\"custom/m\",\"providers\":{\"custom\":{\"api\":\"openai-completions\","
          "\"baseUrl\":\"http://127.0.0.1:8080/v1\",\"apiKey\":\"sk-plaintext\"}}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"model\":\"custom/m\",\"providers\":{\"custom\":{\"api\":\"openai-completions\","
          "\"baseUrl\":\"http://127.0.0.1:8080/v1\",\"env\":[\"CUSTOM_KEY\"]}}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Success);
  CHECK(StrView_Contains(loaded.ProvidersJson, "\"custom\""));
  CHECK(AppSettings_Save(&a, SV(path), &loaded));
  AppSettings roundTripProviders = {};
  CHECK(AppSettings_Load(&a, SV(path), &roundTripProviders) == AppSettingsLoadResult::Success);
  CHECK(StrView_Contains(roundTripProviders.ProvidersJson, "http://127.0.0.1:8080/v1"));

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"legacy\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(loaded.DefaultTrust == DefaultProjectTrust::Ask,
            loaded.Profile.Effort == ModelEffort::None,
            loaded.Profile.ContextWindow == 0, loaded.Theme == TuiThemeMode::Auto,
            loaded.PermissionMode == AgentPermissionMode::Auto,
            !loaded.PermissionReviewerModels.Count,
            !loaded.YoloAcknowledged, loaded.ModelHandoff, loaded.NetworkOnApproval);

  CHECK_ALL(loaded.Retry.Enabled,
            loaded.Retry.MaxRetries == AGENT_RETRY_DEFAULT_MAX_RETRIES,
            loaded.Retry.BaseDelayMs == AGENT_RETRY_DEFAULT_BASE_DELAY_MS,
            loaded.Retry.MaxDelayMs == AGENT_RETRY_DEFAULT_MAX_DELAY_MS);

  CHECK_ALL(loaded.TurnLimit.Enabled,
            loaded.TurnLimit.MaxTurns == AGENT_TURN_LIMIT_DEFAULT_MAX_TURNS);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"legacy\",\"modelHandoff\":\"off\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"m\",\"networkOnApproval\":\"no\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Malformed);

  const char* invalidReviewers[] = {"\"m\"", "null", "[]", "{\"openrouter\":\"\"}",
                                    "{\"openrouter\":42}", "{\"\":\"m\"}"};
  for (u32 i = 0; i < sizeof(invalidReviewers) / sizeof(invalidReviewers[0]);
       i++) {
    StrBuf content = StrBuf_Make(&a, 160);
    StrBuf_AppendCStr(
        &content,
        "{\"provider\":\"openrouter\",\"model\":\"chat\","
        "\"permissionReviewerModels\":");
    StrBuf_AppendCStr(&content, invalidReviewers[i]);
    StrBuf_AppendChar(&content, '}');
    CHECK(ConfigFile_WriteAtomic(&a, SV(path), StrBuf_View(&content)));
    CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
          AppSettingsLoadResult::Malformed);
  }

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"openrouter\",\"model\":\"chat\","
          "\"permissionReviewerModel\":\"jev-latest\",\"permissionReviewerThreshold\":0.95,"
          "\"permissionReviewerModels\":{\"openrouter\":\"jev-latest\"}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Success);
  CHECK(!loaded.PermissionReviewerModels.Count);
  CHECK(AppSettings_Save(&a, SV(path), &loaded));
  StrView retired = {};
  CHECK(ConfigFile_ReadAll(&a, SV(path), &retired) == ConfigFileReadResult::Success);
  CHECK_ALL(!StrView_Contains(retired, "permissionReviewer"), !StrView_Contains(retired, "jev"));

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"openrouter\",\"model\":\"chat\","
          "\"permissionReviewerModels\":{\"openrouter\":\"openai/gpt-6-luna\","
          "\"openai-codex\":\"gpt-6-luna\"},"
          "\"permissionMode\":\"ask\",\"yoloAcknowledged\":true,"
          "\"defaultProjectTrust\":\"never\",\"effort\":\"high\","
          "\"contextWindow\":1000000,\"theme\":\"light\","
          "\"memory\":false,\"networkOnApproval\":false,\"dreamModel\":\"cheap-model\",\"cacheIdleMinutes\":0,"
          "\"retry\":{\"enabled\":false,"
          "\"maxRetries\":5,\"baseDelayMs\":250,\"maxDelayMs\":3000},"
          "\"turnLimit\":{\"enabled\":false,\"maxTurns\":42},"
          "\"skills\":[\"skills/a\"],\"promptTemplates\":[\"prompts/a\"]}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK(AppSettings_Save(&a, SV(path), &loaded));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(StrView_EqCStr(ProviderModelChoice_Find(&loaded.PermissionReviewerModels,
                                                    SVL("openrouter")),
                           "openai/gpt-6-luna"),
            StrView_EqCStr(ProviderModelChoice_Find(&loaded.PermissionReviewerModels,
                                                    SVL("openai-codex")),
                           "gpt-6-luna"),
            !ProviderModelChoice_Find(&loaded.PermissionReviewerModels, SVL("other")).Length,
            StrView_EqCStr(loaded.Provider, "openrouter"),
            StrView_EqCStr(loaded.Model, "chat"),
            loaded.PermissionMode == AgentPermissionMode::Ask,
            loaded.YoloAcknowledged, loaded.Theme == TuiThemeMode::Light, !loaded.Memory,
            !loaded.NetworkOnApproval,
            StrView_EqCStr(loaded.DreamModel, "cheap-model"),
            loaded.HasCacheIdleMinutes, loaded.CacheIdleMinutes == 0,
            loaded.DefaultTrust == DefaultProjectTrust::Never,
            loaded.Profile.Effort == ModelEffort::High,
            loaded.Profile.ContextWindow == 1000000);
  CHECK_ALL(!loaded.Retry.Enabled, loaded.Retry.MaxRetries == 5,
            loaded.Retry.BaseDelayMs == 250, loaded.Retry.MaxDelayMs == 3000,
            !loaded.TurnLimit.Enabled, loaded.TurnLimit.MaxTurns == 42,
            loaded.Skills.Count == 1, loaded.PromptTemplates.Count == 1);
  CHECK_ALL(StrView_EqCStr(loaded.Skills.Data[0], "skills/a"),
            StrView_EqCStr(loaded.PromptTemplates.Data[0], "prompts/a"));

  const char* badIdle[] = {"-1", "1441", "2.5", "\"10\""};
  for (const char* value : badIdle) {
    StrBuf json = StrBuf_Make(&a, 96);
    StrBuf_AppendCStr(&json, "{\"provider\":\"openrouter\",\"model\":\"m\",\"cacheIdleMinutes\":");
    StrBuf_AppendCStr(&json, value);
    StrBuf_AppendChar(&json, '}');
    CHECK(ConfigFile_WriteAtomic(&a, SV(path), StrBuf_View(&json)));
    CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Malformed);
  }

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"effort\":\"extreme\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"legacy\","
          "\"retry\":{\"maxRetries\":0}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(loaded.Retry.Enabled, loaded.Retry.MaxRetries == 0,
            loaded.Retry.BaseDelayMs == AGENT_RETRY_DEFAULT_BASE_DELAY_MS,
            loaded.Retry.MaxDelayMs == AGENT_RETRY_DEFAULT_MAX_DELAY_MS);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"legacy\","
          "\"retry\":{\"enabled\":false,\"baseDelayMs\":500,"
          "\"maxDelayMs\":1500}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(!loaded.Retry.Enabled,
            loaded.Retry.MaxRetries == AGENT_RETRY_DEFAULT_MAX_RETRIES,
            loaded.Retry.BaseDelayMs == 500, loaded.Retry.MaxDelayMs == 1500);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\",\"retry\":true}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"retry\":{\"maxRetries\":-1}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"retry\":{\"maxRetries\":1.5}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"retry\":{\"enabled\":\"yes\"}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"retry\":{\"baseDelayMs\":0}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"legacy\","
          "\"turnLimit\":{\"maxTurns\":0}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(loaded.TurnLimit.Enabled, loaded.TurnLimit.MaxTurns == 0,
            !AgentTurnLimitPolicy_IsValid(&loaded.TurnLimit));

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"legacy\","
          "\"turnLimit\":{\"enabled\":false}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK_ALL(!loaded.TurnLimit.Enabled,
            loaded.TurnLimit.MaxTurns == AGENT_TURN_LIMIT_DEFAULT_MAX_TURNS);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\",\"turnLimit\":7}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"turnLimit\":{\"maxTurns\":-1}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"turnLimit\":{\"maxTurns\":2.5}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"turnLimit\":{\"enabled\":1}}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"contextWindow\":1.5}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"defaultProjectTrust\":\"sometimes\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"theme\":\"neon\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"theme\":false}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"permissionMode\":\"always\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);
  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"permissionMode\":true}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);
  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"permissionReviewerModels\":\"\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);
  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"bad\","
          "\"yoloAcknowledged\":\"yes\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Malformed);

  CHECK(ConfigFile_WriteAtomic(
      &a, SV(path),
      SVL("{\"provider\":\"anthropic\",\"model\":\"legacy\","
          "\"theme\":\"dark\"}")));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) ==
        AppSettingsLoadResult::Success);
  CHECK(loaded.Theme == TuiThemeMode::Dark);

  AppSettings saved = {};
  saved.Provider = SVL("anthropic");
  saved.Model = SVL("claude-\"test\"");
  saved.DefaultTrust = DefaultProjectTrust::Always;
  saved.Profile.Effort = ModelEffort::High;
  saved.Profile.ContextWindow = 1000000;
  saved.Retry.Enabled = true;
  saved.Retry.MaxRetries = 5;
  saved.Retry.BaseDelayMs = 250;
  saved.Retry.MaxDelayMs = 3000;
  saved.TurnLimit.Enabled = true;
  saved.TurnLimit.MaxTurns = 42;
  saved.PermissionMode = AgentPermissionMode::Yolo;
  saved.PermissionReviewerModels =
      ProviderModelChoice_Set(&a, nullptr, SVL("openrouter"), SVL("openai/gpt-6-luna"));
  saved.YoloAcknowledged = true;
  CHECK(AppSettings_Save(&a, SV(path), &saved));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Success);
  CHECK_ALL(StrView_Eq(loaded.Provider, saved.Provider),
            StrView_Eq(loaded.Model, saved.Model),
            loaded.DefaultTrust == DefaultProjectTrust::Always,
            loaded.Profile.Effort == ModelEffort::High,
            loaded.Profile.ContextWindow == 1000000,
            loaded.Theme == TuiThemeMode::Auto);
  CHECK_ALL(loaded.Retry.Enabled, loaded.Retry.MaxRetries == 5,
            loaded.Retry.BaseDelayMs == 250, loaded.Retry.MaxDelayMs == 3000);
  CHECK_ALL(loaded.TurnLimit.Enabled, loaded.TurnLimit.MaxTurns == 42);
  CHECK_ALL(loaded.PermissionMode == AgentPermissionMode::Yolo,
            StrView_EqCStr(ProviderModelChoice_Find(&loaded.PermissionReviewerModels,
                                                    SVL("openrouter")),
                           "openai/gpt-6-luna"),
            loaded.YoloAcknowledged);

  saved.Theme = TuiThemeMode::Light;
  CHECK(AppSettings_Save(&a, SV(path), &saved));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Success);
  CHECK(loaded.Theme == TuiThemeMode::Light);
  saved.Theme = TuiThemeMode::Auto;

  AppSettings zeroed = saved;
  zeroed.Retry = AgentRetryPolicy{};
  zeroed.TurnLimit = AgentTurnLimitPolicy{};
  CHECK(AppSettings_Save(&a, SV(path), &zeroed));
  CHECK(AppSettings_Load(&a, SV(path), &loaded) == AppSettingsLoadResult::Success);
  CHECK_ALL(!loaded.Retry.Enabled, loaded.Retry.MaxRetries == 0,
            loaded.Retry.BaseDelayMs == AGENT_RETRY_DEFAULT_BASE_DELAY_MS,
            loaded.Retry.MaxDelayMs == AGENT_RETRY_DEFAULT_MAX_DELAY_MS);
  CHECK_ALL(!loaded.TurnLimit.Enabled, loaded.TurnLimit.MaxTurns == 0);

#if !defined(_WIN32)
  struct stat st = {};
  CHECK(stat(path, &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
#endif

  CHECK_ALL(!AppSettings_Save(&a, SV(dir), &saved),
            AppSettings_Load(&a, SV(dir), &loaded) ==
                AppSettingsLoadResult::ReadFailure);

  remove(path);
#if defined(_WIN32)
  _rmdir(dir);
#else
  rmdir(dir);
#endif
  ArenaRelease(&a);
}
