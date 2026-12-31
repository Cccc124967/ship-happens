/* init.js - 会话恢复、主题启动、首次渲染；必须最后加载 */
(async () => {
  const prefs = prefsLoad();
  S.prefs = prefs;
  S.view = prefs.view === 'list' ? 'list' : 'grid';
  S.pageSize = [12, 24, 48].includes(+prefs.pageSize) ? +prefs.pageSize : 12;
  S.keep = ['24h', '168h', '720h', 'persistent'].includes(prefs.keep) ? prefs.keep : '168h';
  S.filesCollapsed = !!prefs.filesCollapsed;
  S.fileSort = prefs.fileSort === 'type' ? 'type' : DEFAULT_PREFS.fileSort;
  let savedTheme;
  try { savedTheme = localStorage.getItem('theme'); } catch {}
  const theme = savedTheme || prefs.theme || 'dark';
  document.documentElement.dataset.theme = theme;
  prefsSave({ theme });
  syncThemeColor();
  try {
    S.user = await API.me();
  } catch (e) {
    if (!(e instanceof API.ApiError) || e.status !== 401) console.warn('me failed', e);
  }
  render();
  ShareTarget.resume();
  Live.start();
  const splash = document.getElementById('splash');
  if (splash) {
    const minShow = calm ? 0 : 760;
    const wait = Math.max(0, minShow - performance.now());
    setTimeout(() => {
      splash.classList.add('gone');
      setTimeout(() => splash.remove(), 500);
    }, wait);
  }
})();
