"use strict";
// WSML library. Talks to wsmld on 127.0.0.1:17421. Never shows virtualization vocabulary to the user.
const API = location.origin.startsWith("http") ? location.origin : "http://127.0.0.1:17421";
const $ = (id) => document.getElementById(id);
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;

const state = {
  apps: [], runtime: "unknown", setup: null, busy: new Set(), running: new Set(),
  requestingShutdown: false, shutdownError: "",
  menuFor: null, install: null, lastJobSeen: 0, justInstalled: new Set(), glow: new Map(),
};

async function api(path, opts = {}) {
  const r = await fetch(API + path, opts);
  const text = await r.text();
  let body; try { body = JSON.parse(text); } catch { body = { raw: text }; }
  if (!r.ok && body && body.ok === undefined) body.ok = false;
  return body;
}

// ---------- status pill ----------
const RUNTIME_COPY = {
  ready:             { tone: "ready", text: "Ready" },
  waiting_for_guest: { tone: "busy",  text: "Waking up…" },
  booting:           { tone: "busy",  text: "Waking up…" },
  starting:          { tone: "busy",  text: "Waking up…" },
  stopping:          { tone: "busy",  text: "Shutting down macOS…" },
  shutdown_failed:   { tone: "bad",   text: "macOS shutdown failed." },
  paused:            { tone: "idle",  text: "Resting · apps open in a few seconds" },
  stopped:           { tone: "idle",  text: "Shut down · opening an app starts macOS" },
  crashed:           { tone: "bad",   text: "The runtime stopped unexpectedly.", action: ["Restart", restartRuntime] },
  not_installed:     { tone: "bad",   text: "The macOS runtime isn't installed yet.", action: ["Set up now", () => (location.href = "/setup")] },
};

function renderStatus() {
  let s = RUNTIME_COPY[state.runtime] || { tone: "idle", text: "Checking the runtime…" };
  if (state.setup && state.setup.running) s = { tone: "busy", text: `Installing the runtime · ${Math.round(state.setup.percent || 0)}%` };
  if (state.runtime === "ready" && state.running.size) s = { tone: "ready", text: `Ready · ${state.running.size} open` };
  const stopping = state.requestingShutdown || state.runtime === "stopping";
  if (stopping) s = RUNTIME_COPY.stopping;
  const pill = $("status");
  pill.dataset.tone = s.tone;
  if ($("status-text").textContent !== s.text) $("status-text").textContent = s.text;
  const a = $("status-action");
  if (s.action) { a.hidden = false; a.textContent = s.action[0]; a.onclick = s.action[1]; } else a.hidden = true;

  $("rt-state").textContent = s.text;
  const awake = ["ready", "waiting_for_guest", "booting", "starting"].includes(state.runtime);
  $("rt-toggle").textContent = awake ? "Sleep" : "Wake";
  $("rt-toggle").disabled = stopping || state.runtime === "shutdown_failed";
  const canShutdown = awake || state.runtime === "paused" || state.runtime === "shutdown_failed";
  $("rt-stop").disabled = stopping || !canShutdown || !!state.setup?.running || !!state.install?.running;
  const stopNote = state.shutdownError || "Closes Mac apps and releases the runtime’s memory.";
  if ($("rt-stop-note").textContent !== stopNote) $("rt-stop-note").textContent = stopNote;
}

// ---------- icons: each tile glows in its icon's own colour ----------
function sampleGlow(img, id) {
  if (state.glow.has(id)) return state.glow.get(id);
  try {
    const c = document.createElement("canvas"); c.width = c.height = 24;
    const g = c.getContext("2d", { willReadFrequently: true });
    g.drawImage(img, 0, 0, 24, 24);
    const d = g.getImageData(0, 0, 24, 24).data;
    let r = 0, gg = 0, b = 0, n = 0;
    for (let i = 0; i < d.length; i += 4) {
      const a = d[i + 3], mx = Math.max(d[i], d[i + 1], d[i + 2]), mn = Math.min(d[i], d[i + 1], d[i + 2]);
      if (a < 200 || mx - mn < 30) continue;          // skip transparent and grey pixels
      r += d[i]; gg += d[i + 1]; b += d[i + 2]; n++;
    }
    const v = n ? `${(r / n) | 0}, ${(gg / n) | 0}, ${(b / n) | 0}` : "80, 120, 255";
    state.glow.set(id, v);
    return v;
  } catch { return "80, 120, 255"; }
}

