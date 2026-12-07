#pragma once

// The launcher page, served by `stream_install --ui` on 127.0.0.1.
inline constexpr const char* kLauncherHtml = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><title>Stream Game Installer</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>
:root{--bg:#0f1115;--panel:#171a21;--panel2:#1e222b;--line:#262b36;--text:#e7ecf3;--dim:#93a0b4;--accent:#4cc2ff;--ok:#48d597;--bad:#ff6b6b}
@media (prefers-color-scheme:light){:root{--bg:#f5f7fb;--panel:#fff;--panel2:#eef2f8;--line:#dde3ec;--text:#111826;--dim:#5b6b82;--accent:#0b7fd4;--ok:#0f9d63;--bad:#d33}}
*{box-sizing:border-box}
body{margin:0;font:15px/1.5 ui-sans-serif,system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;background:var(--bg);color:var(--text)}
header{display:flex;align-items:center;gap:12px;padding:18px 22px;border-bottom:1px solid var(--line)}
header h1{font-size:17px;margin:0;font-weight:650;letter-spacing:-.01em}
header .sub{color:var(--dim);font-size:13px}
main{display:grid;grid-template-columns:1fr 360px;gap:18px;padding:18px 22px;max-width:1280px;margin:0 auto}
@media (max-width:900px){main{grid-template-columns:1fr}}
.games{display:grid;grid-template-columns:repeat(auto-fill,minmax(260px,1fr));gap:12px}
.card{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:14px;cursor:pointer;transition:border-color .12s,transform .12s}
.card:hover{border-color:var(--accent);transform:translateY(-1px)}
.card.sel{border-color:var(--accent);box-shadow:0 0 0 1px var(--accent) inset}
.card.off{opacity:.45;cursor:not-allowed}
.card.off:hover{border-color:var(--line);transform:none}
.card.off .meta{color:var(--dim)}
.card h3{margin:0 0 6px;font-size:15px;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.card .meta{color:var(--dim);font-size:12.5px;display:flex;gap:10px;flex-wrap:wrap}
.tag{background:var(--panel2);border:1px solid var(--line);border-radius:999px;padding:1px 8px;font-size:11.5px;color:var(--dim)}
aside{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:16px;height:fit-content;position:sticky;top:18px}
aside h2{font-size:14px;margin:0 0 14px;font-weight:600;color:var(--dim);text-transform:uppercase;letter-spacing:.06em}
label{display:block;font-size:12.5px;color:var(--dim);margin:12px 0 5px}
input[type=text],select{width:100%;padding:9px 10px;background:var(--panel2);border:1px solid var(--line);border-radius:8px;color:var(--text);font:inherit;font-size:13.5px}
.row{display:flex;gap:8px}
button{font:inherit;font-size:13.5px;padding:9px 12px;border-radius:8px;border:1px solid var(--line);background:var(--panel2);color:var(--text);cursor:pointer}
button:hover{border-color:var(--accent)}
button.primary{background:var(--accent);border-color:var(--accent);color:#04121c;font-weight:600}
button.primary:disabled{opacity:.45;cursor:not-allowed}
button.danger{color:var(--bad);border-color:var(--bad)}
.mono{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:12.5px}
.bar{height:14px;border-radius:99px;background:var(--panel2);overflow:hidden;margin-top:10px;border:1px solid var(--line)}
.bar>div{height:100%;width:0;background:var(--accent);transition:width .35s ease}
.bar.live>div{background-image:repeating-linear-gradient(45deg,rgba(255,255,255,.16) 0 9px,transparent 9px 18px);
  animation:stripe 1s linear infinite}
@keyframes stripe{from{background-position:0 0}to{background-position:25.4px 0}}
.console-col{grid-column:1 / -1}
.console-head{display:flex;align-items:baseline;gap:10px;margin:0 0 6px;font-size:12px;
  color:var(--dim);text-transform:uppercase;letter-spacing:.06em}
.console{margin:0;background:#0b0e13;color:#cfdaea;border:1px solid var(--line);border-radius:10px;
  padding:14px 16px;height:46vh;min-height:180px;resize:vertical;overflow:auto;
  font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:13px;line-height:1.55;
  white-space:pre-wrap;word-break:break-word;tab-size:4}
@media (prefers-color-scheme:light){.console{background:#0f131a;color:#d7e2f0}}
.figures{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:10px}
.figures div{background:var(--panel2);border:1px solid var(--line);border-radius:8px;padding:7px 9px}
.figures span{display:block;font-size:11px;color:var(--dim);letter-spacing:.04em;text-transform:uppercase}
.figures b{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:14px;font-weight:600}
.state{margin-top:10px;font-size:13px;color:var(--dim);min-height:20px}
.state.ok{color:var(--ok)}.state.bad{color:var(--bad)}
.hint{font-size:12px;color:var(--dim);margin-top:6px}
.spin{display:inline-block;width:12px;height:12px;border:2px solid var(--line);border-top-color:var(--accent);border-radius:50%;animation:s .8s linear infinite;vertical-align:-2px;margin-right:6px}
@keyframes s{to{transform:rotate(360deg)}}
</style></head>
<body>
<header>
  <h1>Stream Game Installer</h1>
  <span class="sub" id="repo">games-and-programs</span>
  <span style="flex:1"></span>
  <button id="refresh">Refresh</button>
</header>
<main>
  <section>
    <div class="row" style="margin-bottom:12px">
      <input type="text" id="search" placeholder="Search releases…" autocomplete="off" style="flex:1">
      <span class="hint" id="count" style="align-self:center"></span>
    </div>
    <div class="games" id="games"><div class="state"><span class="spin"></span>Loading releases…</div></div>
  </section>
  <aside>
    <h2>Install</h2>
    <div id="picked" class="mono" style="font-size:13px;color:var(--text)">No release selected</div>

    <label>Install folder</label>
    <div class="row">
      <input type="text" id="dir" placeholder="/home/you/Games" autocomplete="off">
      <button id="browse">Browse</button>
    </div>
    <div class="hint" id="space"></div>

    <label id="connlabel">Connections per part</label>
    <select id="connections">
      <option value="1">1 — default, lowest memory</option>
      <option value="2">2 — flattens slow patches</option>
      <option value="3">3 — fastest measured on some links</option>
    </select>

    <label>Behaviour on an existing install</label>
    <select id="mode">
      <option value="update">Verify and apply only what is missing</option>
      <option value="force">Reinstall the base anyway</option>
    </select>

    <div style="margin-top:16px" class="row">
      <button class="primary" id="go" disabled style="flex:1">Install</button>
      <button id="pause" disabled>Pause</button>
      <button id="stop" class="danger" disabled>Stop</button>
    </div>

    <div class="state" id="state">Idle</div>
    <div class="hint" id="stats">The installer's own output appears below.</div>
  </aside>
  <section class="console-col">
    <div class="console-head"><span>Console</span><span class="hint" id="console-hint">installer output, live</span></div>
    <pre id="console" class="console">—</pre>
  </section>
</main>
<div id="modal" style="display:none;position:fixed;inset:0;background:rgba(0,0,0,.55);align-items:center;justify-content:center;z-index:9">
  <div style="background:var(--panel);border:1px solid var(--line);border-radius:14px;width:min(560px,92vw);max-height:80vh;display:flex;flex-direction:column">
    <div style="padding:14px 16px;border-bottom:1px solid var(--line);display:flex;gap:10px;align-items:center">
      <strong style="font-size:14px">Choose a folder</strong>
      <span class="mono" id="mpath" style="color:var(--dim);font-size:12px;flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap"></span>
      <button id="mup">Up</button>
      <button id="mclose">Cancel</button>
    </div>
    <div id="mlist" style="overflow:auto;padding:6px 0;flex:1"></div>
    <div style="padding:12px 16px;border-top:1px solid var(--line);display:flex;gap:10px;align-items:center">
      <span class="hint" id="mfree" style="flex:1"></span>
      <button class="primary" id="muse">Use this folder</button>
    </div>
  </div>
</div>
<script>
let games = [], selected = null, poll = null;
const $ = (id) => document.getElementById(id);
const fmt = (b) => b > 1e9 ? (b/1e9).toFixed(2)+" GB" : (b/1e6).toFixed(1)+" MB";

async function load() {
  $("games").innerHTML = '<div class="state"><span class="spin"></span>Loading releases…</div>';
  try {
    const r = await fetch("/api/games").then(r => r.json());
    games = r.games || [];
    $("repo").textContent = r.repo || "games-and-programs";
    if (!games.length) { $("games").innerHTML = '<div class="state">No releases with a manifest found.</div>'; return; }
    render("");
  } catch (e) { $("games").innerHTML = '<div class="state bad">Could not reach the installer backend.</div>'; }
}

function render(filter) {
  const q = (filter || "").toLowerCase();
  // Only releases carrying a game_installer.json are installable; everything else
  // in the repo is filtered out rather than shown greyed.
  const installable = games.filter(g => g.installable);
  const shown = installable.filter(g => !q || (g.name || "").toLowerCase().includes(q) || (g.tag || "").toLowerCase().includes(q));
  $("count").textContent = `${shown.length} of ${installable.length} games`;
  $("games").innerHTML = shown.length ? shown.map(g => `
      <div class="card ${g.installable ? "" : "off"}" data-tag="${g.tag}">
        <h3 title="${g.name}">${g.name}</h3>
        <div class="meta">
          <span class="tag">${g.tag}</span>
          <span>${fmt(g.size)}</span><span>${g.parts} parts</span>
          ${g.updated ? `<span>${g.updated.slice(0,10)}</span>` : ""}
        </div>
      </div>`).join("") : '<div class="state">Nothing matches that search.</div>';
  document.querySelectorAll(".card").forEach(c => {
    const g = games.find(x => x.tag === c.dataset.tag);
    if (g && g.installable) c.onclick = () => pick(g.tag);
  });
}

function pick(tag) {
  selected = games.find(g => g.tag === tag);
  document.querySelectorAll(".card").forEach(c => c.classList.toggle("sel", c.dataset.tag === tag));
  $("picked").textContent = selected.name;
  const d = $("dir").value.trim();
  if (!d) $("dir").value = suggested(selected.name);
  refreshGo();
  updateSpace();
}
function refreshGo() {
  const ready = !!selected && !!$("dir").value.trim();
  $("go").disabled = !ready;
  $("go").textContent = !selected ? "Pick a release"
                     : !$("dir").value.trim() ? "Pick a folder"
                     : "Install";
}
const suggested = (name) => (navigator.userAgent.includes("Win") ? "C:\\\\Games\\\\" : (window.HOME_HINT || "~/Games/")) + name.replace(/[\\/:*?"<>|]/g, "");

let mcurrent = "";
async function browse() {
  // Native chooser when the OS has one; the in-page browser otherwise. The
  // backend says whether a picker actually ran, so cancelling it does not pop a
  // second dialog.
  $("state").textContent = "Choosing a folder…";
  const r = await fetch("/api/pick-folder", {method:"POST"}).then(r => r.json()).catch(() => ({}));
  $("state").textContent = "Idle";
  if (r.available) {
    if (r.path) { $("dir").value = r.path; updateSpace(); }
    return;
  }
  await openDir($("dir").value.trim() || "");
  $("modal").style.display = "flex";
}
async function openDir(p) {
  const r = await fetch("/api/ls?path=" + encodeURIComponent(p)).then(r => r.json()).catch(() => null);
  if (!r || r.error) { $("mlist").innerHTML = `<div class="state bad" style="padding:14px">${(r && r.error) || "cannot read that folder"}</div>`; return; }
  mcurrent = r.path;
  $("mpath").textContent = r.path;
  $("mfree").textContent = r.free ? fmt(r.free) + " free" : "";
  $("mlist").innerHTML = r.dirs.length
    ? r.dirs.map(d => `<div class="row-item" data-d="${d}" style="padding:9px 16px;cursor:pointer;border-bottom:1px solid var(--line)">${d}</div>`).join("")
    : '<div class="hint" style="padding:14px 16px">No subfolders — you can use this one.</div>';
  document.querySelectorAll("#mlist .row-item").forEach(el =>
    el.onclick = () => openDir(mcurrent.replace(/[\\/]$/, "") + "/" + el.dataset.d));
}
$("mup").onclick = () => openDir(mcurrent.replace(/[\\/][^\\/]*$/, "") || "/");
$("mclose").onclick = () => { $("modal").style.display = "none"; };
$("muse").onclick = () => { $("dir").value = mcurrent; $("modal").style.display = "none"; updateSpace(); };

async function updateSpace() {
  const dir = $("dir").value.trim();
  if (!dir) { $("space").textContent = ""; return; }
  const r = await fetch("/api/space?path=" + encodeURIComponent(dir)).then(r => r.json()).catch(() => ({}));
  $("space").textContent = r.free ? `${fmt(r.free)} free on that volume` : "";
}

async function install() {
  if (!selected) return;
  const body = {tag: selected.tag, manifest: selected.manifest, dir: $("dir").value.trim(),
                connections: +$("connections").value, force: $("mode").value === "force"};
  $("go").disabled = true; $("stop").disabled = false; $("pause").disabled = false;
  $("pause").textContent = "Pause";
  const r = await fetch("/api/install", {method:"POST", headers:{"content-type":"application/json"}, body: JSON.stringify(body)}).then(r => r.json()).catch(() => ({}));
  if (!r.ok) { $("state").textContent = r.error || "Could not start"; $("state").className = "state bad"; $("go").disabled = false; $("stop").disabled = true; return; }
  startPolling();
  refreshConsole();
}

function startPolling() {
  clearInterval(poll);
  poll = setInterval(async () => {
    const dir = encodeURIComponent($("dir").value.trim());
    const s = await fetch("/api/status?dir=" + dir).then(r => r.json()).catch(() => null);
    if (!s) return;
    if (s.running) {
      paused = !!s.paused;
      $("pause").textContent = paused ? "Resume" : "Pause";
      $("pause").disabled = false;
      $("state").className = "state";
      $("state").textContent = paused ? "Paused" : "Installing…";
      refreshConsole();
      return;
    }
    $("state").className = "state" + (s.error ? " bad" : (s.done ? " ok" : ""));
    $("state").textContent = s.error ? s.error : (s.done ? "Finished" : "Stopped");
    refreshConsole();
    refreshGo();
    $("stop").disabled = true;
    $("pause").disabled = true;
    clearInterval(poll);
  }, 2000);
}

async function refreshConsole() {
  const r = await fetch("/api/log?tail=60&dir=" + encodeURIComponent($("dir").value.trim()))
              .then(r => r.json()).catch(() => null);
  if (!r || !r.lines) return;
  const el = $("console");
  const atBottom = el.scrollTop + el.clientHeight >= el.scrollHeight - 24;
  el.textContent = r.lines.slice(-24).join("\n") || "—";
  if (atBottom) el.scrollTop = el.scrollHeight;
}

let paused = false;
async function togglePause() {
  const r = await fetch(paused ? "/api/resume" : "/api/pause", {method:"POST"}).then(r => r.json()).catch(() => null);
  if (!r) return;
  paused = !!r.paused;
  $("pause").textContent = paused ? "Resume" : "Pause";
  $("state").textContent = paused ? "Paused" : "Installing…";
}

async function stop() {
  await fetch("/api/stop", {method:"POST"});
  $("stop").disabled = true;
}

fetch("/api/caps").then(r => r.json()).then(c => {
  if (c.pause === false) { $("pause").style.display = "none"; }
  if (c.connections === false) {
    $("connlabel").style.display = "none";
    $("connections").style.display = "none";
  }
}).catch(() => {});

$("search").oninput = (e) => render(e.target.value);
$("refresh").onclick = load;
$("browse").onclick = browse;
$("go").onclick = install;
$("stop").onclick = stop;
$("pause").onclick = togglePause;
$("dir").oninput = () => { refreshGo(); };
$("dir").onchange = () => { refreshGo(); updateSpace(); };
load();
fetch("/api/home").then(r => r.json()).then(r => { if (r.home && !$("dir").value) $("dir").value = r.home + (navigator.userAgent.includes("Win") ? "\\\\Games" : "/Games"); }).catch(() => {});
</script>
</body></html>
)HTML";
