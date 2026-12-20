import { connect as tcpConnect } from 'node:net';
import { connect as tlsConnect } from 'node:tls';

export class RedisError extends Error {}
export type Resp = string | number | null | Resp[];
// A bounded RESP2 client. No Redis credentials or server error text reaches logs.
export async function redisCommand(address: string, args: string[], timeoutMs = 4000): Promise<Resp> {
  const url = new URL(address);
  if (!['redis:', 'rediss:'].includes(url.protocol)) throw new RedisError('REDIS_CONFIG');
  const socket = url.protocol === 'rediss:'
    ? tlsConnect({ host: url.hostname, port: Number(url.port || 6379), servername: url.hostname })
    : tcpConnect({ host: url.hostname, port: Number(url.port || 6379) });
  let buffer = Buffer.alloc(0);
  let waiting: { resolve: (v: Resp) => void; reject: (e: Error) => void } | undefined;
  function parse(offset = 0): { value: Resp; end: number } | undefined {
    const lineEnd = buffer.indexOf('\r\n', offset);
    if (lineEnd < 0) return;
    const kind = String.fromCharCode(buffer[offset]!);
    const line = buffer.toString('utf8', offset + 1, lineEnd);
    const begin = lineEnd + 2;
    if (kind === '+') return { value: line, end: begin };
    if (kind === '-') throw new RedisError(line.startsWith('BUSYGROUP') ? 'BUSYGROUP' : 'REDIS_COMMAND');
    const n = Number(line);
    if (!Number.isSafeInteger(n) || n < -1 || n > 1048576) throw new RedisError('REDIS_RESPONSE');
    if (kind === ':') return { value: n, end: begin };
    if (n === -1) return { value: null, end: begin };
    if (kind === '$') {
      if (buffer.length < begin + n + 2) return;
      return { value: buffer.toString('utf8', begin, begin + n), end: begin + n + 2 };
    }
    if (kind === '*') {
      const value: Resp[] = []; let end = begin;
      for (let i = 0; i < n; i++) { const child = parse(end); if (!child) return; value.push(child.value); end = child.end; }
      return { value, end };
    }
    throw new RedisError('REDIS_RESPONSE');
  }
  socket.on('data', data => {
    buffer = Buffer.concat([buffer, data]);
    if (buffer.length > 1048576) { waiting?.reject(new RedisError('REDIS_RESPONSE')); socket.destroy(); return; }
    try { const part = parse(); if (part && waiting) { buffer = buffer.subarray(part.end); const w = waiting; waiting = undefined; w.resolve(part.value); } }
    catch { waiting?.reject(new RedisError('REDIS_COMMAND')); socket.destroy(); }
  });
  socket.on('error', () => waiting?.reject(new RedisError('REDIS_UNAVAILABLE')));
  socket.on('close', () => waiting?.reject(new RedisError('REDIS_UNAVAILABLE')));
  const timer = setTimeout(() => { waiting?.reject(new RedisError('REDIS_TIMEOUT')); socket.destroy(); }, timeoutMs);
  const send = (parts: string[]) => new Promise<Resp>((resolve, reject) => {
    waiting = { resolve, reject };
    socket.write('*' + parts.length + '\r\n' + parts.map(p => '$' + Buffer.byteLength(p) + '\r\n' + p + '\r\n').join(''));
  });
  try {
    await new Promise<void>((resolve, reject) => {
      socket.once(url.protocol === 'rediss:' ? 'secureConnect' : 'connect', resolve);
      socket.once('error', () => reject(new RedisError('REDIS_UNAVAILABLE')));
      socket.once('close', () => reject(new RedisError('REDIS_UNAVAILABLE')));
    });
    if (url.password) await send(url.username ? ['AUTH', decodeURIComponent(url.username), decodeURIComponent(url.password)] : ['AUTH', decodeURIComponent(url.password)]);
    if (url.pathname && url.pathname !== '/0' && url.pathname !== '/') await send(['SELECT', url.pathname.slice(1)]);
    return await send(args);
  } finally { clearTimeout(timer); socket.destroy(); }
}
