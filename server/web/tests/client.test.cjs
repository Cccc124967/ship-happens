const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const test = require('node:test');
const assert = require('node:assert/strict');

function response(status, data) {
  return { status, ok: status >= 200 && status < 300, statusText: '', headers: { get: k => k.toLowerCase() === 'content-type' ? 'application/json' : null }, json: async () => data };
}
function client(fetch, clock = { setTimeout, clearTimeout }, extra = {}) {
  const messages = [];
  const handlers = new Map();
  const context = vm.createContext({
    console, AbortController, URLSearchParams, ...clock, fetch, confirm: () => true,
    matchMedia: extra.matchMedia || (() => ({ matches: true })),
    localStorage: { getItem: () => null, setItem() {}, removeItem() {} },
    FormData: function (form) { return Object.entries(form.values); },
    document: { addEventListener: (type, handler) => handlers.set(type, handler), getElementById: () => null, querySelector: () => ({ addEventListener() {} }), body: { classList: { remove() {}, add() {} } } },
    window: { addEventListener() {} }, location: { pathname: '/', hash: '#/account' }, history: { pushState() {} },
    render() {}, go() {}, lastKey: '/account', $: () => ({ addEventListener() {} }),
    ...extra,
  });
  context.toast = extra.toast || (s => messages.push(s));
  context.modal = extra.modal || (() => {});
  for (const file of ['store.js', 'api.js', 'data.js', 'download.js', 'actions.js', 'upload.js', 'views.js']) {
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../assets/js', file), 'utf8'), context, { filename: file });
  }
  const run = code => vm.runInContext(code, context);
  run('S.user = {id:1,username:"tester",unread_notices:0};');
  const login = values => handlers.get('submit')({
    preventDefault() {},
    target: { values, dataset: { form: 'login' }, querySelector: () => null },
  });
  return { run, messages, login };
}

test('incorrect current password keeps the login and active upload queue', async () => {
  for (const [status, code] of [[403, 'invalid_password'], [401, 'invalid_credentials']]) {
    const c = client(async () => response(status, { error: { code } }));
    c.run('S.uploads = [{uid:"active",controller:new AbortController()}];');
    await c.run('API.changePassword({current_password:"typo",new_password:"new-password-123"}).catch(()=>{})');
    assert.equal(c.run('S.user.id'), 1);
    assert.equal(c.run('S.uploads.length'), 1);
    assert.equal(c.run('S.uploads[0].controller.signal.aborted'), false);
  }
});

test('an expired session still stops transfers and requests login', async () => {
  const c = client(async () => response(401, { error: { code: 'unauthenticated' } }));
  c.run('S.uploads = [{uid:"active",controller:new AbortController()}];');
  await c.run('API.me().catch(()=>{})');
  assert.equal(c.run('S.user'), null);
  assert.equal(c.run('S.uploads.length'), 0);
});

test('failed device revocation never announces success', async () => {
  let active = true;
  const c = client(async (url, options) => {
    if (options.method === 'DELETE') return response(503, { error: { code: 'internal_error' } });
    return response(200, { items: active ? [{ id: 'other', current: false }] : [], next_cursor: null });
  });
  await c.run('A.logoutOthers()');
  assert.equal(active, true);
  assert(!c.messages.includes('其他设备已退出'));
  assert(c.messages.length > 0);
});

test('device revocation uses the account-wide operation and refreshes the list', async () => {
  const active = new Set(Array.from({ length: 105 }, (_, i) => String(i)));
  const c = client(async (url, options) => {
    if (url === '/api/v1/sessions' && options.method === 'DELETE') { active.clear(); return response(204); }
    if (url.includes('/sessions?')) return response(200, { items: [{ id: 'current', current: true }], next_cursor: null });
    return response(200, { id: 1, username: 'tester' });
  });
  await c.run('A.logoutOthers()');
  assert.equal(active.size, 0);
  assert.equal(c.run('S.sessions.length'), 1);
  assert(c.messages.includes('其他设备已退出'));
});

