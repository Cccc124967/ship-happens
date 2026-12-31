/* clipboard.js - 共享剪切板交互：复制反馈、展开、左滑操作、桌面右键菜单 */
(() => {
  const REVEAL = 148;   // 两个 74px 操作按钮露出的距离
  const TRASH = 236;    // 垃圾桶完全变红的距离

  const clip = id => S.clips.find(c => c.id === id) || null;
  let menu = null, drag = null, openRow = null;

  function closeMenu() {
    if (menu) { menu.remove(); menu = null; }
  }

  function paint(row, dx, p) {
    row.style.setProperty('--dx', dx.toFixed(1) + 'px');
    row.style.setProperty('--p', p.toFixed(3));
  }

  function closeRows(except) {
    document.querySelectorAll('.clip-row[data-open]').forEach(row => {
      if (row === except) return;
      delete row.dataset.open;
      paint(row, 0, 0);
    });
    if (openRow && openRow !== except) openRow = null;
  }

  function resetRow(row) {
    if (!row) return;
    delete row.dataset.open;
    row.classList.remove('swiping');
    paint(row, 0, 0);
    if (openRow === row) openRow = null;
  }

  /* 复制：成功（或降级成功）后把按钮文字换成「已复制」1.5 秒。 */
  function fallbackCopy(text) {
    const area = document.createElement('textarea');
    area.value = text;
    area.setAttribute('readonly', '');
    area.style.cssText = 'position:fixed;top:0;left:0;opacity:0;pointer-events:none';
    document.body.appendChild(area);
    area.select();
    try { document.execCommand('copy'); } catch {}
    area.remove();
  }

  function flashCopied(button) {
    if (!button || button.dataset.busy) return;
    button.dataset.busy = '1';
    const label = button.dataset.label || button.textContent;
    button.dataset.label = label;
    button.textContent = '已复制';
    button.classList.add('done');
    setTimeout(() => {
      button.textContent = label;
      button.classList.remove('done');
      delete button.dataset.busy;
    }, 1500);
  }

  function copyText(text, button) {
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(
        () => flashCopied(button),
        () => { fallbackCopy(text); flashCopied(button); },
      );
      return;
    }
    fallbackCopy(text);
    flashCopied(button);
  }

  function openMenu(x, y, id) {
    closeMenu();
    const element = document.createElement('div');
    element.className = 'clip-menu';
    element.setAttribute('role', 'menu');
    element.innerHTML = `<button role="menuitem" data-act="clipCopy" data-id="${esc(id)}">复制</button>
      <button role="menuitem" data-act="clipPublish" data-id="${esc(id)}">投递到公开区</button>
      <button role="menuitem" class="danger" data-act="clipDel" data-id="${esc(id)}">删除</button>`;
    document.body.appendChild(element);
    const box = element.getBoundingClientRect();
    element.style.left = Math.max(8, Math.min(x, innerWidth - box.width - 8)) + 'px';
    element.style.top = Math.max(8, Math.min(y, innerHeight - box.height - 8)) + 'px';
    menu = element;
  }

  /* 左滑：先露出操作按钮，继续左滑让垃圾桶从灰变红，全红松手即删除。 */
  document.addEventListener('pointerdown', event => {
    if (event.pointerType === 'mouse' && event.button !== 0) return;
    const row = event.target.closest('.clip-row');
    if (!row || event.target.closest('button, a, input, textarea')) return;
    closeMenu();
    drag = {
      row, pointer: event.pointerId, x: event.clientX, y: event.clientY,
      base: row.dataset.open ? REVEAL : 0, dx: 0, active: false,
    };
    drag.dx = drag.base;
  }, { passive: true });

  document.addEventListener('pointermove', event => {
    if (!drag || event.pointerId !== drag.pointer) return;
    const left = drag.x - event.clientX, up = drag.y - event.clientY;
    if (!drag.active) {
      if (Math.abs(left) < 6 && Math.abs(up) < 6) return;
      if (Math.abs(up) >= Math.abs(left)) { drag = null; return; }   // 交给页面纵向滚动
      drag.active = true;
      drag.row.classList.add('swiping');
      try { drag.row.setPointerCapture(event.pointerId); } catch {}
    }
    const dx = Math.max(0, Math.min(TRASH, drag.base + left));
    drag.dx = dx;
    paint(drag.row, dx, Math.min(1, Math.max(0, (dx - REVEAL) / (TRASH - REVEAL))));
  }, { passive: true });

  document.addEventListener('pointerup', event => {
    if (!drag || event.pointerId !== drag.pointer) return;
    const { row, dx, active } = drag;
    drag = null;
    if (!active) return;
    row.classList.remove('swiping');
    if (dx >= TRASH) { A.clipDel(row.dataset.id); return; }
    if (dx >= REVEAL * 0.6) {
      closeRows(row);
      row.dataset.open = '1';
      openRow = row;
      paint(row, REVEAL, 0);
    } else {
      resetRow(row);
    }
  });

  document.addEventListener('pointercancel', () => {
    if (!drag) return;
    const row = drag.row;
    drag = null;
    resetRow(row);
  });

  document.addEventListener('click', event => {
    if (menu && !menu.contains(event.target)) closeMenu();
    if (openRow && !event.target.closest('.clip-row')) closeRows();
    if (openRow && event.target.closest('.clip-row') === openRow && !event.target.closest('button')) closeRows();
  }, true);

  document.addEventListener('keydown', event => {
    if (event.key !== 'Escape') return;
    if (menu) { closeMenu(); return; }
    closeRows();
  });

  document.addEventListener('contextmenu', event => {
    const row = event.target.closest('.clip-row');
    if (!row) return;
    event.preventDefault();
    closeRows();
    openMenu(event.clientX, event.clientY, row.dataset.id);
  });

  /* 输入框随内容长高（最多 90px）；Ctrl/Cmd+Enter 提交，回车保留换行。 */
  document.addEventListener('input', event => {
    const area = event.target.closest('.clip-add textarea');
    if (!area) return;
    area.style.height = 'auto';
    area.style.height = Math.min(area.scrollHeight, 90) + 'px';
  });

  document.addEventListener('keydown', event => {
    if (!(event.metaKey || event.ctrlKey) || event.key !== 'Enter') return;
    const area = event.target.closest('.clip-add textarea');
    if (!area || !area.form) return;
    event.preventDefault();
    area.form.requestSubmit();
  });

  Object.assign(A, {
    clipCopy(id, element) {
      closeMenu();
      const entry = clip(id);
      if (entry) copyText(entry.content, element);
    },
    clipOpen(id, element) {
      const entry = clip(id);
      if (!entry) return;
      closeMenu();
      const row = element.closest('.clip-row');
      modal({ type: 'clip', clip: entry, rect: row ? row.getBoundingClientRect() : null }, element);
    },
    async clipDel(id) {
      closeMenu();
      closeRows();
      try {
        await API.deleteClip(id);
        S.clips = S.clips.filter(entry => entry.id !== id);
        render();
        toast('已删除');
      } catch (error) {
        toast(errText(error));
      }
    },
    async clipPublish(id) {
      closeMenu();
      const entry = clip(id);
      if (!entry) return;
      try {
        const stamp = new Date().toISOString().slice(0, 16).replace(/[-:]/g, '').replace('T', '-');
        const blob = new Blob([entry.content], { type: 'text/plain' });
        const retention = S.keep === 'persistent'
          ? { retention: 'persistent' }
          : { retention: 'temporary', expires_in: S.keep };
        const created = await API.createUpload({ name: `clipboard-${stamp}.txt`, size: blob.size, ...retention });
        const uploadId = created.data.id;
        const result = await API.uploadPatch(uploadId, 0, blob);
        await API.publish(result.fileId || uploadId);
        await Promise.all([Data.files(true), Data.publicList(true), Data.me()]);
        render();
        toast('已投递到公开区');
      } catch (error) {
        toast(errText(error));
      }
    },
    moreClips() {
      Data.clips(false).then(render, error => toast(errText(error)));
    },
  });
})();
