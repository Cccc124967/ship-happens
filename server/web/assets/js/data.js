/* 路由数据来自真实服务；会话切换后丢弃旧请求的结果。 */
const Data = (() => {
  let epoch = 0, filesEpoch = 0, foldersEpoch = 0;
  const inflight = new Map();
  function resetSession() {
    epoch++;
    resetFiles();
    resetFolders();
    S.folderID = 'root';
    S.fileQuery = '';
    S.pub = []; S.shares = []; S.clips = []; S.sessions = []; S.notices = [];
    S.sessionsLoading = S.noticesLoading = S.sessionsDone = S.noticesDone = false;
    S.sessionsCursor = S.noticesCursor = null;
    S.pubCursor = S.clipsCursor = null;
    S.clipsDone = S.clipsLoading = false;
    S.pubDone = S.pubLoading = S.sharesLoading = false;
    S.pickup = S.pickupError = null; S.pickupLoading = false;
    S.limits = null;
    S.routeKey = null;
  }
  async function me() {
    if (!S.user) return;
    const version = epoch, user = await API.me();
    if (version === epoch && S.user) S.user = user;
  }
  async function limits() {
    if (!S.user || S.limits) return;
    const version = epoch, result = await API.limits();
    if (version === epoch && S.user) S.limits = result;
  }
  function resetFiles() {
    filesEpoch++;
    S.filePage = 1;
    S.files = [];
    S.filesCursor = null;
    S.filesDone = S.filesLoading = S.filesError = false;
  }
  function resetFolders() {
    foldersEpoch++;
    S.folders = [];
    S.breadcrumbs = [];
    S.foldersCursor = null;
    S.foldersDone = S.foldersLoading = S.foldersError = false;
  }
  function setFolder(id) {
    if (S.folderID === id) return;
    S.folderID = id;
    S.fileQuery = '';
    if (id !== 'root') S.filesCollapsed = false;
    resetFiles();
    resetFolders();
    resetRoute();
  }
  function setFileSort(sort) {
    if ((sort !== 'date' && sort !== 'type') || S.fileSort === sort) return false;
    S.fileSort = sort;
    resetFiles();
    return true;
  }
  async function list(kind, reset = false) {
    if (!S.user) return;
    const revision = () => kind === 'files' ? filesEpoch : kind === 'folders' ? foldersEpoch : 0;
    const version = epoch, scope = revision(), sort = S.fileSort, folderID = S.folderID;
    const key = `${version}:${kind}:${scope}`;
    const current = () => version === epoch && scope === revision();
    const trackError = kind === 'files' || kind === 'folders';
    while (inflight.has(key)) {
      try { await inflight.get(key); }
      catch (error) { if (!reset && current()) throw error; }
      if (!reset || !current()) return;
    }
    if (!reset && (S[kind + 'Done'] || !S[kind + 'Cursor'])) return;
    S[kind + 'Loading'] = true;
    if (trackError && reset) S[kind + 'Error'] = false;
    const cursor = reset ? null : S[kind + 'Cursor'];
    const work = Promise.resolve().then(async () => {
      try {
        const fetchPage = {
          files: next => API.files(next, 50, sort, folderID),
          folders: next => API.folders(next, folderID),
          pub: API.publicList,
          sessions: API.sessions,
          notices: API.notices,
          clips: API.clips,
        }[kind];
        const page = await fetchPage(cursor);
        if (!current()) return;
        S[kind] = reset ? (page.items || []) : S[kind].concat(page.items || []);
        S[kind + 'Cursor'] = page.next_cursor;
        S[kind + 'Done'] = !page.next_cursor;
        if (kind === 'folders') S.breadcrumbs = page.breadcrumbs || [];
      } catch (error) {
        if (!current()) return;
        if (trackError && reset) S[kind + 'Error'] = true;
        throw error;
      } finally {
        if (current()) S[kind + 'Loading'] = false;
        inflight.delete(key);
      }
    });
    inflight.set(key, work);
    return work;
  }
  const files = reset => list('files', reset);
  const folders = reset => list('folders', reset);
  const publicList = reset => list('pub', reset);
  async function shares() {
    if (!S.user) return;
    const version = epoch;
    S.sharesLoading = true;
    try {
      const page = await API.shares();
      if (version === epoch) S.shares = page.items || [];
    } finally { if (version === epoch) S.sharesLoading = false; }
  }
  const sessions = (reset = true) => list('sessions', reset);
  const clips = (reset = true) => list('clips', reset);
  const notices = (reset = true) => list('notices', reset);
  async function loadPickup(token, force = false) {
    if (!force && S.pickupToken === token && (S.pickup || S.pickupLoading)) return;
    const version = epoch;
    S.pickupToken = token; S.pickup = S.pickupError = null; S.pickupLoading = true;
    const current = () => version === epoch && S.pickupToken === token;
    try {
      const info = await API.shareInfo(token);
      if (current()) S.pickup = info;
    } catch (e) {
      if (current()) S.pickupError = e;
    } finally { if (current()) S.pickupLoading = false; }
  }
  async function prime(key) {
    if (S.routeKey === key) return true;
    S.routeKey = key;
    if (key === 'login') return true;
    let ok = true;
    try {
      if (key.startsWith('pickup:')) await loadPickup(key.slice(7), true);
      else if (S.user && key === '/home') await Promise.all([me(), limits(), files(true), folders(true), publicList(true), shares(), clips(true)]);
      else if (S.user && key === '/public') await publicList(true);
      else if (S.user && key === '/shares') await shares();
      else if (S.user && key === '/settings') await Promise.all([me(), limits()]);
      else if (S.user && key === '/account') await Promise.all([me(), sessions(), notices()]);
    } catch (e) { ok = false; if (e.status !== 401) toast(errText(e)); }
    finally { render(); }
    return ok;
  }
  function resetRoute() { S.routeKey = null; }
  return { me, limits, files, folders, setFolder, setFileSort, session: () => epoch, publicList, shares, clips, sessions, notices, loadPickup, prime, resetRoute, resetSession };
})();
