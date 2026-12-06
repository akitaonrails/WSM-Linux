"use strict";
// First-time setup. The user picks a runtime, presses Install (which is also the acceptance of
// Apple's license, stated right above the button) and watches progress.
// Every technical step (download, disks, installer, macOS first boot) happens out of sight.
const API = location.origin;
const pane = document.getElementById("pane");
const steps = ["welcome", "runtime", "review", "install"];
const S = { step: "welcome", runtime: "full", accepted: false, env: null, timer: null, shown: 0 };
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;

async function api(path, opts) { const r = await fetch(API + path, opts); try { return await r.json(); } catch { return {}; } }
const gb = (b) => (b / 1e9).toFixed(1).replace(/\.0$/, "") + " GB";
const CHECK = `<svg viewBox="0 0 12 12"><path d="M2.5 6.5l2.2 2.2 4.8-5"/></svg>`;

// Fills the line down the step list up to the current step.
function syncRail(step) {
  const list = document.getElementById("steps");
  const cur = steps.indexOf(step);
  list.querySelectorAll("li").forEach((li) => {
    const i = steps.indexOf(li.dataset.step);
    li.classList.toggle("done", i < cur || step === "done");
    if (i === cur) li.setAttribute("aria-current", "step"); else li.removeAttribute("aria-current");
  });
  const items = list.querySelectorAll("li");
  const target = items[Math.min(Math.max(cur, 0), items.length - 1)];
  const fill = step === "done" ? list.offsetHeight - 44 : target.offsetTop + target.offsetHeight / 2 - 22;
  list.style.setProperty("--fill", `${Math.max(0, fill)}px`);
}

// Steps slide out to the left and the next slides in from the right.
async function go(step) {
  if (pane.children.length && !reduceMotion) {
    pane.classList.remove("in"); pane.classList.add("out");
    await new Promise((r) => setTimeout(r, 200));
  }
  pane.classList.remove("out");
  S.step = step;
  syncRail(step);
  await VIEWS[step]();
  pane.classList.remove("in"); void pane.offsetWidth; pane.classList.add("in");
  const h = pane.querySelector("h2"); if (h) { h.tabIndex = -1; h.focus({ preventScroll: true }); }
}

function foot(...buttons) {
  const f = document.createElement("div"); f.className = "foot";
  for (const [label, fn, primary, disabled] of buttons) {
    const b = document.createElement("button"); b.className = "btn" + (primary ? " primary" : " quiet");
    b.textContent = label; b.onclick = fn; b.disabled = !!disabled; f.appendChild(b);
  }
  pane.appendChild(f); return f;
}

const ICON = {
  window: `<svg viewBox="0 0 20 20"><rect x="2.5" y="4" width="15" height="12" rx="2.5"/><path d="M2.5 7.5h15M5 5.8h.01M7 5.8h.01"/></svg>`,
  start: `<svg viewBox="0 0 20 20"><rect x="3" y="3" width="6" height="6" rx="1.5"/><rect x="11" y="3" width="6" height="6" rx="1.5"/><rect x="3" y="11" width="6" height="6" rx="1.5"/><rect x="11" y="11" width="6" height="6" rx="1.5"/></svg>`,
  moon: `<svg viewBox="0 0 20 20"><path d="M16 12.5A6.5 6.5 0 0 1 7.5 4a6.5 6.5 0 1 0 8.5 8.5z"/></svg>`,
};

