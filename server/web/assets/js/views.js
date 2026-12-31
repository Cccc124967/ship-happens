/* views.js - 页面组合：登录、首页、公开区、我的分享、取件页 */
function vLogin() {
  const r = S.reg, f = S.forgot;
  const corner = `<button class="btn ghost corner" data-act="theme" title="切换深浅色" aria-label="切换深浅色">◐</button>`;
  if (f) return `<div class="center">${corner}
  <form class="card fx auth rise" data-form="reset">
    <div class="brand"><i></i>文件中转站</div>
    <h2 style="margin-bottom:6px">重置密码</h2>
    <p class="sub" style="margin-bottom:16px">重置码由管理员提供，24 小时内有效，且只能使用一次。</p>
    <label class="field"><span>用户名</span><input name="username" required minlength="3" maxlength="32" placeholder="用户名" autocomplete="username"></label>
    <label class="field"><span>重置码</span><input name="reset_code" required placeholder="重置码" autocomplete="off" spellcheck="false"></label>
    <label class="field"><span>新密码（至少 12 个字符）</span><input name="new_password" type="password" required minlength="12" placeholder="新密码" autocomplete="new-password"></label>
    <label class="field"><span>确认新密码</span><input name="confirm_password" type="password" required minlength="12" placeholder="再次输入新密码" autocomplete="new-password"></label>
    <button class="btn primary block" type="submit" data-magnet>重置密码</button>
    <p class="sub" style="margin-bottom:0"><button type="button" class="link" data-act="forgot" data-id="0">返回登录</button></p>
  </form></div>`;
  return `<div class="center">${corner}
  <form class="card fx auth rise" data-form="login">
    <div class="brand"><i></i>文件中转站</div>
    <div class="seg" style="margin-bottom:18px">
      <button type="button" class="${r ? '' : 'on'}" data-act="tab" data-id="">登录</button>
      <button type="button" class="${r ? 'on' : ''}" data-act="tab" data-id="1">注册</button></div>
    <label class="field"><span>用户名</span><input name="username" required minlength="3" maxlength="32" placeholder="用户名" autocomplete="username"></label>
    <label class="field"><span>密码</span><input name="password" type="password" required placeholder="密码" autocomplete="${r ? 'new-password' : 'current-password'}"></label>
    ${r ? '<label class="field"><span>邀请码</span><input name="invite_code" required placeholder="邀请码" autocomplete="off"></label>'
      : '<label class="check"><input type="checkbox" name="remember_me" autocomplete="off"> 记住登录状态</label>'}
    <button class="btn primary block" type="submit" data-magnet>${r ? '注册' : '登录'}</button>
    <p class="sub" style="margin-bottom:0">${r ? '注册成功后需要单独登录。' : '还没有账号？切换到注册。忘记密码？<button type="button" class="link" data-act="forgot" data-id="1">用重置码找回</button>'}</p>
  </form></div>`;
}

