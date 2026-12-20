import { randomUUID } from 'node:crypto';
import { setTimeout as delay } from 'node:timers/promises';
import type { AgentMessage } from '@earendil-works/pi-agent-core';
import type { Config } from './config.js';
import { ApiError, MAX_HISTORY_BYTES, parseSubmission, type Submission } from './contracts.js';
import { startAgent, type AgentRun } from './agent.js';
import { redisCommand, type Resp } from './redis.js';
import { runConfig } from './runtime.js';
import { reserveBudget } from './budget.js';

interface Claimed { job_id: string; lease: string; request: Submission; history: AgentMessage[]; rounds: number; discard?: boolean; }
export class StreamWorker {
  private stopping = false;
  private tasks: Promise<void>[] = [];
  private active = new Set<AgentRun>();
  private completed = 0;
  private failures = 0;
  private connected = false;
  private cursor = 0;
  readonly bootId = randomUUID();
  constructor(private config: Config) {}
  stats() { return { running: this.active.size, completed: this.completed, failures: this.failures, connected: this.connected, boot_id: this.bootId }; }
  start() { for (let i = 0; i < this.config.concurrency; i++) this.tasks.push(this.loop(`${this.config.instanceId}-${this.bootId}-${i}`)); }
  async close() { this.stopping = true; for (const run of this.active) run.cancel(); await Promise.allSettled(this.tasks); }
  private async control(path: string, body: unknown): Promise<any> {
    const urls = this.config.controlUrls;
    for (let i = 0; i < urls.length; i++) {
      const base = urls[(this.cursor++ % urls.length)]!;
      try {
        const response = await fetch(base + '/internal/v1/queue/' + path, { method: 'POST',
          headers: { Authorization: 'Bearer ' + this.config.serviceToken, 'Content-Type': 'application/json' },
          body: JSON.stringify(body), signal: AbortSignal.timeout(4000), redirect: 'error' });
        if (response.status >= 500) continue;
        const value = await response.json() as any;
        if (!response.ok) throw new ApiError(response.status, value.code || 'QUEUE_REJECTED', '任务状态已变化');
        return value;
      } catch (error) { if (error instanceof ApiError) throw error; }
    }
    throw new ApiError(503, 'QUEUE_UNAVAILABLE', '任务存储不可用');
  }
  private async execute(job: Claimed) {
    if (job.discard) return;
    const request = parseSubmission(job.request);
    const mode = request.mode ?? 'solve';
    let run: AgentRun | undefined;
    const interval = setInterval(() => {
      void this.control('heartbeat', { job_id: job.job_id, lease: job.lease })
        .catch(() => run?.cancel());
    }, 1500).unref();
    let result: Record<string, unknown>;
    try {
      const reservation = await reserveBudget(request,job.job_id);
      if (reservation) await this.control('budget-reserved',{job_id:job.job_id,lease:job.lease,reservation});
      const settings=runConfig(this.config,request);
      // A crash after this commit is ambiguous: the server never blindly replays the model call.
      await this.control('start', { job_id: job.job_id, lease: job.lease });
      run = startAgent(settings, request, job.history,
        { mode, ...(mode === 'hint' ? { hintLevel: Math.min(3, job.rounds + 1) } : {}) });
      this.active.add(run);
      const completion = await run.completion;
      if (Buffer.byteLength(JSON.stringify(completion.messages),'utf8') > MAX_HISTORY_BYTES)
        throw new ApiError(409,'CONVERSATION_LIMIT','上下文超过1MiB，请新建对话继续');
      const { messages, ...visible } = completion;
      result = { status: 'succeeded', result: visible, history: messages };
    } catch (error) {
      result = { status: 'failed', code: error instanceof ApiError ? error.code : 'AI_UPSTREAM_ERROR' };
    } finally { if (run) this.active.delete(run); delete request.execution; }
    for (let attempt = 0; attempt < 8; attempt++) {
      try { await this.control('complete', { job_id: job.job_id, lease: job.lease, ...result }); this.completed++; clearInterval(interval); return; }
      catch (error) {
        if (error instanceof ApiError && error.status < 500) { clearInterval(interval); return; }
        await delay(250 * (attempt + 1));
      }
    }
    clearInterval(interval); throw new ApiError(503, 'RESULT_NOT_COMMITTED', '任务结果未确认');
  }
  private async loop(consumer: string) {
    const redis = (args: string[]) => redisCommand(this.config.redisUrl, args);
    while (!this.stopping) {
      try {
        // XGROUP is idempotent through BUSYGROUP; redisCommand sanitizes Redis errors.
        try { await redis(['XGROUP', 'CREATE', this.config.redisStream, this.config.redisGroup, '0', 'MKSTREAM']); } catch { /* Existing group, or the next read will fail safely. */ }
        const reclaimed = await redis(['XAUTOCLAIM', this.config.redisStream, this.config.redisGroup, consumer, '10000', '0-0', 'COUNT', '1']);
        let entries: Resp[] = Array.isArray(reclaimed) && Array.isArray(reclaimed[1]) ? reclaimed[1] : [];
        if (!entries.length) {
          const data = await redis(['XREADGROUP', 'GROUP', this.config.redisGroup, consumer, 'COUNT', '1', 'BLOCK', '1000', 'STREAMS', this.config.redisStream, '>']);
          entries = Array.isArray(data) && Array.isArray(data[0]) && Array.isArray(data[0][1]) ? data[0][1] : [];
        }
        this.connected = true;
        for (const entry of entries) {
          if (!Array.isArray(entry) || typeof entry[0] !== 'string' || !Array.isArray(entry[1])) continue;
          const message = entry[1]; let id = '';
          for (let i = 0; i < message.length; i += 2) if (message[i] === 'job_id' && typeof message[i + 1] === 'string') id = message[i + 1] as string;
          if (!id) { await redis(['XACK', this.config.redisStream, this.config.redisGroup, entry[0]]); continue; }
          try { const job = await this.control('claim', { job_id: id }) as Claimed; await this.execute(job); }
          catch (error) { if (!(error instanceof ApiError) || error.status >= 500) throw error; }
          await redis(['XACK', this.config.redisStream, this.config.redisGroup, entry[0]]);
          await redis(['XDEL', this.config.redisStream, entry[0]]);
        }
      } catch { this.connected = false; this.failures++; if (!this.stopping) await delay(500); }
    }
  }
}
