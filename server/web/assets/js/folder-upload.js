/* 读取本机目录，创建目录结构后把文件交给现有上传队列。 */
const FolderUpload = (() => {
  function target() {
    return { folderID: currentKey() === '/home' ? S.folderID : 'root', session: Data.session() };
  }

  function active(destination) {
    return S.user && Data.session() === destination.session;
  }

  async function importEntries(entries, directories, destination) {
    if (!active(destination)) return;
    const paths = new Map();
    for (const path of directories) paths.set(JSON.stringify(path), path);
    for (const { path } of entries) {
      if (path.length) paths.set(JSON.stringify(path), path);
    }
    const ids = new Map();
    const encoder = new TextEncoder();
    let batch = [], size = 0;

    async function createBatch() {
      const result = await API.createFolders(destination.folderID, batch.map(([, path]) => path));
      if (result.items.length !== batch.length) throw new Error('无法确认文件夹的上传位置');
      for (const [index, [key]] of batch.entries()) {
        const id = result.items[index].id;
        if (!id) throw new Error('无法确认文件夹的上传位置');
        ids.set(key, id);
      }
      batch = [];
      size = 0;
    }

    // Leave room in the API's 64 KiB JSON body for the request envelope.
    for (const [key, path] of paths) {
      const bytes = encoder.encode(key).length + 1;
      if (bytes > 48 * 1024) throw new Error('文件夹路径过长');
      if (batch.length === 100 || size + bytes > 48 * 1024) {
        await createBatch();
        if (!active(destination)) return;
      }
      batch.push([key, path]);
      size += bytes;
    }
    if (batch.length) await createBatch();
    if (!active(destination)) return;
    Uploader.addEntries(entries.map(({ file, path }) => ({
      file, folderID: path.length ? ids.get(JSON.stringify(path)) : destination.folderID,
    })));
    if (paths.size) {
      if (!entries.length) toast('文件夹已添加');
      try { await Data.folders(true); }
      catch (e) { if (e.status !== 401) toast('文件夹已添加，列表刷新失败，请重试'); }
      render();
    }
  }

  async function select(files) {
    if (!S.user) return;
    const destination = target();
    const entries = files.map(file => ({ file, path: (file.webkitRelativePath || file.name).split('/').slice(0, -1) }));
    if (!entries.length) { toast('选中的文件夹没有可读取的文件'); return; }
    try { await importEntries(entries, [], destination); }
    catch (e) { if (e.status !== 401 && active(destination)) toast(errText(e)); }
  }

  async function readEntry(entry, path, entries, directories) {
    if (entry.isDirectory) {
      const directory = [...path, entry.name];
      directories.push(directory);
      const reader = entry.createReader();
      for (;;) {
        const children = await new Promise((resolve, reject) => reader.readEntries(resolve, reject));
        if (!children.length) break;
        for (const child of children) await readEntry(child, directory, entries, directories);
      }
    } else {
      const file = entry.isFile ? await new Promise((resolve, reject) => entry.file(resolve, reject)) : entry;
      if (file) entries.push({ file, path });
    }
  }

  async function drop(transfer) {
    if (!S.user) return;
    const destination = target();
    const entries = [], directories = [];
    try {
      // Capture the entries before the browser closes the drop event's data store.
      const items = Array.from(transfer.items || [])
        .filter(item => item.kind === 'file')
        .map(item => item.webkitGetAsEntry?.() || item.getAsFile?.()).filter(Boolean);
      if (!items.length) {
        Uploader.addFiles(transfer.files, destination.folderID);
        return;
      }
      for (const item of items) await readEntry(item, [], entries, directories);
    } catch {
      if (active(destination)) toast('无法读取拖入的文件夹，请检查本机权限后重试');
      return;
    }
    try { await importEntries(entries, directories, destination); }
    catch (e) { if (e.status !== 401 && active(destination)) toast(errText(e)); }
  }

  $('#picker').addEventListener('change', e => {
    Uploader.addFiles(e.target.files, target().folderID);
    e.target.value = '';
  });
  $('#folderPicker').addEventListener('change', e => {
    select(Array.from(e.target.files));
    e.target.value = '';
  });
  const hasFiles = e => e.dataTransfer && Array.from(e.dataTransfer.types).includes('Files');
  document.addEventListener('dragover', e => {
    if (!hasFiles(e)) return;
    e.preventDefault();
    if ($('#drop')) document.body.classList.add('dragging');
  });
  document.addEventListener('dragleave', e => {
    if (!e.relatedTarget) document.body.classList.remove('dragging');
  });
  document.addEventListener('drop', e => {
    if (!hasFiles(e)) return;
    e.preventDefault();
    document.body.classList.remove('dragging');
    drop(e.dataTransfer);
  });
  return { select, drop };
})();
