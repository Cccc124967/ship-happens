/* api.js - 同源 /api/v1 客户端：错误码、204、Cookie、上传分片 */
const API = (() => {
  const BASE = '/api/v1';
  class ApiError extends Error {
    constructor(status, code, message, retryAfter) {
      super(message || code || 'request failed');
      this.name = 'ApiError';
      this.status = status;
      this.code = code;
      this.retryAfter = retryAfter;
    }
  }
  let unauthorized = null;
  let lastWrite = 0;
  const setUnauthorized = fn => { unauthorized = fn; };
  async function parse(res) {
    const ct = res.headers.get('content-type') || '';
    if (!ct.includes('application/json')) return null;
    try { return await res.json(); } catch { return null; }
  }
  async function request(method, path, { json, body, headers = {}, signal } = {}) {
    const h = { ...headers };
    if (method !== 'GET' && method !== 'HEAD') lastWrite = Date.now();
    let payload;
    if (json !== undefined) { h['Content-Type'] = 'application/json'; payload = JSON.stringify(json); }
    else if (body !== undefined) payload = body;
    const res = await fetch(BASE + path, { method, headers: h, body: payload, credentials: 'same-origin', cache: 'no-store', signal });
    if (res.status === 204) return { res, data: null };
    const data = await parse(res);
    if (!res.ok) {
      const code = data?.error?.code || `http_${res.status}`;
      const message = data?.error?.message || res.statusText;
      if (res.status === 401 && code === 'unauthenticated' && unauthorized) unauthorized();
      throw new ApiError(res.status, code, message, res.headers.get('Retry-After'));
    }
    return { res, data };
  }
  const get = path => request('GET', path).then(r => r.data);
  const post = (path, json) => request('POST', path, { json }).then(r => r.data);
  const put = (path, json) => request('PUT', path, { json }).then(r => r.data);
  const del = path => request('DELETE', path).then(r => r.data);

  function xhrPatch(id, offset, blob, onProgress, signal) {
    return new Promise((resolve, reject) => {
      if (signal && signal.aborted) { const e = new Error('aborted'); e.name = 'AbortError'; reject(e); return; }
      const xhr = new XMLHttpRequest();
      xhr.open('PATCH', `${BASE}/uploads/${id}`, true);
      xhr.setRequestHeader('Upload-Offset', String(offset));
      xhr.setRequestHeader('Content-Type', 'application/offset+octet-stream');
      if (onProgress) xhr.upload.onprogress = e => { if (e.lengthComputable) onProgress(e.loaded); };
      const abort = () => xhr.abort();
      const cleanup = () => signal?.removeEventListener('abort', abort);
      xhr.onload = () => {
        cleanup();
        if (xhr.status === 204) {
          resolve({
            offset: Number(xhr.getResponseHeader('Upload-Offset')),
            fileId: xhr.getResponseHeader('X-File-Id'),
          });
        } else {
          let data = null;
          try { data = JSON.parse(xhr.responseText); } catch {}
          if (xhr.status === 401 && unauthorized) unauthorized();
          reject(new ApiError(xhr.status, data?.error?.code || `http_${xhr.status}`, data?.error?.message || xhr.statusText, xhr.getResponseHeader('Retry-After')));
        }
      };
      xhr.onerror = () => { cleanup(); reject(new ApiError(0, 'network_error', 'network error')); };
      xhr.onabort = () => { cleanup(); const e = new Error('aborted'); e.name = 'AbortError'; reject(e); };
      if (signal) {
        if (signal.aborted) { xhr.abort(); return; }
        signal.addEventListener('abort', abort, { once: true });
      }
      xhr.send(blob);
    });
  }

  async function downloadBlob(url, { signal, onProgress } = {}) {
    const res = await fetch(url, { credentials: 'same-origin', cache: 'no-store', signal });
    if (!res.ok) {
      let data = null;
      const ct = res.headers.get('content-type') || '';
      if (ct.includes('application/json')) {
        try { data = await res.json(); } catch {}
      }
      const code = data?.error?.code || `http_${res.status}`;
      const fallback = { 401: '请先登录', 403: '尚未解锁或没有访问权限', 404: '文件不存在', 410: '链接已过期或撤销' }[res.status] || '下载失败，请重试';
      if (res.status === 401 && code === 'unauthenticated' && unauthorized) unauthorized();
      throw new ApiError(res.status, code, data?.error?.message || fallback, res.headers.get('Retry-After'));
    }
    const type = res.headers.get('content-type') || '';
    const total = Number(res.headers.get('content-length')) || 0;
    let blob;
    if (res.body && typeof res.body.getReader === 'function') {
      const reader = res.body.getReader();
      const chunks = [];
      let loaded = 0;
      for (;;) {
        const { done, value } = await reader.read();
        if (done) break;
        chunks.push(value);
        loaded += value.byteLength ?? value.length ?? 0;
        if (onProgress) onProgress(loaded, total);
      }
      blob = new Blob(chunks, { type: type || undefined });
    } else {
      blob = await res.blob();
    }
    if (onProgress) onProgress(blob.size, blob.size || total);
    return { blob, type: type || blob.type || '' };
  }

  return {
    ApiError, setUnauthorized,
    lastWriteAt: () => lastWrite,
    login: (username, password, rememberMe) => post('/login', { username, password, remember_me: rememberMe }),
    register: body => post('/register', body),
    resetPassword: body => post('/password/reset', body),
    logout: () => post('/logout'),
    me: () => get('/me'),
    changePassword: body => post('/password', body),
    updatePreferences: body => put('/preferences', body),
    deleteAccount: body => request('DELETE', '/account', { json: body }).then(r => r.data),
    sessions: (cursor, limit = 100) => get('/sessions' + (cursor ? `?cursor=${encodeURIComponent(cursor)}&limit=${limit}` : `?limit=${limit}`)),
    revokeSession: id => del(`/sessions/${encodeURIComponent(id)}`),
    revokeOtherSessions: () => del('/sessions'),
    notices: (cursor, limit = 50) => get('/notices?limit=' + limit + (cursor ? '&cursor=' + encodeURIComponent(cursor) : '')),
    readAllNotices: () => post('/notices/read-all'),
    readNotice: id => post(`/notices/${encodeURIComponent(id)}/read`),
    limits: () => get('/limits'),
    files: (cursor, limit = 50, sort = 'date', folderID = 'root') => {
      const query = new URLSearchParams({ limit, sort, folder_id: folderID });
      if (cursor) query.set('cursor', cursor);
      return get('/files?' + query);
    },
    folders: (cursor, parentID) => {
      const query = new URLSearchParams({ parent_id: parentID });
      if (cursor) query.set('cursor', cursor);
      return get('/folders?' + query);
    },
    createFolders: (parentID, paths) => post('/folders', { parent_id: parentID, paths }),
    file: id => get(`/files/${id}`),
    updateFile: (id, body) => request('PATCH', `/files/${id}`, { json: body }).then(r => r.data),
    deleteFile: id => del(`/files/${id}`),
    fileContentUrl: id => `${BASE}/files/${id}/content`,
    filePreviewUrl: id => post(`/files/${id}/preview-url`),
    createUpload: body => request('POST', '/uploads', { json: body }).then(r => ({ data: r.data, headers: r.res.headers })),
    headUpload: async id => {
      const res = await fetch(`${BASE}/uploads/${id}`, { method: 'HEAD', credentials: 'same-origin', cache: 'no-store' });
      if (!res.ok) {
        if (res.status === 401 && unauthorized) unauthorized();
        throw new ApiError(res.status, `http_${res.status}`, '无法读取上传进度', res.headers.get('Retry-After'));
      }
      return { offset: Number(res.headers.get('Upload-Offset')), length: Number(res.headers.get('Upload-Length')) };
    },
    uploadPatch: xhrPatch,
    deleteUpload: id => del(`/uploads/${id}`),
    publicList: (cursor, limit = 30) => get('/public' + (cursor ? `?cursor=${encodeURIComponent(cursor)}&limit=${limit}` : `?limit=${limit}`)),
    publish: id => put(`/files/${id}/public`),
    unpublish: id => del(`/files/${id}/public`),
    publicContentUrl: id => `${BASE}/public/${id}/content`,
    publicPreviewUrl: id => post(`/public/${id}/preview-url`),
    shares: () => get('/shares'),
    clips: (cursor, limit = 50) => get('/clipboard' + (cursor ? `?cursor=${encodeURIComponent(cursor)}&limit=${limit}` : `?limit=${limit}`)),
    addClip: content => post('/clipboard', { content }),
    deleteClip: id => del(`/clipboard/${encodeURIComponent(id)}`),
    createShare: (fileId, body) => post(`/files/${fileId}/shares`, body),
    revokeShare: id => del(`/shares/${id}`),
    shareInfo: token => get(`/s/${token}`),
    unlockShare: (token, code) => post(`/s/${token}/unlock`, { code }),
    shareContentUrl: token => `${BASE}/s/${token}/content`,
    sharePreviewUrl: token => post(`/s/${token}/preview-url`),
    downloadBlob,
    async probe(url) {
      const res = await fetch(url, { method: 'HEAD', credentials: 'same-origin', cache: 'no-store' });
      if (res.ok) return true;
      if (res.status === 401 && unauthorized) unauthorized();
      // HEAD has no JSON body. Present a useful status without downloading file bytes twice.
      const messages = { 401: '请先登录', 403: '尚未解锁或没有访问权限', 404: '文件不存在', 410: '链接已过期或撤销' };
      throw new ApiError(res.status, `http_${res.status}`, messages[res.status] || '下载失败，请重试', res.headers.get('Retry-After'));
    },
  };
})();