function attachTilt(tile) {
  if (reduceMotion) return;
  const icon = tile.querySelector(".tile-icon");
  tile.addEventListener("pointermove", (e) => {
    const r = tile.getBoundingClientRect();
    const x = (e.clientX - r.left) / r.width - 0.5, y = (e.clientY - r.top) / r.height - 0.5;
    tile.style.setProperty("--ry", `${(x * 16).toFixed(1)}deg`);
    tile.style.setProperty("--rx", `${(-y * 16).toFixed(1)}deg`);
  });
  tile.addEventListener("pointerleave", () => { tile.style.setProperty("--rx", "0deg"); tile.style.setProperty("--ry", "0deg"); });
  icon.addEventListener("transitionend", () => {});
}

// ---------- shelf ----------
function initials(name) { return (name || "?").trim().charAt(0).toUpperCase(); }

function makeTile(app, i, firstPaint) {
  const node = $("tile-tpl").content.firstElementChild.cloneNode(true);
  node.dataset.id = app.id;
  if (firstPaint) node.style.setProperty("--i", i); else node.style.animation = "none";
  node.querySelector(".tile-name").textContent = app.name;
  node.title = `${app.name} ${app.version || ""}`.trim();
  const img = node.querySelector("img");
  img.crossOrigin = "anonymous";
  img.src = `${API}/api/apps/icon?id=${encodeURIComponent(app.id)}`;
  img.onload = () => node.style.setProperty("--glow", sampleGlow(img, app.id));
  img.onerror = () => {
    const f = document.createElement("span");
    f.className = "fallback-icon"; f.textContent = initials(app.name);
    img.replaceWith(f);
  };
  if (state.glow.has(app.id)) node.style.setProperty("--glow", state.glow.get(app.id));
  if (state.justInstalled.has(app.id)) { node.classList.add("pop"); state.justInstalled.delete(app.id); }
  node.addEventListener("click", () => openApp(app));
  node.addEventListener("contextmenu", (e) => { e.preventDefault(); showMenu(e.clientX, e.clientY, app); });
  attachTilt(node);
  return node;
}

function syncTileState(node, app) {
  const busy = state.busy.has(app.id);
  const running = state.running.has(app.name);
  node.toggleAttribute("data-busy", busy);
  node.toggleAttribute("data-running", running && !busy);
  const note = busy ? "Opening…" : running ? "Open" : app.requires_arm64_translation ? "Apple silicon only" : "";
  const el = node.querySelector(".tile-note");
  if (el.textContent !== note) el.textContent = note;
}

function installTile(job) {
  let node = document.querySelector(".tile.installing");
  if (!node) {
    node = document.createElement("div");
    node.className = "tile installing";
    node.innerHTML = `<span class="tile-icon"><span class="ring-box"><span class="ring"></span></span></span>
                      <span class="tile-name"></span><span class="tile-note"></span>`;
    $("shelf").appendChild(node);
  }
  node.style.setProperty("--p", job.percent || 0);
  node.querySelector(".tile-name").textContent = (job.file || "App").replace(/\.(dmg|pkg|mpkg|zip|tgz|tar|gz|app)$/i, "");
  node.querySelector(".tile-note").textContent = job.stage || "Installing…";
}

