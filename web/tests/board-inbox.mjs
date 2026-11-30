import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { extname, join } from 'node:path';
import { dumpFixture, requirePass } from './dom-harness.mjs';

async function exercise(mountBoardInbox) {
  const byId = (id) => document.getElementById(id);
  const check = (value, message) => { if (!value) throw new Error(message); };
  const settled = () => new Promise((resolve) => setTimeout(resolve, 0));
  const button = (label) => [...item.querySelectorAll('button')].find((control) => control.textContent === label);
  const trigger = byId('needs-you');
  const panel = byId('decision-panel');
  const layer = byId('decision-layer');
  const previous = byId('decision-previous');
  const next = byId('decision-next');
  const item = byId('decision-item');
  const message = byId('decision-message');
  const conversation = byId('conversation');
  const editor = byId('message');
  byId('profile-identity').hidden = false;
  byId('composer-container').hidden = false;

  const prompt = '<img data-user-content> Supply the deploy token';
  const secret = { botId: 'release', botName: 'Release', itemKind: 'protected_input', itemId: 3, waitId: 0, taskId: 0,
    targetRevision: 0, targetGeneration: 0, requestTitle: 'Protected input', prompt, canDecide: true, conversationEventId: 18 };
  const approval = { ...secret, itemKind: 'policy_approval', itemId: 10, waitId: 10, taskId: 1, targetRevision: 3,
    targetGeneration: 4, status: 'pending', action: 'repository.pr', target: 'team/guide', canSaveRule: false,
    requestTitle: 'repository.pr · team/guide', prompt: JSON.stringify(['git_update_pr', { prNumber: 42 }]) };
  const readOnly = { ...secret, itemId: 4, canDecide: false, prompt: 'Supply another value' };
  const docs = { ...secret, botId: 'docs', botName: 'Docs', itemId: 6, prompt: 'Supply the docs token' };
  const calls = [];
  const sources = [];
  const outcomes = [];
  let items = [secret, approval, docs, readOnly];
  let finishSecret;
  let rejectApproval;
  let readInbox;
  let historySignal;
  let retries = 0;
  const submissions = () => calls.filter(([path]) => path === 'inbox/decide').map(([, data]) => data);
  const board = mountBoardInbox({
    async api(path, data, { signal } = {}) {
      calls.push([path, data]);
      if (path === 'inbox/decide') {
        if (data.itemId === approval.itemId) await new Promise((_, reject) => { rejectApproval = reject; });
        if (data.itemId === secret.itemId) await new Promise((resolve) => { finishSecret = resolve; });
        items = items.filter(({ itemId }) => itemId !== data.itemId);
        return { accepted: true };
      }
      if (path.startsWith('inbox/history')) {
        historySignal = signal;
        return { decisions: [] };
      }
      if (path !== 'inbox') throw new Error('Unexpected route ' + path);
      if (readInbox) {
        const read = readInbox;
        readInbox = undefined;
        return read();
      }
      return { items };
    },
    sourceAction(entry, close) {
      if (!entry.conversationEventId) return null;
      const source = document.createElement('button');
      source.type = 'button';
      source.textContent = 'Show in conversation';
      source.addEventListener('click', () => { sources.push([entry.botId, entry.conversationEventId]); close(); });
      return source;
    },
    onChange() {},
    onAccepted(entry, result) { outcomes.push({ entry, result }); },
    onRefreshError() { retries++; },
    focusComposer: () => editor.focus(),
  });
  const browse = async (control) => { control.click(); await settled(); };

  board.setContext('release', 'viewer');
  await board.refresh();
  check(layer.hidden && !conversation.inert && !trigger.hidden && message.getAttribute('role') === 'status',
    'The decision layer must start closed with a visible pending count and status region');
  check(board.count('release') === 3 && board.count('docs') === 1,
    'Pending counts did not stay scoped to each Bot');
  await browse(trigger);
  check(board.isOpen() && !layer.hidden && conversation.inert && !editor.closest('[inert]') &&
    trigger.getAttribute('aria-expanded') === 'true' && byId(panel.getAttribute('aria-labelledby')).textContent === 'Needs you',
    'The layer did not open inside the conversation with an accessible title and usable composer');
  check(item.textContent.includes(prompt) && !item.textContent.includes(docs.prompt) && !item.querySelector('img,a') &&
    previous.disabled && !next.disabled, 'The first card displayed another Bot, unsafe markup, or invalid navigation');
  check(panel.querySelector('.board-inbox-submeta')?.textContent.includes('Secret needed'),
    'The panel named the secret request differently from the sidebar');
  const historyToggle = byId('decision-history');
  check(!historyToggle.hidden && historyToggle.getAttribute('aria-pressed') === 'false',
    'History was unavailable from Needs you');

  await browse(button('Show in conversation'));
  check(layer.hidden && !conversation.inert && sources.length === 1 && sources[0][0] === 'release' && sources[0][1] === 18,
    'The source shortcut lost the current event or left the layer open');
  await browse(trigger);
  const value = item.querySelector('input[type=password]');
  check(value && value.autocomplete === 'off', 'The secret request did not ask for a hidden value');
  value.value = 'token-1';
  button('Save secret').click();
  await settled();
  const [saved] = submissions();
  check(submissions().length === 1 && saved.decision === 'supply' && saved.data.value === 'token-1' &&
    ['botId', 'itemKind', 'itemId', 'waitId', 'taskId', 'targetRevision', 'targetGeneration'].every(field => saved[field] === secret[field]),
    'Saving the secret changed its exact target or value');
  check(board.busy(secret) && button('Save secret').disabled, 'An in-flight secret could be submitted again');
  await browse(next);
  check(item.textContent.includes('Pull request') && !previous.disabled, 'Navigation did not reach the approval');
  await browse(previous);
  finishSecret();
  await settled();
  await settled();
  check(board.count('release') === 2 && !board.busy(secret) && outcomes.at(-1)?.result.decision === 'supply',
    'An accepted secret stayed pending');

  board.close();
  board.openHistory(trigger);
  await settled();
  check(!layer.hidden && byId(panel.getAttribute('aria-labelledby')).textContent === 'History' &&
    message.textContent === 'No secret requests or approvals yet.',
    'The Bot’s decision history lost its scoped title or empty state');
  check(calls.some(([path]) => path === 'inbox/history?bot=release'), 'History did not request this Bot’s history');
  byId('decision-close').click();
  check(layer.hidden && !conversation.inert, 'The close action left the conversation disabled');
  check(historySignal?.aborted, 'Closing decision history did not abort its fetch signal');

  board.setContext('docs', 'viewer');
  await board.refresh();
  await browse(trigger);
  check(item.textContent.includes(docs.prompt) && previous.disabled && next.disabled,
    'Switching to Docs showed another Bot’s request');
  board.close();
  board.setContext('release', 'viewer');

  const denied = (status) => Object.assign(new Error('access_denied'), { status });
  items = [readOnly];
  for (const [index, error] of [null, new TypeError('Network unavailable'), denied(403)].entries()) {
    let finishRead;
    readInbox = () => new Promise((resolve, reject) => {
      finishRead = () => error ? reject(error) : resolve({ items: [secret, approval] });
    });
    const previousViewer = board.refresh();
    board.setContext('release', `viewer-${index}`);
    await board.refresh();
    await browse(trigger);
    finishRead();
    await previousViewer;
    check(board.count('release') === 1 && item.textContent.includes(readOnly.prompt) &&
      item.textContent.includes('View only') && retries === 0,
      'A response from the previous viewer changed the current Inbox or scheduled a retry');
  }
  for (const status of [401, 403]) {
    await board.refresh();
    board.open(trigger);
    check(!layer.hidden, 'The pending panel must be open before testing authorization denial');
    readInbox = async () => { throw denied(status); };
    await board.refresh();
    check(board.count('release') === 0 && layer.hidden && trigger.hidden && retries === 0,
      `HTTP ${status} did not clear the Inbox and close its pending panel`);
  }

  items = [approval];
  board.setContext('release', 'approver');
  await board.refresh();
  const inline = board.inlinePolicyCard(approval);
  const approvalActions = (card) => [...card.querySelectorAll('.board-inbox-actions button')].map(
    (control) => [control.value, control.textContent],
  );
  const expectApprovalActions = (entry, expected) => {
    for (const card of [board.inlinePolicyCard(entry), item]) {
      check(JSON.stringify(approvalActions(card)) === JSON.stringify(expected),
        'The inline card and Needs you must show the same authorized approval options');
    }
  };
  board.open(trigger);
  expectApprovalActions(approval, [['allow_once', 'Allow once'], ['deny', 'Deny']]);
  const adminApproval = { ...approval, canSaveRule: true };
  items = [adminApproval];
  await board.refresh();
  expectApprovalActions(adminApproval, [['allow_once', 'Allow once'], ['always_allow', 'Allow for this Flock'], ['deny', 'Deny']]);
  const staleAdminCard = board.inlinePolicyCard(adminApproval);
  conversation.append(staleAdminCard);
  const expired = { ...approval, status: 'expired', canDecide: false };
  items = [expired];
  await board.refresh();
  check(approvalActions(board.inlinePolicyCard(expired)).length === 0 && board.itemsFor('release').length === 1,
    'A requester must still see a read-only expired inline card');
  check(board.count('release') === 0 && trigger.hidden && layer.hidden,
    'An expired approval must leave the requester’s Needs you queue');
  const adminExpired = { ...adminApproval, status: 'expired' };
  items = [adminExpired];
  await board.refresh();
  board.open(trigger);
  expectApprovalActions(adminExpired, [['allow_next_time', 'Allow next time for this Flock']]);
  items = [approval];
  await board.refresh();
  const beforeRule = submissions().length;
  staleAdminCard.querySelector('button[value=always_allow]').click();
  check(submissions().length === beforeRule, 'A stale admin card could still send a rule decision after permission changed');
  staleAdminCard.remove();
  board.close();
  conversation.append(inline);
  const allowOnce = inline.querySelector('button[value=allow_once]');
  const beforeApproval = outcomes.length;
  allowOnce.click();
  rejectApproval(new Error('request_changed'));
  await settled();
  check(outcomes.length === beforeApproval + 1 && outcomes.at(-1).result.error,
    'The original viewer did not receive their inline approval error');
  allowOnce.click();
  board.setContext('release', 'next-viewer');
  await board.refresh();
  rejectApproval(new Error('request_changed'));
  await settled();
  check(outcomes.length === beforeApproval + 1, 'A previous viewer’s inline approval error reached the new viewer');
}

