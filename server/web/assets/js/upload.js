/* 8 MiB 分片；进度与服务器已确认的偏移分开保存。 */
const Uploader = (() => {
  const CHUNK = 8 * 1024 * 1024;
  let seq = 0, pumping = false, refreshTimer = 0;
  function paint(u) {
    const el = document.getElementById('up-' + u.id);
    if (!el) return;
    const bar = el.querySelector('.bar i'), txt = el.querySelector('.up-txt');
    if (bar) bar.style.width = pct(u) + '%';
    if (txt) txt.textContent = upText(u);
  }
  function addFiles(list, folderID = 'root') {
    addEntries(Array.from(list, file => ({ file, folderID })));
  }
  function addEntries(entries) {
    if (!S.user) return;
    for (const { file, folderID } of entries) {
      if (!file.size) { toast('空文件无法上传'); continue; }
      if (S.limits && file.size > S.limits.max_file_size) {
        toast('「' + file.name + '」超过服务器单文件上限'); continue;
      }
      S.uploads.push({
        id: 'u' + (++seq), uid: null, file, folderID, name: file.name, size: file.size,
        content_type: file.type || 'application/octet-stream',
        retention: S.keep === 'persistent' ? { retention: 'persistent' } : { retention: 'temporary', expires_in: S.keep },
        received: 0, sent: 0, paused: false, canceled: false, status: 'queued',
        controller: null, running: null, canceling: null,
      });
    }
    render(); pump();
  }
  async function refresh() {
    try { await Promise.all([Data.files(true), Data.me()]); }
    catch (e) { if (e.status !== 401) toast('文件状态已保存，刷新列表失败，请重试'); }
    render();
  }
  function scheduleRefresh() {
    // A folder can finish many small files in one control-request window.
    if (refreshTimer) return;
    refreshTimer = setTimeout(() => {
      refreshTimer = 0;
      if (S.user) refresh();
    }, 750);
  }
  async function completed(u) {
    try {
      const file = await API.file(u.uid);
      return file.id === u.uid && file.size === u.size;
    } catch (e) { if (e.status === 404) return false; throw e; }
  }
  async function reconcile(u) {
    try {
      const head = await API.headUpload(u.uid);
      if (head.length !== u.size || !Number.isSafeInteger(head.offset) || head.offset < 0 || head.offset > u.size) {
        throw new Error('服务器返回了无效的上传进度');
      }
      u.received = u.sent = head.offset;
      return false;
    } catch (e) {
      if (e.status === 404 && await completed(u)) return true;
      throw e;
    }
  }
  function finish(u) {
    u.status = 'done';
    S.uploads = S.uploads.filter(x => x !== u);
    toast('「' + u.name + '」上传完成');
    scheduleRefresh();
  }
  async function start(u) {
    u.status = 'uploading'; u.error = null;
    u.controller = new AbortController();
    render();
    try {
      if (!u.uid) {
        // Do not abort creation: retain the returned ID so cancellation can release its quota.
        const created = await API.createUpload({
          name: u.name, size: u.size, ...u.retention,
          folder_id: u.folderID === 'root' ? undefined : u.folderID,
        });
        u.uid = created.data.id;
        if (u.canceled) return;
        scheduleRefresh();
      } else if (await reconcile(u)) {
        if (!u.canceled) finish(u);
        return;
      }
      let reconciled = false;
      while (u.received < u.size && !u.paused && !u.canceled) {
        const offset = u.received, end = Math.min(offset + CHUNK, u.size);
        try {
          const result = await API.uploadPatch(u.uid, offset, u.file.slice(offset, end), loaded => {
            u.sent = Math.min(end, offset + loaded); paint(u);
          }, u.controller.signal);
          if (!Number.isSafeInteger(result.offset) || result.offset <= offset || result.offset > end) {
            throw new Error('服务器返回了无效的上传进度');
          }
          u.received = u.sent = result.offset;
          if (result.fileId === u.uid) { finish(u); return; }
        } catch (e) {
          if (u.canceled || e.name === 'AbortError') throw e;
          // The final PATCH may have committed even when its response was lost.
          if (e.status === 0 || e.code === 'upload_offset_mismatch' || e.status === 404) {
            if (await reconcile(u)) { finish(u); return; }
            if (!reconciled && e.code === 'upload_offset_mismatch') { reconciled = true; continue; }
          }
          throw e;
        }
      }
      if (u.canceled) return;
      if (u.received === u.size && await completed(u)) { finish(u); return; }
      u.status = 'paused'; u.paused = true;
    } catch (e) {
      if (u.canceled) return;
      u.sent = u.received;
      if (e.name === 'AbortError') {
        u.status = u.paused ? 'paused' : 'queued';
      } else {
        u.status = 'error'; u.error = e; toast(errText(e));
      }
    } finally { render(); }
  }
  async function pump() {
    if (pumping) return;
    pumping = true;
    try {
      for (;;) {
        const u = S.uploads.find(x => x.status === 'queued' && !x.paused && !x.canceled);
        if (!u) break;
        u.running = start(u);
        await u.running;
        u.running = null;
      }
    } finally { pumping = false; }
  }
  function toggle(id) {
    const u = S.uploads.find(x => x.id === id);
    if (!u || u.canceling) return;
    if (u.paused || u.status === 'error') {
      u.paused = false; u.status = 'queued'; render(); pump();
    } else {
      u.paused = true; u.controller?.abort();
      if (!u.running) u.status = 'paused';
      render();
    }
  }
  async function cancel(id) {
    const u = S.uploads.find(x => x.id === id);
    if (!u) return true;
    if (u.canceling) return u.canceling;
    u.canceled = true; u.controller?.abort();
    u.canceling = (async () => {
      try {
        // Wait for an in-flight create/PATCH before DELETE; never leak an unseen allocation.
        if (u.running) await u.running;
        if (u.status === 'done') return true;
        if (u.uid) {
          try { await API.deleteUpload(u.uid); }
          catch (e) {
            if (e.status !== 404) throw e;
            if (await completed(u)) { finish(u); return true; }
          }
        }
        S.uploads = S.uploads.filter(x => x !== u);
        await refresh(); toast('已取消上传'); return true;
      } catch (e) {
        u.canceled = false; u.paused = true; u.status = 'error'; u.error = e;
        toast('取消失败，请再次取消：' + errText(e)); render(); return false;
      } finally { u.canceling = null; }
    })();
    return u.canceling;
  }
  async function cancelAll() {
    // Mark all tasks first so the pump cannot start another queued upload.
    S.uploads.forEach(u => { u.paused = true; u.controller?.abort(); });
    const results = await Promise.all(S.uploads.map(u => cancel(u.id)));
    return results.every(Boolean);
  }
  function stop() {
    clearTimeout(refreshTimer);
    refreshTimer = 0;
    S.uploads.forEach(u => { u.canceled = true; u.controller?.abort(); });
    S.uploads = [];
  }
  return { addFiles, addEntries, toggle, cancel, cancelAll, stop };
})();

window.addEventListener('beforeunload', e => {
  if (S.uploads.length) { e.preventDefault(); e.returnValue = ''; }
});
