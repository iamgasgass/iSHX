// iSHX site: menu, English / Italian, copy buttons, install links, the
// latest build, the terminal's demo and reveal on scroll.
(() => {
  "use strict";
  const REPO = "iamgasgass/iSHX";
  const base = new URL(".", location.href).href;
  const SOURCE = base + "ishx.json";
  const IPA = `https://github.com/${REPO}/releases/download/nightly/iSHX.ipa`;
  const IPA_FULL = `https://github.com/${REPO}/releases/download/nightly/iSHX-Full.ipa`;
  const enc = encodeURIComponent;
  const $$ = (s, r = document) => Array.from(r.querySelectorAll(s));

  // ---- language -----------------------------------------------------------
  const IT = window.ISHX_IT || {};
  const originals = new Map();
  $$("[data-i18n]").forEach((el) => originals.set(el, el.innerHTML));
  let lang = "";
  try { lang = localStorage.getItem("lang") || ""; } catch {}
  if (lang !== "en" && lang !== "it") lang = (navigator.language || "").toLowerCase().startsWith("it") ? "it" : "en";
  const t = (key, en) => (lang === "it" && IT[key]) || en;

  function applyLang() {
    document.documentElement.lang = lang;
    originals.forEach((en, el) => { el.innerHTML = lang === "it" && IT[el.dataset.i18n] ? IT[el.dataset.i18n] : en; });
    $$("[data-i18n-attr]").forEach((el) => {
      const [attr, key] = el.dataset.i18nAttr.split(":");
      if (!el.dataset.en) el.dataset.en = el.getAttribute(attr) || "";
      el.setAttribute(attr, t(key, el.dataset.en));
    });
    $$(".lang button").forEach((b) => b.setAttribute("aria-pressed", String(b.dataset.lang === lang)));
    showBuild();
  }
  $$(".lang button").forEach((b) => b.addEventListener("click", () => {
    lang = b.dataset.lang;
    try { localStorage.setItem("lang", lang); } catch {}
    applyLang();
  }));

  // ---- menu ---------------------------------------------------------------
  const menu = document.querySelector(".nav-menu");
  const links = document.getElementById("navLinks");
  if (menu && links) {
    const set = (open) => { links.classList.toggle("open", open); menu.setAttribute("aria-expanded", String(open)); };
    menu.addEventListener("click", (e) => { e.stopPropagation(); set(!links.classList.contains("open")); });
    document.addEventListener("click", (e) => { if (!links.contains(e.target)) set(false); });
    document.addEventListener("keydown", (e) => { if (e.key === "Escape") set(false); });
    links.addEventListener("click", (e) => { if (e.target.closest("a")) set(false); });
  }
  const here = location.pathname.split("/").pop() || "index.html";
  $$(".nav-links a").forEach((a) => { if (a.getAttribute("href") === here) a.setAttribute("aria-current", "page"); });

  // ---- install links ------------------------------------------------------
  const hrefs = {
    sidestore: "sidestore://source?url=" + enc(SOURCE),
    altstore: "altstore://source?url=" + enc(SOURCE),
    livecontainer: "livecontainer://install?url=" + enc(IPA),
    ipa: IPA,
    full: IPA_FULL,
    source: SOURCE,
  };
  $$("[data-href]").forEach((a) => { if (hrefs[a.dataset.href]) a.href = hrefs[a.dataset.href]; });
  $$("[data-text]").forEach((el) => { if (hrefs[el.dataset.text]) el.textContent = hrefs[el.dataset.text]; });

  // ---- copy ---------------------------------------------------------------
  $$(".cmd").forEach((box) => {
    if (box.querySelector("button")) return;
    const b = document.createElement("button");
    b.type = "button"; b.dataset.copy = ""; b.dataset.i18n = "copy"; b.textContent = "Copy";
    box.appendChild(b); originals.set(b, "Copy");
  });
  $$("[data-copy]").forEach((btn) => btn.addEventListener("click", async () => {
    const target = btn.dataset.copy ? document.getElementById(btn.dataset.copy) : btn.parentElement.querySelector("code");
    const text = target ? target.textContent.trim() : "";
    try { await navigator.clipboard.writeText(text); } catch {
      const r = document.createRange(); r.selectNodeContents(target);
      const s = getSelection(); s.removeAllRanges(); s.addRange(r);
      try { document.execCommand("copy"); } catch {}
    }
    btn.textContent = t("copied", "Copied"); btn.classList.add("done");
    setTimeout(() => { btn.textContent = t("copy", "Copy"); btn.classList.remove("done"); }, 1500);
  }));

  // ---- latest build -------------------------------------------------------
  let build = null; // null: loading, "": none
  function showBuild() {
    $$("[data-version]").forEach((el) => {
      el.textContent = build ? t("build", "Build") + " " + build : build === "" ? t("noRelease", "No build yet") : "…";
    });
  }
  fetch(`https://api.github.com/repos/${REPO}/releases/tags/nightly`, { headers: { Accept: "application/vnd.github+json" } })
    .then((r) => (r.ok ? r.json() : Promise.reject()))
    .then((r) => {
      const d = new Date(r.published_at || r.created_at);
      build = isNaN(d) ? "nightly" : d.toLocaleDateString(lang === "it" ? "it-IT" : "en-GB", { day: "numeric", month: "short", year: "numeric" });
    })
    .catch(() => { build = ""; })
    .finally(showBuild);

  // ---- tabs ---------------------------------------------------------------
  const tabs = $$("[role=tab]");
  function openTab(id, push) {
    tabs.forEach((b) => {
      const on = b.getAttribute("aria-controls") === id;
      b.setAttribute("aria-selected", String(on));
      const panel = document.getElementById(b.getAttribute("aria-controls"));
      if (panel) panel.hidden = !on;
    });
    if (push) history.replaceState(null, "", "#" + id);
  }
  tabs.forEach((b) => b.addEventListener("click", () => openTab(b.getAttribute("aria-controls"), true)));
  if (tabs.length) {
    const wanted = location.hash.slice(1);
    openTab(tabs.some((b) => b.getAttribute("aria-controls") === wanted) ? wanted : tabs[0].getAttribute("aria-controls"), false);
  }
  const q = location.hash && document.getElementById(location.hash.slice(1));
  if (q && q.tagName === "DETAILS") q.open = true;

  // ---- reveal -------------------------------------------------------------
  const io = "IntersectionObserver" in window ? new IntersectionObserver((entries) => {
    entries.forEach((e) => { if (e.isIntersecting) { e.target.classList.add("in"); io.unobserve(e.target); } });
  }, { rootMargin: "0px 0px -8% 0px" }) : null;
  $$("[data-reveal]").forEach((el) => (io ? io.observe(el) : el.classList.add("in")));

  // ---- the terminal's demo: the rootshell steps, typed out ----------------
  const term = document.getElementById("demo");
  if (term && !matchMedia("(prefers-reduced-motion: reduce)").matches) {
    const P = '<span class="p">root@ishx:~#</span> ';
    const script = [
      ["type", "ifconfig en0 > ifconfig.txt"],
      ["out", ""],
      ["type", "./siboot-pair.wasm"],
      ["out", '<span class="acc">iSHX</span> runs siboot-pair as rootshell would.\n'],
      ["out", '<span class="d">Waiting for Settings › Developer Mode › Pair with siboot…</span>\n'],
      ["out", 'Code: <span class="acc">482 913</span>\n', 1300],
      ["out", '<span class="ok">✓</span> Paired. Next: siboot --pairing-file … --ipa iLoaderX.ipa\n', 900],
    ];
    const wait = (ms) => new Promise((r) => setTimeout(r, ms));
    const run = async () => {
      for (;;) {
        term.innerHTML = '<span class="d">Welcome to iSHX · Alpine Linux aarch64</span>\n';
        for (const [kind, text, pause] of script) {
          if (kind === "type") {
            term.insertAdjacentHTML("beforeend", P);
            const line = document.createElement("span");
            term.appendChild(line);
            const cur = document.createElement("span"); cur.className = "cursor"; term.appendChild(cur);
            await wait(500);
            for (const ch of text) { line.textContent += ch; await wait(38 + Math.random() * 40); }
            await wait(350); cur.remove(); term.insertAdjacentHTML("beforeend", "\n");
          } else {
            await wait(pause || 450); term.insertAdjacentHTML("beforeend", text);
          }
        }
        term.insertAdjacentHTML("beforeend", P + '<span class="cursor"></span>');
        await wait(4200);
      }
    };
    run();
  }

  applyLang();
})();
