/* sw.js - 接收 Android 分享面板发来的 multipart POST，把文件暂存到 Cache，再 303 跳回应用。
 * 只有 POST /share-target 会被拦截，其他请求一律交回浏览器。 */
const CACHE = 'transit-share-v1';
const PREFIX = '/__shared__/';

self.addEventListener('install', event => {
  event.waitUntil(self.skipWaiting());
});

self.addEventListener('activate', event => {
  event.waitUntil(self.clients.claim());
});

self.addEventListener('fetch', event => {
  const url = new URL(event.request.url);
  if (event.request.method === 'POST' && url.origin === self.location.origin && url.pathname === '/share-target') {
    event.respondWith(receive(event.request));
  }
});

async function receive(request) {
  try {
    const form = await request.formData();
    const id = randomId();
    const cache = await caches.open(CACHE);
    const items = [];
    for (const file of form.getAll('files')) {
      if (!(file instanceof File)) continue;
      const key = new URL(PREFIX + id + '/' + encodeURIComponent(file.name), self.location.origin).href;
      await cache.put(key, new Response(file, {
        headers: {
          'Content-Type': file.type || 'application/octet-stream',
          'X-File-Name': encodeURIComponent(file.name),
        },
      }));
      items.push({ key, name: file.name, type: file.type, size: file.size });
    }
    const meta = {
      id,
      at: Date.now(),
      items,
      title: text(form.get('title')),
      text: text(form.get('text')),
      url: text(form.get('url')),
    };
    await cache.put(new URL(PREFIX + id + '/meta.json', self.location.origin).href,
      new Response(JSON.stringify(meta), { headers: { 'Content-Type': 'application/json' } }));
    return Response.redirect(new URL('/?share=' + id + '#/home', self.location.origin).href, 303);
  } catch (error) {
    return Response.redirect(new URL('/?share_error=1#/home', self.location.origin).href, 303);
  }
}

function text(value) {
  return typeof value === 'string' ? value : '';
}

function randomId() {
  if (self.crypto && crypto.randomUUID) return crypto.randomUUID();
  const bytes = new Uint8Array(16);
  crypto.getRandomValues(bytes);
  return Array.from(bytes, byte => byte.toString(16).padStart(2, '0')).join('');
}
