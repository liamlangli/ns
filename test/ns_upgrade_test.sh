#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 /absolute/path/to/ns" >&2
    exit 2
fi

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
node - "$1" "$repo" <<'NODE'
const assert = require('assert');
const crypto = require('crypto');
const fs = require('fs');
const http = require('http');
const os = require('os');
const path = require('path');
const { spawn, spawnSync } = require('child_process');

const ns = process.argv[2];
const repoRoot = process.argv[3];
let platform = null;
if (process.platform === 'darwin' && process.arch === 'arm64') {
  platform = 'darwin-arm64';
} else if (process.platform === 'linux' && process.arch === 'x64') {
  platform = 'linux-x86_64';
}
if (!platform) {
  console.log(`SKIP: ns upgrade prebuilt test only runs on darwin-arm64 or linux-x86_64 (got ${process.platform}-${process.arch}).`);
  process.exit(0);
}

const work = fs.mkdtempSync(path.join(os.tmpdir(), 'ns-upgrade-test-'));
const installScript = path.join(repoRoot, 'scripts', 'install.sh');

const runAsync = (cmd, args, opts = {}) => new Promise((resolve, reject) => {
  const child = spawn(cmd, args, { ...opts, stdio: ['ignore', 'pipe', 'pipe'] });
  let stdout = '';
  let stderr = '';
  child.stdout.on('data', d => { stdout += d; });
  child.stderr.on('data', d => { stderr += d; });
  child.on('error', reject);
  child.on('close', status => resolve({ status, stdout, stderr }));
});

const coreStage = path.join(work, 'core-stage');
const toolStage = path.join(work, 'tool-stage');
for (const dir of ['bin', 'lib', 'ref', 'share']) {
  fs.mkdirSync(path.join(coreStage, dir), { recursive: true });
}
fs.copyFileSync(ns, path.join(coreStage, 'bin', 'ns'));
fs.chmodSync(path.join(coreStage, 'bin', 'ns'), 0o755);
fs.writeFileSync(path.join(coreStage, 'lib', 'new_mod.dylib'), 'new-dylib');
fs.writeFileSync(path.join(coreStage, 'ref', 'std.ns'), 'mod std\n// new\n');
fs.writeFileSync(path.join(coreStage, 'ref', 'new_mod.ns'), 'mod new_mod\n');
fs.writeFileSync(path.join(coreStage, 'share', 'runtime.txt'), 'core');
fs.mkdirSync(path.join(toolStage, 'bin', 'ns_lens.app', 'Contents', 'MacOS'), { recursive: true });
fs.writeFileSync(path.join(toolStage, 'bin', 'ns_lens.app', 'Contents', 'MacOS', 'ns_lens'), 'new-app');
fs.mkdirSync(path.join(toolStage, 'share', 'nscode', 'ns_lens'), { recursive: true });
fs.writeFileSync(path.join(toolStage, 'share', 'nscode', 'ns_lens', 'ns.mod'), 'schema = "ns.mod/v2"\nname = "ns_lens"\n');
fs.writeFileSync(path.join(toolStage, 'share', 'nscode', 'ns_lens', 'atlas.bin'), 'atlas-bytes');
fs.mkdirSync(path.join(toolStage, 'bin', 'ns_lens.app', 'Contents', 'Resources'), { recursive: true });
fs.symlinkSync('../../../../share/nscode/ns_lens/atlas.bin', path.join(toolStage, 'bin', 'ns_lens.app', 'Contents', 'Resources', 'atlas.bin'));

const pack = (stageDir, fileName) => {
  const archivePath = path.join(work, fileName);
  const tarResult = spawnSync('tar', [
    '--zstd', '--options', 'zstd:compression-level=19',
    '-cf', archivePath, '-C', stageDir, '.',
  ], { encoding: 'utf8', env: { ...process.env, COPYFILE_DISABLE: '1' } });
  assert.strictEqual(tarResult.status, 0, tarResult.stderr);
  const bytes = fs.readFileSync(archivePath);
  const sha = crypto.createHash('sha256').update(bytes).digest('hex');
  return { bytes, sha };
};

const archiveName = `ns-core-${platform}.tar.zst`;
const toolName = `ns-tool-${platform}.tar.zst`;
const corePack = pack(coreStage, 'core.tar.zst');
const toolPack = pack(toolStage, 'tool.tar.zst');
const archiveBytes = corePack.bytes;
const archiveSha = corePack.sha;

