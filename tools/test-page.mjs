import fs from 'node:fs';
/* Runs the page's own script against a stub DOM and drives the queue button.
 *
 * Why this exists: "I selected a file, pressed 加入下载队列, nothing happened"
 * was not a backend failure. Every answer the button produced - "pick something
 * first", "queued 3", the reason a link failed - was written into the *account*
 * card's status line, which sits above the QR image and the whole cookie block,
 * so it was always off-screen. A screenshot of the page cannot catch that; a
 * test that presses the button and looks at what the user would see, can.
 *
 * The page ships inside the ELF and cannot be unit-tested any other way, so the
 * script is extracted from index.html and run in a vm with just enough DOM. No
 * jsdom, no network: every request is answered from the table below.
 *
 *   node tools/test-page.mjs
 */


import vm from 'node:vm';

const HTML_URL = new URL('../assets/index.html', import.meta.url);
const html = fs.readFileSync(HTML_URL, 'utf8');
const inline = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
if (inline.length !== 1) {
  console.error(`expected exactly one inline script, found ${inline.length}`);
  process.exit(1);
}

/* ------------------------------------------------------------ DOM stub */

let failures = 0;
function check(name, cond, detail) {
  if (cond) {
    console.log(`  ok   ${name}`);
  } else {
    failures++;
    console.log(`  FAIL ${name}${detail ? ' — ' + detail : ''}`);
  }
}

function makeNode(tag) {
  const node = {
    tagName: String(tag).toUpperCase(),
    id: '',
    className: '',
    style: {},
    value: '',
    disabled: false,
    checked: false,
    type: '',
    textContent: '',
    children: [],
    onclick: null,
    onchange: null,
    appendChild(child) {
      this.children.push(child);
      return child;
    },
    /* The baidu QR <img> is cleared with removeAttribute('src') rather than
     * src = '', because an empty src makes a real browser fetch the page URL
     * itself. The stub has no attribute store, so it keeps them in a bag. */
    setAttribute(k, v) {
      this[k] = v;
    },
    getAttribute(k) {
      return this[k];
    },
    removeAttribute(k) {
      delete this[k];
    },
    getElementsByTagName(want) {
      const out = [];
      const walk = (n) => {
        for (const c of n.children) {
          if (c.tagName === String(want).toUpperCase()) out.push(c);
          walk(c);
        }
      };
      walk(this);
      return out;
    },
  };
  /* Real DOM drops the children when textContent or innerHTML is assigned, and
   * the page relies on that to clear the listing and the task list. */
  let text = '';
  Object.defineProperty(node, 'textContent', {
    get() {
      return text;
    },
    set(v) {
      text = v === null || v === undefined ? '' : String(v);
      if (!text) node.children.length = 0;
    },
  });
  Object.defineProperty(node, 'innerHTML', {
    get() {
      return text;
    },
    set(v) {
      text = v === null || v === undefined ? '' : String(v);
      if (!text) node.children.length = 0;
    },
  });
  return node;
}

const byId = new Map();
function nodeFor(id) {
  if (!byId.has(id)) byId.set(id, makeNode('div'));
  return byId.get(id);
}

/* 0.31.0：队列顶部的进度面板（每个来源页一份）：容器 + 文字 + 进度条 + 填充。
 * 解压/安装/完成说明共用这一块，安装开始后替换解压进度条。 */
const qprog = {};
for (const key of ['drive', 'baidu', 'link']) {
  const box = makeNode('div');
  box.style.display = 'none';
  box.setAttribute('data-src', key);
  const text = makeNode('div');
  text.setAttribute('data-src', key);
  const bar = makeNode('div');
  bar.style.display = 'none';
  bar.setAttribute('data-src', key);
  const fill = makeNode('i');
  fill.setAttribute('data-src', key);
  qprog[key] = { box, text, bar, fill };
}
const qprogNodes = ['drive', 'baidu', 'link'].map((k) => qprog[k].box);
const qprogTextNodes = ['drive', 'baidu', 'link'].map((k) => qprog[k].text);
const qprogBarNodes = ['drive', 'baidu', 'link'].map((k) => qprog[k].bar);
const qprogFillNodes = ['drive', 'baidu', 'link'].map((k) => qprog[k].fill);
const progShown = (key) => qprog[key].box.style.display === 'block';
const progText = (key) => qprog[key].text;
const progBar = (key) => qprog[key].bar;
const progFill = (key) => qprog[key].fill;
const allProgHidden = () => ['drive', 'baidu', 'link'].every((k) => !progShown(k));

const document = {
  title: '',
  getElementById: (id) => nodeFor(id),
  createElement: (tag) => makeNode(tag),
  createTextNode: (t) => {
    const n = makeNode('#text');
    n.textContent = t;
    return n;
  },
  /* The page's tab navigation and pane switching query by class. The stub has
   * no HTML parser, so these return the elements the script binds to rather
   * than a real selector match. */
  querySelectorAll: (sel) => {
    if (sel === '.qprog') return qprogNodes.slice();
    if (sel === '.qprog-text') return qprogTextNodes.slice();
    if (sel === '.qprog-bar') return qprogBarNodes.slice();
    if (sel === '.qprog-fill') return qprogFillNodes.slice();
    if (sel === '.nav-item') {
      const out = [];
      for (const name of ['status', 'drive', 'dl', 'log']) {
        const n = makeNode('button');
        n.setAttribute = (k, v) => { n[k] = v; };
        n.getAttribute = (k) => n[k];
        n.setAttribute('data-pane', name);
        n.className = 'nav-item';
        out.push(n);
      }
      return out;
    }
    if (sel === '.pane') {
      const out = [];
      for (const name of ['status', 'drive', 'dl', 'log']) {
        const n = makeNode('section');
        n.id = 'pane-' + name;
        n.className = 'pane';
        out.push(n);
      }
      return out;
    }
    return [];
  },
  querySelector: () => null,
};

/* --------------------------------------------------------- XHR + routes */

const requests = [];
let route = () => ({ status: 200, text: '{}' });

class FakeXHR {
  constructor() {
    this.headers = {};
    this.status = 0;
    this.responseText = '';
    this.timeout = 0;
  }
  open(method, url) {
    this.method = method;
    this.url = url;
  }
  setRequestHeader(k, v) {
    this.headers[k] = v;
  }
  send(body) {
    this.body = body === undefined ? null : body;
    requests.push(this);
  }
  /* Not called by send(): the test drains the queue itself, so it can decide
   * what each endpoint answers and in what order.
   *
   * onload fires for *any* complete response, including 4xx/5xx - that is what
   * XHR does, and the page branches on xhr.status inside onload. Routing a 500
   * to onerror here would test a branch the browser never takes. */
  deliver() {
    const r = route(this.method, this.url, this.body);
    this.status = r.status;
    this.responseText = r.text;
    if (this.onload) this.onload();
  }
}

/* Ticking a row toggles it, so a failure that leaves the selection alone (on
 * purpose: the user may want to retry) has to be accounted for before the next
 * press. */
function ensureChecked(row) {
  const cb = row.children.find((c) => c.tagName === 'INPUT');
  if (!cb.checked) row.onclick({ target: row.children[1] });
  return cb;
}

function drain(limit = 50) {
  for (let i = 0; i < limit && requests.length; i++) {
    const next = requests.shift();
    next.deliver();
  }
}

const timers = [];
const context = {
  document,
  window: {
    event: null,
    prompt: () => null,
    qrCode: { encode: () => ({ size: 1, modules: [[0]] }), darkRuns: () => [] },
  },
  XMLHttpRequest: FakeXHR,
  setInterval: (fn, ms) => {
    const t = { fn, ms, cleared: false };
    timers.push(t);
    return t;
  },
  clearInterval: (t) => {
    if (t) t.cleared = true;
  },
  setTimeout: (fn) => {
    const t = { fn, cleared: false };
    timers.push(t);
    return t;
  },
  clearTimeout: (t) => {
    if (t) t.cleared = true;
  },
  Date,
  Math,
  JSON,
  console,
  parseInt,
  parseFloat,
  isNaN,
  encodeURIComponent,
  decodeURIComponent,
  Error,
};
context.window.document = document;
context.globalThis = context;

/* ------------------------------------------------------------- the page */

const LIST_ENTRIES = [
  { fid: 'f1', name: '第一集.mkv', size: 734003200, dir: false },
  { fid: 'd1', name: '第二季', size: 0, dir: true },
  { fid: 'f2', name: '花絮.mp4', size: 10485760, dir: false },
];

const DEFAULTS = {
  '/api/quark/status': () => ({ ok: true, logged_in: true, nickname: '测试' }),
  '/api/quark/list': () => ({ ok: true, entries: LIST_ENTRIES }),
  '/api/dl/list': () => ({ ok: true, tasks: [] }),
  '/api/diag': () => ({ version: '0.4.6', build: 'test', pid: 1, dl: {} }),
};

let addAnswer = { ok: true, queued: 1, failed: 0 };
route = (method, url) => {
  const path = url.split('?')[0];
  if (path === '/api/quark/add') return { status: 200, text: JSON.stringify(addAnswer) };
  const d = DEFAULTS[path];
  return { status: 200, text: JSON.stringify(d ? d() : {}) };
};

vm.createContext(context);
vm.runInContext(inline[0][1], context, { filename: 'index.html#script' });
drain();

/* --------------------------------------------------------------- checks */

console.log('列表渲染');
const list = nodeFor('qList');
check('三条记录都渲染出来', list.children.length === LIST_ENTRIES.length,
      `got ${list.children.length}`);

const row0 = list.children[0];
const cb0 = row0.children.find((c) => c.tagName === 'INPUT');
const nm0 = row0.children.find((c) => c.tagName === 'SPAN');
check('第一行有复选框和文件名', !!cb0 && !!nm0);
check('未选中时行没有高亮', !/\bon\b/.test(row0.className), row0.className);

console.log('\n未勾选就点「加入下载队列」');
const btn = nodeFor('qAdd');
/* The stub has no HTML parser, so the button's own idle label is seeded here:
 * it is the text the page restores after a run. */
btn.textContent = '加入下载队列';
const labelBefore = btn.textContent;
const msg = nodeFor('qAddMsg');
check('提示元素在网盘卡里（不是账号卡的 qMsg）', !!msg);
btn.onclick();
check('立刻给出可见提示', /先在上面勾选/.test(msg.textContent), msg.textContent);
check('提示是显示状态', msg.style.display === 'block', msg.style.display);
check('提示用错误色', msg.style.color === '#f87171', msg.style.color);
check('没有发请求', requests.length === 0, `${requests.length} 个请求`);

console.log('\n勾选一行（点整行，不是点小方框）');
row0.onclick({ target: nm0 });
check('复选框被勾上', cb0.checked === true);
check('行有高亮', /\bon\b/.test(row0.className), row0.className);
const selLabel = nodeFor('qSel');
check('已选 1 项', /已选 1 项/.test(selLabel.textContent), selLabel.textContent);
check('已选数量变色', selLabel.style.color === '#7aa2ff', selLabel.style.color);

console.log('\n目录行：整行只做勾选，进目录另有按钮');
const row1 = list.children[1];
const cb1 = row1.children.find((c) => c.tagName === 'INPUT');
const nm1 = row1.children.find((c) => c.tagName === 'SPAN');
const go1 = row1.children.find((c) => c.tagName === 'BUTTON');
check('目录行右边有「进入」按钮', !!go1 && go1.textContent === '进入',
      go1 && go1.textContent);
check('目录名后面不带斜杠', !!nm1 && nm1.textContent === '第二季', nm1 && nm1.textContent);
requests.length = 0;
row1.onclick({ target: nm1 });
check('点目录名只是勾选它（不再进去）', cb1.checked === true, String(cb1.checked));
check('点名字没有顺手列一次目录',
      !requests.some((r) => r.url.indexOf('/api/quark/list') === 0),
      requests.map((r) => r.url).join(','));
check('勾上目录是在原有勾选上追加（这里 f1 + 目录 = 2）',
      /已选 2 项/.test(nodeFor('qSel').textContent),
      nodeFor('qSel').textContent);
/* 让后面的用例从"只勾了 f1"开始 */
cb1.checked = false;
if (cb1.onchange) cb1.onchange();
check('取消勾选后回到 1 项', /已选 1 项/.test(nodeFor('qSel').textContent),
      nodeFor('qSel').textContent);
drain();

console.log('\n勾选后点「加入下载队列」');
requests.length = 0;
btn.onclick();
check('按钮被禁用', btn.disabled === true);
check('按钮显示进度而不是静止', /^处理中 \d+ 秒$/.test(btn.textContent), btn.textContent);
const pending = requests.find((r) => r.url.split('?')[0] === '/api/quark/add');
check('请求发到了 /api/quark/add', !!pending);
check('items 带上了勾选的文件 id', !!pending && /items=f1%09/.test(pending.body),
      pending && pending.body);
check('items 带上了 d/f 标记', !!pending && /%09f(&|$)/.test(pending.body),
      pending && pending.body);
/* 0.12.2: the default is its own subdirectory, not /data/homebrew itself. */
check('请求里带了保存目录', !!pending && /dir=%2Fdata%2Fhomebrew%2FPandownload(&|$)/.test(pending.body),
      pending && pending.body);
check('等待时也告诉用户在干什么', /正在加入队列/.test(msg.textContent), msg.textContent);

addAnswer = { ok: true, queued: 1, failed: 0 };
pending.deliver();
check('按钮恢复原样', btn.disabled === false && btn.textContent === labelBefore,
      btn.textContent);
check('结果写在按钮旁边', /已加入 1 个任务/.test(msg.textContent), msg.textContent);
check('成功用绿色', msg.style.color === '#4ade80', msg.style.color);
check('勾选被清空', pending && /已选 0 项/.test(selLabel.textContent), selLabel.textContent);

