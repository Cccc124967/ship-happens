/* dialogs.js - 弹窗壳、预览/分享/删除弹窗、焦点与滚动锁 */
const DLG = 'role="dialog" aria-modal="true" aria-labelledby="dlg-t" tabindex="-1"';
function mPreview(m) {
  const f = m.file, k = kind(f)[1];
  let inner;
  if (k === 'img') inner = `<div class="pv img-wrap"><img src="${esc(m.url)}" alt="${esc(f.name)}"></div>`;
  else if (k === 'video') inner = `<div class="pv video-wrap"><video src="${esc(m.url)}" controls autoplay muted playsinline></video></div>`;
  else inner = `<div class="pv pdf"><iframe src="${esc(m.url)}" title="${esc(f.name)}"></iframe></div>`;
  return `<div class="dialog card wide" ${DLG}><div class="card-head"><b class="name" id="dlg-t">${esc(f.name)}</b><button class="btn ghost" data-act="close" aria-label="关闭">✕</button></div>
    ${inner}<div class="foot"><span class="sub">${esc(f.content_type)} · ${fmtSize(f.size)}</span><button class="btn primary" data-act="download" data-id="${f.id}" data-ctx="${m.ctx}" data-token="${esc(m.token || '')}">下载</button></div></div>`;
}
function mShare(m) {
  const f = m.file;
  if (!m.done) return `<form class="dialog card" ${DLG} data-form="share" data-id="${f.id}">
    <h3 id="dlg-t">分享「${esc(f.name)}」</h3>
    <label class="check"><input type="checkbox" name="code" checked> 需要取件码</label>
    <label class="field"><span>有效期</span><select name="expires_in"><option value="24h">24 小时</option><option value="7d" selected>7 天</option></select></label>
    <p class="sub">有效期不会超过文件本身的保留时间。</p>
    <div class="foot"><button type="button" class="btn" data-act="close">取消</button><button class="btn primary" data-magnet>创建链接</button></div></form>`;
  const s = m.done, url = esc(shareUrl(s));
  return `<div class="dialog card" ${DLG}><h3 id="dlg-t">链接已创建</h3>
    <div class="copy"><code>${url}</code><button class="btn" data-act="copy" data-id="${url}" data-focus>复制</button></div>
    ${s.code ? `<div class="copy" style="margin-top:10px"><span class="bigcode">${s.code}</span><button class="btn" data-act="copy" data-id="${s.code}">复制取件码</button></div>
      <p class="warnp">取件码只显示这一次，关闭后无法再查看，请现在复制。</p>` : ''}
    <div class="foot"><button class="btn primary" data-act="close">完成</button></div></div>`;
}
function mClip(m) {
  const c = m.clip;
  return `<div class="dialog card clip-dlg expand" ${DLG}><div class="card-head"><b class="name" id="dlg-t">共享剪切板</b><button class="btn ghost" data-act="close" aria-label="关闭">✕</button></div>
    <pre class="clip-full">${esc(c.content)}</pre>
    <div class="foot"><span class="sub">${fmtAgo(c.created_at)}</span><button class="btn primary" data-act="clipCopy" data-id="${esc(c.id)}">复制</button></div></div>`;
}
function mSave(m) {
  const s = m.save;
  const media = /^(image|video)\//.test(s.contentType || '');
  const percent = s.total > 0 ? Math.max(0, Math.min(100, Math.floor(s.loaded * 100 / s.total))) : 0;
  const progress = s.total > 0 ? percent + '%' : '';
  let main;
  if (s.phase === 'loading') {
    main = `<div class="save-loading" role="status" aria-live="polite">
      <div class="save-loading-top"><i class="save-spin" aria-hidden="true"></i><b>正在准备文件…</b><span data-save-progress>${progress}</span></div>
      <div class="bar" aria-hidden="true"><i data-save-bar style="width:${percent}%"></i></div>
      <p class="save-hint">文件准备好后会显示保存选项；取消或关闭会停止读取，不会离开当前页面。</p></div>`;
  } else if (s.phase === 'error') {
    main = `<div class="save-error" role="alert"><b>文件没能准备好</b><span>${esc(s.error || '请稍后再试')}</span></div>
      <button class="btn primary block" data-act="saveRetry" data-focus>重试</button>`;
  } else if (s.canShare) {
    main = `<button class="btn primary save-option" data-act="saveShare" data-focus>
        <span class="save-option-icon" aria-hidden="true">↓</span>
        <span class="save-option-text"><b>${media ? '保存到相册 / 文件…' : '保存到文件…'}</b><small>打开系统菜单，再选择保存位置</small></span></button>
      <p class="save-hint">在系统菜单里选${media ? '「存储图像 / 存储视频」保存到相册，或「存储到文件」' : '「存储到文件」'}；完成后会回到这里。</p>`;
  } else {
    main = `<div class="save-note">当前浏览器不能调起系统保存菜单，可以用下面的“仍要直接下载”。手机端建议使用 Safari 或 Chrome。</div>`;
  }
  return `<div class="dialog card save-dialog" ${DLG}>
    <div class="save-head">
      <span class="save-file-icon" aria-hidden="true"><svg viewBox="0 0 24 24" width="22" height="22"><path d="M12 3v12m0 0 4.5-4.5M12 15l-4.5-4.5M4 17v2a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-2" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"/></svg></span>
      <div class="save-file-info"><h3 id="dlg-t">保存到手机</h3><b class="save-filename">${esc(s.name)}</b><span class="sub">${fmtSize(s.size)}${s.contentType ? ' · ' + esc(s.contentType) : ''}</span></div>
      <button class="btn ghost save-close" data-act="close" aria-label="关闭">✕</button>
    </div>
    <div class="save-main">${main}</div>
    <div class="save-foot"><button class="btn ghost" data-act="saveDirect">仍要直接下载</button><button class="btn" data-act="close">取消</button></div>
  </div>`;
}
function mDel(m) {
  const f = m.file;
  return `<div class="dialog card" ${DLG}><h3 id="dlg-t">删除「${esc(f.name)}」？</h3><p class="sub">删除后无法恢复，相关的分享链接会同时失效。</p>
    <div class="foot"><button class="btn" data-act="close" data-focus>取消</button><button class="btn primary" style="background:var(--danger);color:#fff" data-act="delYes" data-id="${f.id}">删除</button></div></div>`;
}

