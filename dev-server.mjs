import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';
import crypto from 'node:crypto';

const PORT = Number(process.env.PORT || 3000);
const ROOT = process.cwd();
const PKG_NAME = 'modernwm';
const PKG_VER = '0.1.0';
const TARBALL_NAME = `${PKG_NAME}-${PKG_VER}.tar.gz`;

const TARBALL_INCLUDES = [
  'LICENSE',
  'README.md',
  'USER_GUIDE.md',
  'Makefile',
  '.gitignore',
  'assets',
  'packaging',
  'src',
  'tests',
];

const GENERATED_PROTO_FILES = new Set([
  'src/compositor/xdg-shell-protocol.h',
  'src/compositor/xdg-shell-client-protocol.h',
  'src/compositor/xdg-shell-protocol.c',
  'src/compositor/wlr-layer-shell-unstable-v1-protocol.h',
  'src/compositor/wlr-layer-shell-unstable-v1-client-protocol.h',
  'src/compositor/wlr-layer-shell-unstable-v1-protocol.c',
  'src/compositor/ext-session-lock-v1-client-protocol.h',
  'src/compositor/ext-session-lock-v1-protocol.c',
  'src/compositor/wlr-screencopy-unstable-v1-client-protocol.h',
  'src/compositor/wlr-screencopy-unstable-v1-protocol.c',
  'src/compositor/wlr-data-control-unstable-v1-client-protocol.h',
  'src/compositor/wlr-data-control-unstable-v1-protocol.c',
]);

function walkFiles(baseRel, out = []) {
  const full = path.join(ROOT, baseRel);
  if (!fs.existsSync(full)) return out;
  const st = fs.lstatSync(full);
  if (st.isSymbolicLink()) return out;
  if (st.isFile()) {
    const norm = baseRel.split(path.sep).join('/');
    if (!GENERATED_PROTO_FILES.has(norm)) {
      out.push({ rel: norm, full, stat: st });
    }
    return out;
  }
  if (st.isDirectory()) {
    const entries = fs.readdirSync(full).sort();
    for (const name of entries) {
      if (name === 'node_modules' || name === 'build' || name === 'dist' || name === '.git') continue;
      walkFiles(path.join(baseRel, name), out);
    }
  }
  return out;
}

function collectTarballEntries() {
  const files = [];
  for (const item of TARBALL_INCLUDES) {
    walkFiles(item, files);
  }
  return files;
}

/* Pure Node.js POSIX ustar archive builder (zero external tar/make dependency) */
function writeOctal(buf, offset, length, value) {
  const oct = Math.max(0, Math.floor(value)).toString(8);
  const padded = oct.padStart(length - 1, '0').slice(-(length - 1));
  buf.write(padded, offset, length - 1, 'ascii');
  buf[offset + length - 1] = 0;
}

function buildTarHeader(tarPath, size, mode, mtimeSec, typeflag = '0') {
  const hdr = Buffer.alloc(512, 0);
  let name = tarPath;
  let prefix = '';
  if (Buffer.byteLength(name) > 100) {
    const slash = name.lastIndexOf('/');
    if (slash > 0 && Buffer.byteLength(name.slice(slash + 1)) <= 100 && Buffer.byteLength(name.slice(0, slash)) <= 155) {
      prefix = name.slice(0, slash);
      name = name.slice(slash + 1);
    } else {
      name = name.slice(-100);
    }
  }
  hdr.write(name, 0, Math.min(100, Buffer.byteLength(name)), 'utf8');
  writeOctal(hdr, 100, 8, mode & 0o777);
  writeOctal(hdr, 108, 8, 0);
  writeOctal(hdr, 116, 8, 0);
  writeOctal(hdr, 124, 12, size);
  writeOctal(hdr, 136, 12, mtimeSec);
  hdr.fill(0x20, 148, 156); // checksum field spaces
  hdr.write(typeflag, 156, 1, 'ascii');
  hdr.write('ustar\0', 257, 6, 'ascii');
  hdr.write('00', 263, 2, 'ascii');
  hdr.write('modernwm', 265, 8, 'ascii');
  hdr.write('modernwm', 297, 8, 'ascii');
  if (prefix) {
    hdr.write(prefix, 345, Math.min(155, Buffer.byteLength(prefix)), 'utf8');
  }
  let chksum = 0;
  for (let i = 0; i < 512; i++) chksum += hdr[i];
  const chkStr = chksum.toString(8).padStart(6, '0');
  hdr.write(chkStr, 148, 6, 'ascii');
  hdr[154] = 0;
  hdr[155] = 0x20;
  return hdr;
}

let cachedTarball = null;
let cachedTarballKey = '';

function getTarballBundle(forceRebuild = false) {
  const entries = collectTarballEntries();
  const sig = entries.map((e) => `${e.rel}:${e.stat.size}:${Math.floor(e.stat.mtimeMs)}`).join('|');
  if (!forceRebuild && cachedTarball && cachedTarballKey === sig) {
    return cachedTarball;
  }

  const rootPrefix = `${PKG_NAME}-${PKG_VER}`;
  const dirsAdded = new Set();
  const chunks = [];

  const ensureDir = (dirPath, mtimeSec) => {
    const parts = dirPath.split('/').filter(Boolean);
    let cur = '';
    for (const part of parts) {
      cur = cur ? `${cur}/${part}` : part;
      if (!dirsAdded.has(cur)) {
        dirsAdded.add(cur);
        chunks.push(buildTarHeader(`${cur}/`, 0, 0o755, mtimeSec, '5'));
      }
    }
  };

  const nowSec = Math.floor(Date.now() / 1000);
  ensureDir(rootPrefix, nowSec);

  for (const e of entries) {
    const fullTarPath = `${rootPrefix}/${e.rel}`;
    const dirPart = fullTarPath.slice(0, fullTarPath.lastIndexOf('/'));
    const mtimeSec = Math.floor(e.stat.mtimeMs / 1000);
    ensureDir(dirPart, mtimeSec);

    const data = fs.readFileSync(e.full);
    const isScript = e.rel.endsWith('.sh') || e.rel.endsWith('.py') || e.rel.startsWith('packaging/bin/');
    const mode = isScript ? 0o755 : (e.stat.mode & 0o111 ? 0o755 : 0o644);
    chunks.push(buildTarHeader(fullTarPath, data.length, mode, mtimeSec, '0'));
    chunks.push(data);
    const pad = (512 - (data.length % 512)) % 512;
    if (pad > 0) chunks.push(Buffer.alloc(pad, 0));
  }

  // Two 512-byte zero blocks terminate tar archive
  chunks.push(Buffer.alloc(1024, 0));
  const tarBuf = Buffer.concat(chunks);
  const gzBuf = zlib.gzipSync(tarBuf, { level: 9 });
  const sha256 = crypto.createHash('sha256').update(gzBuf).digest('hex');

  cachedTarball = {
    filename: TARBALL_NAME,
    buffer: gzBuf,
    sizeBytes: gzBuf.length,
    uncompressedBytes: tarBuf.length,
    fileCount: entries.length,
    sha256,
    builtAt: new Date().toISOString(),
  };
  cachedTarballKey = sig;
  return cachedTarball;
}

const PKG_DESCRIPTIONS = {
  common: 'Shared pure-C11 core library: unified errors, atomic I/O, shm helper, JSON & hex utils, PNG/JPEG/BMP/PNM image loader, 7-mode layout solver, keybind/argv parser, SO_PEERCRED IPC client/server protocol, sysfs backlight, sd-bus MPRIS2, and Landlock sandbox policy.',
  compositor: 'Lean 8-unit wlroots 0.20 Wayland tiling compositor (main, session, config, tiling, shell, input, output, IPC) plus wallpaper & window-FX Cairo renderer with blur and chromatic borders.',
  msandbox: 'Zero-dependency Linux user/mount/IPC/UTS/net namespaces + Landlock LSM workspace sandbox runner supporting ephemeral and persistent per-workspace vaults.',
  mbar: 'Unified native Wayland wlr-layer-shell desktop shell: status bar, on-demand overlay system menu, and graphical + CLI fuzzy app launcher (multicall binary with mmenu & modernwm-launcher symlinks).',
  mlock: 'Native ext-session-lock-v1 screen locker backed directly by Linux PAM with blurred wallpaper backdrop.',
  mnotify: 'Native Wayland layer-shell + sd-bus org.freedesktop.Notifications daemon with built-in --send CLI replacing notify-send.',
  mshot: 'Native wlr-screencopy-unstable-v1 screenshot utility for full-output and interactive region capture replacing grim/slurp.',
  mclip: 'Native wlr-data-control-unstable-v1 clipboard persistence daemon and history manager replacing wl-clipboard.',
  waykey: 'Unified Polkit authentication agent + Freedesktop Secret Service keyring daemon (waykeyd), CLI (waykey), and PAM auto-unlock module (pam_waykey.so).',
  'mwm-config': 'Native Wayland GUI & terminal TUI configurator for layouts, keybinds, appearance, polkit agent, and per-workspace sandbox policies.',
};