function renderApps() {
  const shelf = $("shelf");
  const installing = state.install && state.install.running;
  const any = state.apps.length > 0 || installing;
  $("empty").hidden = any;
  shelf.hidden = !any;
  $("count").hidden = state.apps.length === 0;
  $("count").textContent = state.apps.length;

  // Keyed update: tiles stay put (no re-entrance animation) when only their state changes.
  const firstPaint = !shelf.dataset.painted; shelf.dataset.painted = "1";
  const keep = new Set(state.apps.map((a) => a.id));
  shelf.querySelectorAll(".tile[data-id]").forEach((n) => { if (!keep.has(n.dataset.id)) n.remove(); });
  state.apps.forEach((app, i) => {
    let node = shelf.querySelector(`.tile[data-id="${CSS.escape(app.id)}"]`);
    if (!node) {
      node = makeTile(app, i, firstPaint);
      const inst = shelf.querySelector(".tile.installing");
      shelf.insertBefore(node, inst);
    }
    syncTileState(node, app);
  });
  if (installing) installTile(state.install);
  else shelf.querySelector(".tile.installing")?.remove();

  // Apps that come with macOS, offered until they're in the library.
  for (const b of BUILTIN_APPS) {
    let s = shelf.querySelector(`.suggest-tile[data-builtin="${b.id}"]`);
    const show = !state.apps.some((a) => a.id === b.id) && !(installing && state.install.file === b.path.split("/").pop());
    if (!show) { s?.remove(); continue; }
    if (!s) {
      s = document.createElement("button");
      s.className = "tile suggest-tile";
      s.dataset.builtin = b.id;
      s.innerHTML = `<span class="tile-icon">${b.icon}</span><span class="tile-name"></span><span class="tile-note">Built into macOS · Add</span>`;
      s.querySelector(".tile-name").textContent = b.name;
      s.title = `Add ${b.name} to your apps`;
      s.onclick = () => addBuiltin(b);
    }
    shelf.appendChild(s);
  }

  // A dashed "Add app" tile always closes the shelf.
  let add = shelf.querySelector(".add-tile");
  if (!add) {
    add = document.createElement("button");
    add.className = "tile add-tile";
    add.style.setProperty("--i", state.apps.length);
    add.innerHTML = `<span class="tile-icon"><span class="add-box"><svg viewBox="0 0 24 24"><path d="M12 5v14M5 12h14"/></svg></span></span>
                     <span class="tile-name">Add app</span><span class="tile-note">or drop a file</span>`;
    add.onclick = addApp;
  }
  shelf.appendChild(add);
}

async function openApp(app) {
  if (state.requestingShutdown || state.runtime === "stopping" || state.runtime === "shutdown_failed") return;
  if (state.busy.has(app.id)) return;
  state.busy.add(app.id); renderApps();
  try {
    const r = await api("/api/apps/launch", { method: "POST", body: app.id });
    if (r.ok === false) toast(r.error || `${app.name} couldn't open.`, "bad");
  } catch { toast("WSML's background service isn't responding. Close and reopen WSML.", "bad"); }
  // Keep bouncing until its window shows up (or give up after a while).
  const t0 = Date.now();
  const wait = setInterval(() => {
    if (state.running.has(app.name) || Date.now() - t0 > 45000) {
      clearInterval(wait); state.busy.delete(app.id); renderApps();
    }
  }, 400);
}

// ---------- installing ----------
async function addApp() {
  const pick = await api("/api/dialog/pick-app", { method: "POST" });
  if (!pick.ok) return;
  installFile(pick.path);
}

const BUILTIN_APPS = [
  {
    id: "com.apple.Safari", name: "Safari", path: "/Applications/Safari.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="sf-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1ec8ff"/><stop offset="1" stop-color="#1a6dff"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="#fff"/>
      <circle cx="32" cy="32" r="22" fill="url(#sf-g)"/>
      <path d="M44 20 L35 35 L29 29 Z" fill="#ff3b30"/><path d="M20 44 L29 29 L35 35 Z" fill="#fff"/>
    </svg>`,
  },
  {
    // Sign in with an Apple ID there; apps downloaded from it join this library by themselves.
    id: "com.apple.AppStore", name: "App Store", path: "/System/Applications/App Store.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="as-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1dc0fb"/><stop offset="1" stop-color="#1a74f0"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="url(#as-g)"/>
      <g stroke="#fff" stroke-width="4.5" stroke-linecap="round" fill="none">
        <path d="M27 17 L42 43"/><path d="M37 17 L22 43"/><path d="M17 38 H47"/>
      </g>
    </svg>`,
  },
];

