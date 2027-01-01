// Web flasher for the Tanmatsu launcher on the WHY2025 badge (esptool-js over Web Serial).
//
// The badge's side USB-C port is a CH340 on the ESP32-P4's UART0, with the usual DTR/RTS
// auto-reset. The ESP32-C6 (radio) is not on USB: to flash it, the P4 first runs a small
// bridge program (tools/c6-uart-bridge) that holds the C6 in download mode and passes the
// UART through at 115200 baud. Then the launcher goes back on the P4.
import { ESPLoader, Transport } from "../vendor/esptool-js/esptool.js";
import { md5 } from "./md5.js";
import { readMeta, listApps, addApp, commitMeta, SECTOR } from "./appfs.js";
import { canWriteFolders, appFiles, pickCard, writeFile, unpackOnto, appsZip } from "./sd.js";

const $ = (id) => document.getElementById(id);
const logEl = $("log");
let manifest = null;
let port = null;
let busy = false;

// Appending to textContent re-lays out the whole log for every line, and esptool-js logs every block:
// append text nodes and scroll once per frame. The per-block "Writing at" lines are shown by the progress bar.
let scrollQueued = false;
function out(s) {
  logEl.appendChild(document.createTextNode(s));
  if (!scrollQueued) {
    scrollQueued = true;
    requestAnimationFrame(() => { scrollQueued = false; logEl.scrollTop = logEl.scrollHeight; });
  }
}
const terminal = {
  clean() {},
  writeLine(s) { if (!/^Writing at 0x/.test(s)) log(s); },
  write(s) { out(s); },
};
function log(s) { out(s + "\n"); }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const kb = (n) => Math.round(n / 1024) + " KB";

// ---- progress rows ----
function addStep(title) {
  const el = document.createElement("div");
  el.className = "step";
  el.innerHTML = `<span class="title"></span><span class="state">waiting</span><div class="bar"><span></span></div>`;
  el.querySelector(".title").textContent = title;
  $("steps").appendChild(el);
  return {
    state(s) { el.querySelector(".state").textContent = s; },
    progress(f) { el.querySelector(".bar span").style.width = Math.round(f * 100) + "%"; },
    done(s = "done") { el.classList.add("done"); this.state(s); },
    fail(s) { el.classList.add("failed"); this.state(s); },
  };
}

// ---- firmware ----
async function fetchPart(p) {
  const r = await fetch("firmware/" + p.file, { cache: "no-cache" });
  if (!r.ok) throw new Error(`Download of ${p.file} failed (${r.status})`);
  const data = new Uint8Array(await r.arrayBuffer());
  if (md5(data) !== p.md5) throw new Error(`Download of ${p.file} is damaged (MD5 mismatch); reload the page`);
  return data;
}
const part = (group, name) => manifest.parts[group].find((p) => p.file === `${group}/${name}`);
const blank = (address, size) => ({ address, data: new Uint8Array(size).fill(0xff), label: "erase" });

// PSRAM speed: the launcher and every app pick 120 or 200 MHz at boot from this sector (our ESP-IDF patch,
// CONFIG_SPIRAM_WHY_MARKER_OFFSET; the phy_init partition, which the P4 never uses). "WHYPSRAM", 200, ~200
// means 200 MHz; anything else (an erased sector) 120 MHz.
const PSRAM_MARKER = 0x1f000;
const MARKER_SIZE = 0x1000;  // one flash sector: 0x1f000-0x1ffff, the launcher starts at 0x20000
function psramMarker(mhz) {
  const data = new Uint8Array(MARKER_SIZE).fill(0xff);
  if (mhz === 200) {
    data.set(new TextEncoder().encode("WHYPSRAM"), 0);
    new DataView(data.buffer).setUint32(8, 200, true);
    new DataView(data.buffer).setUint32(12, ~200 >>> 0, true);
  }
  return { address: PSRAM_MARKER, data, label: `PSRAM ${mhz} MHz` };
}
// The helper program (step 1) overwrites the marker: it is read first and written back in step 3.
let savedMarker = null;
async function saveMarker(step, loader) {
  step.state("reading the PSRAM speed");
  const data = await loader.readFlash(PSRAM_MARKER, MARKER_SIZE);
  const is200 = new TextDecoder().decode(data.slice(0, 8)) === "WHYPSRAM";
  savedMarker = psramMarker(is200 ? 200 : 120);
  log(`PSRAM speed on this badge: ${is200 ? 200 : 120} MHz (written back in step 3).`);
  return manifest.parts.bridge;
}

