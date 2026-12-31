#include <stdio.h>
#include <stdlib.h>

#if defined(_WIN32)
#include <direct.h>
#else
#include <unistd.h>
#endif

#include "base/arena.h"
#include "base/str.h"
#include "check.h"
#include "json/json.h"
#include "llm/catalog.h"

namespace {

void TestBuiltinsAndLookup() {
  Arena a = ArenaCreate();
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);

  CHECK(catalog.Providers.Count >= 10);
  const ProviderEntry* openrouter = Catalog_FindProvider(&catalog, SVL("openrouter"));
  const ProviderEntry* openai = Catalog_FindProvider(&catalog, SVL("openai"));
  const ProviderEntry* codex = Catalog_FindProvider(&catalog, SVL("openai-codex"));
  const ProviderEntry* anthropic = Catalog_FindProvider(&catalog, SVL("anthropic"));
  const ProviderEntry* google = Catalog_FindProvider(&catalog, SVL("google"));
  const ProviderEntry* ollama = Catalog_FindProvider(&catalog, SVL("ollama"));
  CHECK_ALL(openrouter != nullptr, openai != nullptr, codex != nullptr,
            anthropic != nullptr, google != nullptr, ollama != nullptr);
  if (openrouter && openai && codex && anthropic && google && ollama) {
    CHECK_ALL(openrouter->Api == WireApi::OpenAIResponses,
              openai->Api == WireApi::OpenAIResponses,
              codex->Api == WireApi::OpenAIResponses,
              anthropic->Api == WireApi::AnthropicMessages,
              google->Api == WireApi::GoogleGemini,
              ollama->Api == WireApi::OpenAICompletions,
              ollama->AuthKind == ProviderAuthKind::None, ollama->Local,
              codex->AuthKind == ProviderAuthKind::OAuthChatGpt,
              openrouter->AuthKind == ProviderAuthKind::ApiKey,
              openai->DefaultModel.Length > 0, anthropic->DefaultModel.Length > 0);
  }
  ArenaRelease(&a);
}

void TestSplitAndResolve() {
  Arena a = ArenaCreate();
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);

  StrView provider = {};
  StrView modelId = {};
  CHECK(Catalog_SplitModelRef(&catalog, SVL("anthropic/claude-sonnet-4-5"),
                              &provider, &modelId));
  CHECK_ALL(StrView_EqCStr(provider, "anthropic"),
            StrView_EqCStr(modelId, "claude-sonnet-4-5"));

  CHECK(Catalog_SplitModelRef(&catalog, SVL("openrouter/openai/gpt-5.4"),
                              &provider, &modelId));
  CHECK_ALL(StrView_EqCStr(provider, "openrouter"),
            StrView_EqCStr(modelId, "openai/gpt-5.4"));

  CHECK(!Catalog_SplitModelRef(&catalog, SVL("unknown-vendor/model-x"),
                               &provider, &modelId));
  CHECK(!Catalog_SplitModelRef(&catalog, SVL("bare-model"), &provider, &modelId));

  const ProviderEntry* resolvedProvider = nullptr;
  Model resolvedModel = {};
  CHECK(Catalog_ResolveModel(&catalog, &a, {}, SVL("anthropic/claude-sonnet-4-5"),
                             &resolvedProvider, &resolvedModel));
  CHECK_ALL(resolvedProvider != nullptr,
            StrView_EqCStr(resolvedProvider->Id, "anthropic"),
            StrView_EqCStr(resolvedModel.Provider, "anthropic"),
            StrView_EqCStr(resolvedModel.Id, "claude-sonnet-4-5"),
            resolvedModel.Api == WireApi::AnthropicMessages,
            resolvedModel.ContextWindow > 0);

  CHECK(Catalog_ResolveModel(&catalog, &a, SVL("openrouter"), SVL("openai/gpt-5.4"),
                             &resolvedProvider, &resolvedModel));
  CHECK_ALL(StrView_EqCStr(resolvedProvider->Id, "openrouter"),
            StrView_EqCStr(resolvedModel.Id, "openai/gpt-5.4"));

  CHECK(!Catalog_ResolveModel(&catalog, &a, SVL("no-such-provider"), SVL("m"),
                              &resolvedProvider, &resolvedModel));

  const char* hosted[] = {"together", "fireworks", "deepinfra", "cerebras",
                          "perplexity"};
  for (const char* id : hosted) {
    CHECK(Catalog_ResolveModel(&catalog, &a, SV(id), {}, &resolvedProvider,
                               &resolvedModel));
    CHECK_ALL(StrView_EqCStr(resolvedModel.Provider, id),
              resolvedModel.Id.Length > 0, resolvedModel.ContextWindow > 0,
              resolvedModel.Api == WireApi::OpenAICompletions);
  }

  CHECK(Catalog_SplitModelRef(&catalog, SVL("perplexity/glm-5.3"), &provider,
                              &modelId));
  CHECK_ALL(StrView_EqCStr(provider, "perplexity"),
            StrView_EqCStr(modelId, "perplexity/glm-5.3"));
  CHECK(Catalog_SplitModelRef(&catalog, SVL("perplexity/perplexity/glm-5.3"),
                              &provider, &modelId));
  CHECK(StrView_EqCStr(modelId, "perplexity/glm-5.3"));
  ArenaRelease(&a);
}

