import assert from 'node:assert/strict';
import { once } from 'node:events';
import test from 'node:test';

import { createBridgeServer, isAllowedSource } from '../src/server.mjs';
import { BrowserService, validatePublicUrl } from '../src/browser-service.mjs';

class FakePage {
  constructor(url = 'about:blank') {
    this.location = url;
    this.clicked = [];
    this.filled = [];
    this.pressed = [];
  }

  async title() {
    return 'Test page';
  }

  locator() {
    return this.locatorFor('css', 'body', {});
  }

  async evaluate() {
    return { links: [], controls: [] };
  }

  url() {
    return this.location;
  }

  async goto(url) {
    this.location = url;
  }

  getByRole(role, options) {
    return this.locatorFor('role', role, options);
  }

  getByText(name, options) {
    return this.locatorFor('text', name, options);
  }

  getByLabel(name, options) {
    return this.locatorFor('label', name, options);
  }

  locatorFor(kind, value, options) {
    const page = this;
    return {
      count: async () => 1,
      innerText: async () => 'safe page text',
      evaluateAll: async () => [],
      nth() {
        return this;
      },
      click: async () => page.clicked.push({ kind, value, options }),
      fill: async (text) => page.filled.push({ kind, value, text }),
      press: async (key) => page.pressed.push({ kind, value, key }),
    };
  }

  async close() {}
}

function fakeChromium() {
  const contexts = [];
  return {
    contexts,
    async launchPersistentContext(profilePath, options) {
      const page = new FakePage();
      const context = {
        profilePath,
        options,
        pages: () => [page],
        async route(pattern, handler) {
          context.routePattern = pattern;
          context.routeHandler = handler;
        },
        on() {},
        async close() {},
      };
      contexts.push(context);
      return context;
    },
  };
}

async function startServer(t, token = 'browser-bridge-secret-at-least-32-bytes') {
  const service = new BrowserService({
    chromium: fakeChromium(),
    profileRoot: 'C:\\Seraph\\test-profiles',
  });
  const server = createBridgeServer({
    token,
    service,
    allowedSources: ['127.0.0.1', '::1'],
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  t.after(async () => {
    await service.close();
    await new Promise((resolve) => server.close(resolve));
  });
  return { server, service, token };
}

function call(server, token, body, authToken = token) {
  const address = server.address();
  const headers = { 'content-type': 'application/json' };
  if (authToken) headers.authorization = `Bearer ${authToken}`;
  return fetch(`http://127.0.0.1:${address.port}/v1/browser/invoke`, {
    method: 'POST',
    headers,
    body: JSON.stringify(body),
  });
}

test('browser bridge requires authentication', async (t) => {
  const { server } = await startServer(t);
  const response = await call(server, undefined, {
    account_id: '12',
    operation: 'list-tabs',
    arguments: {},
  });
  assert.equal(response.status, 401);
});

test('browser bridge routes a read request to the account-isolated context', async (t) => {
  const { server, service, token } = await startServer(t);
  const response = await call(server, token, {
    account_id: '12',
    operation: 'list-tabs',
    arguments: {},
  });
  const payload = await response.json();
  assert.equal(response.status, 200, JSON.stringify(payload));
  assert.equal(payload.ok, true);
  assert.equal(payload.result.tabs.length, 1);
  assert.equal(service.contexts.size, 1);
  const aliceContext = await service.contexts.get('12');
  assert.equal(aliceContext.profilePath, 'C:\\Seraph\\test-profiles\\account-12');
  assert.equal(aliceContext.options.channel, 'chrome');

  await call(server, token, {
    account_id: '13',
    operation: 'list-tabs',
    arguments: {},
  });
  assert.equal(service.contexts.size, 2);
  const bobContext = await service.contexts.get('13');
  assert.notEqual(
    aliceContext.profilePath,
    bobContext.profilePath,
  );
});

test('concurrent requests reuse one account context', async () => {
  const chromium = fakeChromium();
  const service = new BrowserService({
    chromium,
    profileRoot: 'C:\\Seraph\\test-profiles',
  });
  await Promise.all([1, 2, 3].map(() => service.invoke({
    account_id: '12',
    operation: 'list-tabs',
    arguments: {},
  })));
  assert.equal(chromium.contexts.length, 1);
  await service.close();
});

test('browser bridge validates public URLs and prevents private destinations', () => {
  assert.equal(validatePublicUrl('https://example.org/path').hostname, 'example.org');
  assert.equal(validatePublicUrl('http://[2606:4700:4700::1111]/').hostname,
    '[2606:4700:4700::1111]');
  assert.equal(validatePublicUrl('https://[3000::1]/').hostname, '[3000::1]');
  for (const url of [
    'file:///C:/Users/steph/secret.txt',
    'http://localhost/',
    'http://127.0.0.1/',
    'http://192.168.1.10/',
    'http://[fc00::1]/',
    'http://[fe80::1]/',
    'http://[2001:100::1]/',
    'http://[2001:20::1]/',
    'http://[2001:db8::1]/',
    'http://[3fff::1]/',
    'https://user:password@example.org/',
    'javascript:alert(1)',
  ]) {
    assert.throws(() => validatePublicUrl(url));
  }
});

test('browser actions use semantic locators and bounded input', async () => {
  const chromium = fakeChromium();
  const service = new BrowserService({
    chromium,
    profileRoot: 'C:\\Seraph\\test-profiles',
  });
  await service.invoke({
    account_id: '12',
    operation: 'click',
    arguments: { role: 'button', name: 'Continue', exact: true },
  });
  await service.invoke({
    account_id: '12',
    operation: 'fill',
    arguments: { label: 'Search', value: 'Seraph' },
  });
  const page = chromium.contexts[0].pages()[0];
  assert.deepEqual(page.clicked[0], {
    kind: 'role',
    value: 'button',
    options: { name: 'Continue', exact: true },
  });
  assert.deepEqual(page.filled[0], {
    kind: 'label',
    value: 'Search',
    text: 'Seraph',
  });
  await assert.rejects(() =>
    service.invoke({
      account_id: '12',
      operation: 'fill',
      arguments: { label: 'Search', value: 'x'.repeat(8193) },
    }),
  );
  let aborted = false;
  await chromium.contexts[0].routeHandler({
    request: () => ({ url: () => 'http://127.0.0.1/private' }),
    abort: async () => { aborted = true; },
    continue: async () => assert.fail('private request must never continue'),
  });
  assert.equal(aborted, true);
  await service.close();
});

test('browser source filter rejects public and untrusted subnets', () => {
  assert.equal(isAllowedSource('127.0.0.1'), true);
  assert.equal(isAllowedSource('172.18.0.1'), true);
  assert.equal(isAllowedSource('192.168.1.4'), false);
  assert.equal(isAllowedSource('8.8.8.8'), false);
});