// ---- one esptool session ----
// Everything runs through esptool's stub at 115200 baud. Web Serial cannot change the baud rate of an open
// port (esptool-js reopens it, and that resets the badge), and writing through the P4's ROM loader at
// 921600 baud was no faster in the browser (about 10 KB/s either way, while the stub's 16 KB blocks and
// a single session keep it simple): about 1.5 minutes for 1 MB compressed.
const debugLevel = () => Number(new URLSearchParams(location.search).get("debug") || 0);

// The bridge (tools/c6-uart-bridge) restarts the P4 into its ROM download mode when it reads this.
const BRIDGE_EXIT = new TextEncoder().encode("WHY2025-C6-BRIDGE-EXIT-TO-P4-ROM");

class BridgeStillRunning extends Error {
  constructor() { super("the helper program on the P4 keeps running: restart the badge and run step 3 again"); }
}

async function exitBridge(transport) {
  await transport.write(BRIDGE_EXIT);
  await sleep(500);
}

async function checkChip(loader, chip) {
  const name = loader.chip.CHIP_NAME;
  if (name === "ESP32-C6" && chip === "ESP32-P4") {
    // A P4 reset that did not reach the P4's loader: the bridge still runs and passes us on to the C6.
    log("Found the C6 through the helper program: asking it to restart the P4 into its loader.");
    await exitBridge(loader.transport);
    throw new BridgeStillRunning();
  }
  if (name !== chip) throw new Error(`Expected an ${chip} on this port, found ${name}`);
}

async function restart(transport) {
  // esptool-js only releases RTS for a hard reset (it expects RTS to be high already): pull EN low
  // and let go, like esptool does, or the badge keeps running the loader with a dark screen.
  log("Restarting the badge...");
  await transport.setSignals(false, true);
  await sleep(100);
  await transport.setSignals(false, false);
}

async function flashSession(step, { chip, before, after, parts }) {
  step.state("connecting");
  const debug = debugLevel();
  const transport = new Transport(port, debug >= 2);
  const loader = new ESPLoader({ transport, baudrate: 115200, romBaudrate: 115200, terminal,
    debugLogging: debug >= 1 });
  try {
    await loader.main(before);
    await checkChip(loader, chip);
    // parts: a list, or a function of the loader (installing single apps reads the badge first)
    const list = typeof parts === "function" ? await parts(step, loader) : parts;
    step.state("downloading");
    const files = [];
    for (const p of list) files.push(p.data ? p : { address: p.address, data: await fetchPart(p) });
    const total = files.reduce((n, f) => n + f.data.length, 0);
    const offsets = files.map((_, i) => files.slice(0, i).reduce((n, f) => n + f.data.length, 0));
    step.state(`writing ${kb(total)}`);
    const t0 = Date.now();
    await loader.writeFlash({
      fileArray: files.map((f) => ({ data: f.data, address: f.address })),
      flashMode: "keep", flashFreq: "keep", flashSize: "keep",
      eraseAll: false, compress: true,
      reportProgress: (i, written, size) => step.progress((offsets[i] + (written / size) * files[i].data.length) / total),
      calculateMD5Hash: md5,
    });
    log(`Written in ${Math.round((Date.now() - t0) / 1000)} s.`);
    if (after === "hard_reset") await restart(transport);
    else if (after === "exit_bridge") await exitBridge(transport);  // the C6 is done: the P4 to its loader
    else await loader.after(after);
    step.done();
  } catch (e) {
    step.fail(e instanceof BridgeStillRunning ? "helper still running" : "failed");
    throw e;
  } finally {
    try { await transport.disconnect(); } catch (_) { /* already closed */ }
  }
}

// ---- the actions ----

function launcherParts({ storage, apps }) {
  const p = [part("p4", "bootloader.bin"), part("p4", "partition-table.bin"), part("p4", "ota_data_initial.bin"),
    part("p4", "launcher.bin")];
  if (apps) p.push(part("p4", "appfs.bin"));  // an empty AppFS: the apps go in later, under "Apps"
  if (storage) {
    // Fresh install: internal storage, and empty NVS and coredump partitions (BadgeVMS data lived there).
    p.push(part("p4", "locfd.bin"), blank(0x9000, 0x10000), blank(0x19000, 0x4000));
    // The PSRAM speed as it was before step 1 (120 MHz if step 1 ran in another session).
    p.push(savedMarker || psramMarker(120));
  }
  return p;
}