function liveFixture() {
  const bot = { id: 'release', name: 'Release', model: 'demo', latestIncomingEventId: 0,
    presence: 'waiting', preview: 'Open a pull request' };
  const approval = { botId: bot.id, botName: bot.name, itemKind: 'policy_approval', itemId: 2, taskId: 2, waitId: 2,
    targetRevision: 1, targetGeneration: 1, action: 'repository.pr', target: 'team/guide',
    requestTitle: 'repository.pr · team/guide', conversationEventId: 4,
    prompt: JSON.stringify(['git_update_pr', {prNumber: 42, state: 'closed'}]), canDecide: true, canSaveRule: false, status: 'pending' };
  const limits = { messageBytes: 45, attachments: 1 };
  const fixture = window.inboxFixture = { bot, approval, limits, reads: 0, approvalReady: false, updated: false, failed: false,
    answers: [] };
  window.EventSource = class extends EventTarget {
    constructor(path) {
      super();
      this.path = path;
      fixture.stream = this;
    }
    close() { this.closed = true; }
  };
  window.fetch = async (path, init) => {
    const headers = { 'X-Flock-Viewer': '"viewer"' };
    if (path === '/api/inbox/decide') {
      fixture.answers.push(JSON.parse(init.body));
      return Response.json({ accepted: true });
    }
    if (path === '/api/bots') return Response.json([bot], { headers });
    if (path.startsWith('/api/view?')) {
      const events = [{id: 4, taskId: 0, time: 1, kind: 'conversation_message', data: { text: 'Open a pull request' }}];
      return Response.json({ bot, events, olderBefore: 0, presence: 'idle', sessionTasks: [], activeTasks: [],
        historyCursor: 0, sessionCursor: 0, canDecide: true, composerPerson: 'viewer', limits }, { headers });
    }
    if (path === '/api/inbox') {
      fixture.reads++;
      if (fixture.updated && !fixture.failed) {
        fixture.failed = true;
        return Response.json({ error: 'server_error' }, { status: 503 });
      }
      return Response.json({ items: fixture.updated || !fixture.approvalReady ? [] : [approval] });
    }
    throw new Error('Unexpected route ' + path);
  };
}

