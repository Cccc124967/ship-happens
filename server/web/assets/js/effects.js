/* effects.js - pointer glow/tilt/magnet; depends only on DOM hooks + CSS vars */
/* ---------- 鼠标效果：光斑、倾斜、磁吸 ---------- */
let px = 0, py = 0, pt = null, raf = 0, tiltEl = null;
const resetTilt = el => { el.style.removeProperty('--rx'); el.style.removeProperty('--ry'); };
function fx() {
  raf = 0;
  const t = pt instanceof Element ? pt : null;
  const card = t && t.closest('.fx');
  if (card) { const r = card.getBoundingClientRect(); card.style.setProperty('--mx', px - r.left + 'px'); card.style.setProperty('--my', py - r.top + 'px'); }
  if (calm) return;
  const tl = t && t.closest('[data-tilt]');
  if (tiltEl && tiltEl !== tl) resetTilt(tiltEl);
  tiltEl = tl;
  if (tl) {
    const r = tl.getBoundingClientRect(), max = +tl.dataset.tilt || 4;
    const nx = (px - r.left) / r.width - .5, ny = (py - r.top) / r.height - .5;
    tl.style.setProperty('--ry', (nx * 2 * max).toFixed(2) + 'deg');
    tl.style.setProperty('--rx', (-ny * 2 * max).toFixed(2) + 'deg');
  }
  document.querySelectorAll('[data-magnet]').forEach(b => {
    const r = b.getBoundingClientRect(), dx = px - (r.left + r.width / 2), dy = py - (r.top + r.height / 2);
    const near = Math.abs(dx) < r.width / 2 + 18 && Math.abs(dy) < r.height / 2 + 18;
    const shift = v => Math.max(-3, Math.min(3, v * .06));   // 磁吸微动：最大 3px
    b.style.setProperty('--tx', near ? shift(dx).toFixed(1) + 'px' : '0px');
    b.style.setProperty('--ty', near ? shift(dy).toFixed(1) + 'px' : '0px');
  });
}
document.addEventListener('pointermove', e => {
  if (e.pointerType === 'touch') return;
  px = e.clientX; py = e.clientY; pt = e.target;
  if (!raf) raf = requestAnimationFrame(fx);
});
document.documentElement.addEventListener('pointerleave', () => {
  if (tiltEl) { resetTilt(tiltEl); tiltEl = null; }
  document.querySelectorAll('[data-magnet]').forEach(b => { b.style.setProperty('--tx', '0px'); b.style.setProperty('--ty', '0px'); });
});