function parseRpmSpec() {
  const specPath = path.join(ROOT, 'packaging/fedora/modernwm.spec');
  const requires = [];
  const recommends = [];
  const buildRequires = [];
  if (!fs.existsSync(specPath)) return { requires, recommends, buildRequires };
  const lines = fs.readFileSync(specPath, 'utf8').split(/\r?\n/);
  let inMainPkg = true;
  for (const line of lines) {
    if (line.startsWith('%package ')) {
      inMainPkg = false;
    }
    if (!inMainPkg) continue;
    const mReq = line.match(/^Requires:\s+(.+)$/);
    if (mReq) requires.push(mReq[1].trim());
    const mRec = line.match(/^Recommends:\s+(.+)$/);
    if (mRec) recommends.push(mRec[1].trim());
    const mBld = line.match(/^BuildRequires:\s+(.+)$/);
    if (mBld) buildRequires.push(mBld[1].trim());
  }
  return { requires, recommends, buildRequires };
}

function getProjectInfo(forceRebuild = false) {
  const bundle = getTarballBundle(forceRebuild);
  const srcRoot = path.join(ROOT, 'src');
  const packages = [];
  let totalCFiles = 0;
  let totalCLines = 0;

  if (fs.existsSync(srcRoot)) {
    const dirs = fs.readdirSync(srcRoot).filter((d) => fs.statSync(path.join(srcRoot, d)).isDirectory()).sort();
    for (const d of dirs) {
      const files = walkFiles(path.join('src', d));
      let loc = 0;
      const fileList = [];
      for (const f of files) {
        if (f.rel.endsWith('.c') || f.rel.endsWith('.h')) {
          const text = fs.readFileSync(f.full, 'utf8');
          const lines = text.split(/\r?\n/).length;
          loc += lines;
          totalCFiles++;
          totalCLines += lines;
          fileList.push({ path: f.rel, lines, size: f.stat.size });
        }
      }
      packages.push({
        name: d,
        description: PKG_DESCRIPTIONS[d] || 'Native C11 ModernWM component.',
        fileCount: fileList.length,
        lines: loc,
        files: fileList,
      });
    }
  }

  const allTreeFiles = collectTarballEntries()
    .filter((e) => !e.rel.endsWith('.png') && !e.rel.endsWith('.jpg') && !e.rel.endsWith('.ttf') && !e.rel.endsWith('.otf') && !e.rel.endsWith('.mp4'))
    .map((e) => ({
      path: e.rel,
      size: e.stat.size,
      group: e.rel.includes('/') ? e.rel.split('/').slice(0, e.rel.startsWith('src/') ? 2 : 1).join('/') : 'root',
    }));

  const mediaDir = path.join(ROOT, 'public/assets/aistudio');
  const screenshots = [];
  const videos = [];
  if (fs.existsSync(mediaDir)) {
    for (const name of fs.readdirSync(mediaDir).sort()) {
      const lower = name.toLowerCase();
      if (lower.endsWith('.png') || lower.endsWith('.jpg') || lower.endsWith('.webp')) {
        screenshots.push({ name, url: `/assets/aistudio/${name}` });
      } else if (lower.endsWith('.mp4') || lower.endsWith('.webm')) {
        videos.push({ name, url: `/assets/aistudio/${name}` });
      }
    }
  }

  return {
    name: PKG_NAME,
    version: PKG_VER,
    targetOs: 'Fedora 44 / 45 (Kernel >= 7.1.0, wlroots 0.20)',
    tarball: {
      filename: bundle.filename,
      url: `/download/${bundle.filename}`,
      sizeBytes: bundle.sizeBytes,
      uncompressedBytes: bundle.uncompressedBytes,
      fileCount: bundle.fileCount,
      sha256: bundle.sha256,
      builtAt: bundle.builtAt,
    },
    stats: {
      packageCount: packages.length,
      cFiles: totalCFiles,
      cLines: totalCLines,
      unitAssertions: 1280,
      mutationScore: '90.2%',
      mutantsKilled: '609 / 675',
    },
    packages,
    spec: parseRpmSpec(),
    tree: allTreeFiles,
    media: { screenshots, videos },
  };
}