void TestModelsDevOverlay() {
  Arena a = ArenaCreate();
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);

  StrView json = SVL(
      "{"
      "  \"acme\": {"
      "    \"id\": \"acme\","
      "    \"name\": \"Acme AI\","
      "    \"api\": \"https://api.acme.example/v1\","
      "    \"npm\": \"@ai-sdk/openai-compatible\","
      "    \"env\": [\"ACME_API_KEY\"],"
      "    \"models\": {"
      "      \"acme-coder\": {"
      "        \"id\": \"acme-coder\","
      "        \"name\": \"Acme Coder\","
      "        \"tool_call\": true,"
      "        \"reasoning\": true,"
      "        \"modalities\": {\"input\": [\"text\", \"image\"]},"
      "        \"limit\": {\"context\": 256000, \"output\": 16384}"
      "      },"
      "      \"acme-embed\": {"
      "        \"id\": \"acme-embed\","
      "        \"name\": \"Acme Embed\","
      "        \"tool_call\": false,"
      "        \"limit\": {\"context\": 8192, \"output\": 0}"
      "      }"
      "    }"
      "  }"
      "}");
  CHECK(Catalog_LoadModelsDevJson(&catalog, json));
  const ProviderEntry* acme = Catalog_FindProvider(&catalog, SVL("acme"));
  CHECK(acme != nullptr);
  if (acme) {
    CHECK_ALL(StrView_EqCStr(acme->Name, "Acme AI"),
              acme->Api == WireApi::OpenAICompletions,
              StrView_EqCStr(acme->BaseUrl, "https://api.acme.example/v1"),
              acme->EnvVarCount == 1, StrView_EqCStr(acme->EnvVars[0], "ACME_API_KEY"));
    const Model* coder = Catalog_FindModelInProvider(acme, SVL("acme-coder"));
    const Model* embed = Catalog_FindModelInProvider(acme, SVL("acme-embed"));
    CHECK_ALL(coder != nullptr, embed == nullptr);
    if (coder) {
      CHECK_ALL(coder->ContextWindow == 256000, coder->MaxTokens == 16384,
                coder->Reasoning);
    }
  }
  CHECK(!Catalog_LoadModelsDevJson(&catalog, SVL("not json")));
  ArenaRelease(&a);
}

