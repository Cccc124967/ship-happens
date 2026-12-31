/* actions.js - 事件委托动作：所有数据操作走 API，成功后刷新对应数据 */
const calm = matchMedia('(prefers-reduced-motion: reduce)').matches;
let revealFiles = false;

const ERR_TEXT = {
  invalid_credentials: '用户名或密码错误',
  unauthenticated: '请先登录',
  quota_exceeded: '空间配额不足',
  file_too_large: '文件超过服务器单文件上限',
  insufficient_storage: '服务器存储空间不足',
  network_error: '网络连接中断，请重试',
  insufficient_disk: '服务器磁盘空间不足',
  too_many_requests: '请求过于频繁，请稍后重试',
  control_rate_limited: '操作过于频繁，请稍后重试',
  ip_cooldown: '请求过于频繁，请稍后再试',
  ip_banned: '尝试次数过多，已临时封禁',
  account_frozen: '账号已冻结，请联系管理员',
  protection_unavailable: '防护服务暂时不可用，请稍后重试',
  forbidden: '没有权限执行此操作',
  untrusted_source: '请求来源不可信',
  not_previewable: '该类型不支持预览，请下载',
  preview_forbidden: '该文件不允许预览',
  invalid_preview_signature: '预览链接已失效，请重新打开',
  upload_offset_mismatch: '上传偏移不一致，已尝试续传',
  upload_concurrency: '上传任务数已到上限，请完成或取消其他设备上的上传后重试',
  download_concurrency: '同时下载数已到上限，请等当前下载结束',
  unlock_required: '请先输入取件码',
  pickup_locked: '取件码错误次数过多，该链接已临时锁定',
  invalid_code: '取件码或邀请码错误',
  invalid_password: '密码错误',
  invalid_confirmation: '确认短语不正确',
  share_expired: '分享已过期',
  share_revoked: '分享已撤销',
  invalid_origin: 'Origin 不匹配（检查访问地址）',
  invalid_json: '请求格式错误',
  username_taken: '用户名已存在',
  file_not_found: '文件不存在',
  folder_not_found: '文件夹不存在或不可访问',
  invalid_folder: '文件夹名称、层级或路径无效',
  notice_not_found: '通知不存在',
  invalid_limit: '请求参数错误',
  internal_error: '服务器内部错误',
  not_found: '资源不存在',
};
function errText(e) {
  if (e?.code === 'upload_concurrency' || e?.code === 'download_concurrency') return ERR_TEXT[e.code];
  if (e?.status === 429) return '操作过于频繁，请在 ' + (e.retryAfter || '几') + ' 秒后重试';
  if (e instanceof TypeError) return '网络连接失败，请检查网络后重试';
  return (e && (ERR_TEXT[e.code] || e.message)) || '操作失败';
}

function fileFor(ctx, id) {
  if (ctx === 'public') return S.pub.find(p => p.id === id) || null;
  if (ctx === 'share') return shareFile(S.pickup);
  return find(id);
}
function contentUrl(ctx, id, token) {
  if (ctx === 'public') return API.publicContentUrl(id);
  if (ctx === 'share') return API.shareContentUrl(token);
  return API.fileContentUrl(id);
}
function applyTheme(next) {
  document.documentElement.dataset.theme = next;
  try { localStorage.setItem('theme', next); } catch {}
  prefsSave({ theme: next });
  syncThemeColor();
}