/* ---------- 首页拼盘（2×2：上传 / 用量 / 公开区最新 / 最近分享） ---------- */
function vHome() {
  const u = used(), q = quota() || 1, p = Math.min(1, u / q);
  const keeps = [['24h', '24 小时'], ['168h', '7 天'], ['720h', '30 天'], ['persistent', '长期保留']];
  const pubs = S.pub.slice(0, 3);
  const dl = S.files.reduce((a, f) => a + f.downloads, 0);
  const shareMini = s => {
    const dead = s.expires_at <= now();
    return `<div class="mini"><div class="info"><div class="name" title="${esc(s.file_name)}">${esc(s.file_name)}</div>
      <div class="meta"><span class="tag ${dead ? 'warn' : 'ok'}">${fmtLeft(s.expires_at)}</span>${s.requires_code ? '<span class="tag">需取件码</span>' : ''}</div></div>
      ${dead ? '' : `<button class="btn sm" data-act="copy" data-id="${esc(shareUrl(s))}">复制链接</button>`}</div>`;
  };
  const pubMini = f => `<div class="mini">${badge(f)}
    <div class="info"><div class="name" title="${esc(f.name)}">${esc(f.name)}</div><div class="meta"><span>${esc(f.anonymous ? '匿名用户' : f.owner)}</span><span>${fmtSize(f.size)}</span><span>${fmtAgo(f.published_at)}</span></div></div>
    <button class="btn sm" data-act="download" data-id="${f.id}" data-ctx="public">下载</button></div>`;
  const fq = (S.fileQuery || '').trim().toLowerCase();
  const filtered = fq ? S.files.filter(f => (f.name || '').toLowerCase().includes(fq)) : S.files;
  const PAGE = S.pageSize || 12;
  const pageCount = Math.max(1, Math.ceil(filtered.length / PAGE));
  const curPage = Math.min(Math.max(1, S.filePage || 1), pageCount);
  const pageItems = filtered.slice((curPage - 1) * PAGE, curPage * PAGE);
  const folderName = S.breadcrumbs.at(-1)?.name;
  const breadcrumbs = S.folderID === 'root' ? '' : `<nav class="file-path" aria-label="当前目录">
    <a href="${folderHref('root')}">我的文件</a>
    ${S.breadcrumbs.map(folder => folder.id === S.folderID
      ? `<span aria-current="page" title="${esc(folder.name)}">${esc(folder.name)}</span>`
      : `<a href="${folderHref(folder.id)}" title="${esc(folder.name)}">${esc(folder.name)}</a>`).join('')}
  </nav>`;
  const folderCards = S.folders.length ? `<div class="folder-grid">
    ${S.folders.map(folder => `<a class="card folder-card" href="${folderHref(folder.id)}" title="${esc(folder.name)}">
      <i class="folder-icon" aria-hidden="true"></i><span class="name">${esc(folder.name)}</span>
    </a>`).join('')}
  </div>${loadMore('moreFolders', S.foldersCursor, S.folders.length, '个文件夹')}` : '';
  let filesHtml = '';
  if (S.files.length) {
    if (!filtered.length) filesHtml = `<div class="card empty">没有匹配“${esc(fq)}”的文件</div>`;
    else if (S.view === 'grid') filesHtml = `<div class="grid">${pageItems.map((f, i) => fileCard(f, i, 'owner')).join('')}</div>`;
    else filesHtml = `<div class="card list">${pageItems.map(f => fileRow(f, 'owner')).join('')}</div>`;
  } else if (!S.folders.length) {
    if (S.filesLoading || S.foldersLoading) filesHtml = '<div class="card empty">正在加载…</div>';
    else if (S.filesError || S.foldersError) filesHtml = '<div class="card empty"><div>目录加载失败</div><button class="btn" data-act="retry">重试</button></div>';
    else filesHtml = '<div class="card empty"><div>这里还没有文件或文件夹</div><button class="btn primary" data-act="pick" style="margin-top:12px">选择文件</button></div>';
  }
  const pager = pageCount <= 1 ? '' : (() => {
    const b = (n, label, on, dis) => `<button data-act="filePage" data-id="${n}"${on ? ' class="on"' : ''}${dis ? ' disabled' : ''}>${label}</button>`;
    const keep = new Set([1, pageCount, curPage, curPage - 1, curPage + 1].filter(n => n >= 1 && n <= pageCount));
    const nums = [...keep].sort((a, z) => a - z);
    let out = b(curPage - 1, '‹', false, curPage <= 1), prev = 0;
    for (const n of nums) { if (n - prev > 1) out += '<span class="dots">…</span>'; out += b(n, String(n), n === curPage, false); prev = n; }
    out += b(curPage + 1, '›', false, curPage >= pageCount);
    return `<div class="pager">${out}</div>`;
  })();

  return shell('home', `
  <div class="bento">
    <section class="card fx upcard rise" id="drop" data-tilt="3" style="--i:0">
      <div class="up-main" data-act="pick">
        <div class="up-ico">↑</div>
        <h2>拖拽文件或文件夹到这里</h2>
        <div class="sub">或点击选择 · 单个文件${S.limits ? '最大 ' + fmtSize(S.limits.max_file_size) : '大小以服务器限制为准'} · 本页支持暂停续传</div>
        <div class="seg">${keeps.map(([v, l]) => `<button class="${S.keep === v ? 'on' : ''}" data-act="keep" data-id="${v}">${l}</button>`).join('')}</div>
        <div class="upload-choices">
          <button class="btn primary" type="button" data-act="pick" data-magnet>选择文件</button>
          <button class="btn" type="button" data-act="pickFolder">选择文件夹</button>
        </div>
        ${folderName ? `<div class="sub upload-destination" title="${esc(folderName)}">上传到 ${esc(folderName)}</div>` : ''}
      </div>
      <div class="uplist" ${S.uploads.length ? '' : 'hidden'}>${S.uploads.map(upRow).join('')}</div>
    </section>

    <section class="card fx pad rise" data-tilt="6" style="--i:1">
      <div class="card-head"><h3>空间用量</h3></div>
      <div class="usage-body">
        <div class="ring">
          <svg viewBox="0 0 120 120"><defs><linearGradient id="rg" x1="0" y1="0" x2="1" y2="1"><stop offset="0" style="stop-color:var(--accent)"/><stop offset="1" style="stop-color:var(--accent2)"/></linearGradient></defs>
            <circle class="track" cx="60" cy="60" r="52"/>
            <circle class="val" id="ring" cx="60" cy="60" r="52" stroke="url(#rg)" stroke-dasharray="326.7" style="stroke-dashoffset:${(RING * (1 - p)).toFixed(1)}"/></svg>
          <div class="ring-txt"><b id="ring-pct">${fmtPct(p)}</b><span>已用</span></div>
        </div>
        <div class="info"><div class="big" id="ring-used">${fmtSize(u)}</div><div class="sub">共 ${q > 1 ? fmtSize(q) : '—'}</div></div>
      </div>
      <div class="stats"><div><b>${S.files.length}</b><span>当前目录文件</span></div><div><b>${S.shares.length}</b><span>分享</span></div><div><b>${dl}</b><span>已加载文件下载</span></div></div>
    </section>
  </div>

  <div class="bento trio">
    <section class="card fx pad rise" style="--i:2">
      <div class="card-head"><h3>公开区最新</h3><a class="link" href="#/public">全部 →</a></div>
      ${pubs.map(pubMini).join('') || `<div class="sub">${S.pubLoading ? '加载中…' : '公开区还没有文件'}</div>`}
    </section>

    <section class="card fx pad rise" style="--i:3">
      <div class="card-head"><h3>最近分享</h3><a class="link" href="#/shares">全部 ${S.shares.length} →</a></div>
      ${S.shares.slice(0, 3).map(shareMini).join('') || `<div class="sub">${S.sharesLoading ? '加载中…' : '还没有分享，在文件卡片上点“分享”创建'}</div>`}
    </section>

    <section class="card fx pad rise" style="--i:4">
      <div class="card-head"><h3>共享剪切板</h3><span class="sub">${S.clips.length ? S.clips.length + (S.clipsCursor ? '+' : '') + ' 条' : ''}</span></div>
      <form class="clip-add" data-form="clip">
        <textarea name="content" rows="1" placeholder="粘贴或输入文本，Ctrl+Enter 添加" maxlength="8192" aria-label="新增共享文本"></textarea>
        <button class="btn sm primary" type="submit">添加</button>
      </form>
      <div class="clip-list">${S.clips.length ? S.clips.map(clipRow).join('') : `<div class="sub">${S.clipsLoading ? '加载中…' : '还没有条目'}</div>`}</div>
      ${loadMore('moreClips', S.clipsCursor, S.clips.length, '条')}
    </section>
  </div>

  <div class="sec-head">
    <button class="sec-toggle" data-act="toggleFiles" aria-expanded="${!S.filesCollapsed}" aria-label="${S.filesCollapsed ? '展开我的文件' : '折叠我的文件'}">${S.filesCollapsed ? '▸' : '▾'}</button>
    <h2>我的文件 <span class="sub">${fq ? filtered.length + ' / ' : ''}${S.files.length} 个${S.filesCursor ? '（已加载）' : ''}</span></h2>
    ${S.filesCollapsed ? '' : `<input id="fileSearch" class="file-search" data-input="fileSearch" type="search" placeholder="搜索文件名" value="${esc(S.fileQuery || '')}" autocomplete="off" aria-label="搜索文件名">
    <div class="seg" role="group" aria-label="文件排序">
      <button type="button" class="${S.fileSort === 'date' ? 'on' : ''}" data-act="fileSort" data-id="date" aria-pressed="${S.fileSort === 'date'}" title="按上传日期排序，最新优先">按日期</button>
      <button type="button" class="${S.fileSort === 'type' ? 'on' : ''}" data-act="fileSort" data-id="type" aria-pressed="${S.fileSort === 'type'}" title="按文件类型排序，同类型最新优先">按类型</button>
    </div>
    <div class="seg"><button class="${S.view === 'grid' ? 'on' : ''}" data-act="view" data-id="grid">网格</button><button class="${S.view === 'list' ? 'on' : ''}" data-act="view" data-id="list">列表</button></div>`}</div>
  ${S.filesCollapsed ? '' : `<div class="files-body${revealFiles ? ' reveal' : ''}">${breadcrumbs}${folderCards}${filesHtml}
  ${pager}
  ${loadMore('moreFiles', S.filesCursor, S.files.length)}</div>`}`);
}