console.log('\n后端一个都没换到直链');
route = (method, url) => {
  const path = url.split('?')[0];
  if (path === '/api/quark/add') {
    return {
      status: 200,
      text: JSON.stringify({ ok: true, queued: 0, failed: 1, error: '一个直链都没换到' }),
    };
  }
  const d = DEFAULTS[path];
  return { status: 200, text: JSON.stringify(d ? d() : {}) };
};
const list2 = nodeFor('qList');
drain();
const row0b = list2.children[0];
ensureChecked(row0b);
requests.length = 0;
btn.onclick();
const second = requests.find((r) => r.url.split('?')[0] === '/api/quark/add');
check('第二次请求已发出', !!second);
second.deliver();
check('失败原因显示出来', /一个直链都没换到/.test(msg.textContent), msg.textContent);
check('失败用错误色', msg.style.color === '#f87171', msg.style.color);
check('失败后按钮可用', btn.disabled === false);

console.log('\n网络层直接失败');
route = (method, url) => {
  if (url.split('?')[0] === '/api/quark/add') return { status: 500, text: 'boom' };
  const d = DEFAULTS[url.split('?')[0]];
  return { status: 200, text: JSON.stringify(d ? d() : {}) };
};
drain();
const list3 = nodeFor('qList');
const row0c = list3.children[0];
ensureChecked(row0c);
requests.length = 0;
btn.onclick();
const third = requests.find((r) => r.url.split('?')[0] === '/api/quark/add');
third.deliver();
check('HTTP 错误也说得出来', /加入失败/.test(msg.textContent) && /500/.test(msg.textContent),
      msg.textContent);
check('并且带上了耗时', /用时 \d+ 秒/.test(msg.textContent), msg.textContent);

console.log('\n队列按顶层文件夹分组');
/* Feed the queue a mix of folder tasks (relative-path names) and a bare file,
 * then run the queue poll and inspect the DOM the page built. */
DEFAULTS['/api/dl/list'] = () => ({
  ok: true,
  tasks: [
    { id: 1, state: 'queued', done: 0, total: 100, attempts: 0, name: '剧集/第01话/第01集.mkv', dir: '/data/homebrew', exists: null },
    { id: 2, state: 'done', done: 100, total: 100, attempts: 0, name: '剧集/第02话/第01集.mkv', dir: '/data/homebrew', exists: true },
    { id: 3, state: 'queued', done: 0, total: 50, attempts: 0, name: '音乐/专辑/单曲.mp3', dir: '/data/homebrew', exists: null },
    { id: 4, state: 'queued', done: 0, total: 200, attempts: 0, name: '单文件.bin', dir: '/data/homebrew', exists: null },
  ],
});
route = (method, url) => {
  const d = DEFAULTS[url.split('?')[0]];
  return { status: 200, text: JSON.stringify(d ? d() : {}) };
};
drain(); /* pollQueue was scheduled at start-up; run it against the new list */
const tasksHost = nodeFor('tasks');
const grps = tasksHost.children.filter((c) => c.className.indexOf('grp') === 0);
check('两个文件夹分组', grps.length === 2, `got ${grps.length}`);
const head0 = grps[0].children.find((c) => c.className === 'grp-head');
check('第一个分组标题是「剧集」',
      !!head0 && head0.children.some((c) => c.className === 'grp-title' && c.textContent === '剧集'));
check('分组计数是 done/总数',
      !!head0 && head0.children.some((c) => c.className === 'grp-count' && c.textContent === '1 / 2'));
const flat = tasksHost.children.filter((c) => c.className === 'task');
check('裸文件仍平铺', flat.length === 1);
check('分组默认折叠', !/\bopen\b/.test(grps[0].className), grps[0].className);
/* Clicking the header toggles the open class. */
const head = grps[0].children.find((c) => c.className === 'grp-head');
head.onclick();
check('点击后展开', /\bopen\b/.test(grps[0].className), grps[0].className);
/* The 2s pollQueue rebuilds the whole list; the open choice must survive it
 * instead of snapping shut. Re-run the poll and re-grab the freshly-built node. */
drain();
const grps2 = nodeFor('tasks').children.filter((c) => c.className.indexOf('grp') === 0);
check('刷新后展开态保持', /\bopen\b/.test(grps2[0].className), grps2[0].className);
const head2 = grps2[0].children.find((c) => c.className === 'grp-head');
head2.onclick();
check('刷新后再点收起', !/\bopen\b/.test(grps2[0].className), grps2[0].className);

console.log('\n勾选文件夹时，文件夹名作为 d 标记一起发出');
/* The folder row's checkbox is the way in (its name span navigates). The name
 * must travel as the tab field so the backend can use it as the root prefix of
 * the recreated tree - without it the folder vanishes and its files land loose. */
route = (method, url) => {
  const path = url.split('?')[0];
  if (path === '/api/quark/add') return { status: 200, text: JSON.stringify(addAnswer) };
  const d = DEFAULTS[path];
  return { status: 200, text: JSON.stringify(d ? d() : {}) };
};
requests.length = 0;
drain(); /* settle any queued poll before the selection below */
const listD = nodeFor('qList');
/* The "network layer failed" test above left f1 ticked (a failure keeps the
 * selection so the user can retry). Untick it so the folder is the only pick. */
const f1Row = listD.children[0];
const f1Cb = f1Row.children.find((c) => c.tagName === 'INPUT');
if (f1Cb.checked) { f1Cb.checked = false; if (f1Cb.onchange) f1Cb.onchange(); }
const folderRow = listD.children[1]; /* 第二季 (d1) */
const folderCb = folderRow.children.find((c) => c.tagName === 'INPUT');
folderCb.checked = true;
if (folderCb.onchange) folderCb.onchange();
check('只勾选了文件夹一行', /已选 1 项/.test(selLabel.textContent), selLabel.textContent);
requests.length = 0;
btn.onclick();
const dirReq = requests.find((r) => r.url.split('?')[0] === '/api/quark/add');
check('文件夹请求发到了 /api/quark/add', !!dirReq);
check('items 把文件夹 id 和 d 标记一起发出',
      !!dirReq && /items=d1%09/.test(dirReq.body) && /%09d/.test(dirReq.body),
      dirReq && dirReq.body);
check('items 把文件夹名当第二段发出',
      !!dirReq && /items=d1%09%E7%AC%AC%E4%BA%8C%E5%AD%A3%09d/.test(dirReq.body),
      dirReq && dirReq.body);

console.log('\n暂停/继续/取消 与 速度显示');
/* A running task shows 暂停 + 取消, and its meta line carries a speed. */
DEFAULTS['/api/dl/list'] = () => ({
  ok: true, limit_drive: 2, limit_link: 2,
  tasks: [
    { id: 10, state: 'running', done: 5000000, total: 10000000, attempts: 1, speed: 2400000, name: '剧集/第01话.mkv', dir: '/data/homebrew', exists: null },
    { id: 11, state: 'queued', done: 0, total: 50, attempts: 0, speed: 0, name: '单文件.bin', dir: '/data/homebrew', exists: null },
  ],
});
route = (method, url) => {
  const path = url.split('?')[0];
  const d = DEFAULTS[path];
  return { status: 200, text: JSON.stringify(d ? d() : {}) };
};
drain();
const tHost = nodeFor('tasks');
const grpNodes = tHost.children.filter((c) => c.className.indexOf('grp') === 0);
const runGrp = grpNodes[0];
const runTask = runGrp.children.find((c) => c.className === 'grp-body').children[0];
const runBtns = runTask.getElementsByTagName('BUTTON');
check('下载中有暂停和取消两个按钮', runBtns.length === 2, `got ${runBtns.length}`);
check('第一个按钮是「暂停」', runBtns.some((b) => b.textContent === '暂停'));
check('有「取消」按钮', runBtns.some((b) => b.textContent === '取消'));
const runMeta = runTask.children.find((c) => c.className === 'meta');
check('下载中显示速度', !!runMeta && /\/s/.test(runMeta.textContent), runMeta && runMeta.textContent);
const grpHead0 = runGrp.children.find((c) => c.className === 'grp-head');
check('文件夹头显示聚合速度', !!grpHead0 && grpHead0.children.some((c) => c.className === 'grp-speed'),
      grpHead0 && grpHead0.children.map((c) => c.className + ':' + c.textContent).join('|'));

/* 点「暂停」发 /api/dl/pause，点「继续」发 /api/dl/resume，取消发 /api/dl/cancel。 */
requests.length = 0;
const pauseBtn = runBtns.find((b) => b.textContent === '暂停');
pauseBtn.onclick();
let pauseReq = requests.find((r) => r.url.split('?')[0] === '/api/dl/pause');
check('点暂停发到 /api/dl/pause', !!pauseReq);
requests.length = 0;
const cancelBtn = runBtns.find((b) => b.textContent === '取消');
cancelBtn.onclick();
const cancelReq = requests.find((r) => r.url.split('?')[0] === '/api/dl/cancel');
check('点取消发到 /api/dl/cancel', !!cancelReq);
requests.length = 0;

/* 暂停态的任务显示「继续」。触发一次 pollQueue 渲染（借 clear 按钮的回调）。 */
DEFAULTS['/api/dl/list'] = () => ({
  ok: true, limit_drive: 2, limit_link: 2,
  tasks: [
    { id: 10, state: 'paused', done: 5000000, total: 10000000, attempts: 1, speed: 0, name: '剧集/第01话.mkv', dir: '/data/homebrew', exists: null },
  ],
});
requests.length = 0;
nodeFor('clear').onclick(); /* posts /api/dl/clear then re-polls the queue */
drain();
const pGrp = nodeFor('tasks').children.find((c) => c.className.indexOf('grp') === 0);
const pTask = pGrp.children.find((c) => c.className === 'grp-body').children[0];
const pBtns = pTask.getElementsByTagName('BUTTON');
check('暂停态显示「继续」', pBtns.some((b) => b.textContent === '继续'));
check('暂停态仍有「取消」', pBtns.some((b) => b.textContent === '取消'));
requests.length = 0;
const resumeBtn = pBtns.find((b) => b.textContent === '继续');
resumeBtn.onclick();
const resumeReq = requests.find((r) => r.url.split('?')[0] === '/api/dl/resume');
check('点继续发到 /api/dl/resume', !!resumeReq);

console.log('\n并发数选择器');
/* Each page has its own budget, so the selector must say which one it is
 * changing and must not smuggle the directory along with it. */
requests.length = 0;
const limitSel = nodeFor('limitSel');
limitSel.value = '3';
if (limitSel.onchange) limitSel.onchange();
const setReq = requests.find((r) => r.url.split('?')[0] === '/api/settings' && /limit=3/.test(r.body));
check('改网盘并发发 limit=3 到 /api/settings', !!setReq, setReq && setReq.body);
check('网盘并发带 src=drive', !!setReq && /(^|&)src=drive(&|$)/.test(setReq.body),
      setReq && setReq.body);
check('改并发不再连带提交目录', !!setReq && !/dir=/.test(setReq.body),
      setReq && setReq.body);
drain();

/* The settings reply carries both budgets, so each selector echoes its own. */
DEFAULTS['/api/settings'] = () => ({
  ok: true, dir: '/data/homebrew/Pandownload', limit_drive: 2, limit_link: 4,
  tasks: 0, running: 0,
});

requests.length = 0;
const limitSel2 = nodeFor('limitSel2');
limitSel2.value = '4';
if (limitSel2.onchange) limitSel2.onchange();
const setReq2 = requests.find((r) => r.url.split('?')[0] === '/api/settings' && /limit=4/.test(r.body));
check('直链页也有并发选择器，改它发 limit=4', !!setReq2, setReq2 && setReq2.body);
check('直链并发带 src=link', !!setReq2 && /(^|&)src=link(&|$)/.test(setReq2.body),
      setReq2 && setReq2.body);
drain();
check('直链并发在原处回显本页那份', /并发数已设为 4/.test(nodeFor('limitState2').textContent),
      nodeFor('limitState2').textContent);

console.log('\n直链下载页');
/* 0.12.4: this pane is now usable on its own - the queue button sits under the
 * paste box instead of making the user switch tabs for them. 0.13.14: the pane
 * is laid out like the drive one, and the queue controls (清掉已完成 …) moved
 * into a second card, so their status echoes go to #bulkState2.
 * 0.28.2: 保存路径只剩状态页一个输入框（#dir），这里不再测直链页自己的保存按钮。 */
check('直链入队用状态页那个保存目录',
      /&dir=' \+ encodeURIComponent\(el\('dir'\)\.value\.trim\(\)\)/.test(
        html.slice(html.indexOf("el('add').onclick = function"))),
      'add() does not read #dir');

requests.length = 0;
nodeFor('clear2').onclick();
const clear2Req = requests.find((r) => r.url.split('?')[0] === '/api/dl/clear');
drain();
check('直链页的「清掉已完成」发到 /api/dl/clear', !!clear2Req);
check('清空后在队列工具栏回显', /已清掉本页已完成的任务/.test(nodeFor('bulkState2').textContent),
      nodeFor('bulkState2').textContent);

console.log('\n两个页面各看各的队列');
/* One queue on the server, two lists on screen: a drive task carries src
 * "drive", a pasted link carries "link". The split is presentation only, so the
 * page must also say out loud that the concurrency limit is shared - otherwise
 * "0 个下载中，5 个等待中" on this page reads like a stuck queue. */
function allText(node) {
  let out = node.textContent || '';
  for (const c of node.children || []) out += ' ' + allText(c);
  return out;
}

