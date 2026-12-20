import { runConfig } from './runtime.js';
import { randomUUID } from 'node:crypto';
import type { AgentMessage } from '@earendil-works/pi-agent-core';
import type { Config } from './config.js';
import { startAgent, type AgentRun, type Completion } from './agent.js';
import { ApiError, MAX_HISTORY_BYTES, type HistoryMessage, type Submission, type JobStatus, type TeachingMode } from './contracts.js';
import type { TeachingContext } from './teaching.js';

interface Conversation {
  id: string;
  owner: number;
  question: number;
  mode: TeachingMode;
  credentialScope: string;
  messages: AgentMessage[];
  activeJob?: string;
  touched: number;
}
const FORK_PREFIX = '【分支历史】';

/** 把根到父节点的路径折成一条转录消息。
 * 不伪造 assistant 消息对象：第三方 AgentMessage 要求 api/provider/usage 等字段，
 * 手工拼接的历史一旦字段漂移就会污染推理上下文。 */
export function branchTranscript(history: HistoryMessage[]): string {
  const lines = history.map(item => `${item.role === 'user' ? '学生' : '助手'}：${item.content}`);
  return `${FORK_PREFIX}以下是当前分支从根节点到上一轮的对话，仅用于理解上下文，不要重复回答其中的问题：\n\n` +
    lines.join('\n\n') + '\n\n请基于以上上下文回答本次提问。';
}

interface Job {
  id: string;
  owner: number;
  request: Submission;
  teaching: TeachingContext;
  conversation: Conversation;
  status: JobStatus;
  created: number;
  finished?: number;
  run?: AgentRun;
  /** 本次推理的初始上下文（分叉时为一条转录消息，线性追问时为空用会话历史）。 */
  base?: AgentMessage[];
  forked?: boolean;
  result?: Completion;
  error?: { error: string; code: string; http_status: number };
}