test('notices can load older pages and mark unread notices beyond loaded pages', async () => {
  const notices = Array.from({ length: 105 }, (_, i) => ({ id: 105 - i, read_at: null, message: 'notice' }));
  const c = client(async (url, options) => {
    if (url === '/api/v1/notices/read-all') { notices.forEach(n => { n.read_at = 1; }); return response(204); }
    if (url.includes('/notices?')) {
      const start = Number(new URL(url, 'https://example.test').searchParams.get('cursor') || 0);
      return response(200, { items: notices.slice(start, start + 50), next_cursor: start + 50 < notices.length ? String(start + 50) : null });
    }
    return response(200, { id: 1, username: 'tester', unread_notices: notices.filter(n => !n.read_at).length });
  });
  await c.run('Data.notices()');
  await c.run('Data.notices(false)');
  assert.equal(c.run('S.notices.length'), 100);
  assert.equal(c.run('S.notices[99].id'), 6);
  await c.run('A.readAllNotices()');
  assert.equal(notices.filter(n => !n.read_at).length, 0);
  assert.equal(c.run('S.user.unread_notices'), 0);
  assert(c.messages.includes('通知已全部标记为已读'));
});

test('manual refresh refetches the current route every time', async () => {
  let listCalls = 0;
  const c = client(async url => {
    if (url.startsWith('/api/v1/files?')) {
      listCalls++;
      return response(200, { items: [{ id: 'fresh', name: 'fresh.txt', size: 1, created_at: 1 }], next_cursor: null });
    }
    if (url.startsWith('/api/v1/public')) return response(200, { items: [], next_cursor: null });
    if (url === '/api/v1/shares') return response(200, { items: [] });
    return response(200, { id: 1, username: 'tester', unread_notices: 0 });
  });
  c.run('function currentKey() { return "/home"; }');
  await c.run('A.refresh()');
  await c.run('A.refresh()');
  assert.equal(listCalls, 2);
  assert.equal(c.run('S.files.length'), 1);
  assert.equal(c.messages.filter(m => m === '已同步').length, 2);
});

test('the login form disables remembering by default and submits the selected option', async () => {
  const options = [];
  const c = client(async (url, request) => {
    assert.equal(url, '/api/v1/login');
    options.push(JSON.parse(request.body).remember_me);
    return response(200, { user: { id: 1, username: 'tester' } });
  });
  const checkbox = c.run('vLogin()').match(/<input[^>]+name="remember_me"[^>]*>/)?.[0];
  assert.match(checkbox, /type="checkbox"/);
  assert.doesNotMatch(checkbox, /\bchecked\b/);
  const credentials = { username: 'tester', password: 'test-password-123' };
  await c.login(credentials);
  await c.login({ ...credentials, remember_me: 'on' });
  assert.deepEqual(options, [false, true]);
});

test('file sort resets pagination and ignores requests from a previous selection', async () => {
  const pending = [];
  const c = client(url => new Promise(resolve => {
    pending.push({ params: new URL(url, 'https://example.test').searchParams, resolve });
  }));
  const tick = () => new Promise(resolve => setImmediate(resolve));
  const reply = (index, id, next_cursor) => pending[index].resolve(response(200, { items: [{ id }], next_cursor }));

  const first = c.run('Data.files(true)');
  await tick();
  assert.equal(pending[0].params.get('sort'), 'date');
  reply(0, 'date-1', 'date-cursor');
  await first;

  c.run('S.filePage = 3; S.fileQuery = "report";');
  const previousPage = c.run('Data.files(false)');
  await tick();
  assert.equal(pending[1].params.get('cursor'), 'date-cursor');
  const byType = c.run('A.fileSort("type")');
  await tick();
  assert.equal(pending[2].params.get('sort'), 'type');
  assert.equal(pending[2].params.get('cursor'), null);
  assert.equal(c.run('S.filePage'), 1);
  assert.equal(c.run('S.fileQuery'), 'report');
  reply(2, 'type-1', 'type-cursor');
  await byType;

  reply(1, 'date-2', 'old-cursor');
  await previousPage;
  assert.equal(c.run('S.files.map(f => f.id).join()'), 'type-1');
  assert.equal(c.run('S.filesCursor'), 'type-cursor');

  const more = c.run('A.moreFiles()');
  await tick();
  assert.equal(pending[3].params.get('sort'), 'type');
  assert.equal(pending[3].params.get('cursor'), 'type-cursor');
  reply(3, 'type-2', null);
  await more;
  assert.equal(c.run('S.files.map(f => f.id).join()'), 'type-1,type-2');
});

