// Run the actual More page script with controlled HTTP replies. No board required.
const assert = require('node:assert/strict');
const {readFileSync} = require('node:fs');
const {join} = require('node:path');
const vm = require('node:vm');
const html = readFileSync(join(__dirname, '../dashboard_source.html'), 'utf8');
const script = html.match(/<!--P4CAN-FEIFAN-JS-START-->\s*<script>([\s\S]*?)<\/script>/)[1];
const toggle = {dataset: {ff: 'eapNr'}, checked: false};
const fields = {ff_eapNr: toggle, ffEapNrTag: {}, ffEapNrState: {}};
const cache = {p4canFeifan: '{"eapNr":0}'};
const requests = [];
const listeners = {};
const page = {
  document: {
    getElementById: id => fields[id] || null,
    querySelectorAll: selector => selector === 'input[data-ff]' ? [toggle] : [],
    querySelector: () => null,
    addEventListener(type, callback) { listeners[type] = callback; }
  },
  localStorage: {getItem: k => cache[k], setItem: (k,v) => { cache[k] = v; }},
  fetch(url, opts) {
    return new Promise(resolve => requests.push({url, opts, resolve}));
  },
  window: {}, AbortController, setTimeout, clearTimeout, setInterval: () => 1, clearInterval() {}
};
vm.runInNewContext(script, page);
delete page.window.fetchPreheat;
const cached = () => JSON.parse(cache.p4canFeifan).eapNr;
const tick = () => new Promise(resolve => setImmediate(resolve));
async function reply(req, data, ok = true) {
  req.resolve({ok, json: async () => data});
  await tick();
}
function switchOff() {
  toggle.checked = false;
  listeners.change({target: toggle});
  const req = requests.shift();
  assert.equal(req.url, '/api/feifan/config');
  assert.equal(req.opts.method, 'POST');
  assert.deepEqual(JSON.parse(req.opts.body), {id: 'eapNr', value: 0});
  assert.equal(toggle.disabled, true);
  assert.equal(cached(), 1, 'unconfirmed write must not enter local cache');
  return req;
}

(async () => {
  assert.equal(toggle.disabled, true);
  page.window.ffProbe();
  await reply(requests.shift(), {}, false);
  assert.equal(toggle.disabled, true);
  page.window.ffProbe();
  await reply(requests.shift(), {config: {eapNr: '0'}, eapNr: {enabled: true}});
  assert.equal(toggle.disabled, false);
  assert.equal(toggle.checked, true);
  await reply(switchOff(), {ok: false, error: 'nvs-write-failed'}, false);
  assert.equal(toggle.checked, true);
  assert.match(fields.ffEapNrState.textContent, /未能确认/);
  assert.equal(cached(), 1);

  page.window.ffProbe();
  const stale = requests.shift();
  await reply(switchOff(), {ok: true, id: 'eapNr', value: '0', effect: 'applied', persistent: true});
  assert.equal(cached(), 0);
  assert.equal(toggle.disabled, false);
  await reply(requests.shift(), {eapNr: {enabled: false}});
  await reply(stale, {eapNr: {enabled: true}});
  assert.equal(toggle.checked, false);
  assert.equal(cached(), 0);
  assert.equal(requests.length, 0);
  console.log('PASS: X331 offline, cache conflict, failed save, confirmed OFF and stale read');
})().catch(e => { console.error(e); process.exitCode = 1; });
