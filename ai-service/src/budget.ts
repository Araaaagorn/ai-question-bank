import { ApiError } from './contracts.js';
import type { Submission } from './contracts.js';

// B2 owns money/accounting. This adapter never invents a budget or uses a fallback key.
export async function reserveBudget(request: Submission, jobId: string): Promise<string | undefined> {
  const candidates = request.parameters?.cost_models;
  if (!candidates?.length) return;
  const url = process.env.AI_BUDGET_URL;
  if (!url) throw new ApiError(503, 'AI_BUDGET_UNAVAILABLE', '预算服务未配置');
  let parsed: URL;
  try { parsed = new URL(url); } catch { throw new ApiError(503, 'AI_BUDGET_UNAVAILABLE', '预算服务配置不正确'); }
  if (parsed.username || parsed.password || parsed.search || parsed.hash ||
      (parsed.protocol !== 'https:' && (parsed.protocol !== 'http:' || !['127.0.0.1','localhost','[::1]'].includes(parsed.hostname)))) {
    throw new ApiError(503, 'AI_BUDGET_UNAVAILABLE', '预算服务配置不正确');
  }
  const call = async (path: string, body: unknown) => {
    try {
      const response = await fetch(url.replace(/\/$/, '') + path, { method: 'POST', redirect: 'error',
        headers: { 'Content-Type': 'application/json', Authorization: 'Bearer ' + (process.env.AI_BUDGET_TOKEN ?? ''), 'Idempotency-Key': jobId },
        body: JSON.stringify(body), signal: AbortSignal.timeout(2000) });
      if (response.status === 409) throw new ApiError(429, 'AI_BUDGET_EXCEEDED', '可用预算不足');
      if (!response.ok) throw new Error('budget unavailable');
      return await response.json() as Record<string, unknown>;
    } catch (error) { if (error instanceof ApiError) throw error; throw new ApiError(503, 'AI_BUDGET_UNAVAILABLE', '预算服务暂时不可用'); }
  };
  const owner = request.execution?.teacher_id ?? 0;
  const available = await call('/available', { teacher_id: owner, user_id: request.user_id });
  if (!Number.isSafeInteger(available.available) || Number(available.available) < 0) throw new ApiError(503, 'AI_BUDGET_UNAVAILABLE', '预算响应不正确');
  for (const candidate of [...candidates].sort((a,b) => a.maximum_amount - b.maximum_amount)) {
    if (candidate.maximum_amount > Number(available.available)) continue;
    try {
      const held = await call('/reserve', { request_id: jobId, teacher_id: owner, user_id: request.user_id,
        provider: candidate.provider, model: candidate.model, maximum_amount: candidate.maximum_amount,
        config_version: request.parameters!.config_version });
      if (typeof held.reservation_id !== 'string' || !/^[A-Za-z0-9_.:-]{1,128}$/.test(held.reservation_id)) throw new ApiError(503, 'AI_BUDGET_UNAVAILABLE', '预算响应不正确');
      request.parameters!.model = candidate.model;
      return held.reservation_id;
    } catch (error) { if (!(error instanceof ApiError) || error.code !== 'AI_BUDGET_EXCEEDED') throw error; }
  }
  throw new ApiError(429, 'AI_BUDGET_EXCEEDED', '可用预算不足');
}