const newVersion = 'v0.1-test-999';
const badVersion = 'v0.1-bad-sha';
const archiveHits = { good: 0, tool: 0, bad: 0 };

let meterTest = null;
const server = http.createServer((req, res) => {
  if (req.url === '/latest') {
    res.writeHead(200, { 'Content-Type': 'text/plain' });
    res.end(`${newVersion}\n`);
    return;
  }
  if (req.url === `/${newVersion}/${archiveName}`) {
    archiveHits.good += 1;
    if (meterTest) {
      const half = Math.floor(archiveBytes.length / 2);
      if (meterTest === 'known') res.setHeader('content-length', archiveBytes.length);
      res.write(archiveBytes.subarray(0, half));
      setTimeout(() => res.end(archiveBytes.subarray(half)), 800);
      return;
    }
    res.writeHead(200, { 'Content-Type': 'application/zstd', 'Content-Length': archiveBytes.length });
    res.end(archiveBytes);
    return;
  }
  if (req.url === `/${newVersion}/${archiveName}.sha256`) {
    res.writeHead(200, { 'Content-Type': 'text/plain' });
    res.end(`${archiveSha}  ${archiveName}\n`);
    return;
  }
  if (req.url === `/${newVersion}/${toolName}`) {
    archiveHits.tool += 1;
    res.writeHead(200, { 'Content-Type': 'application/zstd', 'Content-Length': toolPack.bytes.length });
    res.end(toolPack.bytes);
    return;
  }
  if (req.url === `/${newVersion}/${toolName}.sha256`) {
    res.writeHead(200, { 'Content-Type': 'text/plain' });
    res.end(`${toolPack.sha}  ${toolName}\n`);
    return;
  }
  if (req.url === `/${badVersion}/${archiveName}`) {
    archiveHits.bad += 1;
    res.writeHead(200, { 'Content-Type': 'application/zstd', 'Content-Length': archiveBytes.length });
    res.end(archiveBytes);
    return;
  }
  if (req.url === `/${badVersion}/${archiveName}.sha256`) {
    res.writeHead(200, { 'Content-Type': 'text/plain' });
    res.end(`${'0'.repeat(64)}  ${archiveName}\n`);
    return;
  }
  res.writeHead(404);
  res.end('not found');
});

const seedOldRoot = rootDir => {
  for (const dir of ['bin', 'lib', 'ref', 'share']) {
    fs.mkdirSync(path.join(rootDir, dir), { recursive: true });
  }
  fs.copyFileSync(ns, path.join(rootDir, 'bin', 'ns'));
  fs.chmodSync(path.join(rootDir, 'bin', 'ns'), 0o755);
  fs.mkdirSync(path.join(rootDir, 'bin', 'stale_old.app', 'Contents'), { recursive: true });
  fs.writeFileSync(path.join(rootDir, 'bin', 'stale_old.app', 'Contents', 'old'), 'stale');
  fs.writeFileSync(path.join(rootDir, 'bin', 'stale_file'), 'stale');
  fs.writeFileSync(path.join(rootDir, 'lib', 'stale_old.dylib'), 'stale');
  fs.writeFileSync(path.join(rootDir, 'ref', 'std.ns'), 'mod std\n// old\n');
  fs.writeFileSync(path.join(rootDir, 'ref', 'stale_old.ns'), 'mod stale\n');
  fs.writeFileSync(path.join(rootDir, 'share', 'stale_old.txt'), 'stale');
  fs.mkdirSync(path.join(rootDir, 'share', 'nscode', 'ns_lens'), { recursive: true });
  fs.writeFileSync(path.join(rootDir, 'share', 'nscode', 'ns_lens', 'ns.mod'), 'old');
  fs.writeFileSync(path.join(rootDir, 'bin', 'ns_lens.AppImage'), 'old-app');
  fs.writeFileSync(path.join(rootDir, 'user_note.txt'), 'keep me');
  fs.writeFileSync(path.join(rootDir, 'VERSION'), 'v0.1-old-100\n');
};