void TestSettingsProvidersAndValidation() {
  Arena a = ArenaCreate();
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);

  StrBuf err = StrBuf_Make(&a, 128);
  JsonValue* badKey = Json_Parse(
      &a, SVL("{\"myprov\":{\"api\":\"openai-completions\","
              "\"baseUrl\":\"http://127.0.0.1:8080/v1\",\"apiKey\":\"sk-inline\"}}"));
  CHECK(badKey != nullptr);
  CHECK(!Catalog_LoadSettingsProviders(&catalog, badKey, &err));
  CHECK(StrView_Contains(StrBuf_View(&err), "apiKey"));

  StrBuf_Clear(&err);
  JsonValue* good = Json_Parse(
      &a, SVL("{"
              "  \"vllm\": {"
              "    \"name\": \"Local vLLM\","
              "    \"api\": \"openai-completions\","
              "    \"baseUrl\": \"http://127.0.0.1:8000/v1\","
              "    \"auth\": \"none\","
              "    \"headers\": {\"X-Tenant\": \"dev\"},"
              "    \"defaultModel\": \"qwen-32b\","
              "    \"models\": ["
              "      {\"id\": \"qwen-32b\", \"contextWindow\": 131072, \"maxTokens\": 8192, \"reasoning\": true}"
              "    ]"
              "  },"
              "  \"corp\": {"
              "    \"api\": \"anthropic-messages\","
              "    \"baseUrl\": \"https://gw.corp.example/v1\","
              "    \"apiKey\": {\"env\": \"CORP_ANTHROPIC_KEY\"}"
              "  }"
              "}"));
  CHECK(good != nullptr);
  CHECK(Catalog_LoadSettingsProviders(&catalog, good, &err));

  const ProviderEntry* vllm = Catalog_FindProvider(&catalog, SVL("vllm"));
  const ProviderEntry* corp = Catalog_FindProvider(&catalog, SVL("corp"));
  CHECK_ALL(vllm != nullptr, corp != nullptr);
  if (vllm) {
    CHECK_ALL(vllm->Configured, vllm->AuthKind == ProviderAuthKind::None,
              vllm->Api == WireApi::OpenAICompletions,
              StrView_EqCStr(vllm->DefaultModel, "qwen-32b"),
              vllm->Headers.Count == 1,
              StrView_EqCStr(vllm->Headers.Data[0].Name, "X-Tenant"),
              StrView_EqCStr(vllm->Headers.Data[0].Value, "dev"));
    const Model* qwen = Catalog_FindModelInProvider(vllm, SVL("qwen-32b"));
    CHECK_ALL(qwen != nullptr, qwen && qwen->ContextWindow == 131072,
              qwen && qwen->MaxTokens == 8192, qwen && qwen->Reasoning);
  }
  if (corp) {
    CHECK_ALL(corp->Api == WireApi::AnthropicMessages,
              corp->ApiKeyRef.Kind == KeyRefKind::Env,
              StrView_EqCStr(corp->ApiKeyRef.Name, "CORP_ANTHROPIC_KEY"));
  }

  CHECK_ALL(Catalog_IsLoopbackUrl(SVL("http://127.0.0.1:11434/v1")),
            Catalog_IsLoopbackUrl(SVL("http://localhost:1234/v1")),
            Catalog_IsLoopbackUrl(SVL("http://[::1]:8080/v1")),
            !Catalog_IsLoopbackUrl(SVL("https://api.openai.com/v1")),
            !Catalog_IsLoopbackUrl(SVL("http://localhost.evil.com/v1")));
  ArenaRelease(&a);
}

