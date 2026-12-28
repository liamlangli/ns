// Real process, real file system. The relay's public network test runs
// separately with a stock Chromium. No live service or storage is touched.
import assert from "node:assert/strict";
import {spawn} from "node:child_process";
import {once} from "node:events";
import {mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync} from "node:fs";
import {tmpdir} from "node:os";
import {join} from "node:path";
import {setTimeout as delay} from "node:timers/promises";

const dir = mkdtempSync(join(tmpdir(), "ns-relay-test-"));
const exe = "nscode/ns_relay/bin/ns_relay";
const env = {...process.env, NS_RELAY_LOG_DIR: dir, NS_RELAY_HTTP: "18789",
  NS_RELAY_STOP: "0", NS_RELAY_UDP: "18489", NS_RELAY_IP: "127.0.0.1"};
const api = "http://127.0.0.1:18789/v1/activity";
let server, exit;
async function start() {
  server = spawn(exe, [], {env, stdio: "inherit"});
  exit = once(server, "exit");
  for (let i = 0; i < 50; i++) {
    await delay(50);
    assert.equal(server.exitCode, null);
    const response = await fetch(api, {signal: AbortSignal.timeout(1500)}).catch(() => null);
    if (response?.ok) return response.json();
  }
  throw Error("relay did not start");
}

async function stop() {
  const helper = spawn(exe, [], {env: {...env, NS_RELAY_STOP: "1"}, stdio: "inherit"});
  assert.equal((await once(helper, "exit"))[0], 0);
  const stopped = await Promise.race([exit, delay(2000, null, {ref:false})]);
  assert.equal(stopped?.[0], 0);
  server = null;
}

try {
  const first = await start();
  assert.equal(first.storage, 1);
  assert.equal(first.count, 1);
  assert.equal(first.rows[0][1], 1);
  assert.equal((await fetch(api + "?size=1000")).status, 400);
  await stop();
  const files = readdirSync(dir);
  assert.equal(files.length, 1);
  const path = join(dir, files[0]);
  const bytes = readFileSync(path);
  assert.equal(bytes.subarray(0, 4).toString(), "NSL1");
  assert(bytes.length < 128);
  const second = await start();
  assert.deepEqual(second.rows.map(r => r[1]), [1, 20, 1]);
  assert.deepEqual(second.rows[2], first.rows[0]);
  await stop();

  // A torn file must be preserved for diagnosis. New events still persist.
  const torn = bytes.subarray(0, bytes.length - 1);
  writeFileSync(path, torn);
  const bad = await start();
  assert.equal(bad.storage, 2);
  assert.equal(bad.count, 1);
  await stop();
  assert.deepEqual(readFileSync(path + ".bad"), torn);
  const recovered = await start();
  assert.equal(recovered.storage, 2);
  assert.deepEqual(recovered.rows.map(r => r[1]), [1, 20, 1]);
  await stop();
  console.log("Archive restart, graceful flush, corruption warning and recovery passed");
} finally {
  if (server && server.exitCode === null && !server.signalCode) {
    server.kill();
    await exit;
  }
  rmSync(dir, {recursive:true, force:true});
}
