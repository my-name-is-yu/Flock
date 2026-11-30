import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { extname, join } from 'node:path';

function fixtures() {
  const realFetch = window.fetch.bind(window);
  window.EventSource = class extends EventTarget {
    close() {}
  };
  const bot = { id: 'release', name: 'Release', model: 'demo', paused: false, canDelete: true, presence: 'waiting' };
  const now = Math.floor(Date.now() / 1000);
  const waitingTask = {
    id: 22,
    request: 'Choose release channel',
    state: 'waiting',
    createdAt: now - 90,
    sessions: [{ state: 'waiting', name: 'T3 Session', detail: 'Which release channel?' }],
  };
  const runningTask = {
    id: 23,
    request: 'Draft changelog summary',
    state: 'running',
    createdAt: now - 60,
    sessions: [{ state: 'running', name: 'T3 Session' }],
  };
  const approval = {
    botId: 'release', botName: 'Release', itemKind: 'policy_approval', itemId: 203, waitId: 203, taskId: 23,
    targetRevision: 1, targetGeneration: 5, action: 'repository.pr', target: 'team/guide',
    requestTitle: 'repository.pr · team/guide', prompt: JSON.stringify(['git_update_pr', { prNumber: 42 }]),
    status: 'pending', canDecide: true, canSaveRule: false,
  };
  window.__operationsCalls = [];
  window.fetch = async (path, options = {}) => {
    if (typeof path === 'string' && path.startsWith('/result?')) return realFetch(path, options);
    const headers = { 'X-Flock-Viewer': '"local-owner"' };
    if (path === '/api/bots') return Response.json([bot], { headers });
    if (path === '/api/inbox') return Response.json({ items: [approval] }, { headers });
    if (path.startsWith('/api/schedules?')) return Response.json({ active: [], history: [], canManage: true }, { headers });
    if (path.startsWith('/api/view?')) {
      return Response.json({
        bot,
        events: [],
        olderBefore: 0,
        presence: 'waiting',
        activeTasks: [waitingTask, runningTask],
        sessionTasks: [],
        sessionsBefore: 0,
        sessionCursor: 0,
        canDecide: true,
        composerPerson: 'local-owner',
        limits: { messageBytes: 16000, attachments: 4 },
      }, { headers });
    }
    if (path === '/api/operations') {
      window.__operationsCalls.push(JSON.parse(options.body));
      return Response.json({ accepted: true });
    }
    return Response.json({ error: 'unknown_path' }, { status: 404 });
  };
}

async function exercise() {
  const $ = (selector) => document.querySelector(selector);
  const $$ = (selector) => [...document.querySelectorAll(selector)];
  const check = (value, message) => { if (!value) throw new Error(message); };
  async function waitFor(predicate, message) {
    for (let attempt = 0; attempt < 60; attempt++) {
      if (predicate()) return;
      await new Promise((resolve) => setTimeout(resolve, 15));
    }
    check(predicate(), message);
  }

  await waitFor(() => $$('#wait-list .wait-row').length === 1 && $$('#session-list .request-stop').length === 2,
    'Sidebar Needs you and active request stop buttons did not render');

  // 1. Needs you lists only what the person must decide; a waiting Session stays under Requests.
  check($('#wait-count')?.textContent === '1', 'Sidebar Needs you count did not match the pending approval');
  check($('#wait-list .wait-row').textContent.includes('Approval needed'), 'The approval was missing from Needs you');
  const waiting = $('#session-list [data-session-group="waiting"]');
  const working = $('#session-list [data-session-group="working"]');
  check(waiting?.textContent.includes('Choose release channel') && waiting.textContent.includes('Waiting for you'),
    'The task whose Session asked a question was not shown as waiting');
  check(working?.textContent.includes('Draft changelog summary') && working.textContent.includes('Working'),
    'The running task was not shown as working');

  // 2. Each active task's stop button confirms first, then cancels the task.
  const stops = [[working, 23], [waiting, 22]];
  for (const [index, [group, taskId]] of stops.entries()) {
    group.querySelector('.request-stop').click();
    await waitFor(() => $('#detail')?.open && $('#detail-title')?.textContent === 'Stop this request?',
      'The stop button did not open its confirmation');
    check(document.activeElement?.classList.contains('wait-stop-keep'), 'Keep working was not focused by default');
    $('#detail .button.danger').click();
    await waitFor(() => window.__operationsCalls.length === index + 1 && !$('#detail').open,
      'Confirming the stop did not call /api/operations');
    const call = window.__operationsCalls[index];
    check(call.operation === 'cancel' && call.taskId === taskId && call.botId === 'release' && Object.keys(call).length === 3,
      `The stop sent the wrong payload: ${JSON.stringify(call)}`);
  }
}

const assets = new URL('../assets/', import.meta.url);
const read = (path) => readFile(new URL(`.${path}`, assets));
const index = (await read('/index.html')).toString().replace('<script type="module" src="/app.js"></script>', () => `
  <script>(${fixtures})();</script>
  <script type="module">
    try {
      await import('/app.js');
      await (${exercise})();
      await fetch('/result?passed');
    } catch (error) {
      await fetch('/result?error=' + encodeURIComponent(error?.stack || error?.message || String(error)));
    }
  </script>`);
const contentTypes = { '.js': 'text/javascript', '.mjs': 'text/javascript', '.css': 'text/css', '.svg': 'image/svg+xml' };
const server = createServer(async (request, response) => {
  const { pathname, searchParams } = new URL(request.url, 'http://localhost');
  if (pathname === '/result') {
    response.writeHead(204).end();
    server.emit('browserResult', searchParams.get('error'));
    return;
  }
  try {
    response.setHeader('Content-Type', pathname === '/' ? 'text/html; charset=utf-8' : contentTypes[extname(pathname)] ?? 'application/octet-stream');
    response.end(pathname === '/' ? index : await read(pathname));
  } catch {
    response.writeHead(404).end();
  }
});

const directory = await mkdtemp(join(tmpdir(), 'flock-stop-requests-dom-'));
let chrome;
try {
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  chrome = spawn(process.argv[2], [
    '--headless', '--disable-gpu', '--no-first-run', '--disable-background-networking',
    `--user-data-dir=${directory}`, `http://127.0.0.1:${server.address().port}/?bot=release`,
  ], { stdio: 'ignore' });
  const result = once(server, 'browserResult', { signal: AbortSignal.timeout(20_000) });
  const exited = once(chrome, 'exit').then(([code]) => { throw new Error(`Chrome exited before the report (${code})`); });
  const [failure] = await Promise.race([result, exited]);
  if (failure) throw new Error(failure);
} finally {
  if (chrome?.pid && chrome.exitCode === null && !chrome.signalCode) {
    const closed = once(chrome, 'exit');
    chrome.kill();
    await closed;
  }
  server.closeAllConnections();
  server.close();
  await rm(directory, { recursive: true, force: true });
}