async function addBuiltin(b) {
  if (state.install && state.install.running) { toast("Another app is being added. One moment."); return; }
  let r;
  try { r = await api("/api/apps/add-builtin", { method: "POST", body: b.path }); }
  catch { toast("WSML's background service isn't responding. Close and reopen WSML.", "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't add ${b.name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 5, stage: "Getting ready", file: b.path.split("/").pop() };
  renderApps();
  pollInstall();
}

async function installFile(path) {
  const name = path.split(/[\\/]/).pop();
  let r;
  try { r = await api("/api/apps/install", { method: "POST", body: path }); }
  catch { toast("WSML's background service isn't responding. Close and reopen WSML.", "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't install ${name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 2, stage: "Getting ready", file: name };
  renderApps();
  pollInstall();
}

// Installs can also start from File Explorer, so the library always watches for them.
let installTimer;
async function pollInstall() {
  clearTimeout(installTimer);
  let s;
  try { s = await api("/api/apps/install/status"); } catch { s = null; }
  if (s && s.job) {
    const wasRunning = state.install && state.install.running;
    if (s.running) { state.install = s; renderApps(); }
    else if (s.done && s.job !== state.lastJobSeen && (wasRunning || state.lastJobSeen)) {
      state.install = null;
      if (s.ok) {
        s.apps.forEach((a) => { state.justInstalled.add(a.id); });
        const names = s.apps.map((a) => a.name).join(", ");
        if (s.opens === false) {
          // Picked up by itself (an App Store download): it's in the library and Start menu now.
          toast(`${names} was added to your apps.`, "ok");
        } else {
          toast(`${names} is installed and opening.`, "ok");
          s.apps.forEach((a) => state.busy.add(a.id));
          setTimeout(() => s.apps.forEach((a) => { state.busy.delete(a.id); renderApps(); }), 8000);
        }
      } else toast(s.error || "Couldn't install the app.", "bad");
      await refreshApps();
    }
    if (s.done) state.lastJobSeen = s.job;
  } else if (s && !state.lastJobSeen) state.lastJobSeen = -1;
  installTimer = setTimeout(pollInstall, state.install && state.install.running ? 500 : 2000);
}

// Drop a Mac app anywhere on the window to install it. wsml-manager (WebKitGTK) intercepts
// Wayland file URI drops and invokes window.wsmlDropInstall(localPath).
window.wsmlDropInstall = (p) => { if (p) installFile(p); };
window.chrome?.webview?.addEventListener("message", (e) => { if (e.data?.installPath) installFile(e.data.installPath); });
let dragDepth = 0;
document.addEventListener("dragenter", (e) => { e.preventDefault(); dragDepth++; document.body.classList.add("dropping"); });
document.addEventListener("dragover", (e) => e.preventDefault());
document.addEventListener("dragleave", () => { if (--dragDepth <= 0) { dragDepth = 0; document.body.classList.remove("dropping"); } });
document.addEventListener("drop", (e) => {
  e.preventDefault();
  dragDepth = 0;
  document.body.classList.remove("dropping");
  const files = e.dataTransfer?.files;
  if (files?.length && window.chrome?.webview?.postMessageWithAdditionalObjects)
    window.chrome.webview.postMessageWithAdditionalObjects("install", files);
});

// ---------- context menu ----------
function showMenu(x, y, app) {
  const m = $("menu");
  state.menuFor = app;
  m.hidden = false;
  m.style.left = Math.min(x, innerWidth - m.offsetWidth - 8) + "px";
  m.style.top = Math.min(y, innerHeight - m.offsetHeight - 8) + "px";
  m.querySelector("button").focus();
}
function hideMenu() { $("menu").hidden = true; state.menuFor = null; }
$("menu").addEventListener("click", async (e) => {
  const act = e.target.closest("button")?.dataset.act, app = state.menuFor;
  hideMenu();
  if (!app) return;
  if (act === "open") openApp(app);
  if (act === "remove") {
    const tile = document.querySelector(`.tile[data-id="${CSS.escape(app.id)}"]`);
    if (tile && !reduceMotion) {
      tile.animate([{ opacity: 1, transform: "scale(1)" }, { opacity: 0, transform: "scale(.6)" }],
                   { duration: 320, easing: "cubic-bezier(.2,.8,.2,1)", fill: "forwards" });
      await new Promise((r) => setTimeout(r, 300));
    }
    await api("/api/apps/remove", { method: "POST", body: app.id });
    toast(`Uninstalled ${app.name}.`);
    refreshApps();
  }
});
document.addEventListener("click", (e) => { if (!$("menu").contains(e.target)) hideMenu(); });

// ---------- settings ----------
function setSettings(open) {
  $("settings").classList.toggle("open", open);
  $("settings").setAttribute("aria-hidden", String(!open));
  $("scrim").hidden = !open;
  requestAnimationFrame(() => $("scrim").classList.toggle("show", open));
  if (open) $("close-settings").focus();
}
$("open-settings").onclick = () => setSettings(true);
$("close-settings").onclick = () => setSettings(false);
$("scrim").onclick = () => setSettings(false);
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && !$("rt-stop-confirm").open) { hideMenu(); setSettings(false); }
});

async function restartRuntime() {
  await api("/api/vm/start", { method: "POST" });
  refreshRuntime();
}
$("rt-toggle").onclick = async () => {
  const awake = ["ready", "waiting_for_guest", "booting", "starting"].includes(state.runtime);
  await api(awake ? "/api/vm/sleep" : "/api/vm/start", { method: "POST" });
  refreshRuntime();
};
const shutdownDialog = $("rt-stop-confirm");
$("rt-stop").onclick = () => {
  shutdownDialog.returnValue = "";
  shutdownDialog.showModal();
};
shutdownDialog.addEventListener("close", async () => {
  if (shutdownDialog.returnValue !== "shutdown") return;
  state.requestingShutdown = true;
  state.shutdownError = "";
  renderStatus();
  try {
    const result = await api("/api/vm/stop?background=1", { method: "POST" });
    if (result.ok) state.runtime = result.state;
    else toast(result.error || "Couldn't shut down macOS.", "bad");
  } catch { toast("Couldn't reach WSML to shut down macOS.", "bad"); }
  finally {
    state.requestingShutdown = false;
    await refreshRuntime();
  }
});
$("open-shared").onclick = () => api("/api/fs/open", { method: "POST" });
$("export-report").onclick = async () => {
  const r = await api("/api/diagnostics/export", { method: "POST" });
  toast(r.ok ? `Report saved to ${r.path}` : "Couldn't save the report.", r.ok ? "ok" : "bad");
};
$("add-app").onclick = addApp;
$("empty-add").onclick = addApp;

// ---------- toast ----------
let toastTimer;
function toast(msg, tone = "") {
  const t = $("toast");
  t.hidden = true; void t.offsetWidth;          // restart the entrance animation
  t.textContent = msg; t.dataset.tone = tone; t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => (t.hidden = true), tone === "bad" ? 7000 : 4200);
}