async function exerciseLiveRetry() {
  const fixture = window.inboxFixture;
  const trigger = document.getElementById('needs-you');
  const panel = document.getElementById('decision-layer');
  async function waitFor(predicate, error) {
    const deadline = performance.now() + 3500;
    while (!predicate()) {
      if (performance.now() >= deadline) throw new Error(error);
      await new Promise(resolve => setTimeout(resolve, 25));
    }
  }
  await waitFor(() => fixture.stream?.path === '/api/events?bot=release' && fixture.reads > 0,
    'The Inbox did not load on the Bot stream');
  const stream = fixture.stream;
  await waitFor(() => document.getElementById('event-4'), 'The conversation message did not appear');
  const byId = (id) => document.getElementById(id);
  const { messageBytes, attachments } = fixture.limits;
  const message = byId('message');
  const send = byId('send');
  const notice = byId('notice');
  const editMessage = (value) => {
    message.value = value;
    message.dispatchEvent(new Event('input', { bubbles: true }));
  };
  const atLimit = '界'.repeat(Math.floor(messageBytes / 3)) + 'x'.repeat(messageBytes % 3);
  editMessage(atLimit);
  if (send.disabled) throw new Error(`The composer rejected ${messageBytes} bytes at its limit`);
  editMessage(atLimit + 'x');
  if (!send.disabled || !notice.textContent.includes(`${messageBytes} bytes`))
    throw new Error(`The composer ignored the ${messageBytes}-byte limit from the view`);
  editMessage('');
  const canvas = new OffscreenCanvas(1, 1);
  canvas.getContext('2d').fillRect(0, 0, 1, 1);
  const screenshot = await canvas.convertToBlob();
  const clipboardData = new DataTransfer();
  for (let index = 0; index <= attachments; index++) {
    clipboardData.items.add(new File([screenshot], `Screenshot-${index}.png`, { type: screenshot.type }));
  }
  message.dispatchEvent(new ClipboardEvent('paste', { clipboardData, bubbles: true, cancelable: true }));
  const previews = byId('screenshot-previews');
  await waitFor(() => previews.childElementCount && byId('attach-screenshots').getAttribute('aria-disabled') === 'false',
    'Pasted screenshots did not finish staging');
  if (previews.childElementCount !== attachments || !notice.textContent.includes(`Attach up to ${attachments}`))
    throw new Error('The composer ignored the attachment limit from the view');
  previews.querySelector('.remove-screenshot').click();

  const reads = fixture.reads;
  fixture.approvalReady = true;
  stream.dispatchEvent(new Event('ready'));
  await waitFor(() => fixture.reads > reads, 'The ready stream did not catch up');
  const approvalCard = () => document.querySelector('.policy-inline-card');
  await waitFor(approvalCard, 'A late Inbox response did not show its approval in the conversation');
  const badge = document.querySelector('#bot-list .decision-count');
  if (badge.hidden || badge.textContent !== '1') throw new Error('The Bot row did not count the approval');
  const { offsetWidth: width, offsetHeight: height } = badge;
  if (width < 24 || height < 24) throw new Error('The count button is smaller than 24 × 24 pixels');
  if (document.querySelectorAll('.policy-inline-card').length !== 1 || !approvalCard().textContent.includes('Pull request: 42') ||
      approvalCard().querySelector('button[value=always_allow]') ||
      ![...approvalCard().querySelectorAll('button')].some(button => button.textContent === 'Allow once'))
    throw new Error('The approval card duplicated the request or displayed the wrong action');
  const review = [...document.querySelectorAll('#wait-list .wait-row')].find(row => row.textContent.includes('Approval needed'));
  if (!review) throw new Error('The approval disappeared from Needs you');
  review.click();
  if (panel.hidden || !panel.textContent.includes('Pull request: 42') || !panel.textContent.includes('State: closed') ||
      panel.querySelector('button[value=always_allow]') ||
      ![...panel.querySelectorAll('button')].some(button => button.textContent === 'Allow once'))
    throw new Error('Needs you did not open the exact approval with its requested change');
  fixture.updated = true;
  stream.dispatchEvent(new MessageEvent('change', { data: '{"list":true,"bot":"release"}' }));
  await waitFor(() => fixture.failed, 'The live invalidation did not fetch the Inbox');
  if (trigger.hidden || panel.hidden) throw new Error('A transient Inbox failure cleared the pending decision');
  await waitFor(() => trigger.hidden && panel.hidden, 'The Inbox stayed stale with a healthy stream after HTTP 503');
  if (!badge.hidden) throw new Error('The Bot kept its count after the approval closed');
  if (approvalCard()) throw new Error('Resolving the approval left its card in the conversation');
  if (stream.closed || fixture.stream !== stream) throw new Error('The Inbox recovered by reconnecting its event stream');
}