const assertCleanUpgradedRoot = (rootDir, full) => {
  assert.strictEqual(fs.readFileSync(path.join(rootDir, 'VERSION'), 'utf8').trim(), newVersion);
  assert.strictEqual(fs.readFileSync(path.join(rootDir, 'user_note.txt'), 'utf8'), 'keep me');
  assert.strictEqual(fs.readFileSync(path.join(rootDir, 'ref', 'std.ns'), 'utf8'), 'mod std\n// new\n');
  assert(fs.existsSync(path.join(rootDir, 'ref', 'new_mod.ns')));
  assert(fs.existsSync(path.join(rootDir, 'lib', 'new_mod.dylib')));
  const lens = path.join(rootDir, 'bin', 'ns_lens.app', 'Contents', 'MacOS', 'ns_lens');
  const lensMod = path.join(rootDir, 'share', 'nscode', 'ns_lens', 'ns.mod');
  if (full) {
    assert.strictEqual(fs.readFileSync(lens, 'utf8'), 'new-app');
    assert(fs.existsSync(lensMod));
    const atlas = path.join(rootDir, 'bin', 'ns_lens.app', 'Contents', 'Resources', 'atlas.bin');
    assert.strictEqual(fs.readlinkSync(atlas), '../../../../share/nscode/ns_lens/atlas.bin');
    assert.strictEqual(fs.readFileSync(atlas, 'utf8'), 'atlas-bytes');
  } else {
    assert.strictEqual(fs.existsSync(path.join(rootDir, 'bin', 'ns_lens.app')), false);
    assert.strictEqual(fs.existsSync(path.join(rootDir, 'bin', 'ns_lens.AppImage')), false);
    assert.strictEqual(fs.existsSync(path.join(rootDir, 'share', 'nscode')), false);
  }

  for (const stale of [
    'bin/stale_old.app',
    'bin/stale_file',
    'lib/stale_old.dylib',
    'ref/stale_old.ns',
    'share/stale_old.txt',
  ]) {
    assert.strictEqual(fs.existsSync(path.join(rootDir, stale)), false, `stale entry ${stale} must be removed`);
  }
  const topEntries = fs.readdirSync(rootDir);
  for (const entry of topEntries) {
    assert(!entry.startsWith('.upgrade-') && !entry.startsWith('.install-'), `leftover temp dir ${entry}`);
  }
};