DEFAULTS['/api/dl/list'] = () => ({
  ok: true, limit_drive: 4, limit_link: 3,
  tasks: [
    { id: 20, state: 'running', src: 'drive', done: 1, total: 10, attempts: 0, speed: 0, name: '网盘文件.mkv', dir: '/data/homebrew/Pandownload', exists: null },
    { id: 21, state: 'queued', src: 'link', done: 0, total: 10, attempts: 0, speed: 0, name: '直链文件.bin', dir: '/data/homebrew/Pandownload', exists: null },
  ],
});

requests.length = 0;
nodeFor('clear2').onclick(); /* clears this page, then re-polls */
const clearLinkReq = requests.find((r) => r.url === '/api/dl/clear?src=link');
drain();

check('直链页清空只清直链那半（?src=link）', !!clearLinkReq,
      clearLinkReq && clearLinkReq.url);
const driveText = allText(nodeFor('tasks'));
const linkText = allText(nodeFor('tasks2'));
check('网盘页只列网盘任务', /网盘文件/.test(driveText) && !/直链文件/.test(driveText), driveText);
check('直链页只列直链任务', /直链文件/.test(linkText) && !/网盘文件/.test(linkText), linkText);
check('直链页写的是本页自己的并发上限', /并发上限 3 个（本页单独设置）/.test(nodeFor('q2Info').textContent),
      nodeFor('q2Info').textContent);
check('两个选择器各显示各的上限',
      nodeFor('limitSel').value === '4' && nodeFor('limitSel2').value === '3',
      nodeFor('limitSel').value + '/' + nodeFor('limitSel2').value);
check('直链页数出本页有几个任务/几个在跑',
      /本页 1 个任务，0 个下载中/.test(nodeFor('q2Info').textContent),
      nodeFor('q2Info').textContent);

requests.length = 0;
nodeFor('clear').onclick();
const clearDriveReq = requests.find((r) => r.url === '/api/dl/clear?src=drive');
drain();
check('网盘页清空只清网盘那半（?src=drive）', !!clearDriveReq,
      clearDriveReq && clearDriveReq.url);

console.log('\n换层会清掉上一层的勾选（0.12.7）');
/* 真实事故：勾了文件夹 → 点进文件夹（勾没取消，只是看不见了）→ 再勾一个文件
 * → 队列里整个文件夹都进去了。两条防线：换层清空 + 提交时只认当前层。 */
requests.length = 0;
const rowDir = nodeFor('qList').children[1];
const goBtn = rowDir.children.find((c) => c.tagName === 'BUTTON');
goBtn.onclick({ stopPropagation() {} });
check('「进入」发出的是这一级的目录请求',
      !!requests.find((r) => r.url === '/api/quark/list?pdir=d1'),
      requests.map((r) => r.url).join(','));
drain();
check('换层后勾选清零', /已选 0 项/.test(nodeFor('qSel').textContent),
      nodeFor('qSel').textContent);
check('换层后没有行还亮着',
      nodeFor('qList').children.every((r) => !/\bon\b/.test(r.className)),
      nodeFor('qList').children.map((r) => r.className).join('|'));

const innerList = nodeFor('qList');
ensureChecked(innerList.children[0]);
check('在子层只勾了一个文件', /已选 1 项/.test(nodeFor('qSel').textContent),
      nodeFor('qSel').textContent);
requests.length = 0;
nodeFor('qAdd').onclick();
const oneReq = requests.find((r) => r.url.split('?')[0] === '/api/quark/add');
check('子层提交的 items 里没有整个文件夹', !!oneReq && !/d1%09/.test(oneReq.body),
      oneReq && oneReq.body);
const itemsPart = oneReq ? ((oneReq.body.match(/items=([^&]*)/) || [])[1] || '') : '';
check('items 只有一行', itemsPart.split('%0A').length === 1, itemsPart);
drain();

console.log('\n批量暂停 / 全部取消（0.12.8）');
/* 一页两个按钮，只动本页这一半；「全部暂停」在本页全停了以后变成「全部继续」；
 * 「全部取消」要两下确认，因为它是真删 .part。 */
DEFAULTS['/api/dl/list'] = () => ({
  ok: true, limit_drive: 2, limit_link: 2,
  tasks: [
    { id: 30, state: 'running', src: 'drive', done: 5, total: 10, attempts: 0, speed: 100, name: '网盘A.mkv', dir: '/d', exists: null },
    { id: 31, state: 'queued', src: 'drive', done: 0, total: 10, attempts: 0, speed: 0, name: '网盘B.mkv', dir: '/d', exists: null },
    { id: 32, state: 'running', src: 'link', done: 1, total: 10, attempts: 0, speed: 50, name: '直链A.bin', dir: '/d', exists: null },
    { id: 33, state: 'queued', src: 'link', done: 0, total: 10, attempts: 0, speed: 0, name: '直链B.bin', dir: '/d', exists: null },
  ],
});
DEFAULTS['/api/dl/pause'] = () => ({ ok: true, paused: 2 });
DEFAULTS['/api/dl/resume'] = () => ({ ok: true, resumed: 2 });
DEFAULTS['/api/dl/cancel'] = () => ({ ok: true, canceled: 2 });

requests.length = 0;
nodeFor('clear').onclick(); /* 借它触发一轮 pollQueue */
drain();
check('网盘页的批量按钮写着「全部暂停」',
      nodeFor('pauseAll').textContent === '全部暂停', nodeFor('pauseAll').textContent);
check('有任务时批量按钮可用',
      nodeFor('pauseAll').disabled === false && nodeFor('cancelAll').disabled === false);
check('直链页也有自己的一份', nodeFor('pauseAll2').textContent === '全部暂停');

requests.length = 0;
nodeFor('pauseAll').onclick();
const bPause = requests.find((r) => r.url.split('?')[0] === '/api/dl/pause');
check('全部暂停发到 /api/dl/pause', !!bPause, bPause && bPause.url);
check('全部暂停只动网盘那一半',
      !!bPause && /id=all/.test(bPause.url) && /src=drive/.test(bPause.url),
      bPause && bPause.url);
drain();
check('暂停后回显几个', /已暂停 2 个/.test(nodeFor('bulkState').textContent),
      nodeFor('bulkState').textContent);

requests.length = 0;
nodeFor('pauseAll2').onclick();
const bPause2 = requests.find((r) => r.url.split('?')[0] === '/api/dl/pause');
check('直链页的全部暂停带 src=link', !!bPause2 && /src=link/.test(bPause2.url),
      bPause2 && bPause2.url);
drain();

/* 本页都停了，同一颗按钮应该变成「全部继续」，不用去逐条点。 */
DEFAULTS['/api/dl/list'] = () => ({
  ok: true, limit_drive: 2, limit_link: 2,
  tasks: [
    { id: 30, state: 'paused', src: 'drive', done: 5, total: 10, attempts: 0, speed: 0, name: '网盘A.mkv', dir: '/d', exists: null },
    { id: 31, state: 'paused', src: 'drive', done: 0, total: 10, attempts: 0, speed: 0, name: '网盘B.mkv', dir: '/d', exists: null },
    { id: 32, state: 'paused', src: 'link', done: 1, total: 10, attempts: 0, speed: 0, name: '直链A.bin', dir: '/d', exists: null },
  ],
});
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('全停了之后按钮变成「全部继续」',
      nodeFor('pauseAll').textContent === '全部继续', nodeFor('pauseAll').textContent);
requests.length = 0;
nodeFor('pauseAll').onclick();
const bResume = requests.find((r) => r.url.split('?')[0] === '/api/dl/resume');
check('全部继续发到 /api/dl/resume', !!bResume, bResume && bResume.url);
check('全部继续也只管本页', !!bResume && /src=drive/.test(bResume.url), bResume && bResume.url);
drain();

requests.length = 0;
nodeFor('cancelAll').onclick();
check('全部取消第一下不发请求',
      requests.filter((r) => r.url.indexOf('/api/dl/cancel') === 0).length === 0,
      requests.map((r) => r.url).join(','));
check('第一下变成「再点一次确认」', nodeFor('cancelAll').textContent === '再点一次确认',
      nodeFor('cancelAll').textContent);
nodeFor('cancelAll').onclick();
const bCancel = requests.find((r) => r.url.split('?')[0] === '/api/dl/cancel');
check('第二下才发 /api/dl/cancel', !!bCancel, bCancel && bCancel.url);
check('全部取消带 id=all 和 src=drive',
      !!bCancel && /id=all/.test(bCancel.url) && /src=drive/.test(bCancel.url),
      bCancel && bCancel.url);
drain();
check('取消后回显几个', /已取消 2 个/.test(nodeFor('bulkState').textContent),
      nodeFor('bulkState').textContent);

/* 只剩已完成的任务，两颗按钮都该变灰，点了也不能再发请求。 */
DEFAULTS['/api/dl/list'] = () => ({
  ok: true, limit_drive: 2, limit_link: 2,
  tasks: [
    { id: 30, state: 'done', src: 'drive', done: 10, total: 10, attempts: 0, name: '网盘A.mkv', dir: '/d', exists: true },
  ],
});
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('没有在动/暂停的任务时批量按钮变灰',
      nodeFor('pauseAll').disabled === true && nodeFor('cancelAll').disabled === true);
requests.length = 0;
nodeFor('pauseAll').onclick();
nodeFor('cancelAll').onclick();
check('变灰后点它不发请求',
      requests.filter((r) => r.url.indexOf('/api/dl/') === 0).length === 0,
      requests.map((r) => r.url).join(','));

console.log('\n百度页（0.13）');
/* 百度是第三个来源，不是夸克那份的副本：目录按路径走、队列按 src 分桶、
 * 并发与批量操作各有一份。这几条钉住的正是"会和夸克串在一起"的地方。 */
DEFAULTS['/api/baidu/list'] = () => ({
  ok: true, path: '/', start: 0, total: -1,
  entries: [
    { fid: '111', path: '/视频', name: '视频', dir: true, size: 0, updated_at: 0 },
    { fid: '222', path: '/影片.mp4', name: '影片.mp4', dir: false, size: 1024, updated_at: 0 },
  ],
});
requests.length = 0;
nodeFor('bCrumb').children[0].onclick();
/* 先看已经发出的请求，再 drain：drain 会把队列里的请求逐个投递并移出数组。 */
const bListReq = requests.find((r) => r.url.indexOf('/api/baidu/list') === 0);
check('百度页读的是根目录', !!bListReq && /path=%2F/.test(bListReq.url),
      bListReq && bListReq.url);
drain();

const bList = nodeFor('bList');
check('百度目录列出两行', bList.children.length === 2, String(bList.children.length));
const bGo = bList.children[0].getElementsByTagName('BUTTON')
  .find((x) => x.textContent === '进入');
check('百度目录行有「进入」按钮', !!bGo);
requests.length = 0;
if (bGo) bGo.onclick();
const bSubReq = requests.find((r) => r.url.indexOf('/api/baidu/list') === 0);
check('进入子目录发的是路径，不是 id',
      !!bSubReq && /path=%2F%E8%A7%86%E9%A2%91/.test(bSubReq.url),
      bSubReq && bSubReq.url);
drain();
check('进了子目录，面包屑多一级', nodeFor('bCrumb').children.length === 3,
      String(nodeFor('bCrumb').children.length));

/* 回到根，勾一个文件再提交：items 必须是「路径 \t 名字 \t f」。 */
nodeFor('bCrumb').children[0].onclick();
drain();
const bFileRow = nodeFor('bList').children[1];
const bFileCb = bFileRow.children.find((c) => c.tagName === 'INPUT');
bFileCb.checked = true;
if (bFileCb.onchange) bFileCb.onchange();
check('百度页已选 1 项', /已选 1 项/.test(nodeFor('bSel').textContent),
      nodeFor('bSel').textContent);
requests.length = 0;
nodeFor('dir').value = '/data/baidu';
DEFAULTS['/api/baidu/add'] = () => ({
  ok: true, queued: 1, failed: 0, dirs: 0, error: '', raw: '',
});
nodeFor('bAdd').onclick();
const bAddReq = requests.find((r) => r.url === '/api/baidu/add');
check('百度提交发到 /api/baidu/add', !!bAddReq);
check('百度 items 带的是完整路径',
      !!bAddReq && /items=%2F%E5%BD%B1%E7%89%87\.mp4%09/.test(bAddReq.body),
      bAddReq && bAddReq.body);
check('百度入队带上状态页那个保存目录',
      !!bAddReq && /&dir=%2Fdata%2Fbaidu/.test(bAddReq.body),
      bAddReq && bAddReq.body);
drain();

console.log('\n保存路径只在状态页有一个入口');
/* 0.31.3：状态页卡片顺序固定为 运行状态 → 网络自检 → 待机 → 安装方式 → 保存位置 → 结束运行；
 * 夸克 / 百度 / 直链三页的保存路径合并到状态页「保存位置」卡片。 */
const iRun = html.indexOf('<h2>运行状态</h2>');
const iProbe = html.indexOf('<h2>网络自检</h2>');
const iStandby = html.indexOf('<h2>待机</h2>');
const iInst = html.indexOf('<h2>安装方式</h2>');
const iSaveCard = html.indexOf('id="saveDirCard"');
const iExit = html.indexOf('<h2>结束运行</h2>');
check('状态页卡片顺序为运行状态、网络自检、待机、安装方式、保存位置、结束运行',
      iRun >= 0 && iRun < iProbe && iProbe < iStandby && iStandby < iInst &&
      iInst < iSaveCard && iSaveCard < iExit,
      [iRun, iProbe, iStandby, iInst, iSaveCard, iExit].join(','));
check('页面只有一个保存路径输入框',
      (html.match(/id="dir"/g) || []).length === 1 &&
      !/id="(dir2|bDir|saveDir2|bSaveDir|dirState2|bDirState)"/.test(html),
      'removed per-pane path inputs are still present');