/* ---------- 设置：本机偏好 + 账号入口 ---------- */
function vSettings() {
  const theme = document.documentElement.dataset.theme === 'light' ? 'light' : 'dark';
  const u = used(), q = quota() || 1;
  const thumbsOn = S.user.thumbnails !== false;
  const opt = (act, val, cur, label) => `<button type="button" class="${val === cur ? 'on' : ''}" data-act="${act}" data-id="${val}">${label}</button>`;
  const keeps = [['24h', '24 小时'], ['168h', '7 天'], ['720h', '30 天'], ['persistent', '长期']];
  return shell('settings', `
  <div class="page-head rise"><h1>设置</h1><div class="sub">主题、视图等偏好只保存在当前浏览器；「文件封面」是账号级设置，会同步到所有设备。</div></div>
  <div class="settings-grid">
    <section class="card pad rise">
      <div class="card-head"><h3>外观</h3></div>
      <div class="set-row"><div><b>主题</b><div class="sub">深色更适合夜间传文件</div></div><div class="seg">${opt('setTheme', 'dark', theme, '深色')}${opt('setTheme', 'light', theme, '浅色')}</div></div>
    </section>
    <section class="card pad rise">
      <div class="card-head"><h3>上传</h3></div>
      <div class="set-row"><div><b>默认保留时间</b><div class="sub">上传面板默认选中的保留策略</div></div><div class="seg">${keeps.map(([v, l]) => opt('setKeep', v, S.keep, l)).join('')}</div></div>
    </section>
    <section class="card pad rise">
      <div class="card-head"><h3>浏览</h3></div>
      <div class="set-row"><div><b>默认视图</b><div class="sub">首页「我的文件」的排列方式</div></div><div class="seg">${opt('setView', 'grid', S.view, '网格')}${opt('setView', 'list', S.view, '列表')}</div></div>
      <div class="set-row"><div><b>每页文件数</b><div class="sub">只影响首页分页</div></div><div class="seg">${[12, 24, 48].map(n => opt('setPageSize', String(n), String(S.pageSize), String(n))).join('')}</div></div>
      <div class="set-row"><div><b>默认折叠「我的文件」</b><div class="sub">首页打开时收起文件区</div></div><div class="seg">${opt('setCollapsed', '1', S.filesCollapsed ? '1' : '0', '折叠')}${opt('setCollapsed', '0', S.filesCollapsed ? '1' : '0', '展开')}</div></div>
    </section>
    <section class="card pad rise">
      <div class="card-head"><h3>文件封面</h3><span class="tag ${thumbsOn ? 'ok' : ''}">${thumbsOn ? '已开启' : '已关闭'}</span></div>
      <div class="set-row"><div><b>显示图片 / 视频 / 音频封面</b><div class="sub">关闭后卡片只显示扩展名色块，服务器也不会再生成新封面；这是账号级设置，所有设备一起生效。</div></div><div class="seg">${opt('setThumbs', '1', thumbsOn ? '1' : '0', '开启')}${opt('setThumbs', '0', thumbsOn ? '1' : '0', '关闭')}</div></div>
    </section>
    <section class="card pad rise">
      <div class="card-head"><h3>账号与安全</h3><a class="link" href="#/account">管理 →</a></div>
      <div class="profile"><div class="avatar">${esc(S.user.username.slice(0, 1).toUpperCase())}</div><div class="info"><div class="name">${esc(S.user.username)}</div><div class="sub">${S.user.unread_notices ? S.user.unread_notices + ' 条未读通知' : '没有未读通知'}</div></div></div>
      <div class="usage-line"><span class="sub">空间用量</span><span>${fmtSize(u)} / ${fmtSize(q)}</span></div>
      <div class="bar"><i style="width:${Math.min(100, u / q * 100)}%"></i></div>
      <div class="foot" style="margin-top:14px"><a class="btn" href="#/account">修改密码 / 登录设备 / 删除账号</a></div>
    </section>
  </div>
  <div class="settings-foot"><button class="btn" data-act="resetPrefs">恢复默认偏好</button></div>`);
}