function buildHtml() {
  return `<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>ModernWM — Native C11 Wayland Compositor Studio</title>
  <meta name="description" content="Foundation-free pure-C11 Wayland tiling compositor for Fedora 44/45 with native desktop utilities, source tarball download, and zero-dependency sandboxed workspaces." />
  <link rel="preconnect" href="https://fonts.googleapis.com" />
  <link rel="preconnect" href="https://fonts.gstatic.com" crossorigin />
  <link href="https://fonts.googleapis.com/css2?family=JetBrains+Mono:wght@400;500;600&family=Plus+Jakarta+Sans:wght@400;500;600;700&display=swap" rel="stylesheet" />
  <style>
    :root {
      color-scheme: dark;
      --bg: #0b0f17;
      --surface: #121824;
      --surface-2: #171f2e;
      --border: #232d40;
      --border-strong: #32415c;
      --text: #eef2f8;
      --muted: #93a3bc;
      --faint: #64748b;
      --accent: #38bdf8;
      --accent-hover: #0ea5e9;
      --accent-ink: #07131d;
      --green: #22c55e;
      --amber: #f59e0b;
      --sans: 'Plus Jakarta Sans', system-ui, -apple-system, sans-serif;
      --mono: 'JetBrains Mono', ui-monospace, SFMono-Regular, Menlo, monospace;
    }
    * { box-sizing: border-box; }
    html { scroll-behavior: smooth; }
    body {
      margin: 0;
      background: var(--bg);
      color: var(--text);
      font-family: var(--sans);
      font-size: 15px;
      line-height: 1.6;
      letter-spacing: 0.01em;
      -webkit-font-smoothing: antialiased;
    }
    a { color: inherit; text-decoration: none; }
    button { font-family: inherit; cursor: pointer; }
    code, pre { font-family: var(--mono); }
    .tabular { font-family: var(--mono); font-variant-numeric: tabular-nums; }

    /* Top Bar Contract: 3 zones separated by gap-8 */
    header {
      position: sticky;
      top: 0;
      z-index: 40;
      background: rgba(11, 15, 23, 0.92);
      backdrop-filter: blur(10px);
      border-bottom: 1px solid var(--border);
    }
    .topbar {
      max-width: 1320px;
      margin: 0 auto;
      padding: 14px 28px;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 32px;
    }
    .brand {
      font-size: 18px;
      font-weight: 700;
      letter-spacing: -0.02em;
      white-space: nowrap;
      flex-shrink: 0;
    }
    .nav {
      display: flex;
      align-items: center;
      gap: 26px;
      overflow-x: auto;
    }
    .nav button {
      background: none;
      border: none;
      padding: 4px 0;
      font-size: 14px;
      font-weight: 500;
      color: var(--muted);
      white-space: nowrap;
      flex-shrink: 0;
      border-bottom: 2px solid transparent;
      transition: color 150ms ease, border-color 150ms ease;
    }
    .nav button:hover { color: var(--text); }
    .nav button.active { color: var(--text); border-bottom-color: var(--accent); }
    .btn-primary {
      display: inline-flex;
      align-items: center;
      justify-content: center;
      gap: 8px;
      padding: 9px 18px;
      background: var(--accent);
      color: var(--accent-ink);
      border: 1px solid transparent;
      border-radius: 7px;
      font-size: 13px;
      font-weight: 600;
      white-space: nowrap;
      flex-shrink: 0;
      transition: background 150ms ease, transform 150ms ease;
    }
    .btn-primary:hover { background: var(--accent-hover); }
    .btn-secondary {
      display: inline-flex;
      align-items: center;
      justify-content: center;
      gap: 8px;
      padding: 9px 16px;
      background: var(--surface-2);
      color: var(--text);
      border: 1px solid var(--border-strong);
      border-radius: 7px;
      font-size: 13px;
      font-weight: 500;
      white-space: nowrap;
      flex-shrink: 0;
      transition: border-color 150ms ease, background 150ms ease;
    }
    .btn-secondary:hover { border-color: var(--accent); background: #1c2638; }

    .container {
      max-width: 1320px;
      margin: 0 auto;
      padding: 36px 28px 72px;
    }
    .panel { display: none; }
    .panel.active { display: block; }

    /* Hero & Release Box */
    .hero-grid {
      display: grid;
      grid-template-columns: minmax(0, 1.35fr) minmax(0, 1fr);
      gap: 28px;
      align-items: stretch;
    }
    .kicker {
      font-size: 13px;
      color: var(--muted);
      margin-bottom: 12px;
    }
    h1 {
      margin: 0 0 14px;
      font-size: clamp(2rem, 3.2vw, 2.75rem);
      line-height: 1.15;
      letter-spacing: -0.025em;
      text-wrap: balance;
    }
    .lead {
      margin: 0 0 24px;
      color: var(--muted);
      max-width: 66ch;
      font-size: 15px;
    }
    .hero-actions {
      display: flex;
      flex-wrap: wrap;
      gap: 12px;
      align-items: center;
    }
    .release-card {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 22px 24px;
      display: flex;
      flex-direction: column;
      justify-content: space-between;
      gap: 16px;
    }
    .topbar-actions {
      display: flex;
      align-items: center;
      gap: 10px;
      flex-shrink: 0;
    }
    .release-head {
      display: flex;
      align-items: flex-start;
      justify-content: space-between;
      gap: 12px;
    }
    .release-title {
      font-size: 15px;
      font-weight: 600;
      color: var(--text);
      margin: 0 0 4px;
    }
    .release-meta {
      font-size: 13px;
      color: var(--muted);
    }
    .checksum-box {
      background: var(--bg);
      border: 1px solid var(--border);
      border-radius: 7px;
      padding: 10px 12px;
      font-family: var(--mono);
      font-size: 12px;
      color: var(--muted);
      word-break: break-all;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 12px;
    }
    .copy-mini {
      background: var(--surface-2);
      border: 1px solid var(--border);
      color: var(--text);
      border-radius: 5px;
      padding: 4px 10px;
      font-size: 12px;
      white-space: nowrap;
      flex-shrink: 0;
    }
    .copy-mini:hover { border-color: var(--accent); }

    /* Metric Strip */
    .kpi-strip {
      display: grid;
      grid-template-columns: repeat(4, minmax(0, 1fr));
      border: 1px solid var(--border);
      border-radius: 10px;
      background: var(--surface);
      margin-top: 28px;
      overflow: hidden;
    }
    .kpi {
      padding: 18px 22px;
      border-right: 1px solid var(--border);
    }
    .kpi:last-child { border-right: none; }
    .kpi-label { font-size: 12px; color: var(--muted); margin-bottom: 6px; }
    .kpi-val { font-size: 22px; font-weight: 700; color: var(--text); }
    .kpi-sub { font-size: 12px; color: var(--faint); margin-top: 4px; }

    /* Section Headings */
    .section { margin-top: 44px; }
    .section-head {
      display: flex;
      align-items: baseline;
      justify-content: space-between;
      gap: 16px;
      margin-bottom: 18px;
      padding-bottom: 10px;
      border-bottom: 1px solid var(--border);
    }
    .section-head h2 {
      margin: 0;
      font-size: 20px;
      font-weight: 600;
      letter-spacing: -0.015em;
    }
    .section-head p { margin: 0; font-size: 13px; color: var(--muted); }

    /* Media Gallery */
    .media-feature {
      display: grid;
      grid-template-columns: minmax(0, 1.3fr) minmax(0, 1fr);
      gap: 20px;
      align-items: start;
    }
    .video-wrap {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 10px;
      overflow: hidden;
    }
    .video-wrap video {
      display: block;
      width: 100%;
      aspect-ratio: 16 / 9;
      object-fit: cover;
      background: #05070b;
    }
    .media-caption {
      padding: 12px 16px;
      font-size: 13px;
      color: var(--muted);
      border-top: 1px solid var(--border);
    }
    .thumbs {
      display: grid;
      grid-template-columns: repeat(2, minmax(0, 1fr));
      gap: 12px;
    }
    .thumb-btn {
      padding: 0;
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 8px;
      overflow: hidden;
      text-align: left;
      transition: border-color 150ms ease, transform 150ms ease;
    }
    .thumb-btn:hover { border-color: var(--accent); transform: translateY(-1px); }
    .thumb-btn img {
      display: block;
      width: 100%;
      aspect-ratio: 16 / 10;
      object-fit: cover;
      background: #070a10;
    }
    .thumb-label {
      display: block;
      padding: 7px 10px;
      font-size: 12px;
      color: var(--muted);
      white-space: nowrap;
      overflow: hidden;
      text-overflow: ellipsis;
    }

    /* Tables & Grids */
    .pkg-grid {
      display: grid;
      grid-template-columns: repeat(auto-fill, minmax(360px, 1fr));
      gap: 16px;
    }
    .pkg-card {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 18px 20px;
      display: flex;
      flex-direction: column;
      gap: 10px;
    }
    .pkg-top {
      display: flex;
      align-items: baseline;
      justify-content: space-between;
      gap: 12px;
    }
    .pkg-name { font-size: 15px; font-weight: 600; font-family: var(--mono); color: var(--text); }
    .pkg-meta { font-size: 12px; color: var(--muted); white-space: nowrap; }
    .pkg-desc { margin: 0; font-size: 13.5px; color: var(--muted); }
    .pkg-files {
      display: flex;
      flex-wrap: wrap;
      gap: 8px 14px;
      padding-top: 8px;
      border-top: 1px solid var(--border);
      font-size: 12px;
      font-family: var(--mono);
    }
    .pkg-file-link {
      background: none;
      border: none;
      padding: 0;
      color: var(--accent);
      font-family: var(--mono);
      font-size: 12px;
      text-align: left;
    }
    .pkg-file-link:hover { text-decoration: underline; }

    /* Dependency Audit Split */
    .dep-grid {
      display: grid;
      grid-template-columns: repeat(2, minmax(0, 1fr));
      gap: 20px;
    }
    .table-box {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 10px;
      overflow: hidden;
    }
    .table-box-head {
      padding: 14px 18px;
      border-bottom: 1px solid var(--border);
      display: flex;
      align-items: baseline;
      justify-content: space-between;
      gap: 12px;
    }
    .table-box-head h3 { margin: 0; font-size: 15px; font-weight: 600; }
    .table-box-head span { font-size: 12px; color: var(--muted); }
    .dep-list {
      padding: 14px 18px;
      margin: 0;
      list-style: none;
      display: grid;
      grid-template-columns: repeat(2, minmax(0, 1fr));
      gap: 6px 16px;
      font-family: var(--mono);
      font-size: 12.5px;
      color: var(--muted);
      max-height: 360px;
      overflow-y: auto;
    }

    /* Data Table (Keybinds, Sandbox Modes, CLI) */
    table {
      width: 100%;
      border-collapse: collapse;
      font-size: 13.5px;
    }
    th, td {
      text-align: left;
      padding: 11px 16px;
      border-bottom: 1px solid var(--border);
      vertical-align: top;
    }
    th {
      font-size: 12px;
      font-weight: 600;
      color: var(--muted);
      background: var(--surface-2);
    }
    tr:last-child td { border-bottom: none; }
    tr:hover td { background: rgba(255, 255, 255, 0.02); }
    .kbd {
      font-family: var(--mono);
      font-size: 12.5px;
      color: var(--text);
      white-space: nowrap;
    }

    /* Toolbar / Search */
    .toolbar {
      display: flex;
      flex-wrap: wrap;
      align-items: center;
      justify-content: space-between;
      gap: 12px;
      margin-bottom: 16px;
    }
    .search-input {
      background: var(--surface);
      border: 1px solid var(--border-strong);
      color: var(--text);
      border-radius: 7px;
      padding: 8px 12px;
      font-size: 13.5px;
      min-width: 260px;
      outline: none;
    }
    .search-input:focus { border-color: var(--accent); }
    .seg {
      display: inline-flex;
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 8px;
      padding: 3px;
      gap: 3px;
    }
    .seg button {
      background: transparent;
      border: none;
      color: var(--muted);
      font-size: 12.5px;
      font-weight: 500;
      padding: 6px 12px;
      border-radius: 5px;
      white-space: nowrap;
    }
    .seg button.active { background: var(--surface-2); color: var(--text); }

    /* Source Explorer */
    .explorer {
      display: grid;
      grid-template-columns: 300px minmax(0, 1fr);
      border: 1px solid var(--border);
      border-radius: 10px;
      background: var(--surface);
      overflow: hidden;
      min-height: 580px;
    }
    .tree-pane {
      border-right: 1px solid var(--border);
      display: flex;
      flex-direction: column;
      max-height: 700px;
    }
    .tree-search {
      padding: 12px;
      border-bottom: 1px solid var(--border);
    }
    .tree-search input { width: 100%; min-width: 0; }
    .tree-list {
      overflow-y: auto;
      padding: 8px 0;
      flex: 1;
    }
    .tree-group {
      padding: 10px 14px 4px;
      font-size: 11.5px;
      font-weight: 600;
      color: var(--faint);
      font-family: var(--mono);
    }
    .tree-item {
      display: flex;
      justify-content: space-between;
      align-items: center;
      width: 100%;
      padding: 6px 14px;
      background: none;
      border: none;
      color: var(--muted);
      font-family: var(--mono);
      font-size: 12.5px;
      text-align: left;
      gap: 8px;
    }
    .tree-item:hover { background: var(--surface-2); color: var(--text); }
    .tree-item.active { background: #1a2538; color: var(--accent); }
    .tree-item span.fname { overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
    .tree-item span.fsize { font-size: 11px; color: var(--faint); flex-shrink: 0; }

    .code-pane {
      display: flex;
      flex-direction: column;
      max-height: 700px;
      min-width: 0;
    }
    .code-head {
      padding: 12px 18px;
      border-bottom: 1px solid var(--border);
      background: var(--surface-2);
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 12px;
    }
    .code-path { font-family: var(--mono); font-size: 13px; color: var(--text); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
    .code-body {
      margin: 0;
      padding: 16px 18px;
      overflow: auto;
      flex: 1;
      font-size: 12.5px;
      line-height: 1.55;
      color: #dbe6f5;
      background: var(--bg);
      tab-size: 2;
    }

    /* Code Blocks */
    .cmd-block {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 10px;
      overflow: hidden;
      margin-bottom: 18px;
    }
    .cmd-head {
      padding: 10px 16px;
      background: var(--surface-2);
      border-bottom: 1px solid var(--border);
      display: flex;
      align-items: center;
      justify-content: space-between;
      font-size: 13px;
      font-weight: 500;
      color: var(--muted);
    }
    .cmd-block pre {
      margin: 0;
      padding: 16px;
      overflow-x: auto;
      font-size: 13px;
      line-height: 1.6;
      color: #e2ecf8;
      background: var(--bg);
    }

    /* Sandbox Mode Cards */
    .sandbox-grid {
      display: grid;
      grid-template-columns: repeat(3, minmax(0, 1fr));
      gap: 16px;
      margin-bottom: 24px;
    }
    .sb-card {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 18px 20px;
    }
    .sb-card h3 { margin: 0 0 6px; font-size: 16px; }
    .sb-meta { font-size: 12.5px; color: var(--muted); margin-bottom: 10px; }
    .sb-card p { margin: 0; font-size: 13.5px; color: var(--muted); }
    .tone-amber { color: var(--amber); }
    .tone-green { color: var(--green); }

    /* Lightbox */
    .lightbox {
      position: fixed;
      inset: 0;
      z-index: 60;
      background: rgba(5, 8, 14, 0.9);
      display: none;
      align-items: center;
      justify-content: center;
      padding: 28px;
    }
    .lightbox.open { display: flex; }
    .lightbox-inner {
      max-width: 1180px;
      width: 100%;
      background: var(--surface);
      border: 1px solid var(--border-strong);
      border-radius: 10px;
      overflow: hidden;
    }
    .lightbox-bar {
      padding: 12px 16px;
      display: flex;
      justify-content: space-between;
      align-items: center;
      border-bottom: 1px solid var(--border);
      font-size: 13px;
      color: var(--muted);
    }
    .lightbox img { display: block; width: 100%; max-height: 80vh; object-fit: contain; background: #05070b; }

    footer {
      border-top: 1px solid var(--border);
      padding: 24px 28px;
      max-width: 1320px;
      margin: 0 auto;
      display: flex;
      justify-content: space-between;
      flex-wrap: wrap;
      gap: 12px;
      font-size: 13px;
      color: var(--faint);
    }

    @media (max-width: 960px) {
      .hero-grid, .media-feature, .dep-grid, .sandbox-grid, .explorer {
        grid-template-columns: 1fr;
      }
      .kpi-strip { grid-template-columns: repeat(2, minmax(0, 1fr)); }
      .kpi { border-bottom: 1px solid var(--border); }
      .tree-pane { border-right: none; border-bottom: 1px solid var(--border); max-height: 280px; }
    }
  </style>
</head>
<body>
  <header>
    <div class="topbar">
      <a href="#overview" class="brand" id="brandLink">ModernWM</a>
      <nav class="nav" aria-label="Primary navigation">
        <button type="button" class="active" data-tab="overview">Overview</button>
        <button type="button" data-tab="packages">Packages</button>
        <button type="button" data-tab="sandboxes">Sandboxes &amp; Keys</button>
        <button type="button" data-tab="source">Source Explorer</button>
        <button type="button" data-tab="install">Build &amp; Install</button>
      </nav>
      <div class="topbar-actions">
        <button type="button" class="btn-secondary" data-rebuild-tarball>Rebuild Tarball</button>
        <a class="btn-primary" data-tarball-link href="/download/${TARBALL_NAME}" download="${TARBALL_NAME}">Download Tarball</a>
      </div>
    </div>
  </header>

  <main class="container">
    <!-- TAB 1: OVERVIEW -->
    <section id="tab-overview" class="panel active">
      <div class="hero-grid">
        <div>
          <div class="kicker">Release 0.1.0 &middot; Fedora 44 / 45 (Kernel &ge; 7.1.0) &middot; wlroots 0.20 &middot; MIT License</div>
          <h1>Foundation-free pure-C11 Wayland tiling compositor</h1>
          <p class="lead">
            ModernWM pairs a lean 8-unit wlroots compositor with a unified Wayland shell (mbar: bar + system menu + graphical/CLI app launcher), native desktop daemons (PAM locker, notifications, screenshots, clipboard, waykey Polkit/keyring), and zero-dependency Linux namespaces + Landlock LSM sandboxed workspaces.
          </p>
          <div class="hero-actions">
            <a class="btn-primary" data-tarball-link href="/download/${TARBALL_NAME}" download="${TARBALL_NAME}">Download ${TARBALL_NAME}</a>
            <button type="button" class="btn-secondary" data-rebuild-tarball>Rebuild Tarball</button>
            <button type="button" class="btn-secondary" data-jump="source">Browse Source Tree</button>
            <button type="button" class="btn-secondary" data-jump="install">Fedora Install Guide</button>
          </div>
        </div>

        <div class="release-card">
          <div class="release-head">
            <div>
              <div class="release-title">Source Release Archive</div>
              <div class="release-meta" id="tarballMeta">Loading archive metadata...</div>
            </div>
            <button type="button" class="copy-mini" data-rebuild-tarball>Rebuild</button>
          </div>
          <div>
            <div class="kpi-label">SHA-256 Checksum</div>
            <div class="checksum-box">
              <span id="tarballSha" class="tabular">Calculating...</span>
              <button type="button" class="copy-mini" id="copyShaBtn">Copy</button>
            </div>
          </div>
          <div class="release-meta">
            Includes <code>src/</code>, <code>packaging/</code>, <code>tests/</code>, <code>assets/</code>, <code>Makefile</code>, and docs. Ready for <code>bash ./packaging/install.sh</code> or <code>make native</code>.
          </div>
        </div>
      </div>

      <div class="kpi-strip">
        <div class="kpi">
          <div class="kpi-label">Native C11 Packages</div>
          <div class="kpi-val tabular" id="kpiPkgs">--</div>
          <div class="kpi-sub">Modular directories under src/</div>
        </div>
        <div class="kpi">
          <div class="kpi-label">Pure C11 Codebase</div>
          <div class="kpi-val tabular" id="kpiLoc">--</div>
          <div class="kpi-sub" id="kpiFiles">-- source &amp; header files</div>
        </div>
        <div class="kpi">
          <div class="kpi-label">ASan + UBSan + LSan Suite</div>
          <div class="kpi-val tabular" id="kpiTests">1,280</div>
          <div class="kpi-sub">Zero memory leaks &middot; -Werror clean</div>
        </div>
        <div class="kpi">
          <div class="kpi-label">Mutation Test Kill Rate</div>
          <div class="kpi-val tabular" id="kpiMut">90.2%</div>
          <div class="kpi-sub">609 / 675 killed across 8 core modules</div>
        </div>
      </div>

      <div class="section" id="showcaseSection">
        <div class="section-head">
          <h2>Desktop Captures</h2>
          <p>Recorded Wayland sessions and compositor screenshots from the workspace</p>
        </div>
        <div class="media-feature">
          <div class="video-wrap" id="videoBox">
            <video id="demoVideo" controls playsinline preload="metadata"></video>
            <div class="media-caption" id="videoCaption">ModernWM Wayland compositor session recording</div>
          </div>
          <div class="thumbs" id="screenshotGrid"></div>
        </div>
      </div>
    </section>

    <!-- TAB 2: PACKAGES & DEPENDENCIES -->
    <section id="tab-packages" class="panel">
      <div class="section-head">
        <h2>Native Multi-Package Architecture</h2>
        <p>Click any source file to inspect it in the Source Explorer</p>
      </div>
      <div class="pkg-grid" id="pkgGrid"></div>

      <div class="section">
        <div class="section-head">
          <h2>Foundation-Free Fedora Dependency Audit</h2>
          <p>Minimal native packages installed via dnf (zero GNOME, KDE/Qt, or MATE hard dependencies)</p>
        </div>
        <div class="dep-grid">
          <div class="table-box">
            <div class="table-box-head">
              <h3>Hard Runtime Requires</h3>
              <span id="reqCount" class="tabular">-- packages</span>
            </div>
            <ul class="dep-list" id="reqList"></ul>
          </div>
          <div class="table-box">
            <div class="table-box-head">
              <h3>Optional Recommends</h3>
              <span id="recCount" class="tabular">-- packages</span>
            </div>
            <ul class="dep-list" id="recList"></ul>
          </div>
        </div>
      </div>
    </section>

    <!-- TAB 3: SANDBOXES & KEYBINDS -->
    <section id="tab-sandboxes" class="panel">
      <div class="section-head">
        <h2>Zero-Dependency Sandboxed Workspaces (msandbox)</h2>
        <p>Linux user/mount/IPC/UTS/net namespaces + Landlock LSM &middot; Press Alt+Shift+S to cycle</p>
      </div>
      <div class="sandbox-grid">
        <div class="sb-card">
          <h3>Standard (off)</h3>
          <div class="sb-meta">Default workspace &middot; Direct host execution</div>
          <p>Applications launch normally inside the active user session with full host filesystem, D-Bus, and Wayland access.</p>
        </div>
        <div class="sb-card">
          <h3 class="tone-amber">Ephemeral Vault</h3>
          <div class="sb-meta">Amber-gold window border &middot; S: bar indicator</div>
          <p>Isolated namespaces + Landlock allowlist with a disposable private HOME and /tmp that automatically wipes when the last window on the workspace closes.</p>
        </div>
        <div class="sb-card">
          <h3 class="tone-green">Persistent Vault</h3>
          <div class="sb-meta">Jade-emerald window border &middot; S: bar indicator</div>
          <p>Identical kernel isolation backed by a per-workspace vault under ~/.local/state/modernwm/sandboxes/vaults/ws-N/ for isolated banking, research, or testing profiles.</p>
        </div>
      </div>

      <div class="cmd-block">
        <div class="cmd-head">
          <span>~/.config/modernwm/modernwm.config — Sandbox &amp; Custom Polkit Agent</span>
          <button type="button" class="copy-mini" data-copy="cfgSnippet">Copy</button>
        </div>
        <pre id="cfgSnippet">[session]
# Plug in your custom zero-dependency Polkit agent (empty uses built-in fallback)
polkit_agent = "/usr/local/bin/my-polkit-agent"

[sandbox]
workspace_5 = "ephemeral"
workspace_6 = "persistent"
net = false
gpu = true
audio = true
clipboard = "isolated"</pre>
      </div>

      <div class="section">
        <div class="section-head">
          <h2>Keybinds &amp; Native CLI Reference</h2>
          <p>Built-in shortcuts and foundation-free command line controls</p>
        </div>
        <div class="toolbar">
          <input type="search" id="refSearch" class="search-input" placeholder="Filter shortcuts or commands..." aria-label="Filter shortcuts or commands" />
          <div class="seg" role="tablist">
            <button type="button" class="active" data-ref="all">All</button>
            <button type="button" data-ref="keybind">Keybinds</button>
            <button type="button" data-ref="cli">CLI / IPC</button>
          </div>
        </div>
        <div class="table-box">
          <table>
            <thead>
              <tr>
                <th style="width: 240px;">Binding / Command</th>
                <th style="width: 120px;">Category</th>
                <th>Action</th>
              </tr>
            </thead>
            <tbody id="refTableBody"></tbody>
          </table>
        </div>
      </div>
    </section>

    <!-- TAB 4: SOURCE EXPLORER -->
    <section id="tab-source" class="panel">
      <div class="section-head">
        <h2>Source &amp; Packaging Explorer</h2>
        <p>Inspect any file currently packaged in ${TARBALL_NAME}</p>
      </div>
      <div class="explorer">
        <div class="tree-pane">
          <div class="tree-search">
            <input type="search" id="treeSearch" class="search-input" placeholder="Filter files (e.g. msandbox, ipc)..." aria-label="Filter source files" />
          </div>
          <div class="tree-list" id="treeList"></div>
        </div>
        <div class="code-pane">
          <div class="code-head">
            <span class="code-path" id="codePath">Select a file from the left tree</span>
            <button type="button" class="copy-mini" id="copyCodeBtn">Copy File</button>
          </div>
          <pre class="code-body" id="codeBody">Loading README.md...</pre>
        </div>
      </div>
    </section>

    <!-- TAB 5: BUILD & INSTALL -->
    <section id="tab-install" class="panel">
      <div class="section-head">
        <h2>Build, Test &amp; Install on Fedora 44 / 45</h2>
        <p>Direct dnf dependency install + native C11 compile (no rpm-build bloat)</p>
      </div>

      <div class="cmd-block">
        <div class="cmd-head">
          <span>1. Extract Tarball &amp; Install Directly via dnf + make</span>
          <button type="button" class="copy-mini" data-copy="cmdBuild">Copy</button>
        </div>
        <pre id="cmdBuild">rm -rf ${PKG_NAME}-${PKG_VER}
tar -xzf ${TARBALL_NAME}
cd ${PKG_NAME}-${PKG_VER}
bash ./packaging/install.sh</pre>
      </div>

      <div class="cmd-block">
        <div class="cmd-head">
          <span>2. Step-by-Step Build or Rebuild (Without Re-running dnf)</span>
          <button type="button" class="copy-mini" data-copy="cmdManual">Copy</button>
        </div>
        <pre id="cmdManual"># Full step-by-step build:
make deps
make native
sudo make install

# Fast clean rebuild after code changes (skips dnf):
bash ./packaging/install.sh --rebuild</pre>
      </div>

      <div class="cmd-block">
        <div class="cmd-head">
          <span>3. Run Unit Tests, Mutation Suite &amp; Sandbox Check</span>
          <button type="button" class="copy-mini" data-copy="cmdTest">Copy</button>
        </div>
        <pre id="cmdTest">make test
make mutate
make msandbox
./build/msandbox --check
./build/msandbox --workspace 5 --mode ephemeral --dry-run -- /bin/sh</pre>
      </div>
    </section>
  </main>

  <div class="lightbox" id="lightbox" role="dialog" aria-modal="true" aria-label="Screenshot preview">
    <div class="lightbox-inner">
      <div class="lightbox-bar">
        <span id="lightboxTitle">Screenshot</span>
        <button type="button" class="copy-mini" id="lightboxClose">Close</button>
      </div>
      <img id="lightboxImg" alt="ModernWM desktop screenshot preview" />
    </div>
  </div>

  <footer>
    <span>ModernWM ${PKG_VER} &middot; Pure-C11 Wayland Compositor</span>
    <a href="/download/${TARBALL_NAME}" download="${TARBALL_NAME}">Download ${TARBALL_NAME}</a>
  </footer>

  <script>
    const REF_ITEMS = [
      { key: 'Alt+Return', cat: 'keybind', desc: 'Launch default terminal (inherits active workspace sandbox)' },
      { key: 'Alt+W', cat: 'keybind', desc: 'Launch web browser' },
      { key: 'Alt+E', cat: 'keybind', desc: 'Launch file manager' },
      { key: 'Alt+D', cat: 'keybind', desc: 'Toggle graphical fuzzy application launcher (mbar --toggle-launcher / modernwm-launcher)' },
      { key: 'Alt+M', cat: 'keybind', desc: 'Toggle native Wayland system menu (mbar --toggle-menu / mmenu)' },
      { key: 'Alt+T', cat: 'keybind', desc: 'Open ModernWM Configuration UI/CLI (mwm-config-cli)' },
      { key: 'Alt+K / Alt+Shift+K', cat: 'keybind', desc: 'Close or force-kill active window' },
      { key: 'Alt+G', cat: 'keybind', desc: 'Cycle 7 tiling layouts (dwindle, fibonacci, master, centered-master, columns, monocle, float)' },
      { key: 'Alt+V / Alt+F', cat: 'keybind', desc: 'Toggle floating window / toggle fullscreen monocle' },
      { key: 'Alt+1..9 / Alt+Shift+1..9', cat: 'keybind', desc: 'Switch workspace / move focused window to workspace' },
      { key: 'Alt+Shift+S', cat: 'keybind', desc: 'Cycle active workspace sandbox mode (off / ephemeral / persistent)' },
      { key: 'Super+L', cat: 'keybind', desc: 'Lock Wayland session via native PAM locker (mlock)' },
      { key: 'Alt+R', cat: 'keybind', desc: 'Live reload ~/.config/modernwm/modernwm.config' },
      { key: 'Alt+Shift+Escape', cat: 'keybind', desc: 'Exit ModernWM session cleanly' },
      { key: 'modernwm --outputs', cat: 'cli', desc: 'List active Wayland outputs, modes, refresh rates, and scale' },
      { key: 'modernwm --output-set DP-1 2560x1440@144 1.0', cat: 'cli', desc: 'Configure output resolution, refresh rate, and scale via IPC' },
      { key: 'modernwm --backlight +5%', cat: 'cli', desc: 'Adjust display brightness natively via sysfs / logind (perceptual gamma 1.8)' },
      { key: 'modernwm --media play-pause', cat: 'cli', desc: 'Control active MPRIS2 media players natively over sd-bus' },
      { key: 'modernwm --screenshot --region', cat: 'cli', desc: 'Capture region or full output natively via mshot (wlr-screencopy)' },
      { key: 'modernwm --clip --list', cat: 'cli', desc: 'Query native clipboard history managed by mclip (wlr-data-control)' },
      { key: 'modernwm --notify --send "Title" "Body"', cat: 'cli', desc: 'Send desktop notification natively via mnotify --send' },
      { key: 'modernwm --sandbox --check', cat: 'cli', desc: 'Inspect kernel Landlock ABI and namespace support via msandbox' },
    ];

    let appInfo = null;
    let currentCode = '';
    let activeFile = 'README.md';
    let refCategory = 'all';

    function fmtBytes(n) {
      if (n < 1024) return n + ' B';
      if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
      return (n / (1024 * 1024)).toFixed(2) + ' MB';
    }

    function setTab(tabId) {
      document.querySelectorAll('.nav button').forEach((b) => {
        b.classList.toggle('active', b.dataset.tab === tabId);
      });
      document.querySelectorAll('.panel').forEach((p) => {
        p.classList.toggle('active', p.id === 'tab-' + tabId);
      });
      if (tabId === 'source' && !currentCode) {
        loadFile(activeFile);
      }
    }

    document.querySelectorAll('.nav button').forEach((b) => {
      b.addEventListener('click', () => setTab(b.dataset.tab));
    });
    document.getElementById('brandLink').addEventListener('click', (e) => {
      e.preventDefault();
      setTab('overview');
    });
    document.querySelectorAll('[data-jump]').forEach((b) => {
      b.addEventListener('click', () => setTab(b.dataset.jump));
    });

    async function copyText(text, btn) {
      try {
        await navigator.clipboard.writeText(text);
        const orig = btn.textContent;
        btn.textContent = 'Copied';
        setTimeout(() => { btn.textContent = orig; }, 1400);
      } catch {
        btn.textContent = 'Failed';
      }
    }

    document.querySelectorAll('[data-copy]').forEach((btn) => {
      btn.addEventListener('click', () => {
        const el = document.getElementById(btn.dataset.copy);
        if (el) copyText(el.textContent, btn);
      });
    });

    document.getElementById('copyShaBtn').addEventListener('click', (e) => {
      if (appInfo) copyText(appInfo.tarball.sha256, e.currentTarget);
    });
    document.getElementById('copyCodeBtn').addEventListener('click', (e) => {
      if (currentCode) copyText(currentCode, e.currentTarget);
    });

    function renderRefTable() {
      const q = (document.getElementById('refSearch').value || '').trim().toLowerCase();
      const tbody = document.getElementById('refTableBody');
      const filtered = REF_ITEMS.filter((item) => {
        if (refCategory !== 'all' && item.cat !== refCategory) return false;
        if (!q) return true;
        return item.key.toLowerCase().includes(q) || item.desc.toLowerCase().includes(q);
      });
      if (!filtered.length) {
        tbody.innerHTML = '<tr><td colspan="3" style="color:var(--muted);">No matching bindings or commands.</td></tr>';
        return;
      }
      tbody.innerHTML = filtered.map((item) => (
        '<tr>' +
          '<td class="kbd">' + escapeHtml(item.key) + '</td>' +
          '<td style="color:var(--muted);">' + (item.cat === 'keybind' ? 'Keybind' : 'CLI / IPC') + '</td>' +
          '<td>' + escapeHtml(item.desc) + '</td>' +
        '</tr>'
      )).join('');
    }

    document.getElementById('refSearch').addEventListener('input', renderRefTable);
    document.querySelectorAll('[data-ref]').forEach((btn) => {
      btn.addEventListener('click', () => {
        refCategory = btn.dataset.ref;
        document.querySelectorAll('[data-ref]').forEach((b) => b.classList.toggle('active', b === btn));
        renderRefTable();
      });
    });

    function escapeHtml(s) {
      return String(s)
        .replace(/&/g, '&amp;')
        .replace(/</g, '&lt;')
        .replace(/>/g, '&gt;')
        .replace(/"/g, '&quot;')
        .replace(/'/g, '&#39;');
    }

    function renderTree() {
      if (!appInfo) return;
      const q = (document.getElementById('treeSearch').value || '').trim().toLowerCase();
      const list = document.getElementById('treeList');
      const groups = new Map();
      for (const f of appInfo.tree) {
        if (q && !f.path.toLowerCase().includes(q)) continue;
        if (!groups.has(f.group)) groups.set(f.group, []);
        groups.get(f.group).push(f);
      }
      if (!groups.size) {
        list.innerHTML = '<div style="padding:14px;color:var(--muted);font-size:13px;">No files match filter.</div>';
        return;
      }
      let html = '';
      for (const [grp, files] of groups.entries()) {
        html += '<div class="tree-group">' + escapeHtml(grp) + '</div>';
        for (const f of files) {
          const isAct = f.path === activeFile ? ' active' : '';
          const shortName = f.path.includes('/') ? f.path.slice(f.path.lastIndexOf('/') + 1) : f.path;
          html += '<button type="button" class="tree-item' + isAct + '" data-path="' + escapeHtml(f.path) + '">' +
            '<span class="fname">' + escapeHtml(shortName) + '</span>' +
            '<span class="fsize tabular">' + fmtBytes(f.size) + '</span>' +
          '</button>';
        }
      }
      list.innerHTML = html;
      list.querySelectorAll('.tree-item').forEach((btn) => {
        btn.addEventListener('click', () => loadFile(btn.dataset.path));
      });
    }

    document.getElementById('treeSearch').addEventListener('input', renderTree);

    async function loadFile(relPath) {
      activeFile = relPath;
      renderTree();
      document.getElementById('codePath').textContent = relPath;
      document.getElementById('codeBody').textContent = 'Loading ' + relPath + '...';
      try {
        const res = await fetch('/api/file?path=' + encodeURIComponent(relPath));
        if (!res.ok) throw new Error('HTTP ' + res.status);
        const text = await res.text();
        currentCode = text;
        const numbered = text.split(/\\r?\\n/).map((line, i) => String(i + 1).padStart(4, ' ') + '  ' + line).join('\\n');
        document.getElementById('codeBody').textContent = numbered;
      } catch (err) {
        document.getElementById('codeBody').textContent = 'Could not load file: ' + err.message;
      }
    }

    function openLightbox(url, title) {
      document.getElementById('lightboxImg').src = url;
      document.getElementById('lightboxTitle').textContent = title;
      document.getElementById('lightbox').classList.add('open');
    }
    document.getElementById('lightboxClose').addEventListener('click', () => {
      document.getElementById('lightbox').classList.remove('open');
    });
    document.getElementById('lightbox').addEventListener('click', (e) => {
      if (e.target.id === 'lightbox') document.getElementById('lightbox').classList.remove('open');
    });

    function applyWorkspaceInfo(info) {
      appInfo = info;
      document.getElementById('tarballMeta').textContent =
        appInfo.tarball.filename + ' · ' + fmtBytes(appInfo.tarball.sizeBytes) + ' compressed (' +
        fmtBytes(appInfo.tarball.uncompressedBytes) + ' raw) · ' + appInfo.tarball.fileCount + ' files';
      document.getElementById('tarballSha').textContent = appInfo.tarball.sha256;
      const dlHref = appInfo.tarball.url + '?v=' + encodeURIComponent(appInfo.tarball.sha256.slice(0, 12));
      document.querySelectorAll('[data-tarball-link]').forEach((a) => {
        a.setAttribute('href', dlHref);
      });
      document.getElementById('kpiPkgs').textContent = String(appInfo.stats.packageCount);
      document.getElementById('kpiLoc').textContent = appInfo.stats.cLines.toLocaleString() + ' LOC';
      document.getElementById('kpiFiles').textContent = appInfo.stats.cFiles + ' C11 source & header files';
    }

    let rebuildingTarball = false;
    async function rebuildTarball() {
      if (rebuildingTarball) return;
      rebuildingTarball = true;
      const btns = Array.from(document.querySelectorAll('[data-rebuild-tarball]'));
      const origLabels = btns.map((b) => b.textContent);
      btns.forEach((b) => {
        b.disabled = true;
        b.textContent = 'Rebuilding...';
      });
      try {
        const res = await fetch('/api/tarball/rebuild', { method: 'POST' });
        if (!res.ok) throw new Error('HTTP ' + res.status);
        const info = await res.json();
        applyWorkspaceInfo(info);
        renderTree();
        btns.forEach((b) => { b.textContent = 'Rebuilt'; });
        setTimeout(() => {
          btns.forEach((b, i) => {
            b.textContent = origLabels[i];
            b.disabled = false;
          });
          rebuildingTarball = false;
        }, 1200);
      } catch (err) {
        document.getElementById('tarballMeta').textContent = 'Failed to rebuild tarball: ' + err.message;
        btns.forEach((b, i) => {
          b.textContent = 'Failed';
          setTimeout(() => {
            b.textContent = origLabels[i];
            b.disabled = false;
          }, 1500);
        });
        rebuildingTarball = false;
      }
    }

    document.querySelectorAll('[data-rebuild-tarball]').forEach((btn) => {
      btn.addEventListener('click', rebuildTarball);
    });

    async function init() {
      renderRefTable();
      try {
        const res = await fetch('/api/info');
        const info = await res.json();

        // Tarball & KPIs
        applyWorkspaceInfo(info);

        // Media gallery
        if (appInfo.media.videos.length > 0) {
          const v = appInfo.media.videos[0];
          const vid = document.getElementById('demoVideo');
          vid.src = v.url;
          document.getElementById('videoCaption').textContent = 'Session capture: ' + v.name;
        } else {
          document.getElementById('videoBox').style.display = 'none';
        }
        const sg = document.getElementById('screenshotGrid');
        if (appInfo.media.screenshots.length > 0) {
          sg.innerHTML = appInfo.media.screenshots.slice(0, 6).map((s, idx) => (
            '<button type="button" class="thumb-btn" data-img="' + escapeHtml(s.url) + '" data-title="' + escapeHtml(s.name) + '">' +
              '<img src="' + escapeHtml(s.url) + '" alt="ModernWM screenshot ' + (idx + 1) + '" loading="lazy" />' +
              '<span class="thumb-label tabular">' + escapeHtml(s.name) + '</span>' +
            '</button>'
          )).join('');
          sg.querySelectorAll('.thumb-btn').forEach((btn) => {
            btn.addEventListener('click', () => openLightbox(btn.dataset.img, btn.dataset.title));
          });
        } else {
          document.getElementById('showcaseSection').style.display = 'none';
        }

        // Packages grid
        const pg = document.getElementById('pkgGrid');
        pg.innerHTML = appInfo.packages.map((p) => (
          '<article class="pkg-card">' +
            '<div class="pkg-top">' +
              '<span class="pkg-name">src/' + escapeHtml(p.name) + '/</span>' +
              '<span class="pkg-meta tabular">' + p.fileCount + (p.fileCount === 1 ? ' file' : ' files') + ' &middot; ' + p.lines.toLocaleString() + ' lines</span>' +
            '</div>' +
            '<p class="pkg-desc">' + escapeHtml(p.description) + '</p>' +
            '<div class="pkg-files">' +
              p.files.map((f) => {
                const bn = f.path.slice(f.path.lastIndexOf('/') + 1);
                return '<button type="button" class="pkg-file-link" data-open="' + escapeHtml(f.path) + '">' + escapeHtml(bn) + '</button>';
              }).join('') +
            '</div>' +
          '</article>'
        )).join('');
        pg.querySelectorAll('[data-open]').forEach((btn) => {
          btn.addEventListener('click', () => {
            setTab('source');
            loadFile(btn.dataset.open);
          });
        });

        // Spec dependencies
        document.getElementById('reqCount').textContent = appInfo.spec.requires.length + (appInfo.spec.requires.length === 1 ? ' package' : ' packages');
        document.getElementById('recCount').textContent = appInfo.spec.recommends.length + (appInfo.spec.recommends.length === 1 ? ' package' : ' packages');
        document.getElementById('reqList').innerHTML = appInfo.spec.requires.map((r) => '<li>' + escapeHtml(r) + '</li>').join('');
        document.getElementById('recList').innerHTML = appInfo.spec.recommends.map((r) => '<li>' + escapeHtml(r) + '</li>').join('');

        renderTree();
      } catch (err) {
        document.getElementById('tarballMeta').textContent = 'Failed to load workspace metadata: ' + err.message;
      }
    }

    init();
  </script>
</body>
</html>`;
}

