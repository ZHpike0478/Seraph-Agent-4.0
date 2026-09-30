import { timingSafeEqual } from 'node:crypto';
import { createServer } from 'node:http';
import path from 'node:path';
import os from 'node:os';
import { fileURLToPath } from 'node:url';

import { chromium } from 'playwright-core';
import { BrowserService } from './browser-service.mjs';

const MAX_BODY_BYTES = 32768;
const DEFAULT_PORT = 9451;
const sourceAllowlist = ['127.0.0.1', '::1'];

function ipv4Parts(address) {
  if (address.startsWith('::ffff:')) address = address.slice(7);
  const parts = address.split('.');
  if (parts.length !== 4) return null;
  const numbers = parts.map(Number);
  if (numbers.some((part) => !Number.isInteger(part) || part < 0 || part > 255)) {
    return null;
  }
  return numbers;
}

export function isAllowedSource(address, allowlist = sourceAllowlist) {
  if (allowlist.includes(address)) return true;
  const parts = ipv4Parts(address);
  return Boolean(parts && parts[0] === 172 && parts[1] >= 16 &&
    parts[1] <= 31);
}

function validToken(candidate, expected) {
  const left = Buffer.from(candidate);
  const right = Buffer.from(expected);
  return left.length === right.length && timingSafeEqual(left, right);
}

function send(response, status, body) {
  response.writeHead(status, {
    'cache-control': 'no-store',
    'content-type': 'application/json; charset=utf-8',
    'x-content-type-options': 'nosniff',
  });
  response.end(JSON.stringify(body));
}

async function readBody(request) {
  const chunks = [];
  let size = 0;
  for await (const chunk of request) {
    size += chunk.length;
    if (size > MAX_BODY_BYTES) throw new Error('request body exceeds 32 KiB');
    chunks.push(chunk);
  }
  return JSON.parse(Buffer.concat(chunks).toString('utf8'));
}

export function createBridgeServer({
  token,
  service,
  allowedSources = sourceAllowlist,
}) {
  if (typeof token !== 'string' || token.length < 32 ||
      token.startsWith('replace-with-')) {
    throw new Error('browser bridge token must be a random secret of 32+ characters');
  }
  return createServer(async (request, response) => {
    if (!isAllowedSource(request.socket.remoteAddress ?? '', allowedSources)) {
      send(response, 403, { ok: false, error: 'source address denied' });
      return;
    }
    const auth = request.headers.authorization ?? '';
    if (!auth.startsWith('Bearer ') || !validToken(auth.slice(7), token)) {
      send(response, 401, { ok: false, error: 'unauthorized' });
      return;
    }
    if (request.method === 'GET' && request.url === '/healthz') {
      send(response, 200, { status: 'ok' });
      return;
    }
    if (request.method !== 'POST' || request.url !== '/v1/browser/invoke') {
      send(response, 404, { ok: false, error: 'not found' });
      return;
    }
    try {
      const body = await readBody(request);
      if (!body || typeof body !== 'object' || Array.isArray(body) ||
          Object.keys(body).sort().join(',') !== 'account_id,arguments,operation' ||
          typeof body.account_id !== 'string' ||
          typeof body.operation !== 'string' ||
          !body.arguments || typeof body.arguments !== 'object' ||
          Array.isArray(body.arguments)) {
        throw new Error('request must contain account_id, operation, and arguments');
      }
      const result = await service.invoke(body);
      send(response, 200, { ok: true, result });
    } catch (error) {
      const message = error instanceof Error ? error.message : 'browser request failed';
      const status = error instanceof SyntaxError ||
        message.includes('must') || message.includes('unsupported') ||
        message.includes('invalid') || message.includes('blocked') ||
        message.includes('private') || message.includes('reserved') ||
        message.includes('not found') || message.includes('ambiguous') ||
        message.includes('out of range')
        ? 400
        : 502;
      send(response, status, { ok: false, error: message.slice(0, 512) });
    }
  });
}

function profileRoot() {
  const base = process.env.LOCALAPPDATA || os.homedir();
  return path.join(base, 'SeraphAgent', 'browser-profiles');
}

async function run() {
  const token = process.env.HERMES_BROWSER_BRIDGE_TOKEN ?? '';
  const portValue = process.env.HERMES_BROWSER_BRIDGE_PORT ?? String(DEFAULT_PORT);
  const port = Number(portValue);
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    throw new Error('HERMES_BROWSER_BRIDGE_PORT must be in 1..65535');
  }
  const service = new BrowserService({ chromium, profileRoot: profileRoot() });
  const server = createBridgeServer({ token, service });
  server.listen(port, '0.0.0.0', () => {
    process.stdout.write(`Seraph isolated Browser Use bridge listening on ${port}\n`);
  });
  const shutdown = async () => {
    server.close();
    await service.close();
  };
  process.once('SIGINT', shutdown);
  process.once('SIGTERM', shutdown);
}

if (process.argv[1] &&
    fileURLToPath(import.meta.url) === path.resolve(process.argv[1])) {
  run().catch((error) => {
    process.stderr.write(`Seraph Browser Use bridge failed: ${error.message}\n`);
    process.exitCode = 1;
  });
}
