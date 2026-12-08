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
.job{background:var(--panel2);border:1px solid var(--line);border-radius:10px;padding:9px 10px;margin-top:8px}
.job .row{margin-top:6px}
.job button{font-size:12px;padding:5px 9px}
.bar{height:14px;border-radius:99px;background:var(--panel2);overflow:hidden;margin-top:10px;border:1px solid var(--line)}
.bar>div{height:100%;width:0;background:var(--accent);transition:width .35s ease}
.bar.live>div{background-image:repeating-linear-gradient(45deg,rgba(255,255,255,.16) 0 9px,transparent 9px 18px);
  animation:stripe 1s linear infinite}
@keyframes stripe{from{background-position:0 0}to{background-position:25.4px 0}}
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

    <label style="display:flex;align-items:center;gap:8px;margin-top:14px;color:var(--text);font-size:13px">
      <input type="checkbox" id="spool" style="width:auto;margin:0">
      Keep the part being downloaded on disk
    </label>
    <div class="hint" id="spoolhint">A stop then resumes at the exact byte instead of the last file header. Costs up to one part of disk, deleted as each part finishes.</div>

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

    <div class="hint" style="margin-top:12px">Progress, speed and ETA are printed by the installer in your terminal. Close this window whenever you like — the transfer keeps its place.</div>
    <div class="state bad" id="state" style="display:none"></div>

    <label style="margin-top:18px">Transfers</label>
    <div id="jobs"><span class="hint">Nothing running.</span></div>
    <div class="hint" style="margin-top:8px">Each game streams on its own, so pick another release and install it while the first keeps going.</div>
  </aside>
  <aside style="grid-column:1/-1;position:static">
    <h2>Pack</h2>
    <div class="row" style="gap:14px;align-items:flex-end;flex-wrap:wrap">
      <div style="flex:2;min-width:240px">
        <label for="pkind">What to pack</label>
        <select id="pkind">
          <option value="game">A game folder — split tar parts plus manifest</option>
          <option value="update">An update — only what is in this folder</option>
          <option value="batch">Every update folder under one parent, in order</option>
        </select>
      </div>
      <div style="flex:0 0 150px">
        <label for="psize" id="psizelabel">Part size (MB)</label>
        <input type="text" id="psize" value="2000" autocomplete="off">
      </div>
    </div>

    <label id="psourcelabel">Game folder</label>
    <div class="row">
      <input type="text" id="psource" placeholder="/home/you/Games/Some Game" autocomplete="off">
      <button id="pbrowse-src">Browse</button>
    </div>

    <div id="poutrow">
      <label>Output folder</label>
      <div class="row">
        <input type="text" id="pout" placeholder="/home/you/packed" autocomplete="off">
        <button id="pbrowse-out">Browse</button>
      </div>
    </div>

    <div id="pupdaterows" style="display:none">
      <label>Version this update brings</label>
      <input type="text" id="pversion" placeholder="v498.593" autocomplete="off">
      <label>File listing paths to delete on install (optional)</label>
      <input type="text" id="premoved" placeholder="/home/you/FH6/v498.593/removed.txt" autocomplete="off">
    </div>

    <label id="plinklabel">Manifest this pack follows (optional — lets the chain find it)</label>
    <input type="text" id="plink" placeholder="https://github.com/…/updatev498.592.json or a local path" autocomplete="off">

    <div style="margin-top:16px" class="row">
      <button class="primary" id="pgo" style="flex:1">Pack</button>
      <button id="pstop" class="danger" disabled>Stop</button>
    </div>
    <div class="hint" id="pstate" style="margin-top:12px">The packer prints its header, bar and file counts in your terminal.</div>
  </aside>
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