let opener = null;
function lock(on) {
  const root = document.documentElement;
  if (on === root.classList.contains('lock')) return;
  root.style.paddingRight = on ? (innerWidth - root.clientWidth) + 'px' : '';
  root.classList.toggle('lock', on);
}
function modal(m, from) {
  const box = $('#modal'), fresh = !box.firstChild;
  const previousClose = box._onClose;
  if (previousClose && (!m || m.onClose !== previousClose)) {
    box._onClose = null;
    previousClose();
  }
  if (m && fresh) opener = from || null;
  box.innerHTML = m ? `<div class="mask${fresh ? ' in' : ''}${m.type === 'save' ? ' sheet' : ''}" data-act="mask">${({ preview: mPreview, share: mShare, del: mDel, clip: mClip, save: mSave })[m.type](m)}</div>` : '';
  box._onClose = m && typeof m.onClose === 'function' ? m.onClose : null;
  $('#app').inert = !!m;
  lock(!!m);
  if (m) {
    if (m.type === 'clip' && m.rect) expandFrom(box, m.rect);
    (box.querySelector('[data-focus]') || box.querySelector('.dialog')).focus();
    return;
  }
  const o = opener; opener = null;
  if (!o) return;
  const back = o.isConnected ? o : document.querySelector(`[data-act="${o.dataset.act}"][data-id="${o.dataset.id}"]`);
  if (back) back.focus();
}
/* 展开动画：从条目所在矩形放大到中间的对话框（FLIP）。 */
function expandFrom(box, rect) {
  const dialog = box.querySelector('.dialog');
  if (!dialog || !dialog.animate || !rect.width || !rect.height) return;
  const to = dialog.getBoundingClientRect();
  if (!to.width || !to.height) return;
  dialog.animate([
    {
      transform: `translate(${rect.left + rect.width / 2 - (to.left + to.width / 2)}px, ${rect.top + rect.height / 2 - (to.top + to.height / 2)}px) scale(${rect.width / to.width}, ${rect.height / to.height})`,
      opacity: .4,
    },
    { transform: 'none', opacity: 1 },
  ], { duration: 280, easing: 'cubic-bezier(.2,.8,.2,1)' });
}

let tt;
function toast(msg) { const el = $('#toast'); el.textContent = msg; el.classList.add('show'); clearTimeout(tt); tt = setTimeout(() => el.classList.remove('show'), 2400); }
