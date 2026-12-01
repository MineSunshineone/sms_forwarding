const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const zlib = require('node:zlib');

function createElement(tag, id) {
  const classes = new Set();
  return {
    tagName: tag,
    id: id || '',
    children: [],
    style: {},
    dataset: {},
    value: '',
    textContent: '',
    _html: '',
    get innerHTML() { return this._html; },
    set innerHTML(v) { this._html = String(v); this.children = []; },
    get className() { return Array.from(classes).join(' '); },
    set className(v) { classes.clear(); String(v).split(/\s+/).filter(Boolean).forEach(x => classes.add(x)); },
    classList: {
      add(x) { classes.add(x); },
      remove(x) { classes.delete(x); },
      contains(x) { return classes.has(x); },
      toggle(x, force) { if (force) classes.add(x); else classes.delete(x); }
    },
    appendChild(child) {
      if (child.tagName === '#fragment') this.children.push(...child.children);
      else this.children.push(child);
    },
    removeAttribute() {},
    setAttribute() {}
  };
}

function setup() {
  const elements = {
    panelHost: createElement('main', 'panelHost'),
    networkCurrent: createElement('div', 'networkCurrent'),
    networkSsid: createElement('div', 'networkSsid'),
    networkConnection: createElement('div', 'networkConnection'),
    dvTempLabel: createElement('td', 'dvTempLabel'),
    dvTemp: createElement('td', 'dvTemp'),
    tabRecv: createElement('button', 'tabRecv'),
    tabSent: createElement('button', 'tabSent'),
    inboxList: createElement('div', 'inboxList'),
    msgDrawer: createElement('div', 'msgDrawer'),
    drawerBg: createElement('div', 'drawerBg'),
    drawerBody: createElement('div', 'drawerBody'),
    smsModal: createElement('div', 'smsModal'),
    smsModalBg: createElement('div', 'smsModalBg'),
    cntRecv: createElement('span', 'cntRecv'),
    cntSent: createElement('span', 'cntSent'),
  };
  const fetches = [];
  const c = {
    console, Date, Promise, URLSearchParams, AbortController,
    confirm: () => true,
    document: {
      hidden: false,
      querySelectorAll: () => [],
      querySelector: () => null,
      addEventListener() {},
      getElementById: id => elements[id] || null,
      createElement: tag => createElement(tag),
      createDocumentFragment: () => createElement('#fragment'),
    },
    location: { hash: '#inbox' },
    addEventListener() {},
    setTimeout: () => 1,
    clearTimeout() {},
    setInterval() {},
    clearInterval() {},
    fetch(url, options) {
      fetches.push({ url, options });
      return Promise.resolve({
        ok: true,
        status: 200,
        json: () => Promise.resolve({ success: true, message: '已删除' }),
        text: () => Promise.resolve(''),
      });
    },
  };
  c.window = c;
  vm.createContext(c);
  vm.runInContext(fs.readFileSync(path.join(__dirname, '../code/web_src/app.js'), 'utf8'), c);
  c.showToast = () => {};
  return { c, elements, fetches };
}

async function run() {
  const { c, elements, fetches } = setup();

  // 1. PR #45：wifiConnected + rssi=0 / rssi=-58 均正确显示已连接，不再卡在"连接中"
  c.renderNetworkConnection({ apMode: false, ssid: 'Office', wifiConnected: true, ip: '192.168.1.50', rssi: -58 });
  assert.equal(elements.networkConnection.textContent, '已连接 · 192.168.1.50 · -58 dBm');
  c.renderNetworkConnection({ apMode: false, ssid: 'Office', wifiConnected: true, ip: '192.168.1.50', rssi: 0 });
  assert.equal(elements.networkConnection.textContent, '已连接 · 192.168.1.50 · 0 dBm');
  c.renderNetworkConnection({ apMode: false, ssid: '', wifiConnected: false, ip: '', rssi: null });
  assert.equal(elements.networkConnection.textContent, '连接中，请稍候');

  // 2. Issue #41：收件箱 4 种状态标签 + 精确验证码高亮（不误高亮前置订单号中的同数字子串）
  c.window.__msgBox = 'recv';
  c.window.__msgFull = [
    { id: 1, recv: 1780000001, sender: 'SHOP', text: '订单号 123456789 您的验证码是 123456 请勿泄露', fwd: false, status: 'pending' },
    { id: 2, recv: 1780000002, sender: 'AD', text: '促销广告', fwd: true, status: 'dropped' },
    { id: 3, recv: 1780000003, sender: 'BANK', text: '扣款通知', fwd: false, status: 'failed' },
    { id: 4, recv: 1780000004, sender: 'AUTH', text: '登录通知', fwd: true, status: 'forwarded' },
  ];
  c.renderMessages();
  assert.equal(elements.inboxList.children.length, 4);
  const body0 = elements.inboxList.children[0].children[2].innerHTML;
  assert.equal(body0, '订单号 123456789 您的验证码是 <mark>123456</mark> 请勿泄露');
  const statusTexts = elements.inboxList.children.map(card => {
    const right = card.children[0].children[1];
    return right.children[right.children.length - 1].textContent;
  });
  assert.deepEqual(statusTexts, ['待处理', '已丢弃', '转发失败', '已转发']);

  // 3. Issue #44：已发信抽屉渲染删除按钮并请求 POST /delete?id=7&box=sent
  c.window.__msgBox = 'sent';
  c.window.__msgFull = [{ id: 7, sent: 1780000010, target: '10086', text: 'CXLL', ok: true }];
  c.renderMessages();
  c.openMsgDrawer(7);
  assert.match(elements.drawerBody.innerHTML, /deleteMsg\(7, true\)/);
  assert.equal(elements.msgDrawer.classList.contains('show'), true);
  c.deleteMsg(7, true);
  await new Promise(r => setImmediate(r));
  assert.ok(fetches.some(f => f.url === '/delete?id=7&box=sent' && f.options.method === 'POST'));

  // 4. 切换面板自动关闭抽屉，且切回 #inbox 时 Tab 高亮与 smsBox 同步
  elements.msgDrawer.classList.add('show');
  c.smsTab('sent');
  c.cleanupPanelRuntime();
  assert.equal(elements.msgDrawer.classList.contains('show'), false);
  elements.tabRecv.classList.add('active');
  elements.tabSent.classList.remove('active');
  c.syncSmsTabs();
  assert.equal(elements.tabRecv.classList.contains('active'), false);
  assert.equal(elements.tabSent.classList.contains('active'), true);

  // 5. CSS 压缩产物验证：calc(100% + 2px) 空格完整保留
  const assetsCpp = fs.readFileSync(path.join(__dirname, '../code/web_assets.cpp'), 'utf8');
  const match = assetsCpp.match(/WEB_APP_CSS_DATA\[\]\s*=\s*\{([^}]+)\}/);
  assert.ok(match, '未找到 WEB_APP_CSS_DATA');
  const bytes = Buffer.from(match[1].match(/0x[0-9a-fA-F]+/g).map(h => parseInt(h, 16)));
  const css = zlib.gunzipSync(bytes).toString('utf8');
  assert.ok(css.includes('calc(100% + 2px)'), '压缩后的 CSS 不得破坏 calc(100% + 2px)');

  console.log('PR #45 status, Issue #41/#44 inbox UI and CSS calc regressions passed');
}

run().catch(err => { console.error(err); process.exit(1); });