test('a batch of small files coalesces account refreshes and keeps uploading', async () => {
  const requests = [], timers = new Map();
  let timerID = 0, uploads = 0;
  const clock = {
    setTimeout(fn) { timers.set(++timerID, fn); return timerID; },
    clearTimeout(id) { timers.delete(id); },
  };
  const c = client(async (url, request) => {
    requests.push({ url, payload: request.body });
    if (url === '/api/v1/uploads') return response(201, { id: String(++uploads) });
    if (url === '/api/v1/me') return response(429, { error: { code: 'control_rate_limited' } });
    return response(200, { items: [], next_cursor: null });
  }, clock);
  c.run(`API.uploadPatch = async (id, offset, blob) => ({ offset: offset + blob.size, fileId: id });
    S.keep = '24h';
    S.folderID = '1'.repeat(32);
    const files = Array.from({ length: 64 }, (_, i) => ({
      name: 'file-' + i + '.txt', size: 1, slice: () => ({ size: 1 }),
    }));
    Uploader.addFiles(files, S.folderID);`);
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(uploads, 64);
  assert.equal(c.run('S.uploads.length'), 0);
  assert.equal(requests.filter(request => request.url === '/api/v1/me').length, 0);
  assert.equal(timers.size, 1);
  for (const request of requests) assert.equal(JSON.parse(request.payload).folder_id, '1'.repeat(32));
  await [...timers.values()][0]();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(requests.filter(request => request.url === '/api/v1/me').length, 1);
  assert.equal(c.run('S.uploads.length'), 0);
});

function downloadDocument(clicks) {
  return {
    addEventListener() {}, getElementById: () => null, querySelector: () => null,
    createElement(tag) {
      return {
        tag, style: {}, href: '', download: '',
        click() { clicks.push({ href: this.href, download: this.download }); },
        remove() { this.removed = true; },
      };
    },
    body: { classList: { remove() {}, add() {} }, appendChild(el) { el.appended = true; } },
    documentElement: {},
  };
}

function blobResponse(content, type) {
  return {
    ok: true, status: 200, statusText: 'OK',
    headers: { get: k => k.toLowerCase() === 'content-type' ? type : null },
    blob: async () => content,
  };
}

function mobileExtra(overrides = {}) {
  const modals = [];
  const shares = [];
  const extra = {
    modal: m => modals.push(m),
    matchMedia: q => ({ matches: q.includes('coarse') }),
    navigator: {
      maxTouchPoints: 5, userAgent: 'iPhone',
      canShare: d => Array.isArray(d.files) && d.files.length === 1,
      share: async d => { shares.push(d); },
    },
    document: downloadDocument([]),
    Blob, File,
    ...overrides,
  };
  return { extra, modals, shares };
}

const tick = () => new Promise(resolve => setImmediate(resolve));

test('mobile download opens a save sheet and shares the prepared file without navigating', async () => {
  const requests = [];
  const content = new Blob(['video-bytes'], { type: 'video/mp4' });
  const { extra, modals, shares } = mobileExtra();
  const c = client(async (url, init = {}) => {
    requests.push({ url, method: init.method || 'GET' });
    return blobResponse(content, 'video/mp4');
  }, undefined, extra);
  c.run('S.files = [{ id: "clip1", name: "clip.mp4", size: 11, content_type: "video/mp4" }];');
  await c.run('A.download("clip1", { dataset: {} })');
  await tick();

  assert.equal(modals[0].type, 'save');
  const state = modals.at(-1).save;
  assert.equal(state.phase, 'ready');
  assert.equal(state.canShare, true);
  assert.equal(state.name, 'clip.mp4');
  assert.equal(state.size, 11);
  assert.deepEqual(requests, [{ url: '/api/v1/files/clip1/content', method: 'GET' }]);
  assert.equal(c.run('location.href'), undefined);

  c.run('A.saveShare()');
  assert.equal(shares.length, 1);
  assert.equal(shares[0].title, 'clip.mp4');
  assert.equal(shares[0].files.length, 1);
  assert.equal(shares[0].files[0].name, 'clip.mp4');
  assert.equal(shares[0].files[0].type, 'video/mp4');
  assert.equal(await shares[0].files[0].text(), 'video-bytes');
  await tick();
  assert.equal(modals.at(-1), null);
});