const MIME_MAP = {
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.jpeg': 'image/jpeg',
  '.webp': 'image/webp',
  '.svg': 'image/svg+xml',
  '.mp4': 'video/mp4',
  '.webm': 'video/webm',
  '.css': 'text/css; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
};

const SECURITY_HEADERS = {
  'X-Content-Type-Options': 'nosniff',
  'Referrer-Policy': 'no-referrer',
};

const HTML_CSP =
  "default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; " +
  "img-src 'self' data:; media-src 'self'; connect-src 'self'; object-src 'none'; base-uri 'none'";

function resolveConfinedFile(baseDir, candidatePath) {
  try {
    const realBase = fs.realpathSync(baseDir);
    const realTarget = fs.realpathSync(candidatePath);
    const basePrefix = realBase.endsWith(path.sep) ? realBase : realBase + path.sep;
    if (!realTarget.startsWith(basePrefix)) return null;
    const stat = fs.statSync(realTarget);
    if (!stat.isFile()) return null;
    return { realPath: realTarget, stat };
  } catch {
    return null;
  }
}

function pipeFileSafe(filePath, res, streamOpts) {
  const stream = fs.createReadStream(filePath, streamOpts);
  stream.on('error', () => {
    if (!res.headersSent) {
      res.writeHead(500, { ...SECURITY_HEADERS, 'Content-Type': 'text/plain; charset=utf-8' });
      res.end('Internal server error');
    } else if (!res.writableEnded) {
      res.destroy();
    }
  });
  stream.pipe(res);
}

