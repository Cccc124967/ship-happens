/* utils.js - DOM/format/kind helpers (no side effects) */
/* ---------- 工具 ---------- */
const $ = s => document.querySelector(s);
const esc = s => String(s).replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
const now = () => Math.floor(Date.now() / 1000);
const H = 3600, D = 86400, MB = 1048576, GB = 1073741824, RING = 2 * Math.PI * 52;
const rid = () => Array.from({length: 32}, () => '0123456789abcdef'[Math.random() * 16 | 0]).join('');
const randCode = () => Array.from({length: 6}, () => 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789'[Math.random() * 32 | 0]).join('');

const fmtSize = b => b < 1024 ? b + ' B' : b < MB ? (b / 1024).toFixed(0) + ' KB' : b < GB ? (b / MB).toFixed(1) + ' MB' : (b / GB).toFixed(2) + ' GB';
const fmtLeft = ts => { if (ts == null) return '长期保留'; const s = ts - now(); return s <= 0 ? '已过期' : s < H ? `剩 ${Math.ceil(s / 60)} 分钟` : s < D ? `剩 ${Math.round(s / H)} 小时` : `剩 ${Math.round(s / D)} 天`; };
const fmtAgo = ts => { const s = now() - ts; return s < 60 ? '刚刚' : s < H ? `${s / 60 | 0} 分钟前` : s < D ? `${s / H | 0} 小时前` : `${s / D | 0} 天前`; };
const fmtPct = p => (p < .1 ? (p * 100).toFixed(1) : Math.round(p * 100)) + '%';
const dayLabel = ts => { const a = new Date(); a.setHours(0, 0, 0, 0); const d = Math.ceil((a / 1000 - ts) / D); return d <= 0 ? '今天' : d === 1 ? '昨天' : `${d} 天前`; };

/* 取件分享列表只返回 file_name、没有 content_type，按扩展名兜一下图标颜色。 */
const EXT_TYPE = {
  jpg: 'image/jpeg', jpeg: 'image/jpeg', png: 'image/png', gif: 'image/gif', webp: 'image/webp', svg: 'image/svg+xml',
  mp4: 'video/mp4', webm: 'video/webm', mkv: 'video/x-matroska', mov: 'video/quicktime',
  pdf: 'application/pdf',
  zip: 'application/zip', tar: 'application/x-tar', gz: 'application/gzip', rar: 'application/vnd.rar', '7z': 'application/x-7z-compressed',
};
const typeOf = f => {
  if (f.content_type) return f.content_type;
  const name = String(f.name || '');
  return (name.includes('.') ? EXT_TYPE[name.split('.').pop().toLowerCase()] : '') || '';
};
const kind = f => { const t = typeOf(f); return t.startsWith('image/') ? ['#22a06b', 'img'] : t.startsWith('video/') ? ['#7c5cff', 'video'] : t === 'application/pdf' ? ['#e5484d', 'pdf'] : /zip|tar|rar|7z/.test(t) ? ['#e08a00', 'zip'] : ['#7b8794', 'file']; };
const extOf = n => (n.includes('.') ? n.split('.').pop() : 'file').slice(0, 4).toUpperCase();
const badge = f => `<div class="ext" style="--c:${kind(f)[0]}">${esc(extOf(f.name))}</div>`;
const canPreview = f => ['image/jpeg', 'image/png', 'image/gif', 'image/webp', 'application/pdf', 'video/mp4', 'video/webm'].includes(f.content_type);

/* 让浏览器/PWA 状态栏底色跟随当前主题（读取 --bg 令牌）。 */
const syncThemeColor = () => {
  const m = document.querySelector('meta[name=theme-color]');
  if (!m) return;
  const bg = getComputedStyle(document.documentElement).getPropertyValue('--bg').trim();
  if (bg) m.setAttribute('content', bg);
};
