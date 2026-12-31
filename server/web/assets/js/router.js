/* router.js - 路径 /s/{token} + hash 应用路由 */
const PICKUP_RE = /^\/s\/([0-9a-f]{32})$/;
const ROUTES = { '/public': vPublic, '/shares': vShares, '/settings': vSettings, '/account': vAccount };
let lastKey = null;

function pickupToken() {
  const m = location.pathname.match(PICKUP_RE);
  return m ? m[1] : null;
}
function currentKey() {
  const token = pickupToken();
  if (token) return 'pickup:' + token;
  if (!S.user) return 'login';
  const h = location.hash.slice(1) || '/home';
  return h === '/login' ? '/home' : (ROUTES[h] ? h : '/home');
}
function render() {
  const key = currentKey();
  if (S.user && location.hash === '#/login') { go('#/home'); return; }
  if (key === '/home') {
    const folder = location.hash.match(/^#\/home\/folder\/([0-9a-f]{32})$/);
    Data.setFolder(folder ? folder[1] : 'root');
  }
  const html = key === 'login' ? vLogin()
    : key.startsWith('pickup:') ? vPickup()
      : (ROUTES[key] || vHome)();
  const app = $('#app'), changed = key !== lastKey;
  lastKey = key;
  app.className = changed ? 'enter' : '';
  app.innerHTML = html;
  if (changed) scrollTo(0, 0);
  Data.prime(key);
}
function go(hash) { if (location.hash === hash) render(); else location.hash = hash; }
window.addEventListener('hashchange', () => { modal(null); render(); });
window.addEventListener('popstate', () => { modal(null); render(); });
