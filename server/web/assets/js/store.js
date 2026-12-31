/* 全局状态与选择器；数据来自同源 Go 服务。 */
const PREFS_KEY = 'transit.prefs';
const DEFAULT_PREFS = { theme: 'dark', view: 'grid', pageSize: 12, keep: '168h', filesCollapsed: false, fileSort: 'date' };
const S = {
  user: null,
  limits: null,
  reg: false,
  forgot: false,
  back: null,
  keep: '168h',
  view: 'grid',
  pageSize: 12,
  prefs: { ...DEFAULT_PREFS },
  filesCollapsed: false,
  fileQuery: '',
  filePage: 1,
  fileSort: DEFAULT_PREFS.fileSort,
  files: [],
  filesCursor: null,
  filesDone: false,
  filesLoading: false,
  filesError: false,
  folderID: 'root',
  folders: [],
  foldersCursor: null,
  foldersDone: false,
  foldersLoading: false,
  foldersError: false,
  breadcrumbs: [],
  pub: [],
  pubCursor: null,
  pubDone: false,
  pubLoading: false,
  shares: [],
  sharesLoading: false,
  clips: [],
  clipsCursor: null,
  clipsDone: false,
  clipsLoading: false,
  sessions: [],
  sessionsCursor: null,
  sessionsDone: false,
  sessionsLoading: false,
  notices: [],
  noticesCursor: null,
  noticesDone: false,
  noticesLoading: false,
  uploads: [],
  unlocked: new Set(),
  pickupToken: null,
  pickup: null,
  pickupError: null,
  pickupLoading: false,
  routeKey: null,
};

const used = () => (S.user ? S.user.used_bytes : 0);
const quota = () => (S.user ? S.user.quota_bytes : 0);
const find = id => S.files.find(f => f.id === id) || null;
const folderHref = id => id === 'root' ? '#/home' : '#/home/folder/' + encodeURIComponent(id);
const shareUrl = s => s.url || (location.origin + '/s/' + s.token);
const shareFile = info => info && info.file_id ? ({
  id: info.file_id, name: info.name, size: info.size, content_type: info.content_type,
}) : null;

/* 本机偏好：主题单独存 localStorage.theme 兼容旧版，其余存一个 JSON。 */
function prefsLoad() {
  let saved = {};
  try { saved = JSON.parse(localStorage.getItem(PREFS_KEY) || '{}') || {}; } catch {}
  return { ...DEFAULT_PREFS, ...saved };
}
function prefsSave(patch) {
  S.prefs = { ...S.prefs, ...patch };
  try { localStorage.setItem(PREFS_KEY, JSON.stringify(S.prefs)); } catch {}
}
