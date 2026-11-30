import { spawn } from 'node:child_process';
import { once } from 'node:events';

export const environmentWithoutFlock = () =>
  Object.fromEntries(Object.entries(process.env).filter(([key]) => !key.startsWith('FLOCK_')));

// Starts `flock run --fixed` and resolves with its Web UI address once it has printed it.
export async function startFlock(executable, home, { env, flags = ['--port', '0'] } = {}) {
  const child = spawn(executable, ['--home', home, 'run', '--fixed', ...flags], { env, stdio: ['ignore', 'pipe', 'pipe'] });
  const closed = once(child, 'close');
  let stdout = '';
  let stderr = '';
  const origins = [];
  const waiting = [];
  child.stderr.setEncoding('utf8').on('data', (text) => { stderr += text; });
  child.stdout.setEncoding('utf8').on('data', (text) => {
    stdout += text;
    const found = [...stdout.matchAll(/Flock Web UI at (http:\/\/127\.0\.0\.1:\d+)/g)].map((match) => match[1]);
    while (origins.length < found.length) origins.push(found[origins.length]);
    for (const [index, resolve] of [...waiting]) if (origins.length > index) resolve(origins[index]);
  });
  // Resolves with the address printed after the given number of earlier ones.
  const origin = (index) => origins.length > index ? Promise.resolve(origins[index]) : new Promise((resolve) => waiting.push([index, resolve]));
  const ready = new Promise((resolve, reject) => {
    origin(0).then(resolve);
    child.once('error', reject);
    child.once('close', (code) => reject(new Error(`Flock exited during startup (${code}): ${stderr}`)));
  });
  let timer;
  const timeout = new Promise((_, reject) => {
    timer = setTimeout(() => reject(new Error(`Flock did not start: ${stderr}`)), 5000);
  });
  const stop = async () => {
    child.kill();
    await closed;
  };
  try {
    const daemon = { origin: await Promise.race([ready, timeout]), stop };
    // Runs a change, then waits until Flock has applied it and serves again.
    daemon.reloadAfter = async (change) => {
      const index = origins.length;
      await change();
      daemon.origin = await origin(index);
      return daemon.origin;
    };
    return daemon;
  } catch (error) {
    await stop();
    throw error;
  } finally {
    clearTimeout(timer);
  }
}