void TestProviderCacheRoundTrip() {
  Arena a = ArenaCreate();
  const char* root = "clippi_catalog_cache_test";
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);

  Model models[2] = {};
  models[0].Id = SVL("live-model-1");
  models[0].Name = SVL("Live Model 1");
  models[0].Provider = SVL("openai");
  models[0].Api = WireApi::OpenAIResponses;
  models[0].ContextWindow = 200000;
  models[0].MaxTokens = 16384;
  models[0].Reasoning = true;
  models[0].AdaptiveThinking = true;
  models[0].Vision = ModelVision::Supported;
  models[0].EffortMask = ModelEffort_Bit(ModelEffort::Low) | ModelEffort_Bit(ModelEffort::High);
  models[0].DefaultEffort = ModelEffort::High;

  models[1].Id = SVL("live-model-2");
  models[1].Name = SVL("Live Model 2");
  models[1].Provider = SVL("openai");
  models[1].Api = WireApi::OpenAIResponses;
  models[1].ContextWindow = 64000;
  models[1].MaxTokens = 4096;
  models[1].Vision = ModelVision::Unsupported;

  CHECK(Catalog_SaveProviderCache(SV(root), SVL("openai"), models, 2));

  Catalog reloaded = {};
  Catalog_Init(&reloaded, &a);
  Catalog_LoadCachedOverlays(&reloaded, SV(root));
  const ProviderEntry* openai = Catalog_FindProvider(&reloaded, SVL("openai"));
  CHECK(openai != nullptr);
  const Model* m1 = openai ? Catalog_FindModelInProvider(openai, SVL("live-model-1")) : nullptr;
  const Model* m2 = openai ? Catalog_FindModelInProvider(openai, SVL("live-model-2")) : nullptr;
  CHECK_ALL(m1 != nullptr, m2 != nullptr);
  if (m1) {
    CHECK_ALL(m1->ContextWindow == 200000, m1->MaxTokens == 16384, m1->Reasoning,
              m1->AdaptiveThinking,
              m1->Vision == ModelVision::Supported,
              m1->DefaultEffort == ModelEffort::High,
              (m1->EffortMask & ModelEffort_Bit(ModelEffort::Low)) != 0);
  }
  if (m2) {
    CHECK_ALL(m2->Vision == ModelVision::Unsupported, !Model_SupportsVision(m2));
  }

  StrView modelsDevJson = SVL(
      "{\"openrouter\":{\"models\":{"
      "\"minimax/minimax-m2.7\":{\"name\":\"MiniMax M2.7\",\"modalities\":{\"input\":[\"text\"]}},"
      "\"openai/gpt-5\":{\"name\":\"GPT-5\",\"modalities\":{\"input\":[\"text\",\"image\"]}}"
      "}}}");
  CHECK(Catalog_LoadModelsDevJson(&reloaded, modelsDevJson));
  const ProviderEntry* orProv = Catalog_FindProvider(&reloaded, SVL("openrouter"));
  const Model* mm = orProv ? Catalog_FindModelInProvider(orProv, SVL("minimax/minimax-m2.7")) : nullptr;
  const Model* gpt5 = orProv ? Catalog_FindModelInProvider(orProv, SVL("openai/gpt-5")) : nullptr;
  CHECK_ALL(mm != nullptr && mm->Vision == ModelVision::Unsupported && !Model_SupportsVision(mm),
            gpt5 != nullptr && gpt5->Vision == ModelVision::Supported && Model_SupportsVision(gpt5));

  const ProviderEntry* ds = Catalog_FindProvider(&reloaded, SVL("deepseek"));
  const Model* dsChat = ds ? Catalog_FindModelInProvider(ds, SVL("deepseek-chat")) : nullptr;
  CHECK(dsChat != nullptr && dsChat->Vision == ModelVision::Unsupported);

  remove("clippi_catalog_cache_test/models/openai.json");
#if defined(_WIN32)
  _rmdir("clippi_catalog_cache_test/models");
  _rmdir(root);
#else
  rmdir("clippi_catalog_cache_test/models");
  rmdir(root);
#endif
  ArenaRelease(&a);
}