test('desktop download stays a one-click download anchor', async () => {
  const requests = [], clicks = [], modals = [];
  const c = client(async (url, init = {}) => {
    requests.push({ url, method: init.method });
    return response(200, {});
  }, undefined, {
    modal: m => modals.push(m),
    matchMedia: () => ({ matches: false }),
    document: downloadDocument(clicks),
  });
  c.run('S.files = [{ id: "doc1", name: "report.txt", size: 3, content_type: "text/plain" }];');
  await c.run('A.download("doc1", { dataset: {} })');

  assert.deepEqual(requests, [{ url: '/api/v1/files/doc1/content', method: 'HEAD' }]);
  assert.equal(modals.length, 0);
  assert.deepEqual(clicks, [{ href: '/api/v1/files/doc1/content', download: 'report.txt' }]);
  assert.equal(c.run('location.href'), undefined);
});

test('cancelling the system save sheet is not reported as an error and keeps the sheet open', async () => {
  const content = new Blob(['image'], { type: 'image/png' });
  const { extra, modals, shares } = mobileExtra();
  extra.navigator.share = async () => {
    const e = new Error('cancelled');
    e.name = 'AbortError';
    throw e;
  };
  const c = client(async () => blobResponse(content, 'image/png'), undefined, extra);
  c.run('S.files = [{ id: "pic1", name: "photo.png", size: 5, content_type: "image/png" }];');
  await c.run('A.download("pic1", { dataset: {} })');
  await tick();
  const state = modals.at(-1).save;
  assert.equal(state.phase, 'ready');
  c.run('A.saveShare()');
  await tick();
  assert.equal(state.sharing, false);
  assert.equal(modals.at(-1).save, state);
  assert.equal(c.messages.some(m => /没能打开/.test(m)), false);
  assert.equal(shares.length, 0);
});

test('a failed preparation can be retried and the direct button falls back to an anchor', async () => {
  const content = new Blob(['ok'], { type: 'text/plain' });
  const clicks = [];
  const { extra, modals } = mobileExtra({ document: downloadDocument(clicks) });
  let calls = 0;
  const c = client(async () => {
    if (++calls === 1) return response(503, { error: { code: 'internal_error' } });
    return blobResponse(content, 'text/plain');
  }, undefined, extra);
  c.run('S.files = [{ id: "note1", name: "note.txt", size: 2, content_type: "text/plain" }];');
  await c.run('A.download("note1", { dataset: {} })');
  await tick();
  assert.equal(modals.at(-1).save.phase, 'error');
  assert.equal(modals.at(-1).save.error, '服务器内部错误');

  c.run('A.saveRetry()');
  await tick();
  assert.equal(modals.at(-1).save.phase, 'ready');
  assert.equal(calls, 2);

  c.run('A.saveDirect()');
  assert.equal(modals.at(-1), null);
  assert.deepEqual(clicks, [{ href: '/api/v1/files/note1/content', download: 'note.txt' }]);
});

test('the save sheet explains album and file destinations for video and offers retry on failure', () => {
  const ctx = vm.createContext({ console });
  for (const file of ['utils.js', 'dialogs.js']) {
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../assets/js', file), 'utf8'), ctx, { filename: file });
  }
  const ready = vm.runInContext(`mSave({ save: {
    name: 'bandicam 2026-12-19 09-07-23-10-375.mp4', size: 1940000, contentType: 'video/mp4',
    phase: 'ready', canShare: true, loaded: 0, total: 0, error: '',
  } })`, ctx);
  assert.match(ready, /保存到相册 \/ 文件…/);
  assert.match(ready, /存储视频/);
  assert.match(ready, /data-act="saveShare"/);
  const failed = vm.runInContext(`mSave({ save: {
    name: 'a & b.txt', size: 1, contentType: 'text/plain', phase: 'error', canShare: false,
    loaded: 0, total: 1, error: '网络连接失败，请检查网络后重试',
  } })`, ctx);
  assert.match(failed, /data-act="saveRetry"/);
  assert.match(failed, /a &amp; b\.txt/);
  assert.match(failed, /网络连接失败/);
});
