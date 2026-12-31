/* templates.js - 纯 HTML 模板：壳、卡片、行、上传行 */
function shell(page, body) {
  const nav = [['home', '首页'], ['public', '公开区'], ['shares', '我的分享']];
  return `<header class="top"><div class="top-in">
    <a class="brand" href="#/home"><i></i><span>文件中转站</span></a>
    <nav class="nav">${nav.map(([k, l]) => `<a href="#/${k}" class="${k === page ? 'on' : ''}">${l}</a>`).join('')}</nav>
    <div class="acts"><button class="btn ghost" data-act="refresh" title="刷新" aria-label="刷新">↻</button><button class="btn ghost" data-act="theme" title="切换深浅色" aria-label="切换深浅色">◐</button><a class="btn ghost" href="#/settings" title="设置" aria-label="设置">⚙</a><a class="user" href="#/account" title="账号管理">${S.user.unread_notices ? '<i class="dot" aria-label="有未读通知"></i>' : ''}<span>${esc(S.user.username)}</span></a><button class="link" data-act="logout">退出</button></div>
  </div></header><main>${body}</main>`;
}

const pct = u => Math.floor((u.sent ?? u.received) / u.size * 100);
const upText = u => `${fmtSize((u.sent ?? u.received))} / ${fmtSize(u.size)} · ${u.status === 'error' ? '失败' : u.paused ? '已暂停' : pct(u) + '%'}`;
const upRow = u => `<div class="row" id="up-${u.id}">${badge(u)}
  <div class="info"><div class="name">${esc(u.name)}</div><div class="bar"><i style="width:${pct(u)}%"></i></div><div class="meta"><span class="up-txt">${upText(u)}</span></div></div>
  <div class="acts"><button class="btn sm" data-act="upToggle" data-id="${u.id}">${u.status === 'error' ? '重试' : u.paused ? '继续' : '暂停'}</button><button class="btn sm ghost" data-act="upCancel" data-id="${u.id}">取消</button></div></div>`;

const fileActs = (f, cls, moreCls, ctx = 'owner') => `
  ${canPreview(f) ? `<button class="btn ${cls}" data-act="preview" data-id="${f.id}" data-ctx="${ctx}">预览</button>` : ''}
  <button class="btn ${cls}" data-act="download" data-id="${f.id}" data-ctx="${ctx}">下载</button>
  <button class="btn ${cls} wide-only" data-act="share" data-id="${f.id}">分享</button>
  <details class="menu"><summary class="btn ${moreCls}" aria-label="更多操作">⋯</summary><div class="pop card">
    <button class="narrow-only" data-act="share" data-id="${f.id}">分享</button>
    <button data-act="togglePublic" data-id="${f.id}">${f.public ? '从公开区撤下' : '发布到公开区'}</button>
    <button data-act="toggleKeep" data-id="${f.id}">${f.retention === 'persistent' ? '改为临时保存' : '改为长期保留'}</button>
    <button class="danger" data-act="del" data-id="${f.id}">删除</button></div></details>`;
const fileTags = f => {
  const soon = f.expires_at && f.expires_at - now() < D;
  return `<span class="tag ${soon ? 'warn' : ''}">${fmtLeft(f.expires_at)}</span>${f.public ? '<span class="tag blue">已公开</span>' : ''}${f.shares ? `<span class="tag">${f.shares} 个分享</span>` : ''}`;
};
const thumbable = f => {
  const t = typeOf(f);
  return t.startsWith('image/') || t.startsWith('video/') || t.startsWith('audio/');
};
/* 卡片右上角的 ··· 菜单：下载 / 分享 / 公开区 / 保留策略 / 删除。
   点击卡片本身是预览，菜单里的按钮不冒泡到卡片。 */
const cardMenu = f => `<details class="menu"><summary class="btn sm ghost menu-trigger" aria-label="更多操作" title="更多操作">···</summary><div class="pop card">
    <button data-act="download" data-id="${f.id}">下载</button>
    <button data-act="share" data-id="${f.id}">分享</button>
    <button data-act="togglePublic" data-id="${f.id}">${f.public ? '从公开区撤下' : '发布到公开区'}</button>
    <button data-act="toggleKeep" data-id="${f.id}">${f.retention === 'persistent' ? '改为临时保存' : '改为长期保留'}</button>
    <button class="danger" data-act="del" data-id="${f.id}">删除</button></div></details>`;
const fileCard = (f, i, ctx = 'owner') => `<div class="card fx fcard rise${canPreview(f) ? ' clickable' : ''}" data-act="openFile" data-id="${f.id}" style="--i:${Math.min(i, 12) + 4}">
  <div class="thumb" style="--c:${kind(f)[0]}"><span>${esc(extOf(f.name))}</span>${ctx === 'owner' && S.user && S.user.thumbnails !== false && thumbable(f) ? `<img class="thumb-img" loading="lazy" decoding="async" alt="" src="/api/v1/files/${f.id}/thumb">` : ''}</div>
  <div class="fbody"><div class="name" title="${esc(f.name)}">${esc(f.name)}</div>
    <div class="meta"><span>${fmtSize(f.size)}</span>${fileTags(f)}${cardMenu(f)}</div></div></div>`;
const fileRow = (f, ctx = 'owner') => `<div class="row">${badge(f)}
  <div class="info"><div class="name">${esc(f.name)}</div>
    <div class="meta"><span>${fmtSize(f.size)}</span><span>${fmtAgo(f.created_at)}</span><span>下载 ${f.downloads}</span>${fileTags(f)}</div></div>
  <div class="acts">${fileActs(f, '', 'ghost', ctx)}</div></div>`;

const loadMore = (act, cursor, count, label) => cursor
  ? `<div class="load-more"><button class="btn" data-act="${act}">加载更多${count ? `（已 ${count} 个）` : ''}</button></div>`
  : '';

/* 共享剪切板：一行一个条目，左滑露出的操作层与垃圾桶都在这层 DOM 里。 */
const CLIP_TRASH = '<svg viewBox="0 0 24 24" width="18" height="18" aria-hidden="true"><path d="M4 7h16M10 11v6M14 11v6M6 7l1 12h10l1-12M9 7V4h6v3" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"/></svg>';
const clipRow = c => `<div class="clip-row" data-id="${esc(c.id)}">
  <div class="clip-acts"><button class="clip-act pub" data-act="clipPublish" data-id="${esc(c.id)}">投递公开</button><button class="clip-act del" data-act="clipDel" data-id="${esc(c.id)}">删除</button></div>
  <div class="clip-trash" aria-hidden="true">${CLIP_TRASH}</div>
  <div class="clip-main"><span class="clip-text">${esc(c.content)}</span><button class="clip-more" data-act="clipOpen" data-id="${esc(c.id)}" aria-label="展开全文" title="展开全文">···</button><button class="clip-copy" data-act="clipCopy" data-id="${esc(c.id)}">复制</button></div>
</div>`;
