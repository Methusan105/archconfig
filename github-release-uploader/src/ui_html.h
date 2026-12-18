// Generated from ui.html by the PKGBUILD. Do not edit.
static const char* kUiHtml = R"UIHTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>GitHub Release Uploader Pro</title>
<style>
*,*::before,*::after{box-sizing:border-box;margin:0;padding:0}
:root{
  --bg:#0A0F1A;--surface:#0F1623;--card:#131B2B;--card2:#182035;
  --border:#1E2D45;--border2:#273A58;--accent:#60CDFF;--accent2:#3A9FD8;
  --accent-glow:rgba(96,205,255,0.18);--success:#4EC994;--danger:#F87272;
  --warn:#F0C060;--muted:#4A6080;--txt:#D0DCF0;--txt2:#7A9AB8;--txt3:#4A6080;
  --nav-w:210px;--hdr-h:48px;--radius:10px;--radius-sm:5px;
  --font:"Segoe UI Variable","Segoe UI",system-ui,sans-serif;
  --mono:"Cascadia Code","Consolas","Courier New",monospace;
}
body{
  background:var(--bg);color:var(--txt);font-family:var(--font);
  font-size:13px;height:100vh;overflow:hidden;display:flex;
  flex-direction:column;user-select:none;
}
#titlebar{
  height:var(--hdr-h);background:var(--surface);border-bottom:1px solid var(--border);
  display:flex;align-items:center;padding:0 16px;gap:10px;flex-shrink:0;
}
.tb-dot{width:10px;height:10px;border-radius:50%;background:var(--accent);}
#tb-title{font-size:13px;font-weight:600;color:var(--txt);flex:1}
#tb-status{font-size:11px;color:var(--txt3)}
#shell{display:flex;flex:1;overflow:hidden}
nav{
  width:var(--nav-w);background:var(--surface);border-right:1px solid var(--border);
  display:flex;flex-direction:column;padding:8px 8px 16px;gap:2px;flex-shrink:0;
}
.nav-section{font-size:9px;font-weight:700;letter-spacing:1.8px;text-transform:uppercase;color:var(--txt3);padding:14px 10px 6px;}
.nav-item{display:flex;align-items:center;gap:10px;padding:9px 10px;border-radius:var(--radius-sm);cursor:pointer;color:var(--txt2);font-size:13px;position:relative;}
.nav-item:hover{background:rgba(96,205,255,0.06);color:var(--txt)}
.nav-item.active{background:rgba(96,205,255,0.10);color:var(--txt);font-weight:500}
.nav-item.active::before{content:'';position:absolute;left:0;top:50%;transform:translateY(-50%);width:3px;height:16px;border-radius:2px;background:var(--accent);}
.nav-icon{width:18px;text-align:center;font-size:14px;flex-shrink:0;opacity:0.7}
nav .spacer{flex:1}
.nav-footer{font-size:10px;color:var(--txt3);padding:4px 10px}
#content{flex:1;overflow-y:auto;padding:24px 28px}
.page{display:none;flex-direction:column;gap:16px}
.page.active{display:flex}
.card{background:var(--card);border:1px solid var(--border);border-radius:var(--radius);padding:20px 22px;}
.card-title{font-size:15px;font-weight:600;color:var(--txt);margin-bottom:16px;display:flex;align-items:center;gap:8px;}
.card-title .ct-icon{color:var(--accent);font-size:13px}
.field-grid{display:grid;grid-template-columns:auto 1fr;gap:10px 16px;align-items:center}
.field-grid.two-col{grid-template-columns:auto 1fr auto 1fr}
.field-label{color:var(--txt2);font-size:12px;font-weight:500;white-space:nowrap}
input[type=text],input[type=password]{
  width:100%;background:var(--surface);color:var(--txt);border:1px solid var(--border);
  border-radius:var(--radius-sm);padding:7px 11px;font-family:var(--font);font-size:13px;
  outline:none;caret-color:var(--accent);
}
input[type=text]:focus,input[type=password]:focus{border-color:var(--accent);box-shadow:0 0 0 2px var(--accent-glow);}
input[type=number]{width:68px;background:var(--surface);color:var(--txt);border:1px solid var(--border);border-radius:var(--radius-sm);padding:7px 8px;font-family:var(--font);font-size:13px;outline:none;}
.folder-row{display:flex;gap:8px;width:100%}
.folder-row input{flex:1}
.action-row{display:flex;align-items:center;gap:14px;margin-top:4px}
.workers-cell{display:flex;align-items:center;gap:8px;color:var(--txt2);font-size:12px}
.btn{
  display:inline-flex;align-items:center;gap:6px;padding:7px 18px;border-radius:var(--radius-sm);
  border:1px solid var(--border);background:var(--card2);color:var(--txt);
  font-family:var(--font);font-size:13px;font-weight:500;cursor:pointer;user-select:none;
}
.btn:hover{background:var(--border);border-color:var(--border2)}
.btn-accent{background:linear-gradient(135deg,var(--accent),var(--accent2));border:none;color:#001828;font-weight:600;}
.btn-sm{padding:5px 12px;font-size:12px}
.btn-danger{background:transparent;color:var(--danger);border-color:rgba(248,114,114,0.3);}
.btn-danger:hover{background:rgba(248,114,114,0.1);border-color:var(--danger)}
.stat-tiles{display:grid;grid-template-columns:1fr auto auto;gap:8px;margin-bottom:12px}
.stat-tile{background:var(--surface);border:1px solid var(--border);border-radius:var(--radius-sm);padding:10px 14px;}
.stat-val{font-family:var(--mono);font-size:14px;font-weight:600;color:var(--txt);}
.stat-cap{font-size:10px;color:var(--txt3);margin-top:2px;letter-spacing:0.5px}
.bar-label{font-size:10px;color:var(--txt3);margin-bottom:4px;font-weight:500}
.bar-track{height:4px;background:var(--border);border-radius:2px;overflow:hidden;margin-bottom:10px;}
.bar-fill{height:100%;border-radius:2px;background:linear-gradient(90deg,var(--accent),var(--accent2));width:0%;transition:width 0.25s ease;}
.bar-fill.green{background:linear-gradient(90deg,#4EC994,#38E890)}
.status-txt{font-size:11px;color:var(--txt3);margin-top:4px}
.log-box{
  background:var(--surface);border:1px solid var(--border);border-radius:var(--radius-sm);
  padding:12px;font-family:var(--mono);font-size:11.5px;line-height:1.7;height:160px;
  overflow-y:auto;color:var(--txt2);
}
.upload-list{display:flex;flex-direction:column;gap:8px;}
.upload-row{background:var(--surface);border:1px solid var(--border);border-radius:var(--radius-sm);padding:10px 12px;}
.upload-top{display:flex;justify-content:space-between;gap:10px;margin-bottom:6px;font-size:12px;}
.upload-name{font-family:var(--mono);color:var(--txt);overflow:hidden;text-overflow:ellipsis;white-space:nowrap;}
.upload-meta{color:var(--txt3);font-size:11px;white-space:nowrap;}
.upload-track{height:4px;background:var(--border);border-radius:2px;overflow:hidden;}
.upload-fill{height:100%;width:0%;background:linear-gradient(90deg,var(--accent),var(--accent2));transition:width .2s ease;}
.assets-toolbar{display:flex;align-items:center;gap:12px;margin-bottom:12px}
.assets-summary{flex:1;font-size:12px;color:var(--txt2)}
.asset-list{display:flex;flex-direction:column;gap:6px}
.asset-row{display:flex;align-items:center;gap:12px;background:var(--surface);border:1px solid var(--border);border-radius:var(--radius-sm);padding:10px 14px;}
.asset-info{flex:1;min-width:0}
.asset-name{font-family:var(--mono);font-size:12px;color:var(--txt);white-space:nowrap;overflow:hidden;text-overflow:ellipsis;}
.asset-size{font-size:10px;color:var(--txt3);margin-top:2px}
.empty-state{text-align:center;padding:48px 0;color:var(--txt3);font-size:13px;}
.session-row{display:flex;align-items:center;gap:10px;flex-wrap:wrap}
.session-dot{width:8px;height:8px;border-radius:50%;background:var(--muted);flex-shrink:0}
.session-dot.ok{background:var(--success);box-shadow:0 0 8px rgba(78,201,148,0.55)}
.session-dot.checking{background:var(--warn)}
.session-dot.bad{background:var(--danger)}
.session-txt{font-size:12px;color:var(--txt2)}
.remember{display:inline-flex;align-items:center;gap:6px;font-size:12px;color:var(--txt2);cursor:pointer;
  background:var(--surface);border:1px solid var(--border);border-radius:var(--radius-sm);padding:5px 10px}
.remember input{accent-color:var(--accent);cursor:pointer}
.session-row .spacer{flex:1}
.link{color:var(--accent);font-size:12px;text-decoration:none;cursor:pointer}
.link:hover{text-decoration:underline}
#tb-ver{font-size:10px;color:var(--txt3);font-family:var(--mono);border:1px solid var(--border);padding:1px 6px;border-radius:4px}
.log-page-box{background:var(--card);border:1px solid var(--border);border-radius:var(--radius);padding:14px;font-family:var(--mono);font-size:12px;line-height:1.8;flex:1;overflow-y:auto;color:var(--txt2);height:calc(100vh - var(--hdr-h) - 100px);}
.divider{height:1px;background:var(--border);margin:14px 0}
#toast{
  position:fixed;bottom:24px;right:24px;background:var(--card2);border:1px solid var(--border2);
  border-radius:var(--radius);padding:12px 18px;font-size:13px;color:var(--txt);
  transform:translateY(80px);opacity:0;pointer-events:none;z-index:999;max-width:340px;
}
#toast.show{transform:translateY(0);opacity:1}
#toast.success{border-color:rgba(78,201,148,0.4)}
#toast.error{border-color:rgba(248,114,114,0.4)}
</style>
</head>
<body>
<div id="titlebar">
  <div class="tb-dot"></div>
  <div id="tb-title">GitHub Release Uploader Pro</div>
  <div id="tb-ver">v1.2</div>
  <div id="tb-status"></div>
</div>

<div id="shell">
<nav>
  <div class="nav-section">Navigation</div>
  <div class="nav-item active" data-page="upload" onclick="switchPage('upload',this)">
    <span class="nav-icon">↑</span> Upload
  </div>
  <div class="nav-item" data-page="assets" onclick="switchPage('assets',this)">
    <span class="nav-icon">▤</span> Assets
  </div>
  <div class="nav-item" data-page="log" onclick="switchPage('log',this)">
    <span class="nav-icon">≡</span> Activity log
  </div>
  <div class="spacer"></div>
  <div class="nav-footer">GitHub API 2022-11-28</div>
</nav>

<div id="content">
  <div class="page active" id="page-upload">
    <div class="card">
      <div class="card-title"><span class="ct-icon">⬡</span> Connection</div>
      <div class="field-grid two-col">
        <span class="field-label">GitHub token</span>
        <input type="password" id="token" placeholder="ghp_xxxxxxxxxxxxxxxxxxxx">
        <span class="field-label">Repository</span>
        <input type="text" id="repo" placeholder="owner/repository">
        <span class="field-label">Release tag</span>
        <input type="text" id="tag" placeholder="v1.0.0">
        <span></span><span></span>
      </div>
      <div class="divider"></div>
      <div class="session-row">
        <span class="session-dot" id="sess-dot"></span>
        <span class="session-txt" id="sess-txt">Not signed in</span>
        <label class="remember"><input type="checkbox" id="remember" checked> Remember this session</label>
        <span class="spacer"></span>
        <a class="link" onclick="openTokenPage()">Create token</a>
        <button class="btn btn-sm" onclick="signInGH()">Sign in with gh CLI</button>
        <button class="btn btn-sm" onclick="verifyToken()">Verify token</button>
        <button class="btn btn-sm btn-danger" onclick="signOut()">Sign out</button>
      </div>
    </div>

    <div class="card">
      <div class="card-title"><span class="ct-icon">↑</span> Upload</div>
      <div class="field-grid" style="margin-bottom:14px">
        <span class="field-label">Files / Folder</span>
        <div class="folder-row">
          <input type="text" id="folder" placeholder="Select files or a folder…" readonly>
          <button class="btn" id="browse-files-btn" onclick="browseFiles()">Files…</button>
          <button class="btn" id="browse-folder-btn" onclick="browseFolder()">Folder…</button>
        </div>
      </div>
      <div class="action-row">
        <div class="workers-cell">
          <span>Workers</span>
          <input type="number" id="workers" value="8" min="1" max="16">
        </div>
        <button class="btn btn-accent" id="upload-btn" onclick="startUpload()">
          ↑ Upload items
        </button>
      </div>
    </div>

    <div class="card">
      <div class="card-title"><span class="ct-icon">◎</span> Progress</div>
      <div class="stat-tiles">
        <div class="stat-tile">
          <div class="stat-val" id="st-file">—</div>
          <div class="stat-cap">ACTIVE FILE</div>
        </div>
        <div class="stat-tile">
          <div class="stat-val" id="st-speed">0.0 MB/s</div>
          <div class="stat-cap">COMBINED SPEED</div>
        </div>
        <div class="stat-tile">
          <div class="stat-val" id="st-eta">0s</div>
          <div class="stat-cap">ESTIMATED ETA</div>
        </div>
      </div>

      <div class="bar-label">Overall</div>
      <div class="bar-track"><div class="bar-fill green" id="overall-bar"></div></div>
      <div class="status-txt" id="status-txt">Ready</div>

      <div class="divider"></div>
      <div class="card-title" style="margin-bottom:10px">
        <span class="ct-icon">▤</span> Active uploads
      </div>
      <div id="active-uploads" class="upload-list"></div>
    </div>

    <div class="card">
      <div class="card-title" style="margin-bottom:10px">
        <span class="ct-icon">≡</span> Log
        <span style="margin-left:auto">
          <button class="btn btn-sm" onclick="clearLog('upload-log')">Clear</button>
        </span>
      </div>
      <div class="log-box" id="upload-log"></div>
    </div>
  </div>

  <div class="page" id="page-assets">
    <div class="assets-toolbar">
      <span class="assets-summary" id="asset-summary">No assets loaded</span>
      <button class="btn" id="load-btn" onclick="loadAssets()">Refresh</button>
    </div>
    <div class="card" style="flex:1">
      <div id="asset-list" class="asset-list">
        <div class="empty-state">Click Refresh to load assets from this release.</div>
      </div>
    </div>
  </div>

  <div class="page" id="page-log">
    <div style="display:flex;align-items:center;gap:12px;margin-bottom:4px">
      <span style="font-size:15px;font-weight:600;color:var(--txt)">Activity log</span>
      <button class="btn btn-sm" style="margin-left:auto" onclick="clearLog('full-log')">Clear</button>
    </div>
    <div class="log-page-box" id="full-log"></div>
  </div>
</div>
</div>

<div id="toast"></div>

<script>
function switchPage(id, el) {
  document.querySelectorAll('.page').forEach(p => p.classList.remove('active'));
  document.querySelectorAll('.nav-item').forEach(n => n.classList.remove('active'));
  document.getElementById('page-' + id).classList.add('active');
  el.classList.add('active');
}
let selectedPaths = [];
function browseFiles() { window.wx.postMessage("BROWSE_FILES"); }
function browseFolder() { window.wx.postMessage("BROWSE_FOLDER"); }
function setSelectedFiles(paths) {
  selectedPaths = paths;
  document.getElementById('folder').value = paths.length === 1 ? paths[0] : `${paths.length} item(s) selected`;
}
function remember() { return document.getElementById('remember').checked; }
function readFields() {
  return {
    token: document.getElementById('token').value.trim(),
    repo: document.getElementById('repo').value.trim(),
    tag: document.getElementById('tag').value.trim(),
    workers: parseInt(document.getElementById('workers').value) || 8,
    persist: remember(),
  };
}
let saveTimer = null;
function saveSettings() {
  window.wx.postMessage("SAVE_CONFIG:" + JSON.stringify(readFields()));
}
function scheduleSave() {
  clearTimeout(saveTimer);
  saveTimer = setTimeout(saveSettings, 400);
}
['token', 'repo', 'tag', 'workers'].forEach(id => {
  const el = document.getElementById(id);
  el.addEventListener('input', scheduleSave);
  el.addEventListener('change', scheduleSave);
});
function startUpload() {
  const f = readFields();
  if (!f.token || !f.repo || !f.tag || !f.paths.length) {
    if (!f.token) { showToast('Sign in with GitHub, or paste a token.', 'error'); return; }
    if (!f.repo || !f.tag) { showToast('Repository and release tag are required.', 'error'); return; }
    showToast('Select files or a folder first.', 'error');
    return;
  }
  const payload = Object.assign({}, f, { paths: selectedPaths });
  window.wx.postMessage("START_UPLOAD:" + JSON.stringify(payload));
}
function loadAssets() {
  const f = readFields();
  if (!f.token || !f.repo || !f.tag) {
    showToast('Token, repo, and tag required.', 'error');
    return;
  }
  window.wx.postMessage("LOAD_ASSETS:" + JSON.stringify(f));
}
function deleteAsset(el) {
  const f = readFields();
  if (!f.token || !f.repo) {
    showToast('Token and repo required to delete.', 'error');
    return;
  }
  if (confirm('Delete this asset from GitHub?')) {
    f.assetId = parseInt(el.dataset.id);
    f.assetName = el.dataset.name;
    window.wx.postMessage("DELETE_ASSET:" + JSON.stringify(f));
  }
}
function signInGH() { window.wx.postMessage("SIGN_IN_GH"); }
function verifyToken() {
  const t = document.getElementById('token').value.trim();
  if (!t) { showToast('Paste a token first.', 'error'); return; }
  window.wx.postMessage("VERIFY_TOKEN:" + JSON.stringify({ token: t }));
}
function signOut() {
  window.wx.postMessage("SIGN_OUT");
  document.getElementById('token').value = '';
}
function openTokenPage() { window.wx.postMessage("OPEN_TOKEN_PAGE"); }
function setSession(status, login, message) {
  const cls = { ok: 'ok', checking: 'checking', bad_token: 'bad', error: 'bad', signed_out: '' }[status] || '';
  document.getElementById('sess-dot').className = 'session-dot ' + cls;
  document.getElementById('sess-txt').textContent = message || 'Not signed in';
  document.getElementById('tb-status').textContent = status === 'ok' && login ? '@' + login : '';
}
function escapeHtml(s) {
  return String(s).replace(/[&<>"']/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
}
function renderAssets(assets) {
  const container = document.getElementById('asset-list');
  document.getElementById('asset-summary').textContent = `${assets.length} assets found`;
  if (!assets.length) {
    container.innerHTML = '<div class="empty-state">No assets found for this release.</div>';
    return;
  }
  container.innerHTML = assets.map(a => `
    <div class="asset-row">
      <div class="asset-info">
        <div class="asset-name">${escapeHtml(a.name)}</div>
        <div class="asset-size">${(a.size / 1024 / 1024).toFixed(2)} MB</div>
      </div>
      <button class="btn btn-sm btn-danger" data-id="${a.id}" data-name="${escapeHtml(a.name)}" onclick="deleteAsset(this)">Delete</button>
    </div>`).join('');
}
function updateActiveUploadRow(id, name, pct, speed, eta) {
  let row = document.getElementById('upload-row-' + id);
  if (!row) {
    row = document.createElement('div');
    row.id = 'upload-row-' + id;
    row.className = 'upload-row';
    document.getElementById('active-uploads').appendChild(row);
  }
  row.innerHTML = `
    <div class="upload-top">
      <span class="upload-name">${escapeHtml(name)}</span>
      <span class="upload-meta">${speed} | ETA: ${eta}</span>
    </div>
    <div class="upload-track"><div class="upload-fill" style="width:${pct}%"></div></div>`;
}
function removeActiveUploadRow(id) {
  const row = document.getElementById('upload-row-' + id);
  if (row) row.remove();
}
function clearActiveRows() { document.getElementById('active-uploads').innerHTML = ''; }
function handleEvent(d) {
  switch (d.kind) {
    case 'log':
      appendLog('upload-log', d.msg, d.cls);
      appendLog('full-log', d.msg, d.cls);
      break;
    case 'config':
      if (d.token) document.getElementById('token').value = d.token;
      if (d.repo) document.getElementById('repo').value = d.repo;
      if (d.tag) document.getElementById('tag').value = d.tag;
      if (d.workers) document.getElementById('workers').value = d.workers;
      break;
    case 'auth':
      setSession(d.status, d.login, d.message);
      if (d.status === 'ok' && d.login) showToast('Signed in as ' + d.login, 'success');
      break;
    case 'files':
      setSelectedFiles(d.paths || []);
      break;
    case 'current':
      document.getElementById('st-file').textContent = d.name;
      document.getElementById('status-txt').textContent = 'Uploading: ' + d.name;
      break;
    case 'progress':
      updateActiveUploadRow(d.id, d.name, d.pct, d.speed, d.eta);
      break;
    case 'file_complete':
      removeActiveUploadRow(d.id);
      break;
    case 'aggregate':
      document.getElementById('st-speed').textContent = d.speed;
      document.getElementById('st-eta').textContent = d.eta;
      break;
    case 'overall':
      document.getElementById('overall-bar').style.width = d.pct + '%';
      break;
    case 'done':
      showToast(d.msg, d.failed ? 'error' : 'success');
      document.getElementById('st-file').textContent = '—';
      document.getElementById('status-txt').textContent = d.msg;
      document.getElementById('st-speed').textContent = '0.0 MB/s';
      clearActiveRows();
      break;
    case 'assets':
      renderAssets(d.data);
      break;
    case 'error':
      showToast(d.msg, 'error');
      break;
  }
}
function appendLog(id, msg, cls = '') {
  const box = document.getElementById(id);
  const line = document.createElement('span');
  line.style.display = 'block';
  if (cls === 'err') line.style.color = 'var(--danger)';
  else if (cls === 'ok') line.style.color = 'var(--success)';
  else if (cls === 'warn') line.style.color = 'var(--warn)';
  line.textContent = msg;
  box.appendChild(line);
  box.scrollTop = box.scrollHeight;
}
function clearLog(id) { document.getElementById(id).innerHTML = ''; }
function showToast(msg, type = '') {
  const t = document.getElementById('toast');
  t.textContent = msg;
  t.className = 'show ' + type;
  setTimeout(() => { t.className = ''; }, 3500);
}
</script>
</body>
</html>)UIHTML";