// Install the chosen apps into AppFS and keep the other apps: read the AppFS metadata from the badge,
// write each app into free pages, then the new metadata (the commit, written last).
async function appWrites(step, loader, apps) {
  const { address, size } = manifest.appfs;
  step.state("reading the installed apps");
  const sector0 = await loader.readFlash(address, SECTOR);
  const meta = readMeta(sector0, size);
  const before = listApps(meta);
  log("Installed now: " + (before.length ? before.map((a) => a.title || a.slug).join(", ") : "none"));
  const writes = [];
  for (const app of apps) {
    step.state("downloading " + app.title);
    const data = await fetchPart(app);
    for (const w of addApp(meta, { slug: app.slug, title: app.title, version: app.revision || 1, data }))
      writes.push({ address: address + w.offset, data: w.data });
    log(`${app.title}: ${kb(data.length)}`);
  }
  const c = commitMeta(meta);
  writes.push({ address: address + c.offset, data: c.data });  // last: until here the old apps stay intact
  return writes;
}

const steps = {
  apps: (apps) => ({ title: "ESP32-P4: " + apps.map((a) => a.title).join(", "), chip: "ESP32-P4",
    before: "default_reset", after: "hard_reset", parts: (step, loader) => appWrites(step, loader, apps) }),
  bridge: () => ({ title: "ESP32-P4: helper program (UART bridge to the C6)", chip: "ESP32-P4",
    before: "default_reset", after: "hard_reset", parts: saveMarker }),
  c6: () => ({ title: "ESP32-C6: WiFi firmware (ESP-Hosted), 115200 baud", chip: "ESP32-C6",
    before: "no_reset", after: "exit_bridge", parts: manifest.parts.c6 }),
  launcherFull: () => ({ title: "ESP32-P4: launcher and empty storage", chip: "ESP32-P4",
    before: "default_reset", after: "hard_reset", parts: launcherParts({ storage: true, apps: true }) }),
  psram: (mhz) => ({ title: `ESP32-P4: PSRAM at ${mhz} MHz`, chip: "ESP32-P4", before: "default_reset",
    after: "hard_reset", parts: [psramMarker(mhz)] }),
  update: () => ({ title: "ESP32-P4: launcher", chip: "ESP32-P4", before: "default_reset",
    after: "hard_reset", parts: launcherParts({ storage: false, apps: false }) }),
};

async function run(list, finalMessage) {
  if (busy) return;
  busy = true;
  setButtons();
  $("steps").textContent = "";
  logEl.textContent = "";
  const rows = list.map((s) => addStep(s.title));
  try {
    for (let i = 0; i < list.length; i++) {
      if (i > 0 && list[i - 1].chip === "ESP32-P4" && list[i].chip === "ESP32-C6") {
        rows[i].state("waiting for the helper to start");
        await sleep(3000);
      }
      log(`\n=== ${list[i].title} ===`);
      try {
        await flashSession(rows[i], list[i]);
      } catch (e) {
        if (!(e instanceof BridgeStillRunning)) throw e;
        await flashSession(rows[i], list[i]);  // once more, now that the P4 waits in its loader
      }
    }
    log("\n" + finalMessage);
  } catch (e) {
    log("\nERROR: " + (e && e.message ? e.message : e));
    log("Nothing is lost that you cannot flash again: you can retry, or run the single steps.");
  } finally {
    busy = false;
    setButtons();
  }
}

function setButtons() {
  const ready = !!port && !!manifest && !busy;
  for (const id of ["do-update", "do-psram120", "do-psram200", "do-apps", "do-full", "do-bridge", "do-c6", "do-launcher"]) $(id).disabled = !ready;
  const picked = !!manifest && chosenApps().length > 0;
  if (ready && !picked) $("do-apps").disabled = true;
  const onCard = picked && !busy && chosenApps().every((a) => a.sd);
  $("do-sd").disabled = !onCard || !canWriteFolders;
  $("do-zip").disabled = !onCard;
  $("connect").disabled = busy;
}

// ---- the app list, by category ----
const mb = (n) => (n >= 1048576 ? (n / 1048576).toFixed(n >= 10485760 ? 0 : 1) + " MB" : kb(n));