const VIEWS = {
  welcome() {
    pane.innerHTML = `
      <div class="hero" aria-hidden="true">
        <span class="glow"></span>
        <span class="orbit"><i></i></span>
        <span class="orbit two"><i></i></span>
        <img src="/ui/wsm.png" alt="" />
      </div>
      <h2>Mac apps, at home on Linux</h2>
      <p class="lede">WSML quietly adds a GPU-accelerated macOS runtime to this Linux machine. Install a Mac app once and it opens like a native Wayland app.</p>
      <div class="features">
        <div class="feature"><div class="fi">${ICON.window}</div><b>Its own window</b><span>Each app on Hyprland &amp; Wayland, never a full Mac desktop.</span></div>
        <div class="feature"><div class="fi">${ICON.start}</div><b>App launcher &amp; MIME</b><span>Launcher entries, app icons, and .dmg / .pkg double-click.</span></div>
        <div class="feature"><div class="fi">${ICON.moon}</div><b>Rests when idle</b><span>Sleeps when you're done, wakes in seconds.</span></div>
      </div>`;
    foot(["Get started", () => go("runtime"), true]);
  },

  runtime() {
    pane.innerHTML = `
      <h2>Choose a runtime</h2>
      <p class="lede">You can change this later in Settings.</p>
      <div class="choices" role="radiogroup" aria-label="Runtime">
        <button class="choice" role="radio" data-v="full"><span class="dot"></span><span><b>Full compatibility <em class="tag">Recommended</em></b><span>Every macOS framework and service. Runs the widest range of apps. Uses about 5 GB of memory while Mac apps are open.</span></span></button>
        <button class="choice" role="radio" data-v="light" disabled><span class="dot"></span><span><b>Lightweight <em class="tag">Later</em></b><span>Starts faster and uses less memory, for apps that need less of macOS.</span></span></button>
      </div>`;
    const sync = () => pane.querySelectorAll(".choice").forEach((c) => c.setAttribute("aria-checked", String(c.dataset.v === S.runtime)));
    pane.querySelectorAll(".choice").forEach((c) => (c.onclick = () => { S.runtime = c.dataset.v; sync(); }));
    sync();
    foot(["Continue", () => go("review"), true], ["Back", () => go("welcome")]);
  },

  async review() {
    S.env = S.env || await api("/api/setup/plan");
    const e = S.env || {};
    const reuse = e.reuse_installer;
    const resume = e.resume_installer;
    const lowSpace = typeof e.free_bytes === "number" && e.free_bytes < (e.disk_needed_bytes || 40e9);
    const action = resume ? "Resume download" : "Install";
    const kvmUnavailable = e.kvm_ready === false || e.whpx_ready === false;
    pane.innerHTML = `
      <h2>Ready when you are</h2>
      <p class="lede">${reuse
        ? "Everything needed is already cached on this machine, so nothing will be downloaded."
        : resume
          ? "WSML found an unfinished download and will reuse it if it matches the selected macOS release. WSML checks the space for the virtual disk after downloading."
          : "The runtime is downloaded directly from Apple."}</p>
      <dl class="facts">
        <div class="fact"><dt>Runtime</dt><dd>${e.macos_name || "macOS Tahoe"}</dd></div>
        <div class="fact"><dt>Download</dt><dd>${reuse ? "Nothing" : resume ? "Continues if the saved download matches" : gb(e.download_bytes || 0)}</dd></div>
        <div class="fact"><dt>${resume ? "Space to resume" : "Space needed"}</dt><dd>About ${gb(e.disk_needed_bytes || 40e9)} on ${e.drive || "~/.local/share/wsml"}</dd></div>
        <div class="fact"><dt>Free space</dt><dd>${typeof e.free_bytes === "number" ? gb(e.free_bytes) : "—"}</dd></div>
      </dl>
      <p class="lede">Takes about ${e.minutes || 35} minutes. Keep using your machine meanwhile; keep it plugged in and awake.</p>
      <p class="fine">By selecting ${action} you agree to Apple's
        <a href="https://www.apple.com/legal/sla/" target="_blank" rel="noopener">macOS Software License Agreement</a>.
        WSML downloads macOS directly from Apple and never redistributes it.</p>`;
    if (kvmUnavailable) {
      const warning = document.createElement("div"); warning.className = "err";
      warning.textContent = "Linux KVM (/dev/kvm) or /dev/udmabuf is not accessible. Ensure AMD-V / Intel VT-x is enabled in BIOS/UEFI and your user belongs to the 'kvm' group (run `wsml doctor` for details).";
      pane.appendChild(warning);
    }
    foot([action, () => { S.accepted = true; startInstall(); }, true, lowSpace || kvmUnavailable],
         ...(lowSpace || kvmUnavailable ? [["Check again", async () => { S.env = null; await go("review"); }]] : []),
         ["Back", () => go("runtime")]);
  },

  install() {
    pane.innerHTML = `
      <h2>Installing the macOS runtime</h2>
      <p class="lede">You can close this window. Installation carries on in the background.</p>
      <div class="install">
        <div class="big-ring">
          <svg viewBox="0 0 184 184"><circle class="track" cx="92" cy="92" r="85"/><circle class="fill" id="ring" cx="92" cy="92" r="85"/></svg>
          <div class="num"><div><b id="pct">0%</b><small id="eta">Starting</small></div></div>
        </div>
        <ol class="phases" id="phases">
          ${PHASES.map((p) => `<li data-at="${p.at}"><span class="pi">${CHECK}</span>${p.name}</li>`).join("")}
        </ol>
      </div>
      <div class="detail" id="detail"></div>
      <div id="err"></div>`;
    S.shown = 0;
    poll();
  },

  done() {
    const colors = ["#3156ff", "#19b5f2", "#925cff", "#12a46b", "#f3b44f"];
    const bits = Array.from({ length: 14 }, (_, i) =>
      `<i style="--a:${(i * 360) / 14}deg;--c:${colors[i % colors.length]};animation-delay:${300 + (i % 3) * 40}ms"></i>`).join("");
    pane.innerHTML = `
      <div class="done-mark" aria-hidden="true">
        <span class="disc"></span>
        <svg viewBox="0 0 120 120"><path d="M36 62l16 16 34-36"/></svg>
        <span class="burst">${bits}</span>
      </div>
      <h2>You're all set</h2>
      <p class="lede">The macOS runtime is ready. Open any .dmg, .pkg or .zip, or drop it on WSML, and it installs into your Linux app launcher.</p>`;
    foot(["Open WSML", () => (location.href = "/"), true]);
  },
};

