import { promises as dns } from 'node:dns';
import net from 'node:net';
import path from 'node:path';

const MAX_TEXT_BYTES = 8192;
const MAX_PAGE_TEXT = 12000;
const MAX_TABS = 32;
const MAX_CONTEXTS = 32;
const MAX_INDEX = 100;
const ALLOWED_ROLES = new Set([
  'button',
  'checkbox',
  'link',
  'menuitem',
  'radio',
  'tab',
]);
const ALLOWED_KEYS = new Set([
  'Enter',
  'Tab',
  'Escape',
  'ArrowDown',
  'ArrowUp',
  'ArrowLeft',
  'ArrowRight',
  'PageDown',
  'PageUp',
  'Home',
  'End',
  'Space',
]);

function assertOnlyKeys(value, allowed) {
  for (const key of Object.keys(value)) {
    if (!allowed.has(key)) throw new Error(`unsupported argument: ${key}`);
  }
}

function boundedString(value, name, maximum, allowEmpty = false) {
  if (typeof value !== 'string' || (!allowEmpty && value.length === 0) ||
      Buffer.byteLength(value, 'utf8') > maximum ||
      value.includes('\0')) {
    throw new Error(`${name} is invalid`);
  }
  return value;
}

function boundedIndex(value, name, maximum = MAX_INDEX) {
  if (!Number.isInteger(value) || value < 0 || value > maximum) {
    throw new Error(`${name} must be an integer in 0..${maximum}`);
  }
  return value;
}

function isPublicAddress(address) {
  const normalized = address.toLowerCase().replace(/^::ffff:/, '');
  if (net.isIPv4(normalized)) {
    const octets = normalized.split('.').map(Number);
    const [a, b] = octets;
    const c = octets[2];
    return !(a === 0 || a === 10 || a === 127 ||
      (a === 100 && b >= 64 && b <= 127) ||
      (a === 169 && b === 254) ||
      (a === 172 && b >= 16 && b <= 31) ||
      (a === 192 && (b === 0 || b === 2 || b === 168) &&
        (b !== 0 || c === 0)) ||
      (a === 198 && b === 51 && c === 100) ||
      (a === 203 && b === 0 && c === 113) ||
      (a === 192 && b === 88 && c === 99) ||
      (a === 198 && (b === 18 || b === 19)) ||
      a >= 224);
  }
  if (net.isIPv6(normalized)) {
    const first = Number.parseInt(normalized.slice(0, 4), 16);
    if (first < 0x2000 || first > 0x3fff) return false;
    const second = Number.parseInt(normalized.split(':')[1] || '0', 16);
    if (normalized.startsWith('2001:') &&
        (second <= 0x01ff || second === 0x0020 || second === 0x0db8)) {
      return false;
    }
    if (normalized.startsWith('2002:')) return false;
    return !normalized.startsWith('3fff:') || second >= 0x1000;
  }
  return false;
}

export function validatePublicUrl(value) {
  const input = boundedString(value, 'url', 2048);
  let url;
  try {
    url = new URL(input);
  } catch {
    throw new Error('url must be an absolute public HTTP(S) URL');
  }
  if (!['http:', 'https:'].includes(url.protocol) ||
      !url.hostname || url.username || url.password ||
      url.hostname.toLowerCase() === 'localhost' ||
      url.hostname.endsWith('.localhost') ||
      (net.isIP(url.hostname.replace(/^\[|\]$/g, '')) &&
        !isPublicAddress(url.hostname.replace(/^\[|\]$/g, '')))) {
    throw new Error('url must target a public HTTP(S) host without credentials');
  }
  return url;
}

async function assertPublicDestination(urlText) {
  const url = validatePublicUrl(urlText);
  const host = url.hostname.replace(/^\[|\]$/g, '');
  if (net.isIP(host)) return;
  const addresses = await dns.lookup(host, { all: true, verbatim: true });
  if (addresses.length === 0 ||
      addresses.some((entry) => !isPublicAddress(entry.address))) {
    throw new Error('browser request to a private or reserved network is blocked');
  }
}

function sanitizedUrl(value) {
  const url = new URL(value);
  url.username = '';
  url.password = '';
  url.search = '';
  url.hash = '';
  return url.toString();
}