for (const pane of ['pane-drive', 'pane-baidu', 'pane-dl']) {
  const body = html.slice(html.indexOf('id="' + pane + '"'));
  check('「' + pane + '」里不再有保存到', body.indexOf('保存到（绝对路径）') < 0);
}

requests.length = 0;
nodeFor('dir').value = '/data/homebrew/Pandownload';
nodeFor('saveDir').onclick();
/* Found before drain(): drain() shifts the queue, so a request is only
 * inspectable while it is still pending. */
const saveReq = requests.find((r) => r.url.split('?')[0] === '/api/settings');
drain();
check('状态页「记住这个目录」发到 /api/settings',
      !!saveReq && /dir=%2Fdata%2Fhomebrew%2FPandownload(&|$)/.test(saveReq.body),
      saveReq && saveReq.body);
check('保存成功后在原处告诉用户存到哪',
      /默认目录已保存/.test(nodeFor('dirState').textContent),
      nodeFor('dirState').textContent);
nodeFor('dir').oninput();
check('改保存目录不再分发到别处（三页已共用 #dir）',
      nodeFor('dir').value === '/data/homebrew/Pandownload');

console.log('\n百度页的队列只放百度任务');
DEFAULTS['/api/dl/list'] = () => ({
  ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 1, bd_conns: 8,
  tasks: [
    { id: 40, state: 'running', src: 'baidu', done: 1, total: 2, attempts: 0,
      speed: 1, name: '影片.mp4', dir: '/d', exists: null },
    { id: 41, state: 'queued', src: 'drive', done: 0, total: 2, attempts: 0,
      speed: 0, name: '夸克.mkv', dir: '/d', exists: null },
  ],
});
requests.length = 0;
nodeFor('clear').onclick();       /* 先发清空，再由回调重新拉一次队列 */
drain();
const bTasks = allText(nodeFor('tasks3'));
check('百度任务进了百度列表', /影片\.mp4/.test(bTasks), bTasks);
check('网盘任务没有跑进百度列表', !/夸克\.mkv/.test(bTasks), bTasks);
check('百度任务没有跑进网盘列表', !/影片\.mp4/.test(allText(nodeFor('tasks'))),
      allText(nodeFor('tasks')));
check('百度页并发选择器读到 limit_baidu',
      nodeFor('limitSel3').value === '1', nodeFor('limitSel3').value);
check('百度页连接数量选择器读到 bd_conns（默认 8）',
      nodeFor('connSel3').value === '8', nodeFor('connSel3').value);

/* 0.18.2：百度下载队列的并发旁新增「连接数量」1–16，默认 8，修改发 bd_conns。 */
const connHtml = html.match(/<select id="connSel3"[\s\S]*?<\/select>/);
const connOpts = connHtml
  ? [...connHtml[0].matchAll(/<option value="(\d+)"/g)].map((m) => Number(m[1]))
  : [];
check('百度队列的「连接数量」紧跟在并发旁、选项 1–16 且默认选中 8',
      /<span class="muted">连接数量<\/span>\s*<select id="connSel3"/.test(html) &&
      /id="limitSel3"[\s\S]*?id="connSel3"/.test(html) &&
      connOpts.length === 16 && connOpts[0] === 1 && connOpts[15] === 16 &&
      /<option value="8" selected>/.test(connHtml ? connHtml[0] : ''),
      connHtml ? connHtml[0].slice(0, 100) : 'no connSel3');

requests.length = 0;
DEFAULTS['/api/settings'] = () => ({
  ok: true, dir: '/data/homebrew/Pandownload', limit_drive: 2, limit_link: 2,
  limit_baidu: 1, bd_conns: 12, tasks: 0, running: 0,
});
const connSel = nodeFor('connSel3');
connSel.value = '12';
if (connSel.onchange) connSel.onchange();
const connReq = requests.find((r) => r.url.split('?')[0] === '/api/settings' &&
                              /(^|&)bd_conns=12(&|$)/.test(r.body || ''));
check('改百度连接数量发 bd_conns=12 到 /api/settings', !!connReq, connReq && connReq.body);
check('改连接数量不连带并发或目录参数',
      !!connReq && !/(^|&)(limit|dir)=/.test(connReq.body), connReq && connReq.body);
drain();
check('改连接数量后原处回显', /连接数量已设为 12/.test(nodeFor('connState3').textContent),
      nodeFor('connState3').textContent);
check('百度页的批量按钮可用', nodeFor('pauseAll3').disabled !== true);
requests.length = 0;
nodeFor('pauseAll3').onclick();
const bBulkReq = requests.find((r) => r.url.indexOf('/api/dl/pause') === 0);
check('百度页的全部暂停只动百度那一半',
      !!bBulkReq && /src=baidu/.test(bBulkReq.url), bBulkReq && bBulkReq.url);
drain();

console.log('\n百度扫码登录（优先路径）');
/* 扫码是这一页的主路：点按钮只取 sign，图交给 <img> 去百度取，状态靠两秒一次
 * 的 poll。这三步各自会独立地坏，所以各自钉一条。 */
let bQrAnswer = {
  ok: true,
  sign: 'SIGN123',
  url: 'https://passport.baidu.com/cgi-bin/genimage?abc',
};
DEFAULTS['/api/baidu/qr'] = () => bQrAnswer;
DEFAULTS['/api/baidu/status'] = () => ({
  ok: true, logged_in: true, nickname: '老雷', total_bytes: 1024, used_bytes: 128,
});
requests.length = 0;
const bTimerBefore = timers.length;
nodeFor('bQr').onclick();
const bQrStart = requests.find((r) => r.url.indexOf('/api/baidu/qr') === 0);
check('点「扫码登录」先取 sign', !!bQrStart && /act=start/.test(bQrStart.url),
      bQrStart && bQrStart.url);
drain();
const bQrImg = nodeFor('bQrImg');
check('二维码由本机代理发给浏览器，不直连百度',
      /^\/api\/baidu\/qr\.png\?t=\d+$/.test(bQrImg.src), bQrImg.src);
check('二维码显示出来', bQrImg.style.display === 'block', bQrImg.style.display);
/* 页面本来就常驻两个 2000ms 定时器（队列、自检），所以只看这一下新增的那个。
 * 扫码取 2000ms：服务端现在只是读一份缓存，请求是瞬时的，间隔只决定"扫完多久
 * 看见反应"。 */
const bQrTick = timers.slice(bTimerBefore).find((t) => t.ms === 2000);
check('起了一个两秒的轮询', !!bQrTick);
if (bQrImg.onload) bQrImg.onload();
check('图加载完提示等待扫码', /等待扫码/.test(nodeFor('bQrMsg').textContent),
      nodeFor('bQrMsg').textContent);

const bQrTick2 = bQrTick;
bQrAnswer = { ok: true, state: 'waiting' };
requests.length = 0;
if (bQrTick2) bQrTick2.fn();
const bQrPoll = requests.find((r) => r.url.indexOf('/api/baidu/qr') === 0);
check('轮询带上了 sign', !!bQrPoll && /act=poll&sign=SIGN123/.test(bQrPoll.url),
      bQrPoll && bQrPoll.url);
drain();
check('没人扫时不改状态', nodeFor('bState').textContent === '未登录' &&
      /acct-state bad/.test(nodeFor('bState').className) &&
      nodeFor('bStateV').textContent === '',
      nodeFor('bState').textContent + ' / ' + nodeFor('bStateV').textContent);

bQrAnswer = { ok: true, state: 'scanned' };
requests.length = 0;
if (bQrTick2) bQrTick2.fn();
drain();
check('扫了没确认时告诉用户去手机上点确认',
      /确认登录/.test(nodeFor('bQrMsg').textContent), nodeFor('bQrMsg').textContent);

bQrAnswer = { ok: true, state: 'ok', nickname: '老雷', total_bytes: 1024, used_bytes: 128 };
requests.length = 0;
if (bQrTick2) bQrTick2.fn();
/* 一步一步投递：poll 的响应在 deliver 之后才触发 bLoad，那一跳产生的 list 请求
 * 必须赶在 drain 之前看一眼，否则数组已经被 shift 空了。 */
if (requests.length) requests.shift().deliver();
const bListAfterQr = requests.find((r) => r.url.indexOf('/api/baidu/list') === 0);
check('扫码成功后自动列一次根目录', !!bListAfterQr,
      requests.map((r) => r.url).join(','));
drain();
check('扫码成功后状态显示昵称', /老雷/.test(nodeFor('bStateV').textContent),
      nodeFor('bStateV').textContent);
check('成功后二维码收起来', bQrImg.style.display === 'none', bQrImg.style.display);
check('成功后轮询停掉', !!bQrTick2 && bQrTick2.cleared === true,
      bQrTick2 && String(bQrTick2.cleared));

bQrAnswer = { ok: false, error: '取二维码失败（errno=-1）', raw: '{"errno":-1}' };
requests.length = 0;
nodeFor('bQr').onclick();
drain();
check('取码失败时把原始返回摊开', /errno=-1/.test(nodeFor('bRaw').textContent),
      nodeFor('bRaw').textContent);

/* 后台那一轮等待结束了（退出登录，或者被别人换了一张码）。接口回 idle，
 * 页面不能继续"等"—— 它得让用户重取一张，否则只会停在那里什么也不说。 */
bQrAnswer = { ok: true, sign: 'SIGN9', url: '/api/baidu/qr.png?t=9' };
requests.length = 0;
const bTimerIdle = timers.length;
nodeFor('bQr').onclick();
drain();
const bQrTickIdle = timers.slice(bTimerIdle).find((t) => t.ms === 2000);
bQrAnswer = { ok: true, state: 'idle' };
requests.length = 0;
if (bQrTickIdle) bQrTickIdle.fn();
drain();
check('后台等待结束时提示重新扫码',
      /重新取一张/.test(nodeFor('bQrHint').textContent),
      nodeFor('bQrHint').textContent);
check('结束时二维码收起来', bQrImg.style.display === 'none', bQrImg.style.display);

/* 「扫码后一直这样」「扫码登录失败」两次真机反馈都只有一句「二维码已过期」，
 * 分不清是码放太久、扫了没确认，还是确认了但没换出会话。服务端现在会带回
 * 原因和通道实况，页面必须原样摊开——这一条是下一次真机排错唯一的信息来源。 */
bQrAnswer = { ok: true, sign: 'SIGN7', url: '/api/baidu/qr.png?t=7' };
requests.length = 0;
const bTimerWhy = timers.length;
nodeFor('bQr').onclick();
drain();
const bQrTickWhy = timers.slice(bTimerWhy).find((t) => t.ms === 2000);
bQrAnswer = {
  ok: true,
  state: 'expired',
  error: '扫到了，但 120 秒内没等到「确认登录」，码已经作废',
  probe: '通道问了 17 次，最后一次 errno=0 status=1，没换过票，已等 121 秒',
};
requests.length = 0;
if (bQrTickWhy) bQrTickWhy.fn();
drain();
check('过期时把服务端给的原因显示出来',
      /没等到「确认登录」/.test(nodeFor('bRaw').textContent),
      nodeFor('bRaw').textContent);
check('过期时把通道实况一起摊开',
      /status=1/.test(nodeFor('bRaw').textContent), nodeFor('bRaw').textContent);
check('过期后让用户重取一张', /有效期是两分钟/.test(nodeFor('bQrHint').textContent),
      nodeFor('bQrHint').textContent);

/* 扫了不确认这件事，页面得自己有个数：等到 20 秒就把通道实况亮出来，
 * 否则用户只能盯着「已扫码，在手机上点确认」看两分钟。 */
bQrAnswer = { ok: true, sign: 'SIGN8', url: '/api/baidu/qr.png?t=8' };
requests.length = 0;
const bTimerWait = timers.length;
nodeFor('bQr').onclick();
drain();
const bQrTickWait = timers.slice(bTimerWait).find((t) => t.ms === 2000);
bQrAnswer = { ok: true, state: 'scanned', probe: '通道问了 9 次，status=1，没换过票' };
if (bQrTickWait) bQrTickWait.fn();
drain();
check('已扫码时说的是去手机上确认',
      /在手机上点「确认登录」/.test(nodeFor('bQrMsg').textContent),
      nodeFor('bQrMsg').textContent);

console.log('\n安装方式与省空间开关（0.16.0 / 0.16.2 / 0.22.0）');
const prevSettingsRoute = route;
const settingsState = { stream: 0, trim: 0, inst_after: 0 };
route = (method, url, body) => {
  const path = url.split('?')[0];
  if (path === '/api/settings' && method === 'POST') {
    const b = body || '';
    const get = (k) => {
      const m = new RegExp('(^|&)' + k + '=([01])(&|$)').exec(b);
      return m ? Number(m[2]) : null;
    };
    const st = get('stream');
    const ia = get('inst_after');
    const tr = get('trim');
    /* 模拟后端的二选一互斥：勾一个清另一个；两个都不选时清省空间。 */
    if (st === 1) { settingsState.stream = 1; settingsState.inst_after = 0; }
    if (st === 0) { settingsState.stream = 0; }
    if (ia === 1) { settingsState.inst_after = 1; settingsState.stream = 0; }
    if (ia === 0) { settingsState.inst_after = 0; }
    if (tr !== null) settingsState.trim = tr;
    if (!settingsState.stream && !settingsState.inst_after) settingsState.trim = 0;
    return { status: 200, text: JSON.stringify({ ok: true, ...settingsState }) };
  }
  if (path === '/api/dl/list') {
    return { status: 200, text: JSON.stringify({ ok: true, tasks: [], ...settingsState }) };
  }
  return prevSettingsRoute(method, url, body);
};