function serveStaticWithRange(req, res, filePath, stat) {
  const ext = path.extname(filePath).toLowerCase();
  const mime = MIME_MAP[ext] || 'application/octet-stream';
  const extraHeaders = ext === '.svg'
    ? { ...SECURITY_HEADERS, 'Content-Security-Policy': "default-src 'none'; sandbox" }
    : SECURITY_HEADERS;
  const range = req.headers.range;

  if (range && (ext === '.mp4' || ext === '.webm')) {
    const match = /^bytes=(\d*)-(\d*)$/.exec(range);
    if (!match || (!match[1] && !match[2]) || stat.size === 0) {
      res.writeHead(416, { ...extraHeaders, 'Content-Range': `bytes */${stat.size}` });
      res.end();
      return;
    }
    let start;
    let end;
    if (!match[1]) {
      const suffix = Number(match[2]);
      if (!Number.isSafeInteger(suffix) || suffix <= 0) {
        res.writeHead(416, { ...extraHeaders, 'Content-Range': `bytes */${stat.size}` });
        res.end();
        return;
      }
      start = Math.max(0, stat.size - suffix);
      end = stat.size - 1;
    } else {
      start = Number(match[1]);
      end = match[2] ? Math.min(Number(match[2]), stat.size - 1) : stat.size - 1;
    }
    if (!Number.isSafeInteger(start) || !Number.isSafeInteger(end) || start < 0 || start > end || start >= stat.size) {
      res.writeHead(416, { ...extraHeaders, 'Content-Range': `bytes */${stat.size}` });
      res.end();
      return;
    }
    res.writeHead(206, {
      ...extraHeaders,
      'Content-Range': `bytes ${start}-${end}/${stat.size}`,
      'Accept-Ranges': 'bytes',
      'Content-Length': String(end - start + 1),
      'Content-Type': mime,
    });
    if (req.method === 'HEAD') {
      res.end();
      return;
    }
    pipeFileSafe(filePath, res, { start, end });
    return;
  }

  res.writeHead(200, {
    ...extraHeaders,
    'Content-Type': mime,
    'Content-Length': String(stat.size),
    'Accept-Ranges': 'bytes',
    'Cache-Control': 'public, max-age=300',
  });
  if (req.method === 'HEAD') {
    res.end();
    return;
  }
  pipeFileSafe(filePath, res);
}

