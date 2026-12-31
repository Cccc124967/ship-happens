/* download.js - 手机端下载面板：先把文件读进内存，再交给系统「存储到相册 / 文件」菜单。
   不再用 location.href 打开 /content，否则 iOS 独立 PWA 会进入没有返回键的预览页。 */
const DownloadSheet = (() => {
  let current = null;

  /* 触屏设备才需要先选保存方式；桌面保留原来的单击直接下载。 */
  function touchUi() {
    try {
      if (typeof matchMedia === 'function' &&
          (matchMedia('(pointer: coarse)').matches || matchMedia('(hover: none)').matches)) return true;
      return typeof navigator !== 'undefined' && navigator.maxTouchPoints > 0 &&
        /Mobi|Android|iPhone|iPad|iPod/i.test(navigator.userAgent || '');
    } catch { return false; }
  }

  function anchorDownload(href, name) {
    const a = document.createElement('a');
    a.href = href;
    if (name) a.download = name;
    a.rel = 'noopener';
    a.style.display = 'none';
    (document.body || document.documentElement).appendChild(a);
    a.click();
    a.remove();
  }

  function progressText(s) {
    return s.total > 0 ? Math.max(0, Math.min(100, Math.floor(s.loaded * 100 / s.total))) + '%' : '';
  }

  function paintProgress(s) {
    if (typeof document === 'undefined') return;
    const bar = document.querySelector('[data-save-bar]');
    const text = document.querySelector('[data-save-progress]');
    const width = s.total > 0 ? Math.max(0, Math.min(100, s.loaded * 100 / s.total)) + '%' : '0%';
    if (bar && bar.style) bar.style.width = width;
    if (text) text.textContent = progressText(s);
  }

  function redraw(s) {
    if (current !== s) return;
    modal({ type: 'save', save: s, onClose: s.onClose });
  }

  async function prepare(s, ctrl) {
    const signal = ctrl.signal;
    try {
      const result = await API.downloadBlob(s.url, {
        signal,
        onProgress: (loaded, total) => {
          if (current !== s || s.controller !== ctrl || signal.aborted) return;
          if (total > 0) s.total = total;
          s.loaded = loaded;
          paintProgress(s);
        },
      });
      if (current !== s || s.controller !== ctrl || signal.aborted) return;
      const blob = result.blob;
      s.blob = blob;
      s.size = blob.size || s.size;
      s.total = s.size;
      s.loaded = s.size;
      const headerType = (result.type || '').split(';')[0].trim();
      const mime = (s.contentType || headerType || blob.type || 'application/octet-stream').split(';')[0].trim() || 'application/octet-stream';
      s.contentType = mime;
      let shareFile = null, canShare = false;
      if (typeof File === 'function' && typeof navigator !== 'undefined' && typeof navigator.share === 'function') {
        try {
          shareFile = new File([blob], s.name, { type: mime });
          canShare = typeof navigator.canShare !== 'function' || navigator.canShare({ files: [shareFile] });
        } catch { shareFile = null; canShare = false; }
      }
      s.shareFile = shareFile;
      s.canShare = canShare;
      s.phase = 'ready';
      redraw(s);
    } catch (e) {
      if (current !== s || s.controller !== ctrl || signal.aborted) return;
      if (e && e.name === 'AbortError') return;
      s.phase = 'error';
      s.error = errText(e);
      redraw(s);
    }
  }

  function open(info, from) {
    if (current) { try { current.controller.abort(); } catch {} }
    const f = info.file || {};
    const size = Number.isFinite(+f.size) ? +f.size : 0;
    const ctrl = new AbortController();
    const s = {
      name: String(f.name || '文件'),
      size,
      total: size,
      loaded: 0,
      contentType: String(f.content_type || ''),
      url: info.url,
      phase: 'loading',
      blob: null,
      shareFile: null,
      canShare: false,
      sharing: false,
      error: '',
      controller: ctrl,
    };
    s.onClose = () => {
      try { s.controller.abort(); } catch {}
      if (current === s) current = null;
    };
    current = s;
    modal({ type: 'save', save: s, onClose: s.onClose }, from);
    prepare(s, ctrl);
  }

  function share() {
    const s = current;
    if (!s || s.phase !== 'ready' || !s.canShare || s.sharing) return;
    s.sharing = true;
    let pending;
    try {
      /* 必须在点击事件调用栈里同步进入 share；文件已经预先取好，这里不能 await。 */
      pending = navigator.share({ files: [s.shareFile], title: s.name });
    } catch (e) {
      s.sharing = false;
      if (!e || e.name !== 'AbortError') toast('没能打开系统保存菜单，可以点“仍要直接下载”');
      return;
    }
    Promise.resolve(pending).then(() => {
      if (current !== s) return;
      s.sharing = false;
      modal(null);
    }, e => {
      if (current !== s) return;
      s.sharing = false;
      if (e && e.name === 'AbortError') return;   /* 用户关掉系统菜单，留在本页 */
      toast('没能打开系统保存菜单，可以点“仍要直接下载”');
    });
  }

  function direct() {
    const s = current;
    if (!s) return;
    let blobUrl = null;
    if (s.phase === 'ready' && s.blob && typeof URL !== 'undefined' && typeof URL.createObjectURL === 'function') {
      try { blobUrl = URL.createObjectURL(s.blob); } catch {}
    }
    const href = blobUrl || s.url, name = s.name;
    modal(null);
    anchorDownload(href, name);
    if (blobUrl) {
      const timer = setTimeout(() => { try { URL.revokeObjectURL(blobUrl); } catch {} }, 60000);
      if (timer && typeof timer.unref === 'function') timer.unref();
    }
  }

  function retry() {
    const s = current;
    if (!s) return;
    try { s.controller.abort(); } catch {}
    s.controller = new AbortController();
    s.phase = 'loading';
    s.loaded = 0;
    s.error = '';
    s.blob = null;
    s.shareFile = null;
    s.canShare = false;
    s.sharing = false;
    redraw(s);
    prepare(s, s.controller);
  }

  return { touchUi, open, share, direct, retry, trigger: anchorDownload };
})();
