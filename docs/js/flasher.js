// Web flasher for the Tanmatsu launcher on the WHY2025 badge (esptool-js over Web Serial).
//
// The badge's side USB-C port is a CH340 on the ESP32-P4's UART0, with the usual DTR/RTS
// auto-reset. The ESP32-C6 (radio) is not on USB: to flash it, the P4 first runs a small
// bridge program (tools/c6-uart-bridge) that holds the C6 in download mode and passes the
// UART through at 115200 baud. Then the launcher goes back on the P4.
import { ESPLoader, Transport } from "../vendor/esptool-js/esptool.js";
import { md5 } from "./md5.js";
import { readMeta, listApps, addApp, commitMeta, SECTOR } from "./appfs.js";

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

// ---- one esptool session ----
// Everything runs through esptool's stub at 115200 baud. Web Serial cannot change the baud rate of an open
// port (esptool-js reopens it, and that resets the badge), and writing through the P4's ROM loader at
// 921600 baud was no faster in the browser (about 10 KB/s either way, while the stub's 16 KB blocks and
// a single session keep it simple): about 1.5 minutes for 1 MB compressed.
const debugLevel = () => Number(new URLSearchParams(location.search).get("debug") || 0);

async function checkChip(loader, chip) {
  const name = loader.chip.CHIP_NAME;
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
    else await loader.after(after);
    step.done();
  } catch (e) {
    step.fail("failed");
    throw e;
  } finally {
    try { await transport.disconnect(); } catch (_) { /* already closed */ }
  }
}

// ---- the actions ----

function launcherParts({ storage, apps }) {
  const p = [part("p4", "bootloader.bin"), part("p4", "partition-table.bin"), part("p4", "ota_data_initial.bin"),
    part("p4", "launcher.bin")];
  if (apps) p.push(part("p4", "appfs.bin"));
  if (storage) {
    // Fresh install: internal storage, and empty NVS and coredump partitions (BadgeVMS data lived there).
    p.push(part("p4", "locfd.bin"), blank(0x9000, 0x10000), blank(0x19000, 0x4000));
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
    before: "default_reset", after: "hard_reset", parts: manifest.parts.bridge }),
  c6: () => ({ title: "ESP32-C6: WiFi firmware (ESP-Hosted), 115200 baud", chip: "ESP32-C6",
    before: "no_reset", after: "no_reset", parts: manifest.parts.c6 }),
  launcherFull: () => ({ title: "ESP32-P4: launcher, internal storage and apps", chip: "ESP32-P4",
    before: "default_reset", after: "hard_reset", parts: launcherParts({ storage: true, apps: true }) }),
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
      await flashSession(rows[i], list[i]);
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
  for (const id of ["do-update", "do-apps", "do-full", "do-bridge", "do-c6", "do-launcher"]) $(id).disabled = !ready;
  if (ready && !chosenApps().length) $("do-apps").disabled = true;
  $("connect").disabled = busy;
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
    $("app-list").textContent = manifest.apps.map((a) => a.title).join(", ");
    const list = $("apps");
    for (const a of manifest.apps) {
      const row = document.createElement("label");
      row.className = "app";
      row.innerHTML = `<input type="checkbox"><span><strong></strong> <span class="muted"></span><br><small></small></span>`;
      row.querySelector("input").value = a.slug;
      row.querySelector("input").addEventListener("change", setButtons);
      row.querySelector("strong").textContent = a.title;
      row.querySelector(".muted").textContent = `${a.version ? "v" + a.version + ", " : ""}${kb(a.size)}`;
      row.querySelector("small").textContent = a.description || "";
      list.appendChild(row);
    }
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
  const slugs = [...document.querySelectorAll("#apps input:checked")].map((i) => i.value);
  return manifest.apps.filter((a) => slugs.includes(a.slug));
}

$("do-update").addEventListener("click", () => run([steps.update()], "Done. The badge restarts into the launcher."));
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

init();