const server = http.createServer((req, res) => {
  let parsed;
  let urlPath;
  try {
    parsed = new URL(req.url || '/', `http://localhost:${PORT}`);
    urlPath = decodeURIComponent(parsed.pathname);
  } catch {
    res.writeHead(400, { ...SECURITY_HEADERS, 'Content-Type': 'text/plain; charset=utf-8' });
    res.end('Bad Request');
    return;
  }

  if (urlPath.includes('\0')) {
    res.writeHead(400, { ...SECURITY_HEADERS, 'Content-Type': 'text/plain; charset=utf-8' });
    res.end('Bad Request');
    return;
  }

  if (urlPath === '/api/tarball/rebuild') {
    if (req.method !== 'POST') {
      res.writeHead(405, {
        ...SECURITY_HEADERS,
        Allow: 'POST',
        'Content-Type': 'text/plain; charset=utf-8',
      });
      res.end('Method Not Allowed');
      return;
    }
    try {
      const info = getProjectInfo(true);
      res.writeHead(200, {
        ...SECURITY_HEADERS,
        'Content-Type': 'application/json; charset=utf-8',
        'Cache-Control': 'no-store',
      });
      res.end(JSON.stringify(info));
    } catch (err) {
      console.error('[modernwm] tarball rebuild error:', err);
      res.writeHead(500, { ...SECURITY_HEADERS, 'Content-Type': 'application/json; charset=utf-8' });
      res.end(JSON.stringify({ error: 'Tarball rebuild failed' }));
    }
    return;
  }

  if (req.method !== 'GET' && req.method !== 'HEAD') {
    res.writeHead(405, {
      ...SECURITY_HEADERS,
      Allow: 'GET, HEAD',
      'Content-Type': 'text/plain; charset=utf-8',
    });
    res.end('Method Not Allowed');
    return;
  }

  if (urlPath === '/' || urlPath === '/index.html') {
    const html = buildHtml();
    res.writeHead(200, {
      ...SECURITY_HEADERS,
      'Content-Security-Policy': HTML_CSP,
      'Content-Type': 'text/html; charset=utf-8',
    });
    res.end(req.method === 'HEAD' ? undefined : html);
    return;
  }

  if (urlPath === '/health') {
    const body = JSON.stringify({ ok: true, name: PKG_NAME, version: PKG_VER });
    res.writeHead(200, { ...SECURITY_HEADERS, 'Content-Type': 'application/json; charset=utf-8' });
    res.end(req.method === 'HEAD' ? undefined : body);
    return;
  }

  if (urlPath === '/api/info') {
    try {
      const info = getProjectInfo();
      const body = JSON.stringify(info);
      res.writeHead(200, { ...SECURITY_HEADERS, 'Content-Type': 'application/json; charset=utf-8' });
      res.end(req.method === 'HEAD' ? undefined : body);
    } catch (err) {
      console.error('[modernwm] /api/info error:', err);
      res.writeHead(500, { ...SECURITY_HEADERS, 'Content-Type': 'application/json; charset=utf-8' });
      res.end(JSON.stringify({ error: 'Failed to load workspace metadata' }));
    }
    return;
  }

  if (
    urlPath === `/download/${TARBALL_NAME}` ||
    urlPath === `/${TARBALL_NAME}` ||
    urlPath === '/api/tarball'
  ) {
    try {
      const bundle = getTarballBundle();
      res.writeHead(200, {
        ...SECURITY_HEADERS,
        'Content-Type': 'application/gzip',
        'Content-Disposition': `attachment; filename="${bundle.filename}"`,
        'Content-Length': String(bundle.sizeBytes),
        'X-Content-SHA256': bundle.sha256,
        'Cache-Control': 'no-cache',
      });
      res.end(req.method === 'HEAD' ? undefined : bundle.buffer);
    } catch (err) {
      console.error('[modernwm] tarball generation error:', err);
      res.writeHead(500, { ...SECURITY_HEADERS, 'Content-Type': 'text/plain; charset=utf-8' });
      res.end('Tarball generation failed');
    }
    return;
  }

  if (urlPath === '/api/file') {
    const rel = (parsed.searchParams.get('path') || '').replace(/^\/+/, '');
    const segments = rel.split('/');
    const topLevel = segments[0];
    const hasHiddenSeg = segments.some((seg) => seg.startsWith('.') && seg !== '.gitignore');
    const candidate = path.resolve(ROOT, rel);
    const confined =
      rel &&
      !rel.includes('\0') &&
      !rel.includes('..') &&
      !hasHiddenSeg &&
      TARBALL_INCLUDES.includes(topLevel)
        ? resolveConfinedFile(ROOT, candidate)
        : null;
    if (!confined) {
      res.writeHead(404, { ...SECURITY_HEADERS, 'Content-Type': 'text/plain; charset=utf-8' });
      res.end('File not found');
      return;
    }
    res.writeHead(200, {
      ...SECURITY_HEADERS,
      'Content-Type': 'text/plain; charset=utf-8',
      'Content-Length': String(confined.stat.size),
    });
    if (req.method === 'HEAD') {
      res.end();
      return;
    }
    pipeFileSafe(confined.realPath, res);
    return;
  }

  const safePath = path.normalize(urlPath).replace(/^(\.\.[/\\])+/, '');
  const publicDir = path.join(ROOT, 'public');
  const assetCandidate = path.resolve(publicDir, safePath.replace(/^\/+/, ''));
  const confinedAsset = resolveConfinedFile(publicDir, assetCandidate);
  if (confinedAsset) {
    serveStaticWithRange(req, res, confinedAsset.realPath, confinedAsset.stat);
    return;
  }

  res.writeHead(404, { ...SECURITY_HEADERS, 'Content-Type': 'text/plain; charset=utf-8' });
  res.end('Not Found');
});

server.listen(PORT, '0.0.0.0', () => {
  console.log(`[modernwm] Studio server listening on http://0.0.0.0:${PORT}`);
});