const instAfterBox = nodeFor('instAfterOn');
const streamBox = nodeFor('streamOn');
const trimBox = nodeFor('trimOn');
const trimItem = nodeFor('trimItem');
const pollInstallSettings = () => {
  timers.filter((tm) => tm.ms === 2000 && !tm.cleared).forEach((tm) => tm.fn());
  drain();
};

pollInstallSettings();
check('默认两个安装方式都未勾选时隐藏省空间',
      streamBox.checked === false && instAfterBox.checked === false &&
      trimItem.style.display === 'none');
check('两个安装方式都未勾选时两项亮度一致（未变暗）',
      nodeFor('streamOpt').style.opacity === '' &&
      nodeFor('instAfterOpt').style.opacity === '');

/* 0.22.0：勾选自动选择 → 发 stream=1，互斥取消先下后装，省空间行显示出来。 */
streamBox.checked = true;
streamBox.onchange();
check('勾选自动选择立即取消先下后装（不等接口返回）',
      streamBox.checked === true && instAfterBox.checked === false &&
      trimItem.style.display !== 'none');
drain();
check('自动选择保存为 stream=1 且后端清掉 inst_after',
      settingsState.stream === 1 && settingsState.inst_after === 0 &&
      streamBox.checked === true && instAfterBox.checked === false);
check('勾选自动选择时先下后装变暗（仍可点击）',
      nodeFor('instAfterOpt').style.opacity === '.45' &&
      nodeFor('streamOpt').style.opacity === '' &&
      instAfterBox.disabled === false);
check('自动选择提示说明 pkg/存储压缩包边下边装且其它压缩包解压安装',
      nodeFor('instModeState').textContent ===
        '已开启：pkg 和单卷存储压缩包边下边装，其它压缩包解压后安装最大pkg',
      nodeFor('instModeState').textContent);

/* 勾选先下后装 → 发 inst_after=1，自动选择自动取消。 */
instAfterBox.checked = true;
instAfterBox.onchange();
check('勾选先下后装立即取消自动选择（不等接口返回）',
      instAfterBox.checked === true && streamBox.checked === false &&
      trimItem.style.display !== 'none');
drain();
check('先下后装保存为 inst_after=1 且后端清掉 stream',
      settingsState.inst_after === 1 && settingsState.stream === 0 &&
      instAfterBox.checked === true && streamBox.checked === false);
check('勾选先下后装时自动选择变暗（仍可点击）',
      nodeFor('streamOpt').style.opacity === '.45' &&
      nodeFor('instAfterOpt').style.opacity === '' &&
      streamBox.disabled === false);
check('先下后装提示说明 pkg/存储压缩包先下后装且其它压缩包解压安装',
      nodeFor('instModeState').textContent ===
        '已开启：pkg 和单卷存储压缩包先下后装，其它压缩包解压后安装最大pkg',
      nodeFor('instModeState').textContent);

/* 两个都不勾选：不自动安装，省空间隐藏且后端一并清掉上次勾的省空间。 */
settingsState.trim = 1;
trimBox.checked = true;
instAfterBox.checked = false;
instAfterBox.onchange();
drain();
pollInstallSettings();
check('两个都不勾选时省空间隐藏并清空勾选',
      settingsState.stream === 0 && settingsState.inst_after === 0 &&
      settingsState.trim === 0 && trimItem.style.display === 'none' &&
      trimBox.checked === false);
check('两个都不勾选时两项亮度恢复一致',
      nodeFor('streamOpt').style.opacity === '' &&
      nodeFor('instAfterOpt').style.opacity === '');
check('两项都不选时共用提示为不自动安装、只下载不安装',
      nodeFor('instModeState').textContent ===
        '未选中：不自动安装，文件只下载不安装',
      nodeFor('instModeState').textContent);

/* 后端偶尔仍返回旧配置两项同时为 1：页面按先下后装显示（与后端归一一致）。 */
settingsState.stream = 1;
settingsState.inst_after = 1;
pollInstallSettings();
check('旧配置同时为 1 时按先下后装显示且自动选择不勾',
      instAfterBox.checked === true && streamBox.checked === false &&
      trimItem.style.display !== 'none');
settingsState.stream = 0;
pollInstallSettings();

/* 0.18.0：「边下边装：单个压缩包」功能下线；0.22.0 面板改为 自动选择 / 先下后装 /
 * 省空间三项，省空间开关默认隐藏，等选中任一安装方式才显示。 */
{
  const htmlSrc = html;
  const iAutoLabel = htmlSrc.indexOf('<span class="k">自动选择</span>');
  const iAfterLabel = htmlSrc.indexOf('<span class="k">先下后装</span>');
  const iTrimLabel = htmlSrc.indexOf('<span class="k">省空间：原文件不保留</span>');
  check('“边下边装：单个压缩包”开关与旧标签已移除',
        htmlSrc.indexOf('streamRarOn') < 0 &&
        htmlSrc.indexOf('streamRarState') < 0 &&
        htmlSrc.indexOf('边下边装：单个压缩包') < 0 &&
        htmlSrc.indexOf('stream_rar') < 0 &&
        htmlSrc.indexOf('下载完成后自动安装') < 0 &&
        htmlSrc.indexOf('边下边装：.pkg安装包') < 0 &&
        iAutoLabel > 0 && iAfterLabel > iAutoLabel && iTrimLabel > iAfterLabel);

  /* 两个安装方式（自动选择 / 先下后装）合为一个 .opt-item、共用一条提示
   * #instModeState；省空间在自己的行下方有单独提示，不再统一堆在卡片底部。 */
  const cardStart = htmlSrc.indexOf('id="instOptCard"');
  const cardEnd = htmlSrc.indexOf('id="saveDirCard"');
  const cardHtml = cardStart >= 0 && cardEnd > cardStart ? htmlSrc.slice(cardStart, cardEnd) : '';
  const ids = ['streamOn', 'instAfterOn', 'instModeState', 'trimOn', 'trimState'];
  const pos = ids.map((id) => cardHtml.indexOf(`id="${id}"`));
  check('安装方式面板两项共用一条提示且紧跟两项正下方、省空间提示紧跟其开关',
        cardHtml.length > 0 && pos.every((p, i) => p >= 0 && (i === 0 || p > pos[i - 1])) &&
        cardHtml.indexOf('id="instModeState"') === cardHtml.lastIndexOf('id="instModeState"') &&
        cardHtml.indexOf('streamState') < 0 && cardHtml.indexOf('instAfterState') < 0 &&
        cardHtml.indexOf('streamRar') < 0);
  /* 0.22.0：自动选择与先下后装并排在同一行（.inst-mode-row），提示在其下方 */
  const rowAt = cardHtml.indexOf('class="inst-mode-row"');
  const rowEnd = rowAt >= 0 ? cardHtml.indexOf('</div>', cardHtml.indexOf('id="instAfterOn"')) : -1;
  check('自动选择与先下后装并排在同一行且提示在行下方',
        rowAt >= 0 && rowEnd > rowAt &&
        rowAt < cardHtml.indexOf('id="streamOpt"') &&
        cardHtml.indexOf('id="streamOpt"') < cardHtml.indexOf('id="instAfterOpt"') &&
        cardHtml.indexOf('id="instAfterOn"') < rowEnd &&
        rowEnd < cardHtml.indexOf('id="instModeState"'));
  /* 0.24.0：卡片底部两行黄色提示——helper 依赖 + 只自动安装游戏本体、补丁/DLC 手动装 */
  check('安装方式卡片底部黄色提示为两行（helper 依赖 / 只安装游戏本体）',
        cardHtml.indexOf('id="helperNote"') > cardHtml.indexOf('id="trimState"') &&
        /id="helperNote">1、已内置wfm-7zip-helper（分卷支持边下边解）<br>2、只安装游戏本体pkg，更新补丁、dlc建议手动安装</.test(cardHtml) &&
        /\.note\.helper-note\s*\{[^}]*color:\s*#fbbf24/.test(htmlSrc),
        cardHtml.slice(cardHtml.indexOf('helperNote') - 24, cardHtml.indexOf('helperNote') + 120));
  /* 运行状态：去掉 PID/父进程与端口两行，地址改名地址端口 */
  check('运行状态不显示 PID/父进程与端口，标签为地址端口',
        htmlSrc.indexOf('id="pid"') < 0 && htmlSrc.indexOf('id="port"') < 0 &&
        htmlSrc.indexOf('PID / 父进程') < 0 &&
        /<span class="k">地址端口<\/span><span class="v" id="host">/.test(htmlSrc));
  /* 省空间整行放在一个可隐藏的容器里（0.22.0） */
  check('省空间开关带可隐藏容器且默认 display:none',
        /id="trimItem"[^>]*style="display:none"/.test(cardHtml) &&
        cardHtml.indexOf('id="trimItem"') < cardHtml.indexOf('id="trimOn"'));
}

/* 勾选自动选择后省空间行显示，提示与省空间说明保持原文案；随后切回先下后装。 */
streamBox.checked = true;
streamBox.onchange();
drain();
check('开启自动选择的提示注明单卷存储压缩包边下边装',
      /单卷存储压缩包边下边装/.test(nodeFor('instModeState').textContent),
      nodeFor('instModeState').textContent);
check('开启自动选择后省空间行显示', trimItem.style.display !== 'none');
streamBox.checked = false;
streamBox.onchange();
drain();
check('取消自动选择后提示恢复为不自动安装',
      /不自动安装/.test(nodeFor('instModeState').textContent),
      nodeFor('instModeState').textContent);
instAfterBox.checked = true;
instAfterBox.onchange();
drain();

requests.length = 0;
trimBox.checked = true;
trimBox.onchange();
check('省空间第一次勾选不发请求并退回未勾选',
      trimBox.checked === false && !requests.some((r) => /trim=/.test(r.body || '')));
check('第一次勾选给出二次确认提示',
      /再勾选一次/.test(nodeFor('trimState').textContent),
      nodeFor('trimState').textContent);

trimBox.checked = true;
trimBox.onchange();
const trimReq = requests.find((r) => r.url.split('?')[0] === '/api/settings' && /(^|&)trim=1(&|$)/.test(r.body || ''));
check('6 秒内第二次勾选才发送 trim=1', !!trimReq);
drain();
check('确认后省空间勾选生效', settingsState.trim === 1 && trimBox.checked === true);
check('省空间开启提示说明安装后删除原文件（pkg/单卷存储压缩包/包内最大pkg）',
      nodeFor('trimState').textContent ===
        '已开启：安装后删除原文件（pkg/单卷存储压缩包/包内最大pkg）',
      nodeFor('trimState').textContent);

requests.length = 0;
trimBox.checked = false;
trimBox.onchange();
const trimOffReq = requests.find((r) => /(^|&)trim=0(&|$)/.test(r.body || ''));
check('取消勾选省空间无需二次确认直接发 trim=0', !!trimOffReq);
drain();

check('安装方式面板提示语简短（≤ 45 字）',
      ['instModeState', 'trimState']
        .every((id) => nodeFor(id).textContent.length > 0 && nodeFor(id).textContent.length <= 45),
      ['instModeState', 'trimState']
        .map((id) => nodeFor(id).textContent).join(' | '));

const tBefore = timers.length;
trimBox.checked = true;
trimBox.onchange();
const armTimer = timers.slice(tBefore).find((t) => typeof t.fn === 'function' && !t.ms);
requests.length = 0;
if (armTimer) armTimer.fn();
trimBox.checked = true;
trimBox.onchange();
check('超时未确认后再勾选仍需重新确认',
      !requests.some((r) => /trim=/.test(r.body || '')) && trimBox.checked === false);

route = prevSettingsRoute;

console.log('\n安装进度只显示在对应来源页（0.16.1）');
const prevInstRoute = route;
let instStatusAnswer = {
  ok: true, state: 'called', state_text: '安装中', id: 202, name: 'B.pkg',
  path: '/dl-b/B.pkg', total: 1000, served: 500, requests: 2,
};
const listTasks = [
  { id: 101, name: 'A.pkg', dir: '/dl-a', src: 'drive', state: 'done' },
  { id: 202, name: 'B.pkg', dir: '/dl-b', src: 'baidu', state: 'done' },
  { id: 303, name: 'C.pkg', dir: '/dl-c', src: 'link', state: 'running' },
];
route = (method, url, body) => {
  const path = url.split('?')[0];
  if (path === '/api/install/status') {
    return { status: 200, text: JSON.stringify(instStatusAnswer) };
  }
  if (path === '/api/dl/list') {
    return { status: 200, text: JSON.stringify({ ok: true, tasks: listTasks, trim: 0, inst_after: 0, stream: 1 }) };
  }
  return prevInstRoute(method, url, body);
};
const instNodeBySrc = (key) => qprog[key].box;
const instTextBySrc = (key) => qprog[key].text;

timers.filter((tm) => tm.ms === 2000 && !tm.cleared).forEach((tm) => tm.fn());
drain();
check('百度任务安装进度只显示在百度页',
      progShown('baidu') &&
      /B\.pkg/.test(instTextBySrc('baidu').textContent) &&
      !progShown('drive') && !progShown('link'),
      ['drive', 'baidu', 'link'].map((k) => qprog[k].box.style.display).join(','));

instStatusAnswer = Object.assign({}, instStatusAnswer, { id: 303, name: 'C.pkg', path: '/dl-c/C.pkg' });
timers.filter((tm) => tm.ms === 2000 && !tm.cleared).forEach((tm) => tm.fn());
drain();
check('切到直链任务后进度只显示在直链页',
      progShown('link') && !progShown('baidu') && !progShown('drive'));

instStatusAnswer = { ok: true, state: 'idle' };
timers.filter((tm) => tm.ms === 2000 && !tm.cleared).forEach((tm) => tm.fn());
drain();
check('安装状态回到 idle 后三页都不显示',
      allProgHidden());