const assets = new URL('../assets/', import.meta.url);
const read = (name) => readFile(new URL(name, assets), 'utf8');
const index = await read('index.html');
const withScript = (html, script) => html.replace('<script type="module" src="/app.js"></script>', () => script);
const boardPage = async () => withScript(index.replace(/<link\b[^>]*>/g, ''), `
  <style>${(await Promise.all(['style.css', 'sidebar.css', 'conversation.css', 'composer.css', 'dialog.css',
    'board-inbox.css'].map(read))).join('')}</style>
  <script type="module">
    import { mountBoardInbox } from ${JSON.stringify(new URL('board-inbox.js', assets).href)};
    try {
      await (${exercise})(mountBoardInbox);
      document.documentElement.dataset.flockResult = 'pass';
    } catch (error) {
      document.documentElement.dataset.flockResult = error.message;
    }
  </script>`);
const livePage = withScript(index, `
  <script>
    const reportBrowserResult = window.fetch.bind(window);
    (${liveFixture})();
  </script>
  <script type="module">
    try {
      await import('/app.js');
      await (${exerciseLiveRetry})();
      await reportBrowserResult('/result?passed');
    } catch (error) {
      await reportBrowserResult('/result?error=' + encodeURIComponent(error.message));
    }
  </script>`);
const contentTypes = { '.js': 'text/javascript', '.mjs': 'text/javascript', '.css': 'text/css', '.svg': 'image/svg+xml' };
async function testLive(browserArgs) {
  const server = createServer(async (request, response) => {
    const { pathname, searchParams } = new URL(request.url, 'http://localhost');
    if (pathname === '/result') {
      response.writeHead(204).end();
      server.emit('browserResult', searchParams.get('error'));
      return;
    }
    if (pathname === '/') return response.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' }).end(livePage);
    try {
      const asset = await read('.' + pathname);
      response.writeHead(200, { 'Content-Type': contentTypes[extname(pathname)] ?? 'application/octet-stream' }).end(asset);
    } catch {
      response.writeHead(404).end();
    }
  });
  let chrome;
  try {
    server.listen(0, '127.0.0.1');
    await once(server, 'listening');
    const url = `http://127.0.0.1:${server.address().port}/?bot=release`;
    chrome = spawn(process.argv[2], [...browserArgs, url], { stdio: 'ignore' });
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
  }
}

if (process.argv[3] === 'live') {
  const directory = await mkdtemp(join(tmpdir(), 'flock-board-inbox-dom-'));
  try {
    await testLive(['--headless', '--disable-gpu', '--no-first-run', '--disable-background-networking', `--user-data-dir=${directory}`]);
  } finally {
    await rm(directory, { recursive: true, force: true });
  }
} else {
  requirePass(await dumpFixture(process.argv[2], await boardPage()), 'The browser did not finish the DOM checks');
}
