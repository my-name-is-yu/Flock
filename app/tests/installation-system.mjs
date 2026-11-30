import assert from 'node:assert/strict';
import { once } from 'node:events';
import { mkdtempSync, readFileSync, rmSync, statSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { environmentWithoutFlock, startFlock } from './daemon.mjs';

const executable = process.argv[2];
const home = mkdtempSync(join(tmpdir(),'flock-system-settings-'));
const systemSettingsFile = join(home,'system-settings.json');
const env = environmentWithoutFlock();
const occupied = createServer();
let daemon;

const start = (...flags) => startFlock(executable, home, { env, flags });


async function stop() {
  if (!daemon) return;
  await daemon.stop();
  daemon = undefined;
}

async function read() {
  const response = await fetch(`${daemon.origin}/api/settings/installation`,{ signal: AbortSignal.timeout(5000) });
  assert.equal(response.status,200);
  return (await response.json()).system;
}

async function change(patch, status = 200, section = 'system') {
  const response = await fetch(`${daemon.origin}/api/settings/installation/${section}`,{
    method: 'POST',
    headers: { Origin: daemon.origin, 'Content-Type': 'application/json', 'X-Flock-Action': '1' },
    body: JSON.stringify(patch),
    signal: AbortSignal.timeout(5000),
  });
  const text = await response.text();
  assert.equal(response.status,status,text);
  return JSON.parse(text);
}

const startedAt = async () => (await (await fetch(`${daemon.origin}/api/settings/installation`,{ signal: AbortSignal.timeout(5000) })).json()).startedAt;

try {
  occupied.listen(0,'127.0.0.1');
  await once(occupied,'listening');
  const nextPort = occupied.address().port;
  daemon = await start();
  const initial = await read();
  assert.deepEqual(initial.saved,{ port: null, remoteAddress: null });
  assert.deepEqual(initial.next,{ port: null, remoteAddress: null });
  assert.deepEqual(initial.pending,{ port: false, remoteAddress: false },'An automatic port must not look pending');

  await change({ port: nextPort, remoteAddress: 'localhost' },409);
  assert.deepEqual(await read(),initial,'Invalid settings must not be applied in part');
  const apply = (patch) => daemon.reloadAfter(() => change(patch));
  const before = await startedAt();
  let saved;
  await daemon.reloadAfter(async () => { saved = await change({ port: nextPort }); });
  assert.deepEqual(saved.reload,{ startedAt: before, port: nextPort },'A save must name the instance that took it and the port Flock tries');
  assert.notEqual(await startedAt(),before,'Flock did not reload after the save');
  assert.deepEqual(await read(),{
    active: initial.active,
    saved: { port: nextPort, remoteAddress: null },
    next: { port: nextPort, remoteAddress: null },
    overrides: { port: false, remoteAddress: false },
    pending: { port: true, remoteAddress: false },
  },'A busy port must leave the earlier port serving requests');
  assert.equal(statSync(systemSettingsFile).mode & 0o777,0o600);

  const released = once(occupied,'close');
  occupied.close();
  await released;
  const fallback = daemon.origin;
  await daemon.reloadAfter(async () => { saved = await change({ remoteAddress: null }); });
  assert.equal(`http://127.0.0.1:${saved.reload.port}`,fallback,'Another save must not move Flock');
  assert.equal(daemon.origin,fallback,'Another save moved Flock');
  assert.equal(await apply({ port: nextPort }),`http://127.0.0.1:${nextPort}`,'A saved port did not apply without a restart');
  const applied = await read();
  assert.deepEqual(applied.active,applied.saved);
  assert.deepEqual(applied.pending,{ port: false, remoteAddress: false });
  await apply({ port: null });
  const automatic = await read();
  assert.deepEqual(automatic.pending,{ port: false, remoteAddress: false },'Returning to an automatic port did not apply');
  assert.equal(automatic.saved.port,null);
  assert.equal(automatic.active.port,applied.active.port,'An automatic port moved Flock without need');
  await change({ port: applied.saved.port });
  assert.deepEqual(await read(),applied);
  for (const address of ['127.0.0.1','mini tailnet','']) await change({ remoteAddress: address },409);
  await apply({ remoteAddress: 'mini.example.ts.net' });
  const remote = await read();
  assert.equal(remote.active.remoteAddress,'mini.example.ts.net','A new address for other computers did not apply');
  assert.equal(remote.pending.remoteAddress,false);
  await apply({ remoteAddress: null });
  assert.deepEqual(await read(),applied);

  await daemon.reloadAfter(() => change({ action: 'search', key: 'fixture-search-key' },200,'tools'));
  const installation = await (await fetch(`${daemon.origin}/api/settings/installation`,{ signal: AbortSignal.timeout(5000) })).json();
  assert.ok(installation.connections.tools.searchKeySet && !installation.connections.tools.pending,'A saved search key did not apply without a restart');

  await stop();
  const savedSettings = JSON.parse(readFileSync(systemSettingsFile,'utf8'));
  writeFileSync(systemSettingsFile,JSON.stringify({ ...savedSettings, remoteAddress: null }));
  daemon = await start('--port','0');
  const overridden = await read();
  assert.deepEqual(overridden.overrides,{ port: true, remoteAddress: false });
  assert.deepEqual(overridden.saved,applied.saved);
  assert.deepEqual(overridden.next,{ port: null, remoteAddress: null });
  assert.deepEqual(overridden.pending,{ port: false, remoteAddress: false },'Launch settings must not look pending');
  await change({ port: null },409);
  assert.deepEqual(await read(),overridden);
} finally {
  await stop();
  if (occupied.listening) occupied.close();
  rmSync(home,{ recursive: true, force: true });
}