/* ---------- 账号管理：密码、设备会话、通知、注销 ---------- */
function vAccount() {
  const u = used(), q = quota() || 1;
  const unread = S.user.unread_notices || 0;
  const sessions = [...S.sessions].sort((a, b) => (b.current ? 1 : 0) - (a.current ? 1 : 0));
  const others = sessions.filter(s => !s.current).length;
  const sess = S.sessionsLoading && !sessions.length
    ? '<div class="sub">正在加载登录设备…</div>'
    : sessions.length
      ? sessions.map(s => `<div class="sess-row">
          <i class="sess-dot ${s.current ? 'on' : ''}" aria-hidden="true"></i>
          <div class="info"><div class="name">${s.current ? '当前设备' : '登录设备'}</div><div class="meta"><span>创建于 ${fmtAgo(s.created_at)}</span><span>最近活动 ${fmtAgo(s.last_seen)}</span><span>${fmtLeft(s.expires_at)}</span></div></div>
          ${s.current ? '<span class="tag ok">当前</span>' : `<button class="btn sm danger" data-act="revokeSession" data-id="${esc(s.id)}">退出</button>`}
        </div>`).join('')
      : '<div class="sub">没有有效的登录设备。</div>';
  const notice = S.noticesLoading && !S.notices.length
    ? '<div class="sub">正在加载通知…</div>'
    : S.notices.length
      ? S.notices.map(n => `<div class="notice ${n.read_at ? 'read' : ''}">
          <i class="notice-dot" aria-hidden="true"></i>
          <div class="info"><div class="text">${esc(n.message)}</div><div class="meta"><span>${fmtAgo(n.at)}</span>${n.read_at ? '<span>已读</span>' : '<span class="tag">未读</span>'}</div></div>
          ${n.read_at ? '' : `<button class="btn sm ghost" data-act="readNotice" data-id="${n.id}">标记已读</button>`}
        </div>`).join('')
      : '<div class="sub">还没有通知。</div>';
  return shell('account', `
  <div class="page-head rise"><h1>账号管理</h1><div class="sub">密码、登录设备、通知和账号注销都在这里。</div></div>
  <div class="account-grid">
    <section class="card pad rise">
      <div class="card-head"><h3>账号</h3><span class="tag blue">${esc(S.user.username)}</span></div>
      <div class="profile"><div class="avatar">${esc(S.user.username.slice(0, 1).toUpperCase())}</div><div class="info"><div class="name">${esc(S.user.username)}</div><div class="sub">账号 ID ${S.user.id}</div></div></div>
      <div class="usage-line"><span class="sub">空间用量</span><span>${fmtSize(u)} / ${fmtSize(q)}</span></div>
      <div class="bar"><i style="width:${Math.min(100, u / q * 100)}%"></i></div>
      <div class="stats" style="margin-top:14px"><div><b>${fmtSize(u)}</b><span>已用</span></div><div><b>${fmtSize(Math.max(0, q - u))}</b><span>剩余</span></div><div><b>${unread}</b><span>未读通知</span></div></div>
      <div class="foot" style="margin-top:14px"><button class="link" data-act="logout">退出当前账号</button></div>
    </section>

    <section class="card pad rise">
      <div class="card-head"><h3>修改密码</h3><span class="sub">修改后退出其他设备</span></div>
      <form data-form="password">
        <label class="field"><span>当前密码</span><input name="current_password" type="password" required autocomplete="current-password"></label>
        <label class="field"><span>新密码（至少 12 个字符）</span><input name="new_password" type="password" required minlength="12" autocomplete="new-password"></label>
        <label class="field"><span>确认新密码</span><input name="confirm_password" type="password" required minlength="12" autocomplete="new-password"></label>
        <button class="btn primary" type="submit">更新密码</button>
      </form>
    </section>

    <section class="card pad rise span2">
      <div class="card-head"><h3>登录设备</h3>${others ? `<button class="btn sm danger" data-act="logoutOthers">退出其他设备</button>` : ''}</div>
      ${sess}
      ${loadMore('moreSessions', S.sessionsCursor, S.sessions.length, '设备')}
    </section>

    <section class="card pad rise span2">
      <div class="card-head"><h3>通知</h3>${unread ? '<button class="btn sm" data-act="readAllNotices">全部已读</button>' : ''}</div>
      ${notice}
      ${loadMore('moreNotices', S.noticesCursor, S.notices.length, '通知')}
    </section>

    <section class="card pad rise span2 danger-zone">
      <div class="card-head"><h3>删除账号</h3></div>
      <p class="sub">删除后文件、分享和会话都会立即失效，无法恢复。请输入当前密码，并输入 <code>delete my account</code> 确认。</p>
      <form data-form="deleteAccount">
        <label class="field"><span>当前密码</span><input name="password" type="password" required autocomplete="current-password"></label>
        <label class="field"><span>确认短语</span><input name="confirmation" required placeholder="delete my account" autocomplete="off" autocapitalize="off" spellcheck="false"></label>
        <button class="btn danger-solid" type="submit">永久删除账号</button>
      </form>
    </section>
  </div>`);
}

