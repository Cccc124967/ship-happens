/* share-target.js - 接住 Android 分享面板送来的文件：从 Cache 取出后交给现有上传队列。 */
const ShareTarget = (() => {
  const CACHE = 'transit-share-v1';
  const PREFIX = '/__shared__/';
  let busy = false;

  const shareId = () => new URLSearchParams(location.search).get('share');
  const failed = () => new URLSearchParams(location.search).has('share_error');
  const keyFor = path => new URL(PREFIX + path, location.origin).href;

  function cleanUrl() {
    const url = new URL(location.href);
    if (!url.searchParams.has('share') && !url.searchParams.has('share_error')) return;
    url.searchParams.delete('share');
    url.searchParams.delete('share_error');
    history.replaceState(null, '', url.pathname + url.search + url.hash);
  }

  async function take(id) {
    if (!('caches' in window)) return null;
    const cache = await caches.open(CACHE);
    const meta = await cache.match(keyFor(id + '/meta.json'));
    if (!meta) return null;
    const data = await meta.json();
    const files = [];
    for (const item of data.items || []) {
      const response = await cache.match(item.key);
      if (!response) continue;
      files.push(new File([await response.blob()], item.name, { type: item.type || 'application/octet-stream' }));
    }
    const keys = await cache.keys();
    await Promise.all(keys
      .filter(request => request.url.includes(PREFIX + id + '/'))
      .map(request => cache.delete(request)));
    return { data, files };
  }

  async function resume() {
    if (busy || !S.user) return;
    if (failed()) {
      cleanUrl();
      toast('分享的文件太大或读取失败，请在应用内重新选择');
      return;
    }
    const id = shareId();
    if (!id) return;
    busy = true;
    try {
      const result = await take(id);
      cleanUrl();
      if (!result) { toast('分享的文件已失效，请重新分享'); return; }
      if (!result.files.length) { toast('这个分享里没有文件'); return; }
      Uploader.addFiles(result.files);
      toast(`已接收 ${result.files.length} 个分享文件`);
    } catch (error) {
      cleanUrl();
      toast('读取分享文件失败，请重新分享');
    } finally {
      busy = false;
    }
  }

  function register() {
    if (!('serviceWorker' in navigator)) return;
    if (location.protocol !== 'https:' && !['localhost', '127.0.0.1'].includes(location.hostname)) return;
    navigator.serviceWorker.register('/sw.js').catch(() => {});
  }

  register();
  return { resume };
})();