console.log('\n安装提示精简与清掉已完成同步清除（0.16.3）');
const runPollTick = () => {
  timers.filter((tm) => tm.ms === 2000 && !tm.cleared).forEach((tm) => tm.fn());
  drain();
};
instStatusAnswer = {
  ok: true, state: 'called', state_text: 'InstallByPackage 已接受，等待 PS5 拉取与安装',
  id: 202, gen: 22, name: 'B.pkg', path: '/dl-b/B.pkg', stream: true, trim: true,
  total: 1000, served: 1000, requests: 5, released: 400,
  has_rc: true, rc_hex: '0x00000000', has_init_rc: true, init_rc_hex: '0x00000000',
  msg: '下载已全部完成，继续等待 PS5 拉取安装',
};
runPollTick();
check('提示精简且保留进度百分比，不拼 rc=0 与重复说明',
      /进度 1000 B \/ 1000 B（100%）/.test(instTextBySrc('baidu').textContent) &&
      !/rc=0x|init=0x|已请求|继续等待/.test(instTextBySrc('baidu').textContent),
      instTextBySrc('baidu').textContent);

nodeFor('clear').onclick();
drain();
check('清掉其它来源的已完成不会误关本页安装提示',
      progShown('baidu'));

listTasks.splice(listTasks.findIndex((t) => t.id === 202), 1);
nodeFor('clear3').onclick();
drain();
check('本页点清掉已完成立即隐藏安装提示',
      allProgHidden());
runPollTick();
check('清掉已完成后的后续轮询不会把同一次安装提示再画出来',
      allProgHidden());

instStatusAnswer = Object.assign({}, instStatusAnswer, { id: 101, gen: 23, name: 'A.pkg' });
runPollTick();
check('新一次安装（gen 变化）自动恢复显示进度',
      progShown('drive') &&
      /A\.pkg/.test(instTextBySrc('drive').textContent) &&
      !progShown('baidu'));

instStatusAnswer = { ok: true, state: 'idle' };
runPollTick();

/* 0.24.0：旧任务被清出队列后，即使后端安装状态还停在 called（刷新/别的设备清除），
 * 安装提示也不能再画出来；任务还在队列里时照常显示。 */
console.log('\n安装提示随任务清出队列消失（0.24.0）');
listTasks.length = 0;
listTasks.push({ id: 501, name: 'X.pkg', dir: '/dl-x', src: 'drive', state: 'installed' });
instStatusAnswer = {
  ok: true, state: 'called', state_text: '安装中', id: 501, gen: 31,
  name: 'X.pkg', path: '/dl-x/X.pkg', total: 100, served: 100, requests: 3,
  has_rc: true, rc_hex: '0x00000000',
};
runPollTick();
runPollTick();
check('安装所属任务仍在队列时显示安装提示',
      progShown('drive') &&
      /安装（X\.pkg）：安装中/.test(instTextBySrc('drive').textContent),
      instTextBySrc('drive').textContent);
listTasks.length = 0;
runPollTick();
runPollTick();
check('安装所属任务被清出队列后旧提示消失（未点本页清除、刷新后同样）',
      allProgHidden(),
      ['drive', 'baidu', 'link'].map((k) => qprog[k].box.style.display).join(','));
instStatusAnswer = { ok: true, state: 'idle' };
runPollTick();

route = prevInstRoute;

console.log('\n压缩包密码与覆盖确认（0.17.6）');
{
  const pwdTasks = [
    { id: 41, state: 'paused', done: 0, total: 10, attempts: 1, name: '加密.zip', dir: '/d', exists: null, need_pwd: true, need_overwrite: false, err: '压缩包已加密，请输入密码' },
    { id: 42, state: 'paused', done: 10, total: 10, attempts: 1, name: '覆盖.rar', dir: '/d', exists: null, need_pwd: false, need_overwrite: true, err: '解压目录已有同名文件，请确认覆盖后重试' },
  ];
  route = (method, url, body) => {
    const path = url.split('?')[0];
    if (path === '/api/dl/list') {
      return { status: 200, text: JSON.stringify({ ok: true, limit_drive: 2, limit_link: 2, tasks: pwdTasks }) };
    }
    if (path === '/api/dl/archive_pwd') {
      return { status: 200, text: JSON.stringify({ ok: true }) };
    }
    return { status: 200, text: '{}' };
  };
  nodeFor('clear').onclick();
  drain();
  const taskName = (c) => {
    const top = c.children.find((k) => k.className === 'top');
    const nm = top ? top.children.find((k) => k.className === 'name') : null;
    return nm ? nm.textContent : '';
  };
  const findTask = (fname) => nodeFor('tasks').children.find((c) =>
    c.className === 'task' && taskName(c) === fname);
  const tEnc = findTask('加密.zip');
  const tOvr = findTask('覆盖.rar');
  check('加密任务与覆盖任务都渲染出来', !!tEnc && !!tOvr);
  const encBtns = tEnc ? tEnc.getElementsByTagName('BUTTON') : [];
  const encInp = tEnc ? tEnc.getElementsByTagName('INPUT').find((i) => i.type === 'password') : null;
  check('加密暂停任务有密码输入框', !!encInp && encInp.type === 'password');
  const pBtn = encBtns.find((b) => b.textContent === '提交密码');
  check('加密暂停任务有「提交密码」按钮', !!pBtn);
  const ovrBtn = tOvr ? tOvr.getElementsByTagName('BUTTON').find((b) => b.textContent === '确认覆盖') : null;
  check('覆盖暂停任务有「确认覆盖」按钮', !!ovrBtn);
  check('普通暂停任务不出现密码/覆盖按钮', !encBtns.some((b) => b.textContent === '确认覆盖'));

  requests.length = 0;
  if(encInp) {
    encInp.value = 'pa ss&=';
    if(encInp.oninput) encInp.oninput();
  }
  if(pBtn) pBtn.onclick();
  const pReq = requests.find((r) => r.url.split('?')[0] === '/api/dl/archive_pwd');
  check('提交密码 POST 到 /api/dl/archive_pwd', !!pReq && pReq.method === 'POST' &&
        pReq.url === '/api/dl/archive_pwd', pReq && pReq.url);
  check('密码放在表单体并 URL 编码', !!pReq && /(^|&)id=41(&|$)/.test(pReq.body || '') &&
        /(^|&)password=pa%20ss%26%3D(&|$)/.test(pReq.body || ''),
        pReq && pReq.body);
  check('密码不出现在 URL 查询串', !!pReq && pReq.url.indexOf('password') < 0);
  drain();

  requests.length = 0;
  if(ovrBtn) ovrBtn.onclick();
  const oReq = requests.find((r) => r.url.split('?')[0] === '/api/dl/archive_pwd');
  check('确认覆盖只发 overwrite=1 不带密码', !!oReq &&
        /(^|&)id=42(&|$)/.test(oReq.body || '') &&
        /(^|&)overwrite=1(&|$)/.test(oReq.body || '') &&
        !/password=/.test(oReq.body || ''), oReq && oReq.body);
  drain();
}

/* 0.22.2：待机休眠模式下拉（1 自动 / 2 永不休眠 / 0 关闭，默认自动），以及电源状态行；
 * 0.22.3：自动/永不休眠允许系统自动待机到 500 后保持，提示语同步。 */
console.log('\n待机休眠模式（0.22.3）');
const standbySelHtml = html.match(/<select id="standbySel"[\s\S]*?<\/select>/);
const standbySelText = standbySelHtml ? standbySelHtml[0] : '';
check('状态页有待机卡片与三档下拉，标签为待机休眠模式，自动默认选中',
      /<h2>待机<\/h2>/.test(html) &&
      /<span class="k">待机休眠模式<\/span>/.test(html) &&
      !/待机时保持任务/.test(html) &&
      /<option value="1" selected>自动（有任务时保持）<\/option>[\s\S]*?<option value="2">永不休眠<\/option>[\s\S]*?<option value="0">关闭<\/option>/.test(standbySelText),
      standbySelText || 'no standbySel');

let standbyListAnswer = {
  ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 1, bd_conns: 8,
  standby: 1, power_state: 1000, power_keep: 0, power_supported: 1,
  tasks: [],
};
let standbySetAnswer = {
  ok: true, dir: '/data/homebrew/Pandownload', limit_drive: 2, limit_link: 2,
  limit_baidu: 1, bd_conns: 8, stream: 1, trim: 0, inst_after: 0,
  standby: 0, tasks: 0, running: 0,
};
route = (method, url, body) => {
  const path = url.split('?')[0];
  if (path === '/api/dl/list') {
    return { status: 200, text: JSON.stringify(standbyListAnswer) };
  }
  if (path === '/api/settings' && method === 'POST') {
    return { status: 200, text: JSON.stringify(standbySetAnswer) };
  }
  return { status: 200, text: '{}' };
};
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('待机下拉回填 standby=1（默认自动）',
      nodeFor('standbySel').value === '1', nodeFor('standbySel').value);
check('待机提示语简短（≤ 45 字）',
      nodeFor('standbyState').textContent.length > 0 &&
      nodeFor('standbyState').textContent.length <= 45,
      nodeFor('standbyState').textContent);
check('自动提示语：安全盘自动待机后继续，USB 任务保持开机',
      /安全盘任务自动待机后继续/.test(nodeFor('standbyState').textContent) &&
      /USB 任务保持开机/.test(nodeFor('standbyState').textContent),
      nodeFor('standbyState').textContent);
check('电源状态行显示运行中',
      /电源运行中（1000）/.test(nodeFor('standbyInfo').textContent),
      nodeFor('standbyInfo').textContent);

standbyListAnswer = {
  ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 1, bd_conns: 8,
  standby: 2, power_state: 1000, power_keep: 1, power_supported: 1,
  tasks: [],
};
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('standby=2 回填永不休眠并提示保持已生效',
      nodeFor('standbySel').value === '2' &&
      /永不休眠/.test(nodeFor('standbyState').textContent) &&
      /自动待机后仍保持在线/.test(nodeFor('standbyState').textContent) &&
      /保持已生效/.test(nodeFor('standbyInfo').textContent),
      nodeFor('standbySel').value + ' / ' + nodeFor('standbyState').textContent + ' / ' +
      nodeFor('standbyInfo').textContent);

standbyListAnswer = {
  ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 1, bd_conns: 8,
  standby: 1, power_state: 500, power_keep: 1, power_supported: 1,
  tasks: [],
};
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('待机准备态显示保持已生效，安全盘任务继续且 USB 任务已暂停',
      /待机准备（500）/.test(nodeFor('standbyInfo').textContent) &&
      /保持已生效/.test(nodeFor('standbyInfo').textContent) &&
      /安全盘任务继续/.test(nodeFor('standbyInfo').textContent) &&
      /USB 任务已暂停/.test(nodeFor('standbyInfo').textContent),
      nodeFor('standbyInfo').textContent);

standbyListAnswer = {
  ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 1, bd_conns: 8,
  standby: 1, power_state: 1000, power_keep: 0, power_supported: 0,
  tasks: [],
};
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('固件不支持时提示按关闭处理',
      /固件不支持/.test(nodeFor('standbyInfo').textContent) &&
      /按关闭处理/.test(nodeFor('standbyInfo').textContent),
      nodeFor('standbyInfo').textContent);

requests.length = 0;
standbyListAnswer = Object.assign({}, standbyListAnswer, { standby: 0, power_supported: 1, power_state: 1000 });
nodeFor('standbySel').value = '0';
if (nodeFor('standbySel').onchange) nodeFor('standbySel').onchange();
const standbyReq = requests.find((r) => r.url.split('?')[0] === '/api/settings' &&
                                 /(^|&)standby=0(&|$)/.test(r.body || ''));
check('改待机发 standby=0 到 /api/settings', !!standbyReq, standbyReq && standbyReq.body);
check('改待机不连带其它设置参数',
      !!standbyReq && !/(^|&)(limit|dir|bd_conns|stream|trim|inst_after)=/.test(standbyReq.body || ''),
      standbyReq && standbyReq.body);
drain();
check('关闭后原处回显', /关闭中/.test(nodeFor('standbyState').textContent),
      nodeFor('standbyState').textContent);

requests.length = 0;
standbyListAnswer = Object.assign({}, standbyListAnswer, { standby: 2, power_state: 1000, power_keep: 1 });
standbySetAnswer = Object.assign({}, standbySetAnswer, { standby: 2 });
nodeFor('standbySel').value = '2';
if (nodeFor('standbySel').onchange) nodeFor('standbySel').onchange();
const standbyNeverReq = requests.find((r) => r.url.split('?')[0] === '/api/settings' &&
                                       /(^|&)standby=2(&|$)/.test(r.body || ''));
check('改成永不休眠发 standby=2 到 /api/settings', !!standbyNeverReq, standbyNeverReq && standbyNeverReq.body);
check('改永不休眠不连带其它设置参数',
      !!standbyNeverReq && !/(^|&)(limit|dir|bd_conns|stream|trim|inst_after)=/.test(standbyNeverReq.body || ''),
      standbyNeverReq && standbyNeverReq.body);
drain();
check('永不休眠回显保留 2 并提示',
      nodeFor('standbySel').value === '2' &&
      /永不休眠/.test(nodeFor('standbyState').textContent),
      nodeFor('standbySel').value + ' / ' + nodeFor('standbyState').textContent);

console.log('\n解压进度与队列顶部进度条（0.24.0 / 0.31.0）');
/* 0.24.0：下载完成后的解压阶段，任务状态仍是 running、done==total，页面原来只显示
 * “下载中 100%”，用户没法判断后台是在解压还是卡住。按 extracting/ex_done/ex_total
 * 显示“解压（文件名）：解压中 xx% · 已解压 / 总量”；总量未知显示“解压中…”。
 * 0.31.0：提示从队列底部移到队列顶部，字号加大加粗，并带一个跟随百分比的进度条；
 * 安装开始后替换为安装进度条；PS5 已有游戏跳过重装时不替换。提示不占用压缩包任务卡。 */
