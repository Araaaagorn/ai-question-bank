export const MAX_HISTORY_BYTES = 1024 * 1024;
export type JobStatus = 'queued' | 'running' | 'succeeded' | 'failed' | 'cancelled';
export type TeachingMode = 'solve' | 'hint' | 'review';
export interface Question {
  id: number;
  content: string;
  options: { label: string; text: string }[];
  knowledge_points: string[];
  type: string;
}
export interface Execution {
  teacher_id: number;
  version: number;
  api_key: string;
  model: string;
}
export interface HistoryMessage {
  role: 'user' | 'assistant';
  content: string;
}
export interface Parameters {
  credential_env?: string;
  cost_models?: { provider: string; model: string; maximum_amount: number }[];
  provider: string; model: string; base_url: string; temperature: number; max_tokens: number;
  template_id: string; template_text: string; template_version: number; config_version: string;
  teacher_version: number; question_version: number; enabled?: boolean;
}
export interface Submission {
  parameters?: Parameters;
  execution?: Execution; // 仅可信C可发送；永不进入prompt/view/工具。

  user_id: number;
  question: Question;
  message: string;
  conversation_id?: string;
  mode?: TeachingMode;
  student_answer?: string;
  /** C3 分叉：根到父节点的成功消息路径。仅在与 conversation_id 同时出现时有效。 */
  history?: HistoryMessage[];
}
export class ApiError extends Error {
  constructor(public status: number, public code: string, message: string) {
    super(message);
  }
}
export const uuidPattern = /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/;

function record(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}
function text(value: unknown, max: number): value is string {
  return typeof value === 'string' && value.trim().length > 0 &&
    Array.from(value).length <= max && !value.includes('\0');
}
function positive(value: unknown): value is number {
  return typeof value === 'number' && Number.isSafeInteger(value) && value > 0 && value <= 2147483647;
}
function onlyKeys(value: Record<string, unknown>, allowed: string[]): boolean {
  return Object.keys(value).every(key => allowed.includes(key));
}

export function parseSubmission(value: unknown): Submission {
  const fail = () => { throw new ApiError(400, 'INVALID_REQUEST', '请求字段或格式不正确'); };
  if (!record(value) || !onlyKeys(value, ['user_id', 'question', 'message', 'conversation_id', 'mode', 'student_answer', 'execution', 'parameters', 'history']) ||
      !positive(value.user_id) || !text(value.message, 4000)) return fail();
  if (value.mode !== undefined && (typeof value.mode !== 'string' || !['solve', 'hint', 'review'].includes(value.mode))) return fail();
  if (value.student_answer !== undefined && !text(value.student_answer, 4000)) return fail();
  if (value.parameters !== undefined) {
    const p = value.parameters;
    if (!record(p) || !onlyKeys(p, ['credential_env','cost_models','provider','model','base_url','temperature','max_tokens','template_id','template_text','template_version','config_version','teacher_version','question_version','enabled']) ||
        !text(p.provider,128) || !text(p.model,128) || !text(p.template_id,128) || !text(p.template_text,8000) || !text(p.config_version,128) ||
        typeof p.temperature !== 'number' || !Number.isFinite(p.temperature) || p.temperature < 0 || p.temperature > 2 ||
        !Number.isInteger(p.max_tokens) || Number(p.max_tokens)<32 || Number(p.max_tokens)>8192 || typeof p.base_url !== 'string' ||
        !Number.isSafeInteger(p.template_version) || Number(p.template_version)<1 || !Number.isSafeInteger(p.teacher_version) || Number(p.teacher_version)<0 ||
        !Number.isSafeInteger(p.question_version) || Number(p.question_version)<0 || (p.enabled !== undefined && p.enabled !== true)) return fail();
    try {
      const u=new URL(p.base_url);
      if (u.username || u.password || u.search || u.hash || (u.protocol !== 'https:' && (u.protocol !== 'http:' || !['127.0.0.1','localhost','[::1]'].includes(u.hostname)))) return fail();
    } catch { return fail(); }
    if (p.credential_env !== undefined && (typeof p.credential_env !== 'string' || !/^[A-Z][A-Z0-9_]{0,127}$/.test(p.credential_env))) return fail();
    if (p.cost_models !== undefined && (!Array.isArray(p.cost_models) || p.cost_models.length > 32 || p.cost_models.some(c => !record(c) ||
        !onlyKeys(c,['provider','model','maximum_amount']) || c.provider !== p.provider || !text(c.model,128) || !Number.isSafeInteger(c.maximum_amount) || Number(c.maximum_amount)<0))) return fail();
  }
  if (value.execution !== undefined) {
    const e = value.execution;
    if (!record(e) || !onlyKeys(e, ['teacher_id', 'version', 'api_key', 'model']) ||
        !positive(e.teacher_id) || !positive(e.version) || typeof e.api_key !== 'string' ||
        !/^[\x21-\x7e]{16,512}$/.test(e.api_key) || typeof e.model !== 'string' ||
        !/^[A-Za-z0-9_.:/-]{1,128}$/.test(e.model)) return fail();
  }
  const question = value.question;
  if (!record(question) || !onlyKeys(question, ['id', 'content', 'options', 'knowledge_points', 'type']) ||
      !positive(question.id) || !text(question.content, 8000) || !text(question.type, 64) ||
      !Array.isArray(question.options) || question.options.length > 20 ||
      !question.options.every(option => record(option) && onlyKeys(option, ['label', 'text']) &&
        text(option.label, 32) && text(option.text, 2000)) ||
      !Array.isArray(question.knowledge_points) || question.knowledge_points.length > 32 ||
      !question.knowledge_points.every(point => text(point, 200))) return fail();
  if (value.conversation_id !== undefined &&
      (typeof value.conversation_id !== 'string' || !uuidPattern.test(value.conversation_id))) return fail();
  if (value.history !== undefined) {
    /* 分叉历史必须挂在已有会话上：没有 conversation_id 的 history 无法归属。 */
    if (value.conversation_id === undefined || !Array.isArray(value.history) ||
        value.history.length > 24) return fail();
    let bytes = 0;
    for (const item of value.history) {
      if (!record(item) || !onlyKeys(item, ['role', 'content']) ||
          (item.role !== 'user' && item.role !== 'assistant') ||
          !text(item.content, 8000)) return fail();
      bytes += item.content.length;
    }
    if (bytes > 64000) return fail();
  }
  return structuredClone(value) as unknown as Submission;
}