function vPublic() {
  const groups = {};
  S.pub.forEach(p => (groups[dayLabel(p.published_at)] ||= []).push(p));
  const row = p => `<div class="row">${badge(p)}
    <div class="info"><div class="name">${esc(p.name)}</div>
      <div class="meta"><span>${esc(p.anonymous ? '匿名用户' : p.owner)}</span><span>${fmtSize(p.size)}</span><span>${fmtAgo(p.published_at)}</span><span>下载 ${p.downloads}</span></div></div>
    <div class="acts">${canPreview(p) ? `<button class="btn" data-act="preview" data-id="${p.id}" data-ctx="public">预览</button>` : ''}<button class="btn" data-act="download" data-id="${p.id}" data-ctx="public">下载</button></div></div>`;
  const body = S.pubLoading && !S.pub.length
    ? '<div class="card empty">正在加载公开区…</div>'
    : !S.pub.length
      ? '<div class="card empty">公开区还没有文件</div>'
      : Object.entries(groups).map(([d, arr], i) => `<div class="day rise" style="--i:${i + 1}">${d}</div><div class="card fx list rise" style="--i:${i + 1}">${arr.map(row).join('')}</div>`).join('') + loadMore('morePublic', S.pubCursor, S.pub.length);
  return shell('public', `<div class="page-head rise"><h1>公开区</h1><div class="sub">所有登录用户都能看到这里的文件</div></div>${body}`);
}