const A = {
  tab(id) { S.reg = !!id; S.forgot = false; render(); },
  forgot(id) { S.forgot = id === '1'; S.reg = false; render(); },
  toggleFiles() { S.filesCollapsed = !S.filesCollapsed; prefsSave({ filesCollapsed: S.filesCollapsed }); revealFiles = !S.filesCollapsed; render(); revealFiles = false; },
  filePage(id) { S.filePage = Math.max(1, +id || 1); render(); },
  async fileSort(id) {
    if (!Data.setFileSort(id)) return;
    prefsSave({ fileSort: id });
    const loading = Data.files(true);
    render();
    try { await loading; }
    catch (error) { if (error.status !== 401) toast(errText(error)); }
    finally { if (S.fileSort === id) render(); }
  },
  theme(id, el) {
    const root = document.documentElement, next = root.dataset.theme === 'dark' ? 'light' : 'dark';
    const apply = () => { applyTheme(next); };
    const refreshSettings = () => { if (lastKey === '/settings') render(); };
    if (!document.startViewTransition || calm) {
      root.classList.add('theme-fade'); apply(); refreshSettings();
      setTimeout(() => root.classList.remove('theme-fade'), 500); return;
    }
    const r = el.getBoundingClientRect(), x = r.left + r.width / 2, y = r.top + r.height / 2;
    const rad = Math.hypot(Math.max(x, innerWidth - x), Math.max(y, innerHeight - y));
    document.startViewTransition(apply).ready.then(() => root.animate(
      { clipPath: [`circle(0px at ${x}px ${y}px)`, `circle(${rad}px at ${x}px ${y}px)`] },
      { duration: 520, easing: 'cubic-bezier(.4,0,.2,1)', pseudoElement: '::view-transition-new(root)' },
    )).catch(() => {}).finally(refreshSettings);
  },
  setTheme(id) {
    const next = id === 'light' ? 'light' : 'dark';
    if (document.documentElement.dataset.theme === next) return;
    applyTheme(next); render();
  },
  setView(id) {
    S.view = id === 'list' ? 'list' : 'grid';
    prefsSave({ view: S.view }); S.filePage = 1; render();
  },
  setPageSize(id) {
    const n = [12, 24, 48].includes(+id) ? +id : 12;
    S.pageSize = n; prefsSave({ pageSize: n }); S.filePage = 1; render();
  },
  setKeep(id) {
    S.keep = ['24h', '168h', '720h', 'persistent'].includes(id) ? id : '168h';
    prefsSave({ keep: S.keep }); render();
  },
  setCollapsed(id) {
    S.filesCollapsed = id === '1';
    prefsSave({ filesCollapsed: S.filesCollapsed }); render();
  },
  resetPrefs() {
    S.prefs = { ...DEFAULT_PREFS };
    S.view = DEFAULT_PREFS.view;
    S.pageSize = DEFAULT_PREFS.pageSize;
    S.keep = DEFAULT_PREFS.keep;
    S.filesCollapsed = DEFAULT_PREFS.filesCollapsed;
    Data.setFileSort(DEFAULT_PREFS.fileSort);
    try { localStorage.removeItem(PREFS_KEY); localStorage.removeItem('theme'); } catch {}
    document.documentElement.dataset.theme = DEFAULT_PREFS.theme;
    syncThemeColor();
    toast('已恢复默认偏好');
    render();
  },
  async logout() {
    try {
      if (!await Uploader.cancelAll()) return;
      await API.logout();
      S.user = null;
      if (typeof Live !== 'undefined') Live.stop();
      Data.resetSession(); lastKey = null;
      history.pushState(null, '', '/#/login'); render();
    } catch (e) { toast(errText(e)); }
  },
  needLogin() {
    S.back = location.pathname.startsWith('/s/') ? location.pathname : (location.hash || '#/home');
    history.pushState(null, '', '/#/login');
    modal(null);
    render();
  },
  retry() { Data.resetRoute(); render(); },
  async refresh() {
    if (!S.user) return;
    Data.resetRoute();
    if (await Data.prime(currentKey())) toast('已同步');
  },
  pick() { $('#picker').click(); },
  pickFolder() {
    const picker = $('#folderPicker');
    if (!('webkitdirectory' in picker)) return toast('当前浏览器不支持选择文件夹，可以拖入文件夹或选择普通文件');
    picker.click();
  },
  keep(id) { S.keep = id; prefsSave({ keep: id }); render(); },
  view(id) { S.view = id; prefsSave({ view: id }); S.filePage = 1; render(); },
  async moreFiles() { try { await Data.files(false); } catch (e) { toast(errText(e)); } render(); },
  async moreFolders() { try { await Data.folders(false); } catch (e) { toast(errText(e)); } render(); },
  async moreSessions() { try { await Data.sessions(false); } catch (e) { toast(errText(e)); } render(); },
  async moreNotices() { try { await Data.notices(false); } catch (e) { toast(errText(e)); } render(); },
  async morePublic() { try { await Data.publicList(false); } catch (e) { toast(errText(e)); } render(); },
  openFile(id, el, event) {
    if (event && event.target.closest('summary, button, a, input, details, .pop')) return;
    const f = find(id);
    if (f && canPreview(f)) A.preview(id, el);
  },
  async preview(id, el) {
    const ctx = el.dataset.ctx || 'owner', token = el.dataset.token || '';
    try {
      let r;
      if (ctx === 'public') r = await API.publicPreviewUrl(id);
      else if (ctx === 'share') r = await API.sharePreviewUrl(token);
      else r = await API.filePreviewUrl(id);
      const file = fileFor(ctx, id);
      if (!file) throw new Error('file missing');
      modal({ type: 'preview', file, url: r.url, ctx, token, id }, el);
    } catch (e) { toast(errText(e)); }
  },
  async download(id, el) {
    const ctx = el.dataset.ctx || 'owner', token = el.dataset.token || '';
    const url = contentUrl(ctx, id, token);
    const file = fileFor(ctx, id);
    if (DownloadSheet.touchUi()) {
      DownloadSheet.open({ url, file }, el);
      return;
    }
    try {
      await API.probe(url);
      DownloadSheet.trigger(url, file && file.name);
    } catch (e) { toast(errText(e)); }
  },
  saveShare() { DownloadSheet.share(); },
  saveDirect() { DownloadSheet.direct(); },
  saveRetry() { DownloadSheet.retry(); },
  share(id, el) {
    const f = find(id);
    if (f) modal({ type: 'share', file: f }, el);
  },
  async togglePublic(id, el) {
    const f = find(id);
    if (!f) return;
    try {
      if (f.public) { await API.unpublish(id); f.public = false; f.published_at = null; toast('已从公开区撤下'); }
      else { const pf = await API.publish(id); f.public = true; f.published_at = pf.published_at; toast('已发布到公开区'); }
      await Data.publicList(true);
      render();
    } catch (e) { toast(errText(e)); }
  },
  async toggleKeep(id) {
    const f = find(id);
    if (!f) return;
    try {
      const next = f.retention === 'persistent' ? 'temporary' : 'persistent';
      const nf = await API.updateFile(id, { retention: next });
      const i = S.files.findIndex(x => x.id === id);
      if (i >= 0) S.files[i] = nf;
      toast(next === 'persistent' ? '已改为长期保留' : '已改为临时保存');
      render();
    } catch (e) { toast(errText(e)); }
  },
  del(id, el) {
    const f = find(id);
    if (f) modal({ type: 'del', file: f }, el);
  },
  async delYes(id) {
    try {
      await API.deleteFile(id);
      modal(null);
      S.files = S.files.filter(x => x.id !== id);
      S.shares = S.shares.filter(s => s.file_id !== id);
      await Promise.all([Data.publicList(true), Data.shares(), Data.me()]);
      toast('已删除');
      render();
    } catch (e) { toast(errText(e)); }
  },
  async revoke(id) {
    try {
      await API.revokeShare(id);
      S.shares = S.shares.filter(s => String(s.id) !== String(id));
      await Data.files(true);
      toast('链接已撤销');
      render();
    } catch (e) { toast(errText(e)); }
  },
  async revokeSession(id) {
    if (!confirm('退出这个登录设备？')) return;
    try {
      await API.revokeSession(id);
      await Promise.all([Data.sessions(), Data.me()]);
      toast('已退出该设备');
      render();
    } catch (e) { toast(errText(e)); }
  },
  async logoutOthers() {
    if (!confirm('退出所有其他登录设备？当前设备会保持登录。')) return;
    try {
      await API.revokeOtherSessions();
      await Promise.all([Data.sessions(), Data.me()]);
      toast('其他设备已退出');
      render();
    } catch (e) { toast(errText(e)); }
  },
  async setThumbs(id) {
    const enabled = id === '1';
    if ((S.user.thumbnails !== false) === enabled) return;
    try {
      S.user = await API.updatePreferences({ thumbnails: enabled });
      toast(enabled ? '已开启文件封面' : '已关闭文件封面');
      render();
    } catch (e) { toast(errText(e)); }
  },
  async readNotice(id) {
    const n = S.notices.find(x => String(x.id) === String(id));
    if (!n || n.read_at) return;
    try {
      await API.readNotice(id);
      await Promise.all([Data.notices(), Data.me()]);
      render();
    } catch (e) { toast(errText(e)); }
  },
  async readAllNotices() {
    try {
      await API.readAllNotices();
      await Promise.all([Data.notices(), Data.me()]);
      toast('通知已全部标记为已读');
      render();
    } catch (e) { toast(errText(e)); }
  },
  copy(text) {
    (navigator.clipboard ? navigator.clipboard.writeText(text) : Promise.reject())
      .then(() => toast('已复制'), () => toast('复制失败，请手动选中复制'));
  },
  close() { modal(null); },
  mask(id, el, e) { if (e.target === el) modal(null); },
  upToggle(id) { Uploader.toggle(id); },
  upCancel(id) { Uploader.cancel(id); },
};