void TestApplyLiveModelsPreservesCapabilitiesAndPrunes() {
  Arena a = ArenaCreate();
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);

  Model liveOpenAI[2] = {};
  liveOpenAI[0].Id = SVL("gpt-5.4");
  liveOpenAI[0].Name = SVL("gpt-5.4");
  liveOpenAI[0].Provider = SVL("openai");
  liveOpenAI[0].Api = WireApi::OpenAIResponses;

  liveOpenAI[1].Id = SVL("gpt-6-new");
  liveOpenAI[1].Name = SVL("GPT-6 New");
  liveOpenAI[1].Provider = SVL("openai");
  liveOpenAI[1].Api = WireApi::OpenAIResponses;
  liveOpenAI[1].ContextWindow = 500000;

  Catalog_ApplyLiveModels(&catalog, SVL("openai"), liveOpenAI, 2);

  CHECK_ALL(StrView_EqCStr(liveOpenAI[0].Name, "GPT-5.4"),
            liveOpenAI[0].ContextWindow == 1050000,
            liveOpenAI[0].MaxTokens == 128000,
            liveOpenAI[0].Reasoning,
            liveOpenAI[0].EffortMask != 0,
            liveOpenAI[0].DefaultEffort == ModelEffort::Medium,
            liveOpenAI[0].Vision == ModelVision::Supported);

  const ProviderEntry* openai = Catalog_FindProvider(&catalog, SVL("openai"));
  CHECK(openai != nullptr && openai->Models.Count == 2);
  if (openai) {
    CHECK_ALL(Catalog_FindModelInProvider(openai, SVL("gpt-5.4")) != nullptr,
              Catalog_FindModelInProvider(openai, SVL("gpt-6-new")) != nullptr,
              Catalog_FindModelInProvider(openai, SVL("gpt-4.1")) == nullptr);
  }

  StrBuf err = StrBuf_Make(&a, 128);
  JsonValue* customCfg = Json_Parse(
      &a, SVL("{\"vllm\":{\"api\":\"openai-completions\","
              "\"baseUrl\":\"http://127.0.0.1:8000/v1\",\"auth\":\"none\","
              "\"models\":[{\"id\":\"pinned-model\",\"contextWindow\":65536}]}}"));
  CHECK(customCfg != nullptr &&
        Catalog_LoadSettingsProviders(&catalog, customCfg, &err));

  Model liveVllm[2] = {};
  liveVllm[0].Id = SVL("pinned-model");
  liveVllm[0].Name = SVL("pinned-model");
  liveVllm[0].Provider = SVL("vllm");
  liveVllm[0].Api = WireApi::OpenAICompletions;
  liveVllm[0].ContextWindow = 32768;

  liveVllm[1].Id = SVL("served-model");
  liveVllm[1].Name = SVL("served-model");
  liveVllm[1].Provider = SVL("vllm");
  liveVllm[1].Api = WireApi::OpenAICompletions;

  Catalog_ApplyLiveModels(&catalog, SVL("vllm"), liveVllm, 2);
  const ProviderEntry* vllm = Catalog_FindProvider(&catalog, SVL("vllm"));
  CHECK(vllm != nullptr && vllm->Models.Count == 2);
  CHECK(liveVllm[0].ContextWindow == 65536);

  ArenaRelease(&a);
}