function vShares() {
  const row = s => {
    const dead = s.expires_at <= now();
    return `<div class="row">${badge({ name: s.file_name, content_type: s.content_type })}
    <div class="info"><div class="name">${esc(s.file_name)}</div>
      <div class="meta"><span class="tag ${dead ? 'warn' : 'ok'}">${fmtLeft(s.expires_at)}</span>${s.requires_code ? '<span class="tag">需取件码</span>' : ''}<span>/s/${s.token.slice(0, 8)}…</span><span>创建于 ${fmtAgo(s.created_at)}</span></div></div>
    <div class="acts">${dead ? '' : `<button class="btn" data-act="copy" data-id="${esc(shareUrl(s))}">复制链接</button><a class="btn" href="${esc(shareUrl(s))}">打开</a>`}
      <button class="btn danger" data-act="revoke" data-id="${s.id}">撤销</button></div></div>`;
  };
  const body = S.sharesLoading && !S.shares.length
    ? '<div class="card empty">正在加载分享…</div>'
    : `<div class="card fx list rise" style="--i:1">${S.shares.map(row).join('') || '<div class="empty"><div>还没有分享，在首页的文件卡片上点“分享”创建</div><a class="btn" href="#/home" style="margin-top:12px">去首页</a></div>'}</div>`;
  return shell('shares', `<div class="page-head rise"><h1>我的分享</h1><div class="sub">已创建的取件链接</div></div>${body}`);
}