let exListAnswer = {
  ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 1, bd_conns: 8,
  standby: 1, power_state: 1000, power_keep: 1, power_supported: 1,
  tasks: [
    { id: 70, state: 'running', src: 'drive', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '游戏.pkg.rar', dir: '/data/homebrew/Pandownload', exists: null,
      extracting: true, ex_done: 420, ex_total: 1000, err: '', dl_done: true },
  ],
};
let exInstAnswer = { ok: true, state: 'idle' };
route = (method, url, body) => {
  const path = url.split('?')[0];
  if (path === '/api/dl/list') {
    return { status: 200, text: JSON.stringify(exListAnswer) };
  }
  if (path === '/api/install/status') {
    return { status: 200, text: JSON.stringify(exInstAnswer) };
  }
  return { status: 200, text: '{}' };
};
requests.length = 0;
nodeFor('clear').onclick();
drain();
let exText = allText(nodeFor('tasks'));
check('下载完成进入解压阶段时任务行显示已完成（不再显示下载中）',
      !/解压中/.test(exText) && /已完成/.test(exText) && !/下载中/.test(exText), exText);
check('解压阶段任务行不再显示暂停/取消按钮',
      nodeFor('tasks').getElementsByTagName('button')
        .filter((b) => b.textContent === '暂停' || b.textContent === '取消').length === 0);
check('解压进度显示在队列顶部（含百分比与已解压/总量）',
      progShown('drive') &&
      /解压（游戏\.pkg\.rar）：解压中 42% · 420 B \/ 1000 B/.test(progText('drive').textContent) &&
      !progShown('link') && !progShown('baidu'),
      progText('drive').textContent);
check('解压进度条跟随百分比（42%）',
      progBar('drive').style.display === 'block' &&
      progBar('drive').className === 'bar qprog-bar' &&
      progFill('drive').style.width === '42%',
      progBar('drive').className + ' width=' + progFill('drive').style.width);

exListAnswer = Object.assign({}, exListAnswer, {
  tasks: [
    { id: 71, state: 'running', src: 'link', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '内置解压.zip', dir: '/data/homebrew/Pandownload', exists: null,
      extracting: true, ex_done: 0, ex_total: 0, err: '' },
  ],
});
requests.length = 0;
nodeFor('clear').onclick();
drain();
exText = allText(nodeFor('tasks2'));
check('解压总量未知时顶部显示「解压中…」并按来源显示',
      progShown('link') &&
      /解压（内置解压\.zip）：解压中…/.test(progText('link').textContent) &&
      !progShown('drive') && progText('drive').textContent === '' &&
      !/解压中/.test(exText), progText('link').textContent);
check('解压总量未知时显示不确定进度条',
      progBar('link').style.display === 'block' &&
      / indet/.test(progBar('link').className) &&
      progFill('link').style.width === '',
      progBar('link').className);

/* 0.30.2：解压/安装收尾期间任务行显示已完成（下载完成），收尾进度只在顶部提示。 */
exListAnswer = Object.assign({}, exListAnswer, {
  tasks: [
    { id: 73, state: 'running', src: 'baidu', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '安装中.pkg', dir: '/data/homebrew/Pandownload', exists: null,
      extracting: false, ex_done: 0, ex_total: 0, err: '', dl_done: true },
  ],
});
requests.length = 0;
nodeFor('clear').onclick();
drain();
exText = allText(nodeFor('tasks3'));
check('下载完成后的安装/收尾阶段任务行也显示已完成',
      /已完成/.test(exText) && !/下载中/.test(exText) &&
      !progShown('baidu'), exText);

exListAnswer = Object.assign({}, exListAnswer, {
  tasks: [
    { id: 72, state: 'done', src: 'drive', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '完成.bin', dir: '/data/homebrew/Pandownload', exists: true,
      extracting: false, ex_done: 0, ex_total: 0, err: '' },
  ],
});
requests.length = 0;
nodeFor('clear').onclick();
drain();
exText = allText(nodeFor('tasks'));
check('非解压任务不显示解压提示',
      /已完成/.test(exText) && !/解压中/.test(exText) &&
      !progShown('drive') && progText('drive').textContent === '',
      exText);

console.log('\n完成说明位置（0.30.4 / 0.31.0）');
/* 0.30.4：已完成/已安装任务的收尾说明（跳过自动安装原因、分卷清理说明）不再
 * 接在任务行大小后面，改到与解压/安装进度同一位置显示；同一句在多卷上重复时
 * 只显示一次；失败任务的错误原因仍留在任务行上。0.31.0 起该位置在队列顶部。 */
exListAnswer = Object.assign({}, exListAnswer, {
  tasks: [
    { id: 81, state: 'done', src: 'drive', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '密码分卷rar/PPSA30553.part08.rar', dir: '/d', exists: false,
      extracting: false, ex_done: 0, ex_total: 0, dl_done: false,
      err: '游戏已安装（PPSA30553），已跳过自动安装，解压出的安装包保留' },
    { id: 82, state: 'done', src: 'drive', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '密码分卷rar/PPSA30553.part05.rar', dir: '/d', exists: false,
      extracting: false, ex_done: 0, ex_total: 0, dl_done: false,
      err: '分卷压缩包已全部解压并清理，解压出的文件保留' },
    { id: 83, state: 'done', src: 'drive', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '密码分卷rar/PPSA30553.part04.rar', dir: '/d', exists: false,
      extracting: false, ex_done: 0, ex_total: 0, dl_done: false,
      err: '分卷压缩包已全部解压并清理，解压出的文件保留' },
    { id: 84, state: 'failed', src: 'drive', done: 10, total: 100, attempts: 2,
      speed: 0, name: '坏的.rar', dir: '/d', exists: null,
      extracting: false, ex_done: 0, ex_total: 0, dl_done: false,
      err: '失败（4 次尝试）' },
  ],
});
requests.length = 0;
nodeFor('clear').onclick();
drain();
let resText = allText(nodeFor('tasks'));
check('完成说明不再挤在任务行大小后面',
      !/游戏已安装/.test(resText) && !/分卷压缩包已全部解压并清理/.test(resText),
      resText);
check('完成说明显示在队列顶部（与解压/安装进度同位置）',
      progShown('drive') &&
      /游戏已安装（PPSA30553），已跳过自动安装，解压出的安装包保留/.test(progText('drive').textContent) &&
      /分卷压缩包已全部解压并清理，解压出的文件保留/.test(progText('drive').textContent) &&
      !progShown('link') && !progShown('baidu'),
      progText('drive').textContent);
check('同组多个分卷的同一句清理说明只显示一次',
      progText('drive').textContent.split('分卷压缩包已全部解压并清理，解压出的文件保留').length === 2,
      progText('drive').textContent);
check('失败任务的错误原因仍显示在任务行上',
      /失败（4 次尝试）/.test(resText), resText);
check('完成说明没有百分比时不显示进度条',
      progBar('drive').style.display === 'none',
      progBar('drive').style.display);

console.log('\n队列顶部进度条替换与跳过重装（0.31.0）');
/* 0.31.0：解压中显示解压进度条，安装开始后替换为安装进度条；PS5 已有游戏而
 * 不需要重装时不会发起安装，不替换（只显示完成说明，不出现安装进度条）；
 * pkg 边下边装没有解压阶段，直接显示安装进度条。 */
let progListAnswer = {
  ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 1, bd_conns: 8,
  tasks: [
    { id: 90, state: 'running', src: 'drive', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '已安装游戏.pkg.rar', dir: '/d', exists: null,
      extracting: true, ex_done: 420, ex_total: 1000, err: '', dl_done: true },
  ],
};
let progInstAnswer = { ok: true, state: 'idle' };
route = (method, url, body) => {
  const path = url.split('?')[0];
  if (path === '/api/dl/list') {
    return { status: 200, text: JSON.stringify(progListAnswer) };
  }
  if (path === '/api/install/status') {
    return { status: 200, text: JSON.stringify(progInstAnswer) };
  }
  return { status: 200, text: '{}' };
};
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('解压中顶部显示解压提示与 42% 进度条',
      progShown('drive') &&
      /解压（已安装游戏\.pkg\.rar）：解压中 42% · 420 B \/ 1000 B/.test(progText('drive').textContent) &&
      progBar('drive').style.display === 'block' &&
      progBar('drive').className === 'bar qprog-bar' &&
      progFill('drive').style.width === '42%',
      progText('drive').textContent + ' / ' + progFill('drive').style.width);

progInstAnswer = {
  ok: true, state: 'called', state_text: '安装中', id: 90, gen: 5,
  name: '已安装游戏.pkg', path: '/d/已安装游戏.pkg', total: 1000, served: 500, requests: 2,
};
timers.filter((tm) => tm.ms === 2000 && !tm.cleared).forEach((tm) => tm.fn());
drain();
check('安装开始后替换为安装提示与 50% 安装进度条',
      progShown('drive') &&
      /^安装（已安装游戏\.pkg）：安装中 · 进度 500 B \/ 1000 B（50%）$/.test(progText('drive').textContent) &&
      progBar('drive').style.display === 'block' &&
      / inst/.test(progBar('drive').className) &&
      progFill('drive').style.width === '50%',
      progText('drive').textContent + ' / ' + progFill('drive').style.width);

progInstAnswer = { ok: true, state: 'idle' };
timers.filter((tm) => tm.ms === 2000 && !tm.cleared).forEach((tm) => tm.fn());
drain();
check('安装结束回到 idle 后恢复显示解压进度条',
      progShown('drive') &&
      /解压（已安装游戏\.pkg\.rar）：解压中 42%/.test(progText('drive').textContent) &&
      progFill('drive').style.width === '42%' &&
      progBar('drive').className === 'bar qprog-bar',
      progText('drive').textContent);

progListAnswer = Object.assign({}, progListAnswer, {
  tasks: [
    { id: 90, state: 'done', src: 'drive', done: 1000, total: 1000, attempts: 0,
      speed: 0, name: '已安装游戏.pkg.rar', dir: '/d', exists: false,
      extracting: false, ex_done: 0, ex_total: 0, dl_done: false,
      err: '游戏已安装（PPSA30553），已跳过自动安装，解压出的安装包保留' },
  ],
});
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('PS5 已有游戏跳过重装时不替换为安装进度条（只显示完成说明）',
      progShown('drive') &&
      /游戏已安装（PPSA30553），已跳过自动安装，解压出的安装包保留/.test(progText('drive').textContent) &&
      !/^安装（|边下边装|安装中/.test(progText('drive').textContent) &&
      progBar('drive').style.display === 'none',
      progText('drive').textContent + ' / bar=' + progBar('drive').style.display);

progListAnswer = Object.assign({}, progListAnswer, {
  tasks: [
    { id: 91, state: 'running', src: 'link', done: 250, total: 1000, attempts: 0,
      speed: 0, name: '直链.pkg', dir: '/d', exists: null,
      extracting: false, ex_done: 0, ex_total: 0, err: '', dl_done: false },
  ],
});
progInstAnswer = {
  ok: true, state: 'called', state_text: '安装中', id: 91, gen: 6,
  name: '直链.pkg', path: '/d/直链.pkg', stream: true, total: 1000, served: 250, requests: 3,
};
requests.length = 0;
nodeFor('clear').onclick();
drain();
check('pkg 边下边装直接显示安装进度条（25%）',
      progShown('link') &&
      /^边下边装（直链\.pkg）：安装中 · 进度 250 B \/ 1000 B（25%）$/.test(progText('link').textContent) &&
      progBar('link').style.display === 'block' &&
      / inst/.test(progBar('link').className) &&
      progFill('link').style.width === '25%',
      progText('link').textContent + ' / ' + progFill('link').style.width);

progInstAnswer = {
  ok: true, state: 'called', state_text: '安装中', id: 91, gen: 7,
  name: '直链.pkg', path: '/d/直链.pkg', stream: true, total: 1000, served: 0, requests: 0,
};
timers.filter((tm) => tm.ms === 2000 && !tm.cleared).forEach((tm) => tm.fn());
drain();
check('等待 PS5 拉取时显示不确定进度条',
      progShown('link') &&
      /边下边装（直链\.pkg）：安装中 · 等待 PS5 拉取/.test(progText('link').textContent) &&
      / indet/.test(progBar('link').className) &&
      progFill('link').style.width === '',
      progText('link').textContent + ' / ' + progBar('link').className);

console.log('\n下载中显示跳过自动安装原因（0.31.1）');
/* 0.31.1：pkg 预检判定跳过边下边装/自动安装（典型是 PS5 已安装同一游戏）时，
 * dl_json 在任务 err 为空且仍在运行时临时输出跳过原因，页面直接显示在任务行，
 * 不再让人误以为该来源页没启用边下边装；不显示安装/解压进度条。 */
progListAnswer = {
  ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 2, bd_conns: 2,
  tasks: [
    { id: 95, state: 'running', src: 'baidu', done: 300, total: 1000, attempts: 0,
      speed: 10, name: 'PPSA30553.pkg', dir: '/d', exists: null,
      extracting: false, ex_done: 0, ex_total: 0, dl_done: false,
      err: '游戏已安装（PPSA30553），已跳过自动安装（仅下载并保留文件）' },
  ],
};
progInstAnswer = { ok: true, state: 'idle' };
requests.length = 0;
nodeFor('clear').onclick();
drain();
let skipText = allText(nodeFor('tasks3'));
check('百度页下载中在任务行显示跳过自动安装原因（如游戏已安装）',
      /游戏已安装（PPSA30553），已跳过自动安装（仅下载并保留文件）/.test(skipText) &&
      /下载中/.test(skipText), skipText);