function renderApps() {
  const list = $("apps");
  list.textContent = "";
  const order = manifest.categories || [];
  const cats = [...new Set([...order, ...manifest.apps.map((a) => a.category || "Other")])]
    .filter((c) => manifest.apps.some((a) => (a.category || "Other") === c));
  for (const cat of cats) {
    const apps = manifest.apps.filter((a) => (a.category || "Other") === cat);
    const group = document.createElement("details");
    group.className = "category";
    group.innerHTML = `<summary><strong></strong> <span class="muted"></span></summary>`;
    group.querySelector("strong").textContent = cat;
    group.querySelector(".muted").textContent = `${apps.length} app${apps.length === 1 ? "" : "s"}`;
    for (const a of apps) {
      const row = document.createElement("div");
      row.className = "app";
      row.innerHTML = `<label><input type="checkbox" class="pick-app"><span><strong></strong> <span class="muted"></span><br><small></small></span></label>`;
      const box = row.querySelector("input");
      box.value = a.slug;
      box.addEventListener("change", () => { row.classList.toggle("picked", box.checked); setButtons(); });
      row.querySelector("strong").textContent = a.title;
      row.querySelector(".muted").textContent = `${a.version ? "v" + a.version + ", " : ""}${kb(a.size)}`;
      row.querySelector("small").textContent = a.description || "";
      if (a.data && a.data.length) {
        const data = document.createElement("div");
        data.className = "data";
        data.innerHTML = `<div class="muted">Also put game data on the SD card (free to share):</div>`;
        for (const d of a.data) {
          const l = document.createElement("label");
          l.innerHTML = `<input type="checkbox" class="pick-data"> <span></span> <span class="muted"></span>`;
          l.querySelector("input").value = d.id;
          l.querySelector("input").addEventListener("change", (ev) => {
            if (ev.target.checked && !box.checked) { box.checked = true; row.classList.add("picked"); }
            setButtons();
          });
          l.querySelector("span").textContent = d.title;
          l.querySelector(".muted").textContent = `${mb(d.size)}; ${d.licence}`;
          data.appendChild(l);
        }
        row.appendChild(data);
      }
      group.appendChild(row);
    }
    list.appendChild(group);
  }
}

function chosenData() {
  if (!manifest) return [];
  const ids = [...document.querySelectorAll("#apps input.pick-data:checked")].map((i) => i.value);
  return manifest.apps.flatMap((a) => (a.data || []).filter((d) => ids.includes(d.id)));
}

// After the apps: each game data package as a link and an "unpack onto the card" button. GitHub's release
// downloads cannot be read by a page on another site, so the browser downloads the file and the user hands it
// back here.
function offerData(packages, root) {
  const box = $("gamedata");
  box.textContent = "";
  if (!packages.length) { box.hidden = true; return; }
  box.hidden = false;
  const intro = document.createElement("p");
  intro.innerHTML = root
    ? "<b>Game data</b>: 1. download each file, 2. click <i>Unpack onto the card</i> and choose that file. It is unpacked into the right folder on the card."
    : "<b>Game data</b>: download each file and unpack it in the <b>top folder</b> of the SD card (it makes the game's folder itself).";
  box.appendChild(intro);
  for (const d of packages) {
    const row = document.createElement("div");
    row.className = "data-row";
    row.innerHTML = `<a download></a> <span class="muted"></span> <button hidden>Unpack onto the card</button> <span class="state muted"></span>`;
    const a = row.querySelector("a");
    a.href = d.url;
    a.textContent = `${d.title} (${mb(d.size)})`;
    row.querySelector(".muted").textContent = `→ ${d.folder}`;
    const btn = row.querySelector("button");
    const state = row.querySelector(".state");
    if (root) {
      btn.hidden = false;
      btn.addEventListener("click", async () => {
        try {
          const [h] = await window.showOpenFilePicker({ id: "why2025-gamedata",
            types: [{ description: "Game data (ZIP)", accept: { "application/zip": [".zip"] } }] });
          const file = await h.getFile();
          btn.disabled = true;
          const n = await unpackOnto(root, file, d, (f, name) => { state.textContent = `${Math.round(f * 100)}% ${name}`; });
          state.textContent = `done: ${n} files in ${d.folder}`;
          row.classList.add("done");
        } catch (e) {
          if (e.name !== "AbortError") state.textContent = "ERROR: " + (e.message || e);
          btn.disabled = false;
        }
      });
    }
    box.appendChild(row);
  }
}

