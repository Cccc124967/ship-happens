/* live.js - SSE 变更通知：同账号任一设备改动后，本端重新拉取当前页面。 */
const Live = (() => {
  let source = null, refreshTimer = 0, retryTimer = 0, failures = 0;

  function scheduleRefresh() {
    clearTimeout(refreshTimer);
    refreshTimer = setTimeout(() => {
      if (!S.user) return;
      // 本端刚发生写入时事件是自己的回声，界面已经更新过了，不必再刷。
      if (Date.now() - API.lastWriteAt() < 1200) return;
      const active = document.activeElement;
      if (active && ['INPUT', 'TEXTAREA', 'SELECT'].includes(active.tagName)) {
        scheduleRefresh();   // 等用户输入结束再重绘，避免抢焦点
        return;
      }
      Data.resetRoute();
      render();
    }, 350);
  }

  function connect() {
    if (!S.user || source || typeof EventSource === 'undefined') return;
    source = new EventSource('/api/v1/events');
    source.addEventListener('change', scheduleRefresh);
    source.addEventListener('resync', scheduleRefresh);
    source.onopen = () => { failures = 0; };
    source.onerror = () => {
      if (source) { source.close(); source = null; }
      scheduleReconnect();
    };
  }

  function scheduleReconnect() {
    clearTimeout(retryTimer);
    const delay = Math.min(30000, 1000 * 2 ** failures++);
    retryTimer = setTimeout(async () => {
      if (!S.user) return;
      try {
        await API.me();          // 会话失效时触发全局登出，避免 401 重连风暴
      } catch (error) {
        if (error instanceof TypeError) scheduleReconnect();
        return;
      }
      connect();
    }, delay);
  }

  function stop() {
    clearTimeout(refreshTimer);
    clearTimeout(retryTimer);
    failures = 0;
    if (source) { source.close(); source = null; }
  }

  return { start: connect, stop };
})();