function vPickup() {
  const token = S.pickupToken;
  const info = S.pickup;
  const err = S.pickupError;
  let body;
  if (S.pickupLoading && !info && !err) {
    body = '<h2>正在加载…</h2>';
  } else if (err) {
    const map = {
      share_expired: ['链接已过期', '请联系分享者重新分享。'],
      share_revoked: ['链接已撤销', '分享者已经撤销了这个链接。'],
      not_found: ['链接不存在', '它可能已被删除，请联系分享者。'],
    };
    const [title, desc] = map[err.code] || ['链接不可用', err.message || '请稍后再试。'];
    body = `<h2>${title}</h2><p class="sub">${esc(desc)}</p><button class="btn" data-act="retry">重试</button>`;
  } else if (!info) {
    body = '<h2>链接不可用</h2>';
  } else if (!info.unlocked) {
    body = `<h2>${esc(info.owner)} 给你分享了一个文件</h2>
      <p class="sub">输入取件码后查看 · ${fmtLeft(info.expires_at)}</p>
      <form data-form="unlock" data-token="${esc(token)}">
        <input class="code" name="code" maxlength="128" placeholder="取件码" aria-label="取件码" autocomplete="off" required>
        <button class="btn primary block" data-magnet>解锁</button>
      </form>
      <p class="sub" style="margin-bottom:0">${S.user ? '' : '需要先登录才能解锁。'}</p>`;
  } else {
    const f = { id: info.file_id, name: info.name, size: info.size, content_type: info.content_type };
    const acts = S.user
      ? `<div class="foot">${canPreview(f) ? `<button class="btn" data-act="preview" data-id="${info.file_id}" data-ctx="share" data-token="${esc(token)}">预览</button>` : ''}<button class="btn primary" data-magnet data-act="download" data-id="${info.file_id}" data-ctx="share" data-token="${esc(token)}">下载</button></div>`
      : '<button class="btn primary block" data-magnet data-act="needLogin">登录后下载</button>';
    body = `<h2>${esc(info.owner)} 给你分享了一个文件</h2>
      <div class="pk">${badge(f)}<div class="info"><div class="name">${esc(info.name)}</div><div class="meta"><span>${fmtSize(info.size)}</span><span>${fmtLeft(info.expires_at)}</span></div></div></div>
      ${acts}`;
  }
  return `<div class="center"><button class="btn ghost corner" data-act="theme" title="切换深浅色" aria-label="切换深浅色">◐</button>
    <div class="card fx auth rise"><div class="brand"><i></i>文件中转站</div>${body}
    ${S.user ? '<p style="margin:16px 0 0"><a class="link" href="/#/shares">← 返回我的分享</a></p>' : '<p style="margin:16px 0 0"><button class="link" data-act="needLogin">去登录</button></p>'}</div></div>`;
}