document.addEventListener('click', e => {
  document.querySelectorAll('details.menu[open]').forEach(d => { if (!d.contains(e.target)) d.open = false; });
  const el = e.target.closest('[data-act]');
  if (!el || !A[el.dataset.act]) return;
  const menu = el.closest('details.menu'); if (menu) menu.open = false;
  A[el.dataset.act](el.dataset.id, el, e);
});
const I = {
  fileSearch(v) {
    S.fileQuery = v; S.filePage = 1; render();
    const i = document.getElementById('fileSearch');
    if (i) { i.focus(); try { const n = i.value.length; i.setSelectionRange(n, n); } catch {} }
  },
};
document.addEventListener('input', e => {
  const el = e.target.closest('[data-input]');
  if (!el || !I[el.dataset.input] || e.isComposing) return;   // 等输入法合成结束
  I[el.dataset.input](el.value, el);
});
document.addEventListener('compositionend', e => {
  const el = e.target && e.target.closest && e.target.closest('[data-input]');
  if (el && I[el.dataset.input]) I[el.dataset.input](el.value, el);
});
document.addEventListener('keydown', e => { if (e.key === 'Escape' && $('#modal').firstChild) modal(null); });

document.addEventListener('submit', async e => {
  e.preventDefault();
  const f = e.target, d = Object.fromEntries(new FormData(f)), kind = f.dataset.form;
  const btn = f.querySelector('button[type="submit"], button.primary');
  if (btn) btn.disabled = true;
  try {
    if (kind === 'login') {
      if (S.reg) {
        await API.register({ username: d.username, password: d.password, invite_code: d.invite_code });
        S.reg = false;
        toast('注册成功，请登录');
        render();
      } else {
        const r = await API.login(d.username, d.password, d.remember_me === 'on');
        Data.resetSession();
        S.forgot = false;
        S.user = r.user;
        S.routeKey = null;
        const back = S.back; S.back = null;
        if (back) { history.pushState(null, '', back); S.routeKey = null; render(); }
        else go('#/home');
        if (typeof ShareTarget !== 'undefined') ShareTarget.resume();
        if (typeof Live !== 'undefined') Live.start();
      }
    } else if (kind === 'reset') {
      if (d.new_password !== d.confirm_password) throw new Error('两次输入的新密码不一致');
      if (d.new_password.length < 12) throw new Error('新密码至少 12 个字符');
      await API.resetPassword({ username: d.username, reset_code: d.reset_code, new_password: d.new_password });
      S.forgot = false; S.reg = false;
      toast('密码已重置，请用新密码登录');
      render();
    } else if (kind === 'share') {
      const file = find(f.dataset.id);
      if (!file) throw new Error('file missing');
      const share = await API.createShare(file.id, { requires_code: !!d.code, expires_in: d.expires_in });
      modal({ type: 'share', file, done: share });
      await Promise.all([Data.files(true), Data.shares()]);
      render();
    } else if (kind === 'unlock') {
      if (!S.user) { A.needLogin(); return; }
      const token = f.dataset.token || S.pickupToken;
      await API.unlockShare(token, d.code);
      toast('已解锁');
      await Data.loadPickup(token, true);
      render();
    } else if (kind === 'password') {
      if (d.new_password !== d.confirm_password) throw new Error('两次输入的新密码不一致');
      if (d.new_password.length < 12) throw new Error('新密码至少 12 个字符');
      await API.changePassword({ current_password: d.current_password, new_password: d.new_password });
      f.reset();
      await Promise.all([Data.sessions(), Data.me()]);
      toast('密码已更新，其他设备已退出');
      render();
    } else if (kind === 'clip') {
      const text = d.content || '';
      if (!text.trim()) throw new Error('请输入要共享的文本');
      if (new TextEncoder().encode(text).length > 8192) throw new Error('文本太长（上限 8 KiB）');
      const entry = await API.addClip(text);
      S.clips.unshift(entry);
      f.reset();
      render();
    } else if (kind === 'deleteAccount') {
      if (d.confirmation !== 'delete my account') throw new Error('确认短语不正确');
      await API.deleteAccount({ password: d.password, confirmation: d.confirmation });
      Uploader.stop();
      S.user = null;
      Data.resetSession(); lastKey = null;
      history.pushState(null, '', '/#/login'); render();
      toast('账号已删除');
    }
  } catch (err) {
    toast(errText(err));
  } finally {
    if (btn) btn.disabled = false;
  }
});

/* 菜单靠近视口底部时改为向上展开，避免菜单被屏幕下缘截掉。 */
document.addEventListener('toggle', event => {
  const menu = event.target;
  if (!menu.classList || !menu.classList.contains('menu') || !menu.open) return;
  menu.classList.remove('up');
  const pop = menu.querySelector('.pop');
  if (!pop) return;
  const box = pop.getBoundingClientRect();
  if (box.bottom > innerHeight - 8 && box.top - box.height >= 8) menu.classList.add('up');
}, true);

/* 缩略图缺失时后端返回 204，<img> 会报 error：移除图片回退到扩展名色块。 */
document.addEventListener('error', event => {
  const img = event.target;
  if (img && img.classList && img.classList.contains('thumb-img')) img.remove();
}, true);

API.setUnauthorized(() => {
  if (!S.user) return;
  if (typeof Live !== 'undefined') Live.stop();
  Uploader.stop();
  S.user = null; Data.resetSession(); lastKey = null;
  toast('登录已失效，请重新登录');
  A.needLogin();
});