// ---------- polling ----------
async function refreshApps() {
  try { state.apps = await api("/api/apps"); if (!Array.isArray(state.apps)) state.apps = []; } catch { state.apps = []; }
  renderApps();
}
async function refreshRuntime() {
  try {
    const [vm, setup, wins] = await Promise.all([api("/api/vm/status"), api("/api/provision/status"), api("/api/windows")]);
    state.runtime = setup && setup.vm_exists === false ? "not_installed" : vm.state;
    state.setup = setup;
    state.shutdownError = vm.shutdown_error || "";
    state.running = new Set(Array.isArray(wins) ? wins.map((w) => w.title) : []);
    if (vm.ram_mb) {
      const used = vm.working_set_mb || 0;
      $("rt-mem").textContent = used
        ? `${(used / 1024).toFixed(1)} GB in use of ${(vm.ram_mb / 1024).toFixed(0)} GB`
        : `Up to ${(vm.ram_mb / 1024).toFixed(0)} GB while Mac apps are open`;
      $("rt-meter").style.width = `${Math.min(100, (used / vm.ram_mb) * 100).toFixed(0)}%`;
    }
  } catch { state.runtime = "unknown"; }
  renderStatus();
  renderApps();
}

// The runtime's disk speed matters more than anything else. Say so once if it's a hard disk.
async function checkStorage() {
  let s; try { s = await api("/api/system/storage"); } catch { return; }
  if (!s || !s.drive) return;
  $("storage-row").hidden = false;
  $("storage-note").textContent = s.slow
    ? `The runtime is on a hard disk (${s.drive}). Mac apps start much faster from an SSD.`
    : `The runtime is on ${s.drive}${s.bus === "nvme" ? " (NVMe SSD)" : s.bus === "usb" ? " (USB drive)" : ""}.`;
  let seen = false; try { seen = sessionStorage.getItem("wsm-slow-disk") === "1"; } catch {}
  if (s.slow && !seen) {
    toast(`Mac apps are on a hard disk (${s.drive}), so they'll start slowly. An SSD makes them start in seconds.`);
    try { sessionStorage.setItem("wsm-slow-disk", "1"); } catch {}
  }
}