check('跳过自动安装时不显示解压/安装进度条',
      !progShown('baidu') && !progShown('drive') && !progShown('link'),
      ['drive', 'baidu', 'link'].map((k) => qprog[k].box.style.display).join(','));

console.log('\n网络自检明细默认折叠（0.31.2）');
/* 0.31.2：网络自检卡片保持展开；每个目标结果是 details.probe-item，标题行
 * 只显示「✓/✗ 地址」，DNS/TLS/证书/HTTP 明细默认折叠，点标题行展开。 */
{
  check('网络自检卡片保持展开，不折叠整卡',
        html.indexOf('id="probeCard"') < 0 &&
        !/details[^>]*class="[^"]*card fold/.test(html) &&
        /<div class="result" id="probeOut"><\/div>/.test(html));
  const prevProbeRoute = route;
  route = (method, url) => {
    if (url.indexOf('/api/net/selftest') === 0) {
      const u = decodeURIComponent((url.split('url=')[1] || ''));
      const good = u.indexOf('fail') < 0;
      return { status: 200, text: JSON.stringify({
        ok: good, url: u, host: u.replace(/^https?:\/\//, '').replace(/\/$/, ''),
        ip: good ? '1.2.3.4' : '', resolver: good ? 'DoH' : '', dns_ms: 12,
        tls: good ? 'TLS 1.3' : '', cert: good ? 'CN=test' : '',
        cert_expires: '2027-12-31', cert_issuer: 'Test CA',
        status: good ? 200 : 0, bytes: 4096, total_ms: 55,
        error: good ? '' : '连接超时', stage: 'tcp',
      }) };
    }
    return prevProbeRoute(method, url);
  };
  nodeFor('probeUrl').value = 'https://fail.example/';
  requests.length = 0;
  nodeFor('probe').onclick();
  drain();
  const probeItems = nodeFor('probeOut').children;
  check('自检每个目标渲染为默认折叠的 details 条目',
        probeItems.length === 3 &&
        probeItems.every((n) => n.tagName === 'DETAILS' && n.className === 'probe-item' && !n.open),
        probeItems.map((n) => `${n.tagName}.${n.className}.open=${!!n.open}`).join(','));
  const probeHeads = probeItems.map((n) => n.children[0]);
  const probeBodies = probeItems.map((n) => n.children[1]);
  check('标题行只显示 ✓/✗ 与目标地址，明细收在折叠体内',
        probeHeads.every((s) => s.tagName === 'SUMMARY') &&
        probeHeads[0].textContent === '✓ https://pan.quark.cn/' &&
        probeHeads[1].textContent === '✓ https://pan.baidu.com/' &&
        probeHeads[2].textContent === '✗ https://fail.example/' &&
        probeHeads[0].className === 'probe-head ok' &&
        probeHeads[2].className === 'probe-head bad' &&
        /TLS 1\.3/.test(probeBodies[0].textContent) &&
        /HTTP 200 · 4096 字节 · 55 ms/.test(probeBodies[0].textContent) &&
        /失败于 tcp：连接超时/.test(probeBodies[2].textContent) &&
        !/✓ https:/.test(probeBodies[0].textContent),
        probeHeads.map((s) => s.textContent).join(' | '));
  check('结果条目折叠样式：可点标题行、隐藏默认三角、展开时箭头旋转',
        /details\.probe-item\s*>\s*summary\s*\{[^}]*cursor:\s*pointer/.test(html) &&
        /details\.probe-item\s*>\s*summary::-webkit-details-marker\s*\{\s*display:\s*none/.test(html) &&
        /details\.probe-item\[open\]\s*>\s*summary::before\s*\{[^}]*rotate\(90deg\)/.test(html) &&
        /details\.probe-item\s*>\s*summary\.ok\s*\{\s*color:\s*#4ade80/.test(html) &&
        /details\.probe-item\s*>\s*summary\.bad\s*\{\s*color:\s*#f87171/.test(html));
  route = prevProbeRoute;
  nodeFor('probeUrl').value = '';
}

console.log('\n账号卡片状态与扫码按钮（0.31.4）');
/* 0.31.4：已登录/未登录紧挨「状态」标签并用颜色区分（ok 绿 / bad 红），右侧只放昵称/容量；
 * 登录后不再显示「已登录，下面是网盘根目录…」引导语；扫码按钮登录后变「重新扫码」；
 * 夸克页「网盘」卡片改名「夸克网盘」。 */
{
  check('账号卡片状态词紧挨状态标签并带颜色类',
        /<span class="k">状态 <span class="acct-state bad" id="qState">未登录<\/span><\/span><span class="v" id="qStateV"><\/span>/.test(html) &&
        /<span class="k">状态 <span class="acct-state bad" id="bState">未登录<\/span><\/span><span class="v" id="bStateV"><\/span>/.test(html) &&
        /\.acct-state\s*\{[^}]*margin-left:\s*4px/.test(html) &&
        /\.ok\s*\{\s*color:\s*#4ade80/.test(html) &&
        /\.bad\s*\{\s*color:\s*#f87171/.test(html));
  check('登录后的引导语不再存在，空提示自动隐藏',
        html.indexOf('已登录，下面') < 0 && html.indexOf('想换账号就点') < 0 &&
        /#qrHint:empty,\s*#bQrHint:empty\s*\{\s*display:\s*none/.test(html));
  check('夸克网盘卡片标题改为「夸克网盘」',
        html.indexOf('<h2>夸克网盘</h2>') >= 0 && html.indexOf('<h2>网盘</h2>') < 0);
  check('登录后扫码按钮改为「重新扫码」',
        /function qrBtnLabel\(id, logged\)/.test(html) &&
        /text\(id, logged \? '重新扫码' : '扫码登录'\)/.test(html) &&
        /qrBtnLabel\('qQr', true\)/.test(html) && /qrBtnLabel\('bQr', true\)/.test(html) &&
        /qrBtnLabel\('qQr', false\)/.test(html) && /qrBtnLabel\('bQr', false\)/.test(html));

  const prevAcctRoute = route;
  route = (method, url) => {
    if (url === '/api/quark/login') {
      return { status: 200, text: JSON.stringify({
        ok: true, count: 2, keys: '__pus, __puus', nickname: '夸克测试',
        total_bytes: 1024, used_bytes: 256,
      }) };
    }
    if (url === '/api/quark/logout') return { status: 200, text: '{}' };
    if (url.indexOf('/api/quark/list') === 0) {
      return { status: 200, text: JSON.stringify({ ok: true, entries: [] }) };
    }
    return prevAcctRoute(method, url);
  };
  requests.length = 0;
  nodeFor('qCookie').value = '__pus=x; __puus=y';
  nodeFor('qLogin').onclick();
  drain();
  check('夸克登录成功后状态变为已登录（绿色）、按钮变重新扫码、引导语清空',
        nodeFor('qState').textContent === '已登录' &&
        nodeFor('qState').className === 'acct-state ok' &&
        /夸克测试/.test(nodeFor('qStateV').textContent) &&
        /夸克测试 （已用 256 B \/ 1\.0 KB）/.test(nodeFor('qStateV').textContent) &&
        nodeFor('qQr').textContent === '重新扫码' &&
        nodeFor('qrHint').textContent === '',
        nodeFor('qState').className + ' / ' + nodeFor('qStateV').textContent +
        ' / ' + nodeFor('qQr').textContent + ' / ' + nodeFor('qrHint').textContent);
  requests.length = 0;
  nodeFor('qLogout').onclick();
  drain();
  check('夸克退出登录后回到未登录（红色）、按钮回扫码登录',
        nodeFor('qState').textContent === '未登录' &&
        nodeFor('qState').className === 'acct-state bad' &&
        nodeFor('qStateV').textContent === '' &&
        nodeFor('qQr').textContent === '扫码登录' &&
        /扫码登录/.test(nodeFor('qrHint').textContent),
        nodeFor('qState').className + ' / ' + nodeFor('qQr').textContent);
  route = prevAcctRoute;
}

console.log('\n夸克/直链连接数量与队列提示（0.31.6）');
{
  /* 0.31.6：
   * ① 百度网盘卡片底部不再显示「保存位置在「状态」页统一修改。」；
   * ② 夸克与直链队列各有一个「连接数量」下拉（1–16，默认 8，紧跟在并发旁），
   *    分别回填 q_conns / link_conns 并只提交本字段；
   * ③ 夸克下载队列的提示语改成和百度一样：本页任务数 / 并发上限 / 每任务连接。 */
  const bCard = html.slice(html.indexOf('<h2>百度网盘</h2>'),
                            html.indexOf('<h2>百度下载队列</h2>'));
  check('百度网盘卡片底部不再有保存位置提示',
        bCard.length > 0 && bCard.indexOf('保存位置在') < 0 &&
        (html.match(/保存位置在「状态」页统一修改。/g) || []).length === 1,
        bCard.slice(-160));

  check('夸克队列卡片不再显示 .part 提示，改为动态统计行 #qInfo',
        !/<p class="note">\s*文件先写成/.test(html.slice(html.indexOf('<h2>夸克下载队列</h2>'),
                                                         html.indexOf('<div class="qprog" data-src="drive"')) ) &&
        /<p class="note" id="qInfo"><\/p>/.test(html));

  const optsOf = (id) => {
    const m = html.match(new RegExp('<select id="' + id + '"[\\s\\S]*?</select>'));
    const opts = m ? [...m[0].matchAll(/<option value="(\d+)"/g)].map((x) => Number(x[1])) : [];
    return { m, opts };
  };
  const c1 = optsOf('connSel');
  const c2 = optsOf('connSel2');
  check('夸克队列的连接数量下拉：紧跟在并发旁、1–16、默认 8',
        c1.opts.length === 16 && c1.opts[0] === 1 && c1.opts[15] === 16 &&
        /<span class="muted">连接数量<\/span>\s*<select id="connSel"/.test(html) &&
        /id="limitSel"[\s\S]*?id="connSel"/.test(html) &&
        /<option value="8" selected>/.test(c1.m ? c1.m[0] : ''),
        c1.m ? c1.m[0].slice(0, 80) : 'no connSel');
  check('直链队列的连接数量下拉：紧跟在并发旁、1–16、默认 8',
        c2.opts.length === 16 && c2.opts[0] === 1 && c2.opts[15] === 16 &&
        /<span class="muted">连接数量<\/span>\s*<select id="connSel2"/.test(html) &&
        /id="limitSel2"[\s\S]*?id="connSel2"/.test(html) &&
        /<option value="8" selected>/.test(c2.m ? c2.m[0] : ''),
        c2.m ? c2.m[0].slice(0, 80) : 'no connSel2');

  const prevRoute = route;
  route = (method, url) => {
    const path = url.split('?')[0];
    if (path === '/api/settings') {
      return { status: 200, text: JSON.stringify({
        ok: true, dir: '/data/homebrew/Pandownload', limit_drive: 2, limit_link: 2,
        limit_baidu: 1, bd_conns: 8, q_conns: 12, link_conns: 6, tasks: 0, running: 0,
      }) };
    }
    if (path === '/api/dl/list') {
      return { status: 200, text: JSON.stringify({
        ok: true, limit_drive: 2, limit_link: 2, limit_baidu: 1,
        bd_conns: 8, q_conns: 12, link_conns: 6, tasks: [],
      }) };
    }
    return prevRoute(method, url);
  };

  requests.length = 0;
  const qSel = nodeFor('connSel');
  qSel.value = '12';
  if (qSel.onchange) qSel.onchange();
  const qReq = requests.find((r) => r.url.split('?')[0] === '/api/settings' &&
                               /(^|&)q_conns=12(&|$)/.test(r.body || ''));
  check('改夸克连接数量只发 q_conns=12 到 /api/settings', !!qReq &&
        !/(^|&)(limit|dir|src|bd_conns|link_conns)=/.test(qReq.body || ''),
        qReq && qReq.body);
  drain();
  check('夸克连接数量原地回显', /连接数量已设为 12/.test(nodeFor('connState').textContent),
        nodeFor('connState').textContent);

  requests.length = 0;
  const lSel = nodeFor('connSel2');
  lSel.value = '6';
  if (lSel.onchange) lSel.onchange();
  const lReq = requests.find((r) => r.url.split('?')[0] === '/api/settings' &&
                               /(^|&)link_conns=6(&|$)/.test(r.body || ''));
  check('改直链连接数量只发 link_conns=6 到 /api/settings', !!lReq &&
        !/(^|&)(limit|dir|src|bd_conns|q_conns)=/.test(lReq.body || ''),
        lReq && lReq.body);
  drain();
  check('直链连接数量原地回显', /连接数量已设为 6/.test(nodeFor('connState2').textContent),
        nodeFor('connState2').textContent);

  check('队列轮询回填夸克/直链连接数量选择器',
        nodeFor('connSel').value === '12' && nodeFor('connSel2').value === '6',
        nodeFor('connSel').value + '/' + nodeFor('connSel2').value);
  check('夸克队列提示语与百度同格式：本页任务数 / 并发上限 / 每任务连接',
        /^本页 0 个任务，并发上限 2 个，每任务连接 12 条$/.test(nodeFor('qInfo').textContent),
        nodeFor('qInfo').textContent);
  check('直链队列提示语也带上每任务连接',
        /并发上限 2 个（本页单独设置），每任务连接 6 条/.test(nodeFor('q2Info').textContent),
        nodeFor('q2Info').textContent);

  route = prevRoute;
}

console.log('');
if (failures) {
  console.log(`${failures} 项失败`);
  process.exit(1);
}
console.log('全部通过');