function pageIndex(argumentsValue) {
  return argumentsValue.tab_index === undefined
    ? 0
    : boundedIndex(argumentsValue.tab_index, 'tab_index', MAX_TABS - 1);
}

function requireUnique(locator, index, operation) {
  return locator.count().then((count) => {
    if (count === 0) throw new Error('browser target was not found');
    if (index === undefined && count !== 1) {
      throw new Error('browser target is ambiguous; specify its index');
    }
    if (index !== undefined && index >= count) {
      throw new Error('browser target index is out of range');
    }
    return index === undefined ? locator : locator.nth(index);
  }).then(operation);
}

export class BrowserService {
  constructor({ chromium, profileRoot, maxContexts = MAX_CONTEXTS }) {
    if (!chromium || !profileRoot) {
      throw new TypeError('Chromium and an isolated browser profile path are required');
    }
    this.chromium = chromium;
    this.profileRoot = profileRoot;
    this.maxContexts = maxContexts;
    this.contexts = new Map();
    this.queues = new Map();
  }

  async contextFor(accountId) {
    if (!/^[1-9][0-9]{0,11}$/.test(accountId)) {
      throw new Error('account_id must be a numeric Seraph account ID');
    }
    const existing = this.contexts.get(accountId);
    if (existing) return existing;
    if (this.contexts.size >= this.maxContexts) {
      throw new Error('the isolated browser context limit has been reached');
    }
    const profile = path.join(this.profileRoot, `account-${accountId}`);
    const pending = this.launchContext(accountId, profile);
    this.contexts.set(accountId, pending);
    try {
      return await pending;
    } catch (error) {
      if (this.contexts.get(accountId) === pending) {
        this.contexts.delete(accountId);
      }
      throw error;
    }
  }

  async launchContext(accountId, profile) {
    const context = await this.chromium.launchPersistentContext(profile, {
      channel: 'chrome',
      headless: false,
      args: [
        '--disable-sync',
        '--no-first-run',
        '--no-default-browser-check',
        '--disable-features=PasswordManagerOnboarding,AutofillServerCommunication',
      ],
      viewport: { width: 1280, height: 900 },
    });
    await context.route('**/*', async (route) => {
      try {
        await assertPublicDestination(route.request().url());
        await route.continue();
      } catch {
        await route.abort('blockedbyclient');
      }
    });
    const pending = this.contexts.get(accountId);
    context.on('close', () => {
      if (this.contexts.get(accountId) === pending) {
        this.contexts.delete(accountId);
      }
    });
    return context;
  }

  async currentPage(context, argumentsValue) {
    const pages = context.pages();
    const index = pageIndex(argumentsValue);
    if (!pages[index]) throw new Error('browser tab was not found');
    return pages[index];
  }

  async pageState(page) {
    const [title, text, details] = await Promise.all([
      page.title(),
      page.locator('body').innerText({ timeout: 5000 }),
      page.evaluate(() => {
        const clip = (value, max = 256) =>
          (value || '').trim().replace(/\s+/g, ' ').slice(0, max);
        const links = [...document.querySelectorAll('a[href]')].slice(0, 50)
          .map((anchor) => ({
            text: clip(anchor.innerText || anchor.getAttribute('aria-label')),
            url: (() => {
              const target = new URL(anchor.href);
                  if (!['http:', 'https:'].includes(target.protocol)) return '';
                  target.username = '';
              target.password = '';
              target.search = '';
              target.hash = '';
              return target.toString();
            })(),
          })).filter((link) => link.url !== '');
        const controls = [...document.querySelectorAll(
          'button,input,textarea,select,[role="button"]',
        )].slice(0, 50).map((element) => ({
          tag: element.tagName.toLowerCase(),
          type: clip(element.getAttribute('type'), 32),
          label: clip(element.getAttribute('aria-label') ||
            element.getAttribute('placeholder') ||
            element.labels?.[0]?.innerText ||
            element.innerText),
          disabled: Boolean(element.disabled),
        }));
        return {
          links,
          controls,
          headings: [...document.querySelectorAll('h1,h2,h3')]
            .slice(0, 30).map((heading) => clip(heading.innerText)),
        };
      }),
    ]);
    return {
      url: sanitizedUrl(page.url()),
      title: title.slice(0, 512),
      text: text.slice(0, MAX_PAGE_TEXT),
      ...details,
    };
  }