$("free-space").onclick = async () => {
  const r = await api("/api/vm/compact", { method: "POST" }).catch(() => null);
  toast(r && r.ok ? "WSML will free up space the next time no Mac app is open for a few minutes." : "Couldn't schedule that. Try again.", r && r.ok ? "ok" : "bad");
};

function syncSegPair(onBtn, offBtn, isFirstOn) {
  if (!onBtn || !offBtn) return;
  onBtn.classList.toggle("on", isFirstOn);
  onBtn.setAttribute("aria-checked", String(isFirstOn));
  offBtn.classList.toggle("on", !isFirstOn);
  offBtn.setAttribute("aria-checked", String(!isFirstOn));
}

async function loadDesktopSettings() {
  try {
    const s = await api("/api/settings");
    if (s && typeof s.ctrl_as_cmd === "boolean") {
      syncSegPair($("kbd-cmd"), $("kbd-raw"), s.ctrl_as_cmd);
      syncSegPair($("wm-float"), $("wm-tile"), !s.hyprland_tiling);
      syncSegPair($("share-on"), $("share-off"), s.share_host !== false);
    }
  } catch {}
  try {
    const th = await api("/api/theme");
    if (th && th.omarchy && /^#[0-9a-fA-F]{6}$/.test(th.accent)) {
      document.documentElement.style.setProperty("--accent", th.accent);
      document.documentElement.style.setProperty("--brand-1", th.accent);
    }
  } catch {}
}

if ($("kbd-cmd")) {
  $("kbd-cmd").onclick = async () => { syncSegPair($("kbd-cmd"), $("kbd-raw"), true); await api("/api/settings", { method: "POST", body: JSON.stringify({ ctrl_as_cmd: true }) }); };
  $("kbd-raw").onclick = async () => { syncSegPair($("kbd-cmd"), $("kbd-raw"), false); await api("/api/settings", { method: "POST", body: JSON.stringify({ ctrl_as_cmd: false }) }); };
}
if ($("wm-float")) {
  $("wm-float").onclick = async () => { syncSegPair($("wm-float"), $("wm-tile"), true); await api("/api/settings", { method: "POST", body: JSON.stringify({ hyprland_tiling: false }) }); };
  $("wm-tile").onclick = async () => { syncSegPair($("wm-float"), $("wm-tile"), false); await api("/api/settings", { method: "POST", body: JSON.stringify({ hyprland_tiling: true }) }); };
}
if ($("share-on")) {
  $("share-on").onclick = async () => { syncSegPair($("share-on"), $("share-off"), true); await api("/api/share", { method: "POST", body: "on" }); };
  $("share-off").onclick = async () => { syncSegPair($("share-on"), $("share-off"), false); await api("/api/share", { method: "POST", body: "off" }); };
}

refreshApps();
refreshRuntime();
pollInstall();
checkStorage();
loadDesktopSettings();
setInterval(refreshRuntime, 2500);

// Deep link: wsml-manager --settings opens straight to Settings.
if (location.hash === "#settings") setSettings(true);