export class Jobs {
  private jobs = new Map<string, Job>();
  private conversations = new Map<string, Conversation>();
  private queue: Job[] = [];
  private running = 0;
  private stopped = false;
  private housekeeping: NodeJS.Timeout;
  constructor(private config: Config) {
    this.housekeeping = setInterval(() => this.clean(), 60000).unref();
  }
  private clean() {
    const cutoff = Date.now() - this.config.ttlMs;
    for (const [id, job] of this.jobs) {
      if (job.finished !== undefined && job.finished < cutoff) this.jobs.delete(id);
    }
    for (const [id, conversation] of this.conversations) {
      if (!conversation.activeJob && conversation.touched < cutoff) this.conversations.delete(id);
    }
  }
  submit(request: Submission) {
    this.clean();
    if (request.parameters?.cost_models) throw new ApiError(503,'AI_COST_ROUTING_REQUIRES_STREAMS','成本选模须使用持久化队列');
    if ((this.config.routingMode === 'teacher') !== (request.execution !== undefined)) {
      throw new ApiError(400, 'INVALID_EXECUTION_CONFIG', '内部执行配置不匹配');
    }
    const credentialScope = request.execution ? `${request.execution.teacher_id}:${request.execution.version}` : 'platform';
    if (this.stopped || this.running + this.queue.length >= this.config.concurrency + this.config.queueLimit ||
        this.jobs.size >= this.config.maxConversations * 4) {
      throw new ApiError(503, 'AI_BUSY', '解答任务已满，请稍后重试');
    }
    let conversation: Conversation;
    if (request.conversation_id) {
      const found = this.conversations.get(request.conversation_id);
      if (!found || found.owner !== request.user_id || found.question !== request.question.id) {
        throw new ApiError(404, 'CONVERSATION_NOT_FOUND', '对话不存在或已过期');
      }
      conversation = found;
      if (conversation.credentialScope !== credentialScope) {
        throw new ApiError(409, 'AI_CREDENTIAL_CHANGED', '教师API配置已更新，请新建对话');
      }
      if (request.mode !== undefined && request.mode !== conversation.mode) {
        throw new ApiError(409, 'CONVERSATION_MODE_MISMATCH', '切换教学模式时请新建对话');
      }
      if (request.history !== undefined) {
        /* 分叉按"根到父节点"计轮：路径已满 12 轮不再放行，与线性追问口径一致。 */
        if (request.history.filter(item => item.role === 'user').length >= 12) {
          throw new ApiError(409, 'CONVERSATION_LIMIT', '该分支对话较长，请从更近的节点继续或新建对话');
        }
      }
      if (conversation.activeJob) throw new ApiError(409, 'CONVERSATION_BUSY', '请等待当前解答完成');
      // 保留完整工具消息，达到历史边界时明确要求新对话，不截断工具调用对。
      if (Buffer.byteLength(JSON.stringify(conversation.messages), 'utf8') >= MAX_HISTORY_BYTES ||
          conversation.messages.filter(message => message.role === 'user').length >= 12) {
        throw new ApiError(409, 'CONVERSATION_LIMIT', '对话较长，请新建对话继续');
      }
    } else {
      if (this.conversations.size >= this.config.maxConversations) {
        throw new ApiError(503, 'AI_BUSY', '解答任务已满，请稍后重试');
      }
      conversation = { id: randomUUID(), owner: request.user_id, question: request.question.id, mode: request.mode ?? 'solve', credentialScope,
                       messages: [], touched: Date.now() };
    }
    if ((conversation.mode === 'review') !== (request.student_answer !== undefined)) {
      throw new ApiError(400, 'INVALID_REQUEST', '错因分析须提供 student_answer；其他模式不接受该字段');
    }
    this.conversations.set(conversation.id, conversation);
    const teaching: TeachingContext = { mode: conversation.mode };
    const forked = request.history !== undefined && request.history.length > 0;
    const base: AgentMessage[] | undefined = forked
      ? [{ role: 'user', content: branchTranscript(request.history!), timestamp: Date.now() }]
      : undefined;
    if (conversation.mode === 'hint') {
      const prior = forked
        ? request.history!.filter(item => item.role === 'user').length
        : conversation.messages.filter(message => message.role === 'user').length;
      teaching.hintLevel = Math.min(3, 1 + prior);
    }
    const job: Job = { id: randomUUID(), owner: request.user_id, request, conversation,
                       teaching, base, forked, status: 'queued', created: performance.now() };
    conversation.activeJob = job.id;
    conversation.touched = Date.now();
    this.jobs.set(job.id, job);
    this.queue.push(job);
    // 返回时仍为 queued，随后事件循环启动运行。
    setImmediate(() => this.pump());
    return this.view(job);
  }
  private find(id: string, owner: number): Job {
    this.clean();
    const job = this.jobs.get(id);
    if (!job || job.owner !== owner) throw new ApiError(404, 'JOB_NOT_FOUND', '任务不存在或已过期');
    return job;
  }
  get(id: string, owner: number) { return this.view(this.find(id, owner)); }
  cancel(id: string, owner: number) {
    const job = this.find(id, owner);
    if (job.status === 'queued') {
      this.queue = this.queue.filter(item => item !== job);
      job.status = 'cancelled'; job.finished = Date.now();
      delete job.request.execution;
      job.conversation.activeJob = undefined;
    } else if (job.status === 'running') {
      job.status = 'cancelled'; job.finished = Date.now();
      job.run?.cancel(); // 历史只在成功后提交；运行释放在 finally 中完成。
    }
    return this.view(job);
  }
  /** 运行期统计（T2-D 可观测性）：只读快照，不改变任务状态。 */
  stats() {
    return {
      queued: this.queue.length,
      running: this.running,
      jobs: this.jobs.size,
      conversations: this.conversations.size,
      stopped: this.stopped,
    };
  }
  private view(job: Job) {
    const result: Record<string, unknown> = {
      job_id: job.id, conversation_id: job.conversation.id, question_id: job.request.question.id,
      status: job.status,
      mode: job.teaching.mode,
      ...(job.teaching.hintLevel !== undefined ? { hint_level: job.teaching.hintLevel } : {}),
    };
    if (job.result) { result.reply = job.result.reply; result.model = job.result.model; result.usage = job.result.usage; }
    if (job.error) Object.assign(result, job.error);
    return result;
  }
  private pump() {
    while (!this.stopped && this.running < this.config.concurrency && this.queue.length) {
      const job = this.queue.shift()!;
      job.status = 'running';
      this.running++;
      void this.execute(job);
    }
  }
  private async execute(job: Job) {
    try {
      const remaining = Math.floor(this.config.timeoutMs - (performance.now() - job.created));
      if (remaining <= 0) throw new ApiError(504, 'AI_TIMEOUT', '解答超时，请稍后重试');
      const settings = { ...runConfig(this.config, job.request), timeoutMs: remaining };
      job.run = startAgent(settings, job.request, job.base ?? job.conversation.messages, job.teaching);
      const result = await job.run.completion;
      if (Buffer.byteLength(JSON.stringify(result.messages),'utf8') > MAX_HISTORY_BYTES)
        throw new ApiError(409,'CONVERSATION_LIMIT','上下文超过1MiB，请新建对话继续');
      if (job.status !== 'cancelled') {
        job.status = 'succeeded'; job.result = { ...result, messages: [] };
        /* 分叉只把本次真实问答并入会话历史，合成的转录前缀不落库，
         * 否则后续线性追问会重复看到上一段历史。 */
        job.conversation.messages = job.forked
          ? result.messages.filter(message => {
              const content = (message as { content?: unknown }).content;
              return !(typeof content === 'string' && content.startsWith(FORK_PREFIX));
            })
          : result.messages;
      }
    } catch (error) {
      if (job.status !== 'cancelled') {
        const api = error instanceof ApiError ? error : new ApiError(500, 'AI_INTERNAL_ERROR', '解答服务发生错误');
        job.status = 'failed';
        job.error = { error: api.message, code: api.code, http_status: api.status };
      }
    } finally {
      delete job.request.execution;
      job.run = undefined; job.finished = Date.now();
      job.conversation.activeJob = undefined; job.conversation.touched = Date.now();
      this.running--;
      this.pump();
    }
  }
  close() {
    this.stopped = true;
    clearInterval(this.housekeeping);
    for (const job of this.jobs.values()) {
      if (job.status === 'queued' || job.status === 'running') this.cancel(job.id, job.owner);
    }
  }
}
