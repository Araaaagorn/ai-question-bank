import type { Config } from './config.js';
import type { Submission } from './contracts.js';
import { ApiError } from './contracts.js';
export function runConfig(config: Config, request: Submission): Config {
  const p = request.parameters;
  const selectedKey = !request.execution && p?.credential_env ? process.env[p.credential_env] : undefined;
  if (!request.execution && p?.credential_env && !selectedKey &&
      (typeof __AQB_RELEASE__ !== 'undefined' || !config.mock)) {
    throw new ApiError(503, 'AI_MODEL_UNAVAILABLE', '模型凭证未配置');
  }
  return { ...config,
    ...(selectedKey ? { apiKey: selectedKey } : {}),
    ...(request.execution ? { apiKey: request.execution.api_key, model: request.execution.model } : {}),
    ...(p ? { model: p.model, baseUrl: p.base_url, maxOutputTokens: p.max_tokens,
      temperature: p.temperature, templateText: p.template_text } : {}),
  };
}
