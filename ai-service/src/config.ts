// Only the distribution build defines this constant. Do not rely on NODE_ENV
// or on the installer to prevent the development provider reaching a release.
const development = typeof __AQB_RELEASE__ === 'undefined';

export interface Config {
  temperature?: number;
  templateText?: string;
  redisUrl: string;
  redisStream: string;
  redisGroup: string;
  controlUrls: string[];
  host: string;
  port: number;
  instanceId: string;
  serviceToken: string;
  mock?: boolean;
  mockDelayMs?: number;
  apiKey: string;
  routingMode: 'teacher' | 'platform';
  baseUrl: string;
  model: string;
  timeoutMs: number;
  maxModelCalls: number;
  maxToolCalls: number;
  maxOutputTokens: number;
  concurrency: number;
  queueLimit: number;
  ttlMs: number;
  maxConversations: number;
}

function integer(env: NodeJS.ProcessEnv, name: string, fallback: number,
                 min: number, max: number): number {
  const value = env[name] === undefined ? fallback : Number(env[name]);
  if (!Number.isSafeInteger(value) || value < min || value > max) {
    throw new Error(`${name} must be an integer between ${min} and ${max}`);
  }
  return value;
}

export function loadConfig(env: NodeJS.ProcessEnv = process.env): Config {
  const serviceToken = env.AI_SERVICE_TOKEN ?? '';
  if (!/^[A-Za-z0-9_-]{32,128}$/.test(serviceToken)) {
    throw new Error('AI_SERVICE_TOKEN must contain 32-128 ASCII letters, digits, _ or -');
  }
  if (!development && env.AI_MOCK && env.AI_MOCK !== '0') {
    throw new Error('AI_MOCK is unsupported in the production service');
  }
  const mock = development && env.AI_MOCK === '1';
  const apiKey = env.AI_API_KEY ?? '';
  const routingMode = env.AI_ROUTING_MODE ?? 'teacher';
  if (routingMode !== 'teacher' && routingMode !== 'platform') throw new Error('Invalid AI_ROUTING_MODE');
  if (!mock && routingMode === 'platform' && !apiKey) throw new Error('AI_API_KEY is required in real platform mode');
  const baseUrl = env.AI_API_BASE_URL ?? 'https://api.deepseek.com';
  const url = new URL(baseUrl);
  if (!['https:', 'http:'].includes(url.protocol) || url.username || url.password ||
      url.search || url.hash) throw new Error('Invalid AI_API_BASE_URL');
  if (url.protocol === 'http:' && !['127.0.0.1', 'localhost', '[::1]'].includes(url.hostname)) {
    throw new Error('Plain HTTP model endpoints are only allowed on loopback');
  }
  const model = env.AI_MODEL ?? 'deepseek-flash';
  if (!model || model.length > 200) throw new Error('Invalid AI_MODEL');
  const redisUrl = env.AI_REDIS_URL ?? '';
  const controlUrls = (env.AI_CONTROL_URLS ?? 'http://127.0.0.1:8000').split(',').map(v => v.trim());
  for (const base of controlUrls) {
    const u = new URL(base);
    if (u.username || u.password || u.search || u.hash || u.pathname !== '/' ||
        (u.protocol !== 'https:' && (u.protocol !== 'http:' || !['localhost', '127.0.0.1', '[::1]'].includes(u.hostname)))) throw new Error('Invalid AI_CONTROL_URLS');
  }
  if (redisUrl) { const u = new URL(redisUrl); if (!['redis:', 'rediss:'].includes(u.protocol)) throw new Error('Invalid AI_REDIS_URL'); }
  return {
    redisUrl, controlUrls,
    redisStream: env.AI_REDIS_STREAM ?? 'aqb:jobs', redisGroup: env.AI_REDIS_GROUP ?? 'pi-workers',
    host: env.AI_SERVICE_HOST ?? '127.0.0.1',
    port: integer(env, 'AI_SERVICE_PORT', 8001, 0, 65535),
    instanceId: env.INSTANCE_ID && env.INSTANCE_ID.length <= 32
      ? env.INSTANCE_ID
      : `port-${env.AI_SERVICE_PORT ?? '8001'}`,
    serviceToken, apiKey, baseUrl, model, routingMode,
    ...(development ? { mock, mockDelayMs: integer(env, 'AI_MOCK_DELAY_MS', 40, 0, 30000) } : {}),
    timeoutMs: integer(env, 'AI_TIMEOUT_MS', 30000, 50, 120000),
    maxModelCalls: integer(env, 'AI_MAX_MODEL_CALLS', 3, 1, 8),
    maxToolCalls: integer(env, 'AI_MAX_TOOL_CALLS', 6, 0, 16),
    maxOutputTokens: integer(env, 'AI_MAX_OUTPUT_TOKENS', 2048, 32, 8192),
    concurrency: integer(env, 'AI_CONCURRENCY', 4, 1, 32),
    queueLimit: integer(env, 'AI_QUEUE_LIMIT', 32, 0, 256),
    ttlMs: integer(env, 'AI_STATE_TTL_MS', 3600000, 1000, 86400000),
    maxConversations: integer(env, 'AI_MAX_CONVERSATIONS', 1000, 1, 10000),
  };
}