void TestCapabilityInferenceAndCustomProviderMaps() {
  Arena a = ArenaCreate();
  Catalog catalog = {};
  Catalog_Init(&catalog, &a);

  const ProviderEntry* prov = nullptr;
  Model manualClaude = {};
  CHECK(Catalog_ResolveModel(&catalog, &a, SVL("anthropic"),
                             SVL("claude-opus-5-5"), &prov, &manualClaude));
  CHECK_ALL(manualClaude.Reasoning, manualClaude.AdaptiveThinking,
            manualClaude.EffortMask == MODEL_EFFORT_THROUGH_MAX_MASK,
            manualClaude.DefaultEffort == ModelEffort::Medium,
            manualClaude.ContextWindow == 200000);

  Model manualO3 = {};
  CHECK(Catalog_ResolveModel(&catalog, &a, SVL("openai"), SVL("o3"), &prov,
                             &manualO3));
  CHECK_ALL(manualO3.Reasoning,
            manualO3.EffortMask == MODEL_EFFORT_STANDARD_MASK,
            manualO3.DefaultEffort == ModelEffort::Medium);

  StrView devJson = SVL(
      "{"
      "  \"anthropic\": {\"models\": {\"claude-opus-5-5\": {\"id\": \"claude-opus-5-5\", \"reasoning\": true}}},"
      "  \"deepseek\": {\"models\": {\"deepseek-reasoner\": {\"id\": \"deepseek-reasoner\", \"reasoning\": true}}}"
      "}");
  CHECK(Catalog_LoadModelsDevJson(&catalog, devJson));
  const ProviderEntry* anth = Catalog_FindProvider(&catalog, SVL("anthropic"));
  const Model* opus55 =
      anth ? Catalog_FindModelInProvider(anth, SVL("claude-opus-5-5")) : nullptr;
  CHECK_ALL(opus55 != nullptr, opus55 && opus55->AdaptiveThinking,
            opus55 && opus55->EffortMask == MODEL_EFFORT_THROUGH_MAX_MASK);

  const ProviderEntry* ds = Catalog_FindProvider(&catalog, SVL("deepseek"));
  const Model* dsReasoner =
      ds ? Catalog_FindModelInProvider(ds, SVL("deepseek-reasoner")) : nullptr;
  CHECK_ALL(dsReasoner != nullptr, dsReasoner && dsReasoner->Reasoning,
            dsReasoner && dsReasoner->EffortMask == 0);

  StrBuf err = StrBuf_Make(&a, 128);
  JsonValue* cfg = Json_Parse(
      &a, SVL("{"
              "  \"proxy-anth\": {"
              "    \"api\": \"anthropic-messages\","
              "    \"baseUrl\": \"https://proxy.example/v1\","
              "    \"models\": {"
              "      \"custom-claude\": {"
              "        \"efforts\": [\"low\", \"high\", \"max\"],"
              "        \"defaultEffort\": \"high\","
              "        \"adaptiveThinking\": true,"
              "        \"vision\": true"
              "      },"
              "      \"claude-opus-5-5\": {\"reasoning\": false}"
              "    }"
              "  },"
              "  \"proxy-list\": {"
              "    \"api\": \"anthropic-messages\","
              "    \"baseUrl\": \"https://proxy2.example/v1\","
              "    \"models\": [\"claude-sonnet-5-5\"]"
              "  }"
              "}"));
  CHECK(cfg != nullptr && Catalog_LoadSettingsProviders(&catalog, cfg, &err));

  const ProviderEntry* proxyAnth =
      Catalog_FindProvider(&catalog, SVL("proxy-anth"));
  const Model* customClaude =
      proxyAnth ? Catalog_FindModelInProvider(proxyAnth, SVL("custom-claude"))
                : nullptr;
  const Model* disabledClaude =
      proxyAnth ? Catalog_FindModelInProvider(proxyAnth, SVL("claude-opus-5-5"))
                : nullptr;
  CHECK_ALL(customClaude != nullptr,
            customClaude && customClaude->AdaptiveThinking,
            customClaude && customClaude->Vision == ModelVision::Supported,
            customClaude &&
                customClaude->EffortMask ==
                    (ModelEffort_Bit(ModelEffort::Low) |
                     ModelEffort_Bit(ModelEffort::High) |
                     ModelEffort_Bit(ModelEffort::Max)),
            customClaude && customClaude->DefaultEffort == ModelEffort::High,
            disabledClaude != nullptr,
            disabledClaude && !disabledClaude->Reasoning,
            disabledClaude && disabledClaude->EffortMask == 0);

  const ProviderEntry* proxyList =
      Catalog_FindProvider(&catalog, SVL("proxy-list"));
  const Model* sonnet55 =
      proxyList ? Catalog_FindModelInProvider(proxyList, SVL("claude-sonnet-5-5"))
                : nullptr;
  CHECK_ALL(sonnet55 != nullptr, sonnet55 && sonnet55->AdaptiveThinking,
            sonnet55 && sonnet55->EffortMask == MODEL_EFFORT_THROUGH_MAX_MASK);

  ArenaRelease(&a);
}

}

void TestCatalog() {
  TestBuiltinsAndLookup();
  TestSplitAndResolve();
  TestModelsDevOverlay();
  TestSettingsProvidersAndValidation();
  TestProviderCacheRoundTrip();
  TestApplyLiveModelsPreservesCapabilitiesAndPrunes();
  TestCapabilityInferenceAndCustomProviderMaps();
}