(async () => {
  try {
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    const port = server.address().port;
    const baseUrl = `http://127.0.0.1:${port}`;

    // 1. Upgrade an existing installation cleanly and print the new version.
    const sdkRoot = path.join(work, 'sdk');
    seedOldRoot(sdkRoot);
    const installedNs = path.join(sdkRoot, 'bin', 'ns');
    const env = { ...process.env, NS_RELEASE_URL: baseUrl };
    delete env.NS_UPGRADE_ROOT;
    delete env.NS_VERSION;

    const up = await runAsync(installedNs, ['upgrade'], { env });
    assert.strictEqual(up.status, 0, up.stdout + up.stderr);
    assert.match(up.stdout, /Checking version[\s\S]*Downloading[\s\S]*Verifying SHA-256[\s\S]*Unpacking SDK[\s\S]*Installing SDK[\s\S]*Checking installation/);
    assert.doesNotMatch(up.stderr, /\r|\x1b\[|100\.0%/);
    assert(up.stdout.includes(newVersion), `upgrade output must print ${newVersion}:\n${up.stdout}`);
    assert.strictEqual(archiveHits.good, 1);
    assert.strictEqual(archiveHits.tool, 0);
    assertCleanUpgradedRoot(sdkRoot, false);

    // 2. Running again reports already up to date without re-downloading.
    const upAgain = await runAsync(installedNs, ['upgrade'], { env });
    assert.strictEqual(upAgain.status, 0, upAgain.stdout + upAgain.stderr);
    assert(upAgain.stdout.includes('already up to date') && upAgain.stdout.includes(newVersion), upAgain.stdout);
    assert.strictEqual(archiveHits.good, 1);

    // 3. --force reinstalls even when already on the latest version.
    const upForce = await runAsync(installedNs, ['upgrade', '--force'], { env });
    assert.strictEqual(upForce.status, 0, upForce.stdout + upForce.stderr);
    assert(upForce.stdout.includes(newVersion), upForce.stdout);
    assert.strictEqual(archiveHits.good, 2);
    assert.strictEqual(archiveHits.tool, 0);
    assertCleanUpgradedRoot(sdkRoot, false);

    // 4. Bad checksum fails cleanly and keeps existing install + leaves no temp dirs.
    const upBad = await runAsync(installedNs, ['upgrade', '--version', badVersion], { env });
    assert.notStrictEqual(upBad.status, 0);
    assert.doesNotMatch(upBad.stdout, /Unpacking SDK|Installing SDK|Checking installation/);
    assert.match(upBad.stdout + upBad.stderr, /checksum mismatch/);
    assert.strictEqual(archiveHits.bad, 1);
    assertCleanUpgradedRoot(sdkRoot, false);

    // 5. Re-running scripts/install.sh over an existing install also removes stale files.
    const shRoot = path.join(work, 'sh-sdk');
    seedOldRoot(shRoot);
    const shRun = await runAsync('sh', [installScript], {
      env: { ...process.env, NS_ROOT: shRoot, NS_RELEASE_URL: baseUrl, NS_NO_MODIFY_PATH: '1' },
    });
    assert.strictEqual(shRun.status, 0, shRun.stdout + shRun.stderr);
    assert(shRun.stdout.includes(newVersion), `install.sh output must print ${newVersion}:\n${shRun.stdout}`);
    assert.strictEqual(archiveHits.tool, 0);
    assertCleanUpgradedRoot(shRoot, false);

    // 6. NS_FULL=1 and `ns upgrade --full` install ns-tool on top of ns-core.
    const shFull = await runAsync('sh', [installScript], {
      env: { ...process.env, NS_ROOT: shRoot, NS_RELEASE_URL: baseUrl, NS_NO_MODIFY_PATH: '1', NS_FULL: '1' },
    });
    assert.strictEqual(shFull.status, 0, shFull.stdout + shFull.stderr);
    assertCleanUpgradedRoot(shRoot, true);
    const upFull = await runAsync(installedNs, ['upgrade', '--full'], { env });
    assert.strictEqual(upFull.status, 0, upFull.stdout + upFull.stderr);
    assert(upFull.stdout.includes(newVersion), upFull.stdout);
    assertCleanUpgradedRoot(sdkRoot, true);
    assert.strictEqual(archiveHits.tool, 2);
    const upFullAgain = await runAsync(installedNs, ['upgrade', '--full'], { env });
    assert.strictEqual(upFullAgain.status, 0, upFullAgain.stdout + upFullAgain.stderr);
    assert(upFullAgain.stdout.includes('already up to date'), upFullAgain.stdout);
    assert.strictEqual(archiveHits.tool, 2);

    // Give the CLI a real terminal and hold the transfer halfway for several samples.
    if (spawnSync('script', ['--version']).error?.code !== 'ENOENT' &&
        spawnSync('curl', ['--version']).status === 0) {
      const ttyEnv = { ...env, TERM: 'xterm-256color', TEST_NS: installedNs };
      delete ttyEnv.NO_COLOR;
      const args = process.platform === 'darwin'
        ? ['-q', '/dev/null', installedNs, 'upgrade', '--force']
        : ['-qec', '"$TEST_NS" upgrade --force', '/dev/null'];
      for (meterTest of ['known', 'chunked']) {
        const tty = await runAsync('script', args, { env: ttyEnv });
        assert.strictEqual(tty.status, 0, tty.stdout + tty.stderr);
        const output = tty.stdout.replace(/\x1b\[[0-9;]*m/g, '');
        if (meterTest === 'known') {
          assert.match(output, /━+─+ +\d+\.\d% +[1-9][\d.]* [KMG]?i?B\/s +ETA \d\d:\d\d/);
        } else {
          assert.match(output, /─+ +[1-9][\d.]* [KMG]?i?B +[\d.]+ [KMG]?i?B\/s +ETA --:--/);
        }
        assert.match(output, /━{12} +100\.0% +[\d.]+ [KMG]?i?B\/s +ETA 00:00/);
        assertCleanUpgradedRoot(sdkRoot, false);
      }
    }

    console.log('PASS: ns upgrade and install.sh install ns-core, --full/NS_FULL add ns-tool, and both verify SHA-256.');
  } finally {
    server.close();
    fs.rmSync(work, { recursive: true, force: true });
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
NODE