// The checklist the ring walks through; "at" is the overall percent where each phase starts.
const PHASES = [
  { name: "Preparing this machine", at: 0 },
  { name: "Getting macOS", at: 8 },
  { name: "Installing macOS", at: 30 },
  { name: "First start", at: 75 },
  { name: "Finishing touches", at: 92 },
];

async function startInstall() {
  const r = await api("/api/setup/begin", { method: "POST", body: JSON.stringify({ runtime: S.runtime, license_accepted: S.accepted }) });
  if (r.ok === false && r.error) {
    const box = document.createElement("div"); box.className = "err"; box.textContent = r.error;
    pane.appendChild(box);
    return;
  }
  go("install");
}

// Counts the number up smoothly instead of jumping.
function animatePercent(to) {
  const el = document.getElementById("pct"); if (!el) return;
  // poll() calls this every 2 s; an unchanged value must not start another 900 ms frame loop.
  if (to === S.shown && el.textContent === to + "%") return;
  const from = S.shown;
  const t0 = performance.now(), dur = reduceMotion ? 0 : 900;
  const step = (t) => {
    const k = dur ? Math.min(1, (t - t0) / dur) : 1;
    const v = Math.round(from + (to - from) * (1 - Math.pow(1 - k, 3)));
    el.textContent = v + "%";
    if (k < 1) requestAnimationFrame(step);
  };
  requestAnimationFrame(step);
  S.shown = to;
}

async function poll() {
  clearTimeout(S.timer);
  let s;
  try { s = await api("/api/setup/progress"); }
  catch {
    // The background service is gone (closed, crashed or restarting): say so instead of freezing.
    const d = document.getElementById("detail");
    if (d) d.textContent = "Lost contact with WSML's background service. Reopen WSML if this doesn't clear up.";
    S.timer = setTimeout(poll, 3000);
    return;
  }
  const ring = document.getElementById("ring"); if (!ring) return;
  const pct = Math.max(1, Math.min(100, Math.round(s.percent || 0)));
  ring.style.strokeDashoffset = String(534 * (1 - pct / 100));
  animatePercent(pct);
  document.getElementById("eta").textContent = s.title || "Working";
  document.getElementById("detail").textContent = s.detail || "";
  document.querySelectorAll("#phases li").forEach((li, i, all) => {
    const at = +li.dataset.at, next = i + 1 < all.length ? +all[i + 1].dataset.at : 101;
    li.classList.toggle("done", pct >= next || s.state === "ready");
    li.classList.toggle("now", pct >= at && pct < next && s.state !== "ready");
  });
  const err = document.getElementById("err");
  if (s.state === "failed") {
    err.innerHTML = "";
    const box = document.createElement("div"); box.className = "err"; box.textContent = s.error || "Setup stopped.";
    err.appendChild(box);
    const f = foot(["Try again", async () => { f.remove(); err.innerHTML = ""; await api("/api/setup/begin", { method: "POST", body: JSON.stringify({ runtime: S.runtime, license_accepted: true, retry: true }) }); poll(); }, true],
                   ["Save diagnostic report", async () => { const r = await api("/api/diagnostics/export", { method: "POST" }); box.textContent = r.ok ? "Report saved to " + r.path : "Couldn't save the report."; }]);
    return;
  }
  if (s.state === "ready") { setTimeout(() => go("done"), 700); return; }
  S.timer = setTimeout(poll, 2000);
}

(async () => {
  const s = await api("/api/setup/progress");
  if (s.state && s.state !== "idle" && s.state !== "failed" && s.state !== "ready") { S.accepted = true; go("install"); }
  else if (s.state === "ready" || location.hash === "#done") go("done");  // never offer a fresh install over a finished one
  else go("welcome");
})();