let mcurrent = "", mtarget = "dir";
async function browse(target) {
  // Called straight from onclick, the first argument is the click event, not a
  // field name.
  mtarget = (typeof target === "string" && target) ? target : "dir";
  // Native chooser when the OS has one; the in-page browser otherwise. The
  // backend says whether a picker actually ran, so cancelling it does not pop a
  // second dialog.

  const r = await fetch("/api/pick-folder", {method:"POST"}).then(r => r.json()).catch(() => ({}));

  if (r.available) {
    if (r.path) {
      $(mtarget).value = r.path;
      // A value set from script fires no input event, so the buttons have to be
      // refreshed by hand or they stay on "Pick a folder".
      if (mtarget === "dir") { refreshGo(); updateSpace(); }
    }
    return;
  }
  await openDir($(mtarget).value.trim() || $("dir").value.trim() || "");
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
$("muse").onclick = () => {
  $(mtarget).value = mcurrent;
  $("modal").style.display = "none";
  if (mtarget === "dir") { refreshGo(); updateSpace(); }
};

async function updateSpace() {
  const dir = $("dir").value.trim();
  if (!dir) { $("space").textContent = ""; return; }
  const r = await fetch("/api/space?path=" + encodeURIComponent(dir)).then(r => r.json()).catch(() => ({}));
  $("space").textContent = r.free ? `${fmt(r.free)} free on that volume` : "";
}

async function setSpool(dir, on) {
  if (!dir) return;
  await fetch("/api/spool", {method:"POST", headers:{"content-type":"application/json"},
    body: JSON.stringify({dir: dir, on: on})}).catch(() => {});
  pollJobs();
}
$("spool").onchange = () => setSpool($("dir").value.trim(), $("spool").checked);

async function install() {
  if (!selected) return;
  const body = {tag: selected.tag, manifest: selected.manifest, dir: $("dir").value.trim(),
                connections: +$("connections").value, force: $("mode").value === "force"};
  $("state").style.display = "none";
  const r = await fetch("/api/install", {method:"POST", headers:{"content-type":"application/json"}, body: JSON.stringify(body)}).then(r => r.json()).catch(() => ({}));
  if (!r.ok) {
    $("state").style.display = "block";
    $("state").textContent = r.error || "Could not start";
    return;
  }
  await pollJobs();
}

let jobs = [];
const jobFor = (dir) => jobs.find(j => j.dir === dir) || null;
let capsPause = true;
const baseName = (p) => p.replace(/[\\/]+$/, "").split(/[\\/]/).pop();

function syncInstallButtons() {
  const job = jobFor($("dir").value.trim());
  const live = !!(job && job.running);
  $("stop").disabled = !live;
  $("pause").disabled = !live;
  $("pause").textContent = job && job.paused ? "Resume" : "Pause";
  if (job && job.error) {
    $("state").style.display = "block";
    $("state").textContent = job.error;
  } else {
    $("state").style.display = "none";
  }
}

function renderJobs() {
  const box = $("jobs");
  if (!jobs.length) { box.innerHTML = '<span class="hint">Nothing running.</span>'; return; }
  box.innerHTML = jobs.map(j => {
    const pct = j.total ? Math.min(100, Math.round(100 * j.bytes / j.total)) : 0;
    const state = j.running ? (j.paused ? "paused" : "streaming")
                  : j.error ? j.error : "finished";
    const rate = j.running && j.rate ? " · " + fmt(j.rate) + "/s" : "";
    const fraction = j.total ? " · " + pct + "%" : "";
    const gap = j.running && j.resume_percent >= 0 && j.total
      ? Math.max(0, (100 * j.bytes / j.total) - j.resume_percent) : 0;
    // The resume point is the last file header, so it sits still while one large
    // file streams: say that, or the figure looks stuck.
    const resume = j.spool
      ? `<div class="hint">exact resume on — a stop continues at ${fmt(j.bytes)} of this part</div>`
      : j.running && j.resume_percent >= 0
      ? `<div class="hint">if stopped: resumes at about ${j.resume_percent}%${j.resume_parts ? ` (part ${j.resume_part} of ${j.resume_parts})` : ""}${
          gap > 1 ? `, refetching ${fmt(j.total * gap / 100)} — it only moves when the file being written finishes` : ""}</div>`
      : "";
    return `<div class="job" data-dir="${j.dir}">
      <div class="mono" style="font-size:13px">${j.tag || baseName(j.dir)}</div>
      <div class="hint">${state}${fraction}${rate}</div>
      ${resume}
      <div class="hint" style="font-size:11.5px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap">${j.dir}</div>
      <div class="row">
        ${j.running ? `${capsPause ? `<button data-act="${j.paused ? "resume" : "pause"}" data-dir="${j.dir}">${j.paused ? "Resume" : "Pause"}</button>` : ""}
        <button class="danger" data-act="stop" data-dir="${j.dir}">Stop</button>` : ""}
        <button data-act="select" data-dir="${j.dir}">Select</button>
      </div>
    </div>`;
  }).join("");
  box.querySelectorAll("button").forEach(b => {
    b.onclick = async () => {
      const dir = b.dataset.dir;
      if (b.dataset.act === "select") {
        $("dir").value = dir;
        const match = games.find(g => g.tag === (jobFor(dir) || {}).tag);
        if (match) pick(match.tag);
        refreshGo();
        updateSpace();
        syncInstallButtons();
        return;
      }
      await fetch(`/api/${b.dataset.act}?dir=${encodeURIComponent(dir)}`, {method:"POST"});
      pollJobs();
    };
  });
}

// Closing the tab does not stop a transfer, but it does hide the pace of it, so
// say where a rerun would land before letting the window go.
window.addEventListener("beforeunload", (e) => {
  const live = jobs.filter(j => j.running);
  if (!live.length) return;
  const worst = live[0];
  const where = worst.resume_percent >= 0
    ? ` It would resume at about ${worst.resume_percent}% of the download.`
    : "";
  e.preventDefault();
  e.returnValue = `A transfer is still running.${where}`;
  return e.returnValue;
});

async function pollJobs() {
  const r = await fetch("/api/jobs").then(r => r.json()).catch(() => null);
  if (!r) return;
  jobs = r.jobs || [];
  renderJobs();
  syncInstallButtons();
  const current = jobFor($("dir").value.trim());
  $("spool").checked = !!(current && current.spool);
}

$("pause").onclick = async () => {
  const dir = $("dir").value.trim();
  if (!dir) return;
  const job = jobFor(dir);
  await fetch(`/api/${job && job.paused ? "resume" : "pause"}?dir=${encodeURIComponent(dir)}`, {method:"POST"});
  pollJobs();
};
$("stop").onclick = async () => {
  const dir = $("dir").value.trim();
  if (!dir) return;
  const job = jobFor(dir);
  if (job && job.running && !job.spool) {
    if (confirm(`Keep the part on disk from the next run so stopping costs almost nothing?\n\nIt uses up to one part of disk space and is deleted as parts finish.`)) {
      await fetch("/api/spool", {method:"POST", headers:{"content-type":"application/json"},
        body: JSON.stringify({dir: dir, on: true})}).catch(() => {});
      await pollJobs();
    }
  }
  if (job && job.running) {
    const where = job.resume_percent >= 0 && job.total
      ? `Rerunning it resumes at about ${job.resume_percent}% (part ${job.resume_part} of ${job.resume_parts}), so ${fmt(Math.max(0, job.bytes - job.total * job.resume_percent / 100))} is fetched again. The resume point is the last file header and only moves when the file being written finishes.`
      : "Rerunning it resumes from its last checkpoint.";
    if (!confirm(`Stop the transfer into ${dir}?\n\n${where}`)) return;
  }
  await fetch("/api/stop?dir=" + encodeURIComponent(dir), {method:"POST"});
  pollJobs();
};

fetch("/api/caps").then(r => r.json()).then(c => {
  if (c.pause === false) { capsPause = false; $("pause").style.display = "none"; renderJobs(); }
  if (c.spool === false) {
    $("spool").parentElement.style.display = "none";
    $("spoolhint").style.display = "none";
  }
  if (c.connections === false) {
    $("connlabel").style.display = "none";
    $("connections").style.display = "none";
  }
}).catch(() => {});

function packFields() {
  const kind = $("pkind").value;
  $("poutrow").style.display = kind === "batch" ? "none" : "";
  $("pupdaterows").style.display = kind === "update" ? "" : "none";
  $("psizelabel").textContent = kind === "batch" ? "Part size (MB, fixed 2000)" : "Part size (MB)";
  $("psize").disabled = kind === "batch";
  $("psourcelabel").textContent = kind === "batch"
    ? "Parent folder holding one subfolder per update"
    : kind === "update" ? "Folder with the changed files" : "Game folder";
  $("plinklabel").textContent = kind === "game"
    ? "Ignored for a new game — a base manifest starts its own chain"
    : "Manifest this pack follows (optional — lets the chain find it)";
}

let packTimer = null;
async function startPack() {
  const kind = $("pkind").value;
  const body = {kind: kind, source: $("psource").value.trim(), output: $("pout").value.trim(),
                part_mb: parseInt($("psize").value || "2000", 10),
                version: $("pversion").value.trim(), removed: $("premoved").value.trim(),
                link: $("plink").value.trim()};
  $("pgo").disabled = true;
  $("pstate").className = "hint";
  $("pstate").textContent = "Starting the packer…";
  const r = await fetch("/api/pack", {method:"POST", headers:{"content-type":"application/json"}, body: JSON.stringify(body)}).then(r => r.json()).catch(() => ({}));
  if (!r.ok) {
    $("pstate").className = "state bad";
    $("pstate").textContent = r.error || "Could not start the packer";
    $("pgo").disabled = false;
    return;
  }
  $("pstop").disabled = false;
  $("pstate").textContent = "Packing — its progress is in your terminal.";
  clearInterval(packTimer);
  packTimer = setInterval(async () => {
    const s = await fetch("/api/pack/status").then(r => r.json()).catch(() => null);
    if (!s || s.running) return;
    clearInterval(packTimer);
    $("pgo").disabled = false;
    $("pstop").disabled = true;
    if (s.exit === 0) {
      $("pstate").className = "hint";
      $("pstate").textContent = "Packed into " + s.output;
    } else {
      $("pstate").className = "state bad";
      $("pstate").textContent = s.error || "The packer stopped with an error";
    }
  }, 1500);
}

$("search").oninput = (e) => render(e.target.value);
$("pkind").onchange = packFields;
$("pbrowse-src").onclick = () => browse("psource");
$("pbrowse-out").onclick = () => browse("pout");
$("pgo").onclick = startPack;
$("pstop").onclick = async () => { await fetch("/api/pack/stop", {method:"POST"}); };
packFields();
$("refresh").onclick = load;
$("browse").onclick = () => browse("dir");
$("go").onclick = install;
$("dir").oninput = () => { refreshGo(); syncInstallButtons(); };
$("dir").onchange = () => { refreshGo(); updateSpace(); };
load();
pollJobs();
setInterval(() => { pollJobs(); }, 2000);
fetch("/api/home").then(r => r.json()).then(r => { if (r.home && !$("dir").value) $("dir").value = r.home + (navigator.userAgent.includes("Win") ? "\\\\Games" : "/Games"); }).catch(() => {});
</script>
</body></html>
)HTML";