async function installOnCard() {
  const apps = chosenApps();
  const data = chosenData();
  let root;
  try {
    root = await pickCard();
  } catch (e) {
    if (e.name !== "AbortError") alert(e.message || e);
    return;
  }
  busy = true;
  setButtons();
  $("steps").textContent = "";
  logEl.textContent = "";
  try {
    for (const app of apps) {
      const row = addStep(`SD card: ${app.title}`);
      const files = await appFiles(app, (s) => row.state(s));
      let i = 0;
      for (const [path, bytes] of files) {
        row.state(`writing ${path}`);
        await writeFile(root, path, bytes);
        row.progress(++i / files.length);
      }
      row.done(`${files.length} files`);
      log(`${app.title}: ${files.length} files in apps/${app.slug}/`);
    }
    log("\nThe apps are on the card. Put it back in the badge: the launcher lists them, and copies one into its app memory when you start it.");
    offerData(data, root);
  } catch (e) {
    log("\nERROR: " + (e && e.message ? e.message : e));
  } finally {
    busy = false;
    setButtons();
  }
}

async function downloadZip() {
  const apps = chosenApps();
  busy = true;
  setButtons();
  $("steps").textContent = "";
  logEl.textContent = "";
  const row = addStep("ZIP for the SD card");
  try {
    const blob = await appsZip(apps, (s) => row.state(s));
    const a = document.createElement("a");
    a.href = URL.createObjectURL(blob);
    a.download = apps.length === 1 ? `${apps[0].slug}-sd.zip` : "why2025-apps-sd.zip";
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 60000);
    row.done(mb(blob.size));
    log(`Unpack ${a.download} in the top folder of the SD card: it makes apps/<app>/ for each app. Put the card back in the badge; the launcher lists them.`);
    offerData(chosenData(), null);
  } catch (e) {
    row.fail("failed");
    log("\nERROR: " + (e && e.message ? e.message : e));
  } finally {
    busy = false;
    setButtons();
  }
}

// ---- wiring ----
async function init() {
  if (!("serial" in navigator)) {
    $("unsupported").hidden = false;
    $("connect").disabled = true;
  }
  try {
    manifest = await (await fetch("firmware/manifest.json", { cache: "no-cache" })).json();
    const launcher = manifest.launcher ? `launcher ${manifest.launcher}` : "launcher";
    $("build").textContent = `Firmware of ${manifest.date} (${launcher}${manifest.repo ? ", repo " + manifest.repo : ""}).`;
    renderApps();
  } catch (e) {
    $("build").textContent = "Could not load the firmware list: " + e;
  }
  setButtons();
}

$("connect").addEventListener("click", async () => {
  try {
    port = await navigator.serial.requestPort();
    const info = port.getInfo();
    const id = info.usbVendorId ? ` (USB ${info.usbVendorId.toString(16).padStart(4, "0")}:${info.usbProductId.toString(16).padStart(4, "0")})` : "";
    $("port-state").textContent = "Port chosen" + id;
  } catch (_) {
    /* cancelled */
  }
  setButtons();
});

function chosenApps() {
  if (!manifest) return [];
  const slugs = [...document.querySelectorAll("#apps input.pick-app:checked")].map((i) => i.value);
  return manifest.apps.filter((a) => slugs.includes(a.slug));
}

$("do-update").addEventListener("click", () => run([steps.update()], "Done. The badge restarts into the launcher."));
$("do-psram120").addEventListener("click", () =>
  run([steps.psram(120)], "Done. The badge restarts with its PSRAM at 120 MHz."));
$("do-psram200").addEventListener("click", () => {
  if (!confirm("200 MHz is only for an M.2 module with the PSRAM supply mod. Without the mod the memory " +
    "corrupts data at this speed. Is the mod done on this module?")) return;
  run([steps.psram(200)], "Done. The badge restarts with its PSRAM at 200 MHz.");
});
$("do-apps").addEventListener("click", () => {
  const apps = chosenApps();
  if (apps.length) run([steps.apps(apps)], "Done. The badge restarts into the launcher; the apps are under Apps.");
});
$("do-full").addEventListener("click", () => {
  if (!confirm("This erases BadgeVMS and all data in the badge's flash (not the SD card). Continue?")) return;
  run([steps.bridge(), steps.c6(), steps.launcherFull()],
    "Done. The badge restarts into the launcher. Set up WiFi under Settings.");
});
$("do-bridge").addEventListener("click", () => run([steps.bridge()], "Helper is running: now do step 2."));
$("do-c6").addEventListener("click", () => run([steps.c6()], "WiFi firmware written: now do step 3."));
$("do-launcher").addEventListener("click", () => {
  if (!confirm("Step 3 writes the internal storage (/int) fresh: saved files there are lost. Continue?")) return;
  run([steps.launcherFull()], "Done. The badge restarts into the launcher.");
});

$("do-sd").addEventListener("click", installOnCard);
$("do-zip").addEventListener("click", downloadZip);
if (!canWriteFolders) $("sd-nofolders").hidden = false;

init();
