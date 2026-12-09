// AppFS (badgeteam/appfs) in the browser: install one app into the badge's AppFS partition and keep the others.
//
// Layout: the first 64 KB sector holds two copies of the metadata (32 KB each: a 128-byte header with magic,
// serial and CRC32, then 255 page descriptors of 128 bytes). The copy with a valid CRC and the highest serial
// counts. Page n is the 64 KB sector n + 1. A file is a chain of pages; its first descriptor has the name
// (slug), title, size and version. Writing the new metadata into the other copy is the commit.

export const SECTOR = 64 * 1024;
const PAGES = 255;
const DESC = 128;
const META_SIZE = DESC * (PAGES + 1);
const MAGIC = "AppFsDsc";
const USE_DATA = 0x00, USE_FREE = 0xff, ILLEGAL = 0x55;

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();
function crc32(data) {
  let c = 0xffffffff;
  for (let i = 0; i < data.length; i++) c = CRC_TABLE[(c ^ data[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

const text = (b) => new TextDecoder().decode(b.subarray(0, b.indexOf(0) < 0 ? b.length : b.indexOf(0)));
function putText(dst, s, max) {
  dst.fill(0);
  const e = new TextEncoder().encode(s).subarray(0, max - 1);
  dst.set(e);
}

function parseCopy(sector0, index) {
  const raw = sector0.slice(index * META_SIZE, (index + 1) * META_SIZE);
  if (text(raw.subarray(0, 8)) !== MAGIC) return null;
  const dv = new DataView(raw.buffer);
  const stored = dv.getUint32(12, true);
  const check = raw.slice();
  check.fill(0, 12, 16);
  if (crc32(check) !== stored) return null;
  return { index, serial: dv.getUint32(8, true), raw };
}

// The current metadata from the first 64 KB of the partition, or a fresh one (empty AppFS).
export function readMeta(sector0, partitionSize) {
  const copies = [parseCopy(sector0, 0), parseCopy(sector0, 1)].filter(Boolean);
  if (copies.length) return copies.reduce((a, b) => (b.serial > a.serial ? b : a));
  const raw = new Uint8Array(META_SIZE).fill(0xff);
  raw.set(new TextEncoder().encode(MAGIC), 0);
  for (let p = partitionSize / SECTOR - 1; p < PAGES; p++) raw[DESC + p * DESC + 117] = ILLEGAL;
  return { index: 1, serial: 0xffffffff, raw, fresh: true };  // the commit goes to copy 0 with serial 0
}

const desc = (meta, p) => meta.raw.subarray(DESC + p * DESC, DESC + (p + 1) * DESC);
const used = (meta, p) => desc(meta, p)[117];

// The installed apps: [{slug, title, version, size, pages}]
export function listApps(meta) {
  const apps = [];
  for (let p = 0; p < PAGES; p++) {
    const d = desc(meta, p);
    if (d[117] !== USE_DATA) continue;
    if (d[0] === 0xff) continue;  // a continuation page (name left at 0xFF)
    const slug = text(d.subarray(0, 48));
    const dv = new DataView(d.buffer, d.byteOffset);
    apps.push({ slug, title: text(d.subarray(48, 112)), size: dv.getUint32(112, true), version: dv.getUint16(118, true), first: p });
  }
  return apps;
}

function freeChain(meta, first) {
  let p = first;
  for (let n = 0; n < PAGES; n++) {
    const next = desc(meta, p)[116];
    desc(meta, p).fill(0xff);
    if (next === 0) break;
    p = next;
  }
}

export function freeBytes(meta) {
  let n = 0;
  for (let p = 0; p < PAGES; p++) if (used(meta, p) === USE_FREE) n++;
  return n * SECTOR;
}

// Put an app into meta (replacing one with the same slug). Returns the flash writes for its data:
// [{offset, data}] relative to the partition start, contiguous pages merged.
export function addApp(meta, { slug, title, version, data }) {
  const need = Math.ceil(data.length / SECTOR);
  const pages = [];
  // free pages first: until the commit the old copy of this app stays intact; its pages only if needed
  for (let p = 0; p < PAGES && pages.length < need; p++) if (used(meta, p) === USE_FREE) pages.push(p);
  for (const a of listApps(meta)) if (a.slug === slug) freeChain(meta, a.first);
  if (pages.length < need) {
    for (let p = 0; p < PAGES && pages.length < need; p++)
      if (used(meta, p) === USE_FREE && !pages.includes(p)) pages.push(p);
    pages.sort((x, y) => x - y);
  }
  if (pages.length < need)
    throw new Error(`Not enough room in AppFS for ${title}: ${Math.round(data.length / 1024)} KB needed, ` +
      `${Math.round(freeBytes(meta) / 1024)} KB free. Remove an app in the launcher first.`);
  pages.forEach((p, i) => {
    const d = desc(meta, p);
    d.fill(0xff);
    if (i === 0) {
      putText(d.subarray(0, 48), slug, 48);
      putText(d.subarray(48, 112), title, 64);
      const dv = new DataView(d.buffer, d.byteOffset);
      dv.setUint32(112, data.length, true);
      dv.setUint16(118, version & 0xffff, true);
    }  // continuation pages keep name, title, size and version at 0xFF, as appfs.c writes them
    d[116] = i + 1 < pages.length ? pages[i + 1] : 0;
    d[117] = USE_DATA;
  });
  const writes = [];
  let i = 0;
  while (i < pages.length) {
    let j = i;
    while (j + 1 < pages.length && pages[j + 1] === pages[j] + 1) j++;
    const start = i * SECTOR, end = Math.min((j + 1) * SECTOR, data.length);
    writes.push({ offset: (pages[i] + 1) * SECTOR, data: data.slice(start, end) });
    i = j + 1;
  }
  return writes;
}

// The commit: the new metadata copy and where it goes (the copy that is not current).
export function commitMeta(meta) {
  const index = (meta.index + 1) % 2;
  const serial = (meta.serial + 1) >>> 0;
  const raw = meta.raw.slice();
  const dv = new DataView(raw.buffer);
  dv.setUint32(8, serial, true);
  dv.setUint32(12, 0, true);
  dv.setUint32(12, crc32(raw), true);
  return { offset: index * META_SIZE, data: raw };
}