  async invoke(request) {
    const accountId = request?.account_id;
    if (typeof accountId !== 'string' ||
        !/^[1-9][0-9]{0,11}$/.test(accountId)) {
      throw new Error('account_id must be a numeric Seraph account ID');
    }
    const previous = this.queues.get(accountId) ?? Promise.resolve();
    const execute = () => this.execute(request);
    const current = previous.then(execute, execute);
    this.queues.set(accountId, current);
    try {
      return await current;
    } finally {
      if (this.queues.get(accountId) === current) {
        this.queues.delete(accountId);
      }
    }
  }

  async execute({ account_id: accountId, operation, arguments: args }) {
    const context = await this.contextFor(accountId);
    if (!args || typeof args !== 'object' || Array.isArray(args)) {
      throw new Error('arguments must be a JSON object');
    }
    if (operation === 'list-tabs') {
      assertOnlyKeys(args, new Set());
      return {
        tabs: await Promise.all(context.pages().slice(0, MAX_TABS).map(
          async (page, index) => ({
            tab_index: index,
            url: sanitizedUrl(page.url()),
            title: (await page.title()).slice(0, 512),
          }),
        )),
      };
    }
    if (operation === 'open-url') {
      assertOnlyKeys(args, new Set(['url', 'tab_index']));
      const target = validatePublicUrl(args.url);
      const page = await this.currentPage(context, {
        tab_index: args.tab_index,
      });
      await assertPublicDestination(target.href);
      await page.goto(target.href, {
        waitUntil: 'domcontentloaded',
        timeout: 20000,
      });
      return this.pageState(page);
    }
    const page = await this.currentPage(context, args);
    if (operation === 'get-page-state') {
      assertOnlyKeys(args, new Set(['tab_index']));
      return this.pageState(page);
    }
    if (operation === 'click') {
      assertOnlyKeys(args, new Set(['tab_index', 'role', 'name', 'exact', 'index']));
      const role = boundedString(args.role, 'role', 32);
      const name = boundedString(args.name, 'name', 512);
      const exact = args.exact === undefined ? true : args.exact;
      if (!ALLOWED_ROLES.has(role) || typeof exact !== 'boolean') {
        throw new Error('click requires an allowed role and boolean exact flag');
      }
      const locator = page.getByRole(role, { name, exact });
      const index = args.index === undefined
        ? undefined
        : boundedIndex(args.index, 'index');
      return requireUnique(locator, index, async (target) => {
        await target.click({ timeout: 10000 });
        return this.pageState(page);
      });
    }
    if (operation === 'fill') {
      assertOnlyKeys(args, new Set(['tab_index', 'label', 'value', 'index']));
      const label = boundedString(args.label, 'label', 512);
      const value = boundedString(args.value, 'value', MAX_TEXT_BYTES, true);
      const locator = page.getByLabel(label, { exact: true });
      const index = args.index === undefined
        ? undefined
        : boundedIndex(args.index, 'index');
      return requireUnique(locator, index, async (target) => {
        await target.fill(value, { timeout: 10000 });
        return { filled: true, page: await this.pageState(page) };
      });
    }
    if (operation === 'press-key') {
      assertOnlyKeys(args, new Set(['tab_index', 'label', 'key', 'index']));
      const label = boundedString(args.label, 'label', 512);
      const key = boundedString(args.key, 'key', 32);
      if (!ALLOWED_KEYS.has(key)) throw new Error('key is not allowlisted');
      const locator = page.getByLabel(label, { exact: true });
      const index = args.index === undefined
        ? undefined
        : boundedIndex(args.index, 'index');
      return requireUnique(locator, index, async (target) => {
        await target.press(key, { timeout: 10000 });
        return this.pageState(page);
      });
    }
    if (operation === 'scroll') {
      assertOnlyKeys(args, new Set(['tab_index', 'delta_y']));
      if (!Number.isInteger(args.delta_y) || args.delta_y < -2000 ||
          args.delta_y > 2000 || args.delta_y === 0) {
        throw new Error('delta_y must be a non-zero integer in -2000..2000');
      }
      await page.mouse.wheel(0, args.delta_y);
      return this.pageState(page);
    }
    throw new Error('unsupported browser operation');
  }

  async close() {
    const contexts = await Promise.all([...this.contexts.values()]);
    await Promise.all(contexts.map((context) => context.close()));
    this.contexts.clear();
  }
}
