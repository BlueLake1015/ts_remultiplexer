import { h, api, session, toast, attempt, ask, rate, count, ago, span, hex, pid, local, state, table, panel, tabs, remember, spark, chart, form, list } from '/ui.js';

const app = document.getElementById('app');
let st = null;              // the last answer of /api/status
let main, lostBar, page = null, timer = null;
const isAdmin = () => session.role === 'admin';
const clone = o => JSON.parse(JSON.stringify(o));
const enc = encodeURIComponent;
const go = p => { location.hash = '#/' + p; };

/* ------------------------------------------------------------ frame */

session.onlogout = () => { clearTimeout(timer); page = null; login(); };
session.onlost = lost => { if (lostBar) lostBar.hidden = !lost; };

function login() {
  const o = { user: 'admin', password: '' }, err = h('div', { class: 'err', role: 'alert' });
  const send = async e => {
    e.preventDefault();
    err.textContent = '';
    try { const r = await api('POST', 'login', o); session.role = r.role; session.user = r.user; start(); } catch (x) { err.textContent = x.message; }
  };
  app.replaceChildren(h('div', { class: 'login' }, h('form', { onsubmit: send },
    h('div', { class: 'brand' }, h('img', { src: '/icon.svg', alt: '' }), 'TS Remultiplexer'),
    h('div', { class: 'field' }, h('label', { htmlFor: 'u' }, 'User'), h('input', { id: 'u', value: o.user, autocomplete: 'username', oninput: e => { o.user = e.target.value; } })),
    h('div', { class: 'field' }, h('label', { htmlFor: 'p' }, 'Password'), h('input', { id: 'p', type: 'password', autocomplete: 'current-password', oninput: e => { o.password = e.target.value; } })),
    err, h('button', { class: 'primary' }, 'Log in'))));
  document.getElementById('p').focus();
}

const pages = [['overview', 'Overview'], ['inputs', 'Inputs'], ['outputs', 'Outputs'], ['routing', 'Routing'], ['guide', 'Programme guide'], ['events', 'Events'], ['system', 'System']];

function frame() {
  lostBar = h('div', { class: 'lost', hidden: true, role: 'alert' }, 'No connection to the service. Trying again …');
  main = h('main', { class: 'main' });
  const theme = () => {
    const dark = getComputedStyle(document.documentElement).colorScheme === 'dark', t = dark ? 'light' : 'dark';
    document.documentElement.dataset.theme = t;
    try { localStorage.setItem('theme', t); } catch (e) { /* not stored */ }
  };
  app.replaceChildren(lostBar, h('div', { class: 'shell' },
    h('nav', { class: 'side', 'aria-label': 'Pages' }, h('div', { class: 'brand' }, h('img', { src: '/icon.svg', alt: '' }), h('span', { id: 'sysname' }, 'TS Remultiplexer')),
      pages.map(([k, t]) => h('a', { class: 'nav', href: '#/' + k, 'data-k': k }, t)), h('span', { class: 'grow' }),
      h('button', { class: 'link', onclick: theme }, 'Light or dark'),
      h('div', { class: 'who' }, h('span', {}, session.user), h('button', { class: 'link', onclick: attempt(async () => { await api('POST', 'logout', {}); session.onlogout(); }) }, 'Log out'))),
    main));
}

async function poll() {
  clearTimeout(timer);
  try {
    st = await api('GET', 'status');
    let i = 0, o = 0;
    for (const x of st.inputs) { remember('in:' + x.id, x.bitrate); i += x.bitrate; }
    for (const x of st.outputs) { remember('out:' + x.id, x.bitrate); o += x.bitrate; }
    remember('in', i);
    remember('out', o);
    const n = document.getElementById('sysname');
    if (n) n.textContent = st.name;
    if (page && page.live) await page.live();
  } catch (e) { if (!page) return; }
  if (page) timer = setTimeout(poll, document.hidden ? 5000 : 1000);
}

async function start() { frame(); current = null; page = {}; await poll(); route(); }

const unsaved = () => page && page.dirty && !confirm('Leave without saving the changes?');
let current = null;
async function route() {
  if (!main) return;
  if (current !== null && location.hash === current) return;
  if (unsaved()) { history.replaceState(null, '', current); return; }
  current = location.hash || '#/overview';
  const [k, id, sub] = current.slice(2).split('/').map(decodeURIComponent);
  document.querySelectorAll('.nav').forEach(a => { const on = a.dataset.k === k; a.classList.toggle('on', on); if (on) a.setAttribute('aria-current', 'page'); else a.removeAttribute('aria-current'); });
  const f = { overview, inputs, outputs, routing, guide, events, system }[k] || overview;
  page = {};
  main.replaceWith(main = h('main', { class: 'main' }));
  try { await f(id, sub); } catch (e) { main.replaceChildren(h('div', { class: 'empty' }, e.message)); }
  window.scrollTo(0, 0);
}
window.addEventListener('hashchange', route);
window.addEventListener('beforeunload', e => { if (page && page.dirty) e.preventDefault(); });

const head = (title, sub, ...actions) => h('div', { class: 'head' }, h('div', {}, h('h1', {}, title), sub && h('div', { class: 'sub' }, sub)), h('span', { class: 'grow' }), actions);
const back = (k, t) => h('a', { href: '#/' + k }, '← ' + t);

/* ------------------------------------------------------------ states */

function inputState(i) {
  if (!i.enabled) return state('off', 'Off');
  if (!i.receiving) { const s = i.sources[i.active_source]; return state('bad', s && s.state === 'connecting' ? 'Waiting' : 'No signal'); }
  if (i.prio1) return state('bad', 'Errors');
  if (i.active_source > 0) return state('warn', 'On backup ' + i.active_source);
  if (i.prio2) return state('warn', 'Warnings');
  return state('good', 'Receiving');
}
function outputState(o) {
  if (!o.enabled) return state('off', 'Off');
  if (o.overflow) return state('bad', 'Overflow');
  if (!o.destinations_ok) return state('bad', 'Not delivered');
  if (o.problem) return state('warn', 'Incomplete');
  if (!o.destinations.some(d => d.enabled)) return state('warn', 'No destination');
  if (o.prio1) return state('warn', 'Errors in stream');
  return state('good', 'Sending');
}
const inputCols = () => [
  { t: 'Input', v: i => h('div', {}, h('div', { class: 'name' }, i.name), h('div', { class: 'url' }, i.sources[i.active_source].url)) },
  { t: 'State', v: inputState },
  { t: 'Services', num: true, v: i => i.programs ? i.programs.length : 0 },
  { t: 'CC errors', num: true, v: i => count(i.cc_errors) },
  { t: 'Last minute', v: i => spark('in:' + i.id) },
  { t: 'Bit rate', num: true, v: i => rate(i.bitrate) }];
const outputCols = () => [
  { t: 'Output', v: o => h('div', {}, h('div', { class: 'name' }, o.name), h('div', { class: 'url' }, o.destinations.map(d => d.url).join('  ') || 'no destination')) },
  { t: 'State', v: outputState },
  { t: 'Services', num: true, v: o => o.mode === 'passthrough' ? 'all' : o.services.length },
  { t: 'Used', v: o => o.rate_mode === 'cbr' ? h('div', { title: rate(o.payload_bitrate) + ' of ' + rate(o.configured_bitrate) }, meter(o.payload_bitrate / o.configured_bitrate), h('span', { class: 'dim' }, Math.round(o.payload_bitrate / o.configured_bitrate * 100) + ' %')) : h('span', { class: 'dim' }, 'variable') },
  { t: 'Last minute', v: o => spark('out:' + o.id) },
  { t: 'Bit rate', num: true, v: o => rate(o.bitrate) }];
const big = b => { const [n, u] = rate(b).split(' '); return [n, h('small', {}, ' ' + (u || 'bit/s'))]; };
const meter = f => h('div', { class: 'meter' + (f > 0.95 ? ' hot' : '') }, h('i', { style: `width:${Math.min(100, Math.max(0, f * 100))}%` }));

/* ---------------------------------------------------------- overview */

function overview() {
  const box = h('div', {});
  main.replaceChildren(head('Overview'), box);
  page.live = () => {
    const ie = st.inputs.filter(i => i.enabled), oe = st.outputs.filter(o => o.enabled), io = ie.filter(i => i.receiving).length, oo = oe.filter(o => o.destinations_ok && !o.overflow).length;
    const sum = (a, k) => a.reduce((n, x) => n + x[k], 0);
    const tile = (label, value, note) => h('div', { class: 'tile' }, h('div', { class: 'label' }, label), h('div', { class: 'value' }, value), h('div', { class: 'note' }, note));
    const srv = Object.entries(st.servers).filter(([, s]) => s.error);
    box.replaceChildren(
      ...srv.map(([k, s]) => h('div', { class: 'panel' }, h('div', { class: 'body' }, state('bad', `${k.toUpperCase()} server: ${s.error}`)))),
      h('div', { class: 'tiles' },
        tile('Inputs receiving', [io, h('small', {}, ' of ' + ie.length)], io < ie.length ? state('bad', `${ie.length - io} without signal`) : ie.length ? state('good', 'All') : ''),
        tile('Outputs sending', [oo, h('small', {}, ' of ' + oe.length)], oo < oe.length ? state('bad', `${oe.length - oo} with a fault`) : oe.length ? state('good', 'All') : ''),
        tile('Coming in', big(sum(ie, 'bitrate')), ''), tile('Going out', big(sum(oe, 'bitrate')), ''),
        tile('Processor', st.cpu_percent.toFixed(0) + ' %', `of ${st.cpus * 100} %, ${(st.memory / 1048576).toFixed(0)} MB memory`),
        tile('Busiest worker', st.worker_load_percent.toFixed(1) + ' %', meter(st.worker_load_percent / 100))),
      panel('Inputs', table(inputCols(), st.inputs, { go: i => go('inputs/' + enc(i.id)), empty: h('div', {}, 'No inputs yet.', h('br'), isAdmin() && h('button', { class: 'primary', onclick: () => go('inputs/+') }, 'Add an input')) })),
      panel('Outputs', table(outputCols(), st.outputs, { go: o => go('outputs/' + enc(o.id)), empty: 'No outputs yet.' })),
      h('div', { class: 'sub' }, `Version ${st.version}, running for ${span(st.uptime_s)}`));
  };
  page.live();
}

/* ------------------------------------------------ inputs and outputs */

function channels(kind, cols, id, sub, detail, editor) {
  if (id === '+') return editor(null);
  if (id && sub === 'edit') return editor(id);
  if (id) return detail(id);
  const title = kind === 'inputs' ? 'Inputs' : 'Outputs', box = h('div', { class: 'panel' });
  let q = '';
  const draw = () => box.replaceChildren(table(cols(), st[kind].filter(x => !q || JSON.stringify([x.name, x.id, x.sources, x.destinations, x.programs, x.services]).toLowerCase().includes(q)), { go: x => go(`${kind}/${enc(x.id)}`), empty: q ? 'Nothing matches.' : `No ${kind} yet.` }));
  main.replaceChildren(head(title, `${st[kind].length} of 128`, h('input', { placeholder: 'Search', 'aria-label': 'Search', style: 'width:200px', oninput: e => { q = e.target.value.toLowerCase(); draw(); } }),
    isAdmin() && h('button', { class: 'primary', onclick: () => go(kind + '/+') }, kind === 'inputs' ? 'Add input' : 'Add output')), box);
  page.live = draw;
  draw();
}
const inputs = (id, sub) => channels('inputs', inputCols, id, sub, inputDetail, inputEditor);
const outputs = (id, sub) => channels('outputs', outputCols, id, sub, outputDetail, outputEditor);

const trView = s => h('div', {}, [1, 2, 3].map(p => panel(['', 'First priority: needed for decoding', 'Second priority: recommended monitoring', 'Third priority: depending on the application'][p],
  table([{ t: 'No.', v: t => h('span', { class: 'mono' }, t.no) }, { t: 'Check', v: t => t.name.replaceAll('_', ' ') }, { t: 'State', v: t => t.active ? state(p === 1 ? 'bad' : 'warn', 'Active') : t.count ? state('off', 'Occurred') : state('good', 'Good') },
    { t: 'Count', num: true, v: t => count(t.count) }, { t: 'Last', v: t => t.count ? h('span', { class: 'dim' }, `${ago(t.ago_ms)}: ${t.detail}`) : '' }], s.tr101290.filter(t => t.priority === p), { class: 'tr' }))));

const pidView = s => { const max = Math.max(1, ...s.pids.map(p => p.bitrate)); return table([{ t: 'PID', num: true, v: p => pid(p.pid) }, { t: 'Content', v: p => [p.content, p.lang ? ' (' + p.lang + ')' : ''] }, { t: 'Service', num: true, v: p => p.sid || '' },
  { t: 'Share', v: p => h('div', { class: 'meter', style: 'width:140px' }, h('i', { style: `width:${p.bitrate / max * 100}%` })) }, { t: 'Bit rate', num: true, v: p => rate(p.bitrate) }, { t: 'Packets', num: true, v: p => count(p.packets) },
  { t: 'CC errors', num: true, v: p => count(p.cc_errors) }, { t: 'PCR interval', num: true, v: p => p.pcr ? p.pcr_interval_ms.toFixed(1) + ' ms' : '' }, { t: 'PCR accuracy', num: true, v: p => p.pcr_accuracy_ns !== undefined ? p.pcr_accuracy_ns + ' ns' : '' },
  { t: '', v: p => p.scrambled ? h('span', { class: 'tag' }, 'scrambled') : '' }], s.pids); };

const progView = l => l.length ? l.map(g => h('section', { class: 'panel' }, h('header', {}, h('h2', {}, g.name || 'Service ' + g.sid), h('span', { class: 'dim' }, `no. ${g.sid}`), g.provider && h('span', { class: 'dim' }, g.provider), g.scrambled && h('span', { class: 'tag' }, 'scrambled'), h('span', { class: 'grow' }), h('span', {}, rate(g.bitrate))),
  table([{ t: 'PID', num: true, v: e => pid(e.pid) }, { t: 'Stream', v: e => e.codec }, { t: 'Type', v: e => h('span', { class: 'mono' }, hex(e.type, 2)) }, { t: 'Language', v: e => e.lang || '' }, { t: '', v: e => e.pid === g.pcr_pid ? h('span', { class: 'tag' }, 'PCR') : '' }, { t: 'Bit rate', num: true, v: e => rate(e.bitrate) }], g.streams, { empty: 'The PMT has not come yet.' })))
  : h('div', { class: 'panel' }, h('div', { class: 'empty' }, 'No services found in the stream yet.'));

/* A decoded table as a tree that can be opened. */
function tree(v, key) {
  if (v === null || typeof v !== 'object') return h('div', { class: 'leaf' }, h('span', { class: 'k' }, key + ': '), typeof v === 'number' && /pid|id$|type|tag|ext/i.test(key) ? `${v} (${hex(v)})` : String(v));
  const kids = Array.isArray(v) ? v.map((x, i) => tree(x, x && typeof x === 'object' ? [x.name, x.codec, x.text, x.id, x.sid, x.program, x.tsid].filter(y => y !== undefined).slice(0, 2).join(' ') || String(i) : String(i))) : Object.entries(v).map(([k, x]) => tree(x, k));
  return h('details', {}, h('summary', {}, key + (Array.isArray(v) ? ` (${v.length})` : '')), kids);
}
async function tableView(kind, id) {
  const j = await api('GET', `${kind}/${enc(id)}/tables`);
  return panel('Tables in the stream', h('div', { class: 'body tree' }, j.tables.length ? j.tables.map(t => { const o = clone(t); return tree(o, `${t.table}  PID ${t.pid}${t.ext !== undefined ? `, id ${t.ext}, version ${t.version}, section ${t.section} of ${t.last_section}` : ''}${t.interval_ms ? `, every ${t.interval_ms} ms` : ''}`); }) : 'No tables yet.'),
    kind === 'inputs' && h('a', { class: 'btn', href: `/api/inputs/${enc(id)}/sections`, download: id + '-sections.bin' }, 'Download as sections'));
}

function detailPage(kind, id, listTabs, body, actions) {
  const box = h('div', {}), headBox = h('div', {}), tabBox = h('div', {});
  let tab = listTabs[0][0], s = null, extra = null;
  const draw = () => {
    if (!s) return;
    headBox.replaceChildren(back(kind, kind === 'inputs' ? 'Inputs' : 'Outputs'), head(s.name, h('span', {}, (kind === 'inputs' ? inputState : outputState)(s), '  ', h('span', { class: 'mono dim' }, s.id)), actions(s),
      isAdmin() && h('button', { class: 'primary', onclick: () => go(`${kind}/${enc(id)}/edit`) }, 'Edit')));
    tabBox.replaceChildren(tabs(listTabs, tab, k => { tab = k; extra = null; draw(); load(); }));
    if (tab === 'tables' || tab === 'events') { if (extra) box.replaceChildren(extra); else box.replaceChildren(h('div', { class: 'sub' }, 'Loading …')); } else box.replaceChildren(...[body(tab, s)].flat(Infinity).filter(Boolean));
  };
  const load = async () => {
    const t = tab;
    let e = null;
    if (t === 'tables') e = await tableView(kind, id);
    if (t === 'events') e = panel('Events', eventTable(await api('GET', `events?limit=200&source=${enc(id)}`)));
    if (t === tab && e) { extra = e; draw(); }
  };
  main.replaceChildren(headBox, tabBox, box);
  page.live = async () => {
    s = await api('GET', `${kind}/${enc(id)}/status`);
    if (tab === 'tables' || (tab === 'events' && extra)) { if (!extra) await load(); return; }
    if (!document.getSelection().isCollapsed && box.contains(document.getSelection().anchorNode)) return; /* someone is copying text */
    draw();
  };
  return page.live();
}

function inputDetail(id) {
  return detailPage('inputs', id, [['services', 'Services'], ['pids', 'PIDs'], ['tr', 'TR 101 290'], ['tables', 'Tables'], ['events', 'Events']], (tab, s) => {
    if (tab === 'pids') return h('div', { class: 'panel' }, pidView(s));
    if (tab === 'tr') return trView(s);
    const info = { idle: 'off', connecting: 'warn', running: 'good', error: 'bad' };
    return [panel('Bit rate, last three minutes', h('div', { class: 'body' }, chart('in:' + id))),
      panel('Sources', table([{ t: '', v: x => x === s.sources[s.active_source] ? h('span', { class: 'tag' }, 'in use') : '' }, { t: 'Address', v: x => h('div', { class: 'url' }, x.url) }, { t: 'State', v: x => state(x.receiving ? 'good' : info[x.state] === 'good' ? 'warn' : info[x.state], x.info || { idle: 'Standing by', connecting: 'Connecting', running: 'Receiving', error: 'Fault' }[x.state]) },
        { t: 'Bit rate', num: true, v: x => x.receiving ? rate(x.bitrate) : '' }, { t: 'Packet', num: true, v: x => x.packet_size + ' B' }, { t: 'Jitter', num: true, v: x => x.jitter_ms !== undefined ? x.jitter_ms.toFixed(2) + ' ms' : '' }, { t: 'Clock', num: true, v: x => x.clock_offset_ppm !== undefined ? x.clock_offset_ppm.toFixed(1) + ' ppm' : '' },
        { t: 'RTP lost', num: true, v: x => x.rtp_received ? count(x.rtp_lost) : '' },
        { t: '', v: x => { const k = s.sources.indexOf(x); return isAdmin() && s.sources.length > 1 && k !== s.active_source && h('button', { class: 'small', onclick: attempt(async () => { await api('POST', `inputs/${enc(id)}/switch`, { source: k }); toast('Switched to source ' + (k + 1)); }) }, 'Switch to it'); } }], s.sources)),
      progView(s.programs || [])];
  }, () => isAdmin() && h('button', { onclick: attempt(async () => { await api('POST', `inputs/${enc(id)}/reset`, {}); toast('Counters set to zero'); }) }, 'Reset counters'));
}

function outputDetail(id) {
  return detailPage('outputs', id, [['services', 'Services'], ['pids', 'PIDs'], ['tr', 'TR 101 290'], ['tables', 'Tables'], ['events', 'Events']], (tab, s) => {
    if (tab === 'pids') return h('div', { class: 'panel' }, pidView(s));
    if (tab === 'tr') return trView(s);
    return [s.problem && h('div', { class: 'panel' }, h('div', { class: 'body' }, state('warn', s.problem))),
      panel('Bit rate, last three minutes', h('div', { class: 'body' }, chart('out:' + id), s.rate_mode === 'cbr' && h('div', { style: 'margin-top:10px' }, meter(s.payload_bitrate / s.configured_bitrate), h('span', { class: 'dim' }, `${rate(s.payload_bitrate)} of ${rate(s.configured_bitrate)} used, the rest is stuffing`)))),
      panel('Destinations', table([{ t: 'Address', v: d => h('div', { class: 'url' }, d.url) }, { t: 'State', v: d => !d.enabled ? state('off', 'Off') : state(d.ok ? 'good' : 'bad', d.info) }, { t: 'Sent', num: true, v: d => d.bytes ? (d.bytes / 1048576).toFixed(1) + ' MB' : '' },
        { t: 'Errors', num: true, v: d => d.enabled ? count(d.errors) : '' }, { t: 'Viewers', num: true, v: d => d.viewers ?? '' }], s.destinations, { empty: 'The stream goes nowhere yet: add a destination.' })),
      ...(s.mode === 'passthrough' ? [progView(s.programs)] : s.services.map(v => panel(v.name || 'Service ' + v.sid, table([{ t: 'PID in the input', num: true, v: e => pid(e.pid) }, { t: 'PID in the output', num: true, v: e => pid(e.out) }, { t: 'Stream', v: e => e.codec }, { t: 'Language', v: e => e.lang }], v.streams),
        h('span', { class: 'dim' }, `no. ${v.sid}, PMT on PID ${v.pmt_pid}`), h('a', { href: '#/inputs/' + enc(v.input) }, `from ${nameOf(v.input)}, no. ${v.program}`), v.scrambling !== 'none' && h('span', { class: 'tag' }, scrName(v.scrambling)))))];
  }, () => isAdmin() && h('button', { onclick: attempt(async () => { await api('POST', `outputs/${enc(id)}/reset`, {}); toast('Counters set to zero'); }) }, 'Reset counters'));
}
const nameOf = id => (st.inputs.find(i => i.id === id) || { name: id }).name;

/* ----------------------------------------------------------- editors */

let nics = null;
async function nicList() {
  if (!nics) nics = await api('GET', 'interfaces');
  return h('datalist', { id: 'nics' }, nics.map(n => h('option', { value: n.name }, n.addresses.filter(a => !a.includes(':')).join(', '))));
}
const keyModes = [['none', 'None'], ['biss1', 'BISS mode 1 (DVB-CSA)'], ['biss2', 'BISS 2 mode 1 (DVB-CISSA)'], ['biss2e', 'BISS 2 mode E'], ['csa2', 'DVB-CSA2, fixed keys'], ['csa3', 'DVB-CSA3, fixed keys'], ['cissa', 'DVB-CISSA, fixed keys'], ['aes-cbc', 'AES-CBC, fixed keys']];
const scrName = m => (keyModes.find(k => k[0] === m) || [0, m])[1];
const keyHint = o => ({ biss1: '12 digits, or 16 with checksums', biss2: '32 digits', biss2e: '32 digits: the encrypted session word', csa2: '16 digits', csa3: '32 digits', cissa: '32 digits', 'aes-cbc': '32 or 64 digits' })[o.mode];
const keyFields = send => [
  { k: 'mode', label: 'Method', type: 'enum', options: keyModes, hint: o => o.mode === 'csa3' && !st.csa3 ? 'Needs a licensed cipher module, see System' : '' },
  { k: 'even_key', label: 'Key (even)', mono: true, hint: keyHint, when: o => o.mode !== 'none' },
  { k: 'odd_key', label: 'Key (odd)', mono: true, hint: send ? 'Optional; with it the keys take turns' : 'If it differs from the even one', when: o => !['none', 'biss1', 'biss2', 'biss2e'].includes(o.mode) },
  { k: 'injected_id', label: 'Injected ID', mono: true, hint: '32 digits', when: o => o.mode === 'biss2e' },
  { k: 'iv', label: 'Initialisation vector', mono: true, hint: '32 digits; empty means zero', when: o => o.mode === 'aes-cbc' },
  { k: 'residue', label: 'Rest of a payload', type: 'enum', options: [['clear', 'Stays clear'], ['cts', 'Residual block termination']], when: o => o.mode === 'aes-cbc' },
  ...(send ? [{ k: 'crypto_period_s', label: 'Change keys every (s)', type: 'int', when: o => o.mode !== 'none' && o.odd_key },
    { k: 'scramble', label: 'Scramble', type: 'enum', options: [['all', 'All streams'], ['audio_video', 'Video and audio'], ['video', 'Video only'], ['audio', 'Audio only']], when: o => o.mode !== 'none' }] : [])];

let schema = null;
/* An object with the default values, from the description the engine gives. */
function blank(fields) {
  const o = {};
  for (const f of fields) o[f.name] = f.type === 'object' ? blank(f.fields) : f.type === 'array' || f.type === 'integers' ? [] : f.default;
  return o;
}
const part = (fields, ...path) => { let f = fields; for (const p of path) f = f.find(x => x.name === p).fields; return f; };

async function editor(kind, id, build) {
  if (!isAdmin()) throw new Error('This user may only look.');
  if (!schema) schema = await api('GET', 'schema');
  const sch = schema[kind === 'inputs' ? 'input' : 'output'], cfg = id ? await api('GET', `${kind}/${enc(id)}`) : blank(sch), dl = await nicList();
  if (!id) build.init(cfg, sch);
  const err = h('span', { class: 'err', role: 'alert' }), to = () => { page.dirty = false; go(id ? `${kind}/${enc(id)}` : kind); };
  const save = attempt(async () => {
    if (document.querySelector('.main input.bad')) { err.textContent = 'Some values cannot be used; they are marked.'; return; }
    err.textContent = '';
    try {
      const r = id ? await api('PUT', `${kind}/${enc(id)}`, cfg) : await api('POST', kind, cfg);
      page.dirty = false;
      toast('Saved');
      await poll();
      go(`${kind}/${enc(r.id)}`);
    } catch (e) { err.textContent = e.message; }
  });
  main.replaceChildren(dl, back(id ? `${kind}/${enc(id)}` : kind, id ? cfg.name : kind === 'inputs' ? 'Inputs' : 'Outputs'), head(id ? 'Edit ' + cfg.name : kind === 'inputs' ? 'New input' : 'New output', '',
    id && h('button', { class: 'danger', onclick: attempt(async () => { if (await ask('Delete ' + cfg.name + '?', 'This cannot be undone.', 'Delete', true)) { await api('DELETE', `${kind}/${enc(id)}`); page.dirty = false; toast('Deleted'); await poll(); go(kind); } }) }, 'Delete')),
    ...build.sections(cfg, sch, () => { page.dirty = true; }),
    h('div', { class: 'bar' }, h('button', { class: 'primary', onclick: save }, 'Save'), h('button', { onclick: to }, 'Cancel'), err));
  const mine = page; /* changes on other pages do not count */
  main.addEventListener('input', () => { if (page === mine) mine.dirty = true; });
}

const kindOf = (o, types) => { if (o.type !== 'auto') return o.type; const m = /^([a-z]+):/i.exec(o.url || ''), s = m ? m[1].toLowerCase().replace(/^(rts|rtm)ps$/, '$1p') : ''; if (/^https?$/.test(s)) return /\.m3u8?(\?|$)/i.test(o.url) ? 'hls' : /\.mpd(\?|$)/i.test(o.url) ? 'dash' : 'http'; return types.includes(s) ? s : ''; };
const srcKind = o => kindOf(o, ['udp', 'rtp', 'rtsp', 'rtmp', 'file']), dstKind = o => kindOf(o, ['udp', 'rtp', 'rtsp', 'rtmp', 'hls', 'dash', 'file']);
const is = (f, ...k) => o => k.includes(f(o));

const srcFields = [
  { k: 'url', label: 'Address', wide: true, mono: true, redraw: true, zero: 'udp://239.1.1.1:5000', hint: o => ({ udp: 'udp://group:port, udp://source@group:port for one sender, udp://:port for unicast', rtp: 'rtp://group:port', rtsp: 'rtsp://user:password@host/path', rtmp: 'rtmp://host/application/stream', hls: 'HLS playlist', dash: 'MPEG-DASH manifest', http: 'Transport stream over HTTP', file: 'A file on the machine of the service, played in a loop' })[srcKind(o)] || 'udp, rtp, rtsp, rtmp, http(s) with .m3u8 or .mpd, file' },
  { k: 'type', label: 'Kind', type: 'enum', options: [['auto', 'By the address'], ['udp', 'UDP'], ['rtp', 'RTP'], ['rtsp', 'RTSP'], ['rtmp', 'RTMP'], ['hls', 'HLS'], ['dash', 'MPEG-DASH'], ['http', 'HTTP transport stream'], ['file', 'File']] },
  { k: 'interface', label: 'Network interface', list: 'nics', zero: 'Chosen by the system', when: is(srcKind, 'udp', 'rtp', 'rtsp') },
  { k: 'transport', label: 'RTSP transport', type: 'enum', options: [['auto', 'TCP, else UDP'], ['tcp', 'TCP'], ['udp', 'UDP']], when: is(srcKind, 'rtsp') },
  { k: 'listen', label: 'Wait for a publisher', type: 'bool', redraw: true, when: is(srcKind, 'rtmp'), hint: o => o.listen ? 'Publish to the RTMP port of this machine under the path given' : '' },
  { k: 'jitter_ms', label: 'Wait for late packets (ms)', type: 'int', when: is(srcKind, 'rtp', 'rtsp', 'udp') },
  { k: 'max_bandwidth', label: 'Highest bit rate to choose (kbit/s)', type: 'int', scale: 1000, zero: 'No limit', when: is(srcKind, 'hls', 'dash') },
  { k: 'user_agent', label: 'User agent', when: is(srcKind, 'hls', 'dash', 'http') },
  { k: 'verify_tls', label: 'Check the certificate', type: 'bool', when: o => /^(https|rtsps|rtmps):/.test(o.url) },
  { k: 'headers', label: 'More HTTP headers', type: 'area', wide: true, zero: 'Name: value, one a line', when: is(srcKind, 'hls', 'dash', 'http') }];

const inputEditor = id => editor('inputs', id, {
  init: (c, s) => c.sources.push(blank(part(s, 'sources'))),
  sections: (c, s, touch) => {
    const red = h('div', {});
    const drawRed = () => red.replaceChildren(...(c.sources.length > 1 ? [panel('Redundancy', h('div', { class: 'body' }, form(c, [
      { k: 'standby', label: 'Backups', type: 'enum', options: [['hot', 'Always received (hot)'], ['cold', 'Connected when needed (cold)']] },
      { k: 'loss_ms', label: 'Switch after a loss of (ms)', type: 'int' },
      { k: 'switch_on_errors', label: 'Also switch on errors of the first priority', type: 'bool' },
      { k: 'revert', label: 'Return to the preferred source', type: 'bool', redraw: true },
      { k: 'revert_s', label: 'Return when it was good for (s)', type: 'int', when: o => o.revert }], touch)))] : []));
    drawRed();
    return [panel('General', h('div', { class: 'body' }, form(c, [{ k: 'name', label: 'Name' }, ...(id ? [] : [{ k: 'id', label: 'Identifier', zero: 'Given automatically', hint: 'Letters, digits, - and _' }]), { k: 'enabled', label: 'In operation', type: 'bool' }], touch))),
      panel('Sources', h('div', { class: 'body' }, list(c.sources, { title: (o, i) => i ? 'Backup ' + i : 'Primary', order: true, min: 1, max: 4, add: 'Add a backup source', make: () => { touch(); setTimeout(drawRed); return blank(part(s, 'sources')); }, extra: () => { setTimeout(drawRed); }, body: o => form(o, srcFields, touch) }))),
      red,
      panel('Descrambling', h('div', { class: 'body' }, list(c.descramble, { title: o => o.program ? 'Service ' + o.program : 'All services', add: 'Add keys', make: () => ({ ...blank(part(s, 'descramble')), mode: 'biss1' }), body: o => form(o, [{ k: 'program', label: 'Service number', type: 'int', zero: 'All' }, ...keyFields(false)], touch) }))),
      panel('Buffer', h('div', { class: 'body' }, form(c, [{ k: 'buffer_packets', label: 'Packets kept for the outputs', type: 'int', hint: 'More for very high bit rates or long delays' }], touch)))];
  } });

const dstFields = [
  { k: 'url', label: 'Address', wide: true, mono: true, redraw: true, zero: 'udp://239.1.1.1:5000', hint: o => ({ udp: 'udp://group-or-host:port', rtp: 'rtp://group-or-host:port', rtsp: o.listen ? `Viewers use rtsp://this-machine:${st.servers.rtsp.port}/path` : 'rtsp://host/path of a media server', rtmp: o.listen ? `Viewers use rtmp://this-machine:${st.servers.rtmp.port}/application/stream` : 'rtmp://host/application/stream', hls: `hls://name; viewers use http://this-machine:${st.servers.media.port}/hls/name/index.m3u8`, dash: `dash://name; viewers use http://this-machine:${st.servers.media.port}/dash/name/manifest.mpd`, file: 'A file on the machine of the service' })[dstKind(o)] || 'udp, rtp, rtsp, rtmp, hls, dash, file' },
  { k: 'enabled', label: 'In operation', type: 'bool' },
  { k: 'listen', label: 'Serve viewers instead of sending', type: 'bool', redraw: true, when: is(dstKind, 'rtsp', 'rtmp') },
  { k: 'interface', label: 'Network interface', list: 'nics', zero: 'Chosen by the system', when: is(dstKind, 'udp', 'rtp') },
  { k: 'packet_size', label: 'Packet size', type: 'enum', num: true, options: [[188, '188 bytes'], [204, '204 bytes']], when: is(dstKind, 'udp', 'rtp', 'rtsp', 'file') },
  { k: 'reed_solomon', label: 'Reed-Solomon parity in the 16 extra bytes', type: 'bool', when: o => o.packet_size === 204 },
  { k: 'packets_per_datagram', label: 'Packets per datagram', type: 'int', when: is(dstKind, 'udp', 'rtp', 'rtsp') },
  { k: 'ttl', label: 'Time to live', type: 'int', when: is(dstKind, 'udp', 'rtp') }, { k: 'dscp', label: 'DSCP', type: 'int', when: is(dstKind, 'udp', 'rtp') },
  { k: 'source_port', label: 'Source port', type: 'int', zero: 'Any', when: is(dstKind, 'udp', 'rtp') },
  { k: 'loopback', label: 'Also to programs on this machine', type: 'bool', when: is(dstKind, 'udp', 'rtp') },
  { k: 'program', label: 'Service number', type: 'int', zero: 'The first one', when: is(dstKind, 'rtmp', 'hls', 'dash') },
  { k: 'segment_ms', label: 'Segment length (ms)', type: 'int', when: is(dstKind, 'hls', 'dash') }, { k: 'segments', label: 'Segments in the list', type: 'int', when: is(dstKind, 'hls', 'dash') },
  { k: 'directory', label: 'Also write into the directory', mono: true, when: is(dstKind, 'hls', 'dash') },
  { k: 'verify_tls', label: 'Check the certificate', type: 'bool', when: o => /^(rtsps|rtmps):/.test(o.url) }];

const pass = t => [['regenerate', 'Made anew'], ['pass', 'Passed from an input'], ['off', t || 'Left out']];
const inputOptions = none => [...(none ? [['', none]] : []), ...st.inputs.map(i => [i.id, i.name])];

const outputEditor = id => editor('outputs', id, {
  init: (c, s) => c.destinations.push(blank(part(s, 'destinations'))),
  sections: (c, s, touch) => {
    const mode = h('div', {}), info = {};  // info: the details of the inputs, for the streams of a service
    const need = async i => { if (!info[i]) info[i] = await api('GET', `inputs/${enc(i)}/status`).catch(() => ({ programs: [] })); return info[i]; };

    const streams = (v, box) => need(v.input).then(i => {
      const g = i.programs.find(p => v.program ? p.sid === v.program : p.streams.length) || { streams: [] };
      const known = g.streams.map(e => e.pid), rest = v.streams.filter(x => !known.includes(x.pid));
      const row = (pidIn, what) => {
        const cur = v.streams.find(x => x.pid === pidIn), set = p => { let e = v.streams.find(x => x.pid === pidIn); if (!e) v.streams.push(e = { pid: pidIn, enabled: true, out: [] }); Object.assign(e, p); touch(); };
        const o = { on: cur ? cur.enabled : v.other_streams, out: cur ? cur.out : [] };
        return { pidIn, what, on: h('input', { type: 'checkbox', checked: o.on, 'aria-label': 'Take PID ' + pidIn, onchange: e => set({ enabled: e.target.checked }) }), out: form(o, [{ k: 'out', label: '', type: 'pids', zero: 'Automatic' }], () => set({ enabled: o.on, out: o.out })) };
      };
      box.replaceChildren(table([{ t: 'Take', v: r => r.on }, { t: 'PID', num: true, v: r => pid(r.pidIn) }, { t: 'Stream', v: r => r.what }, { t: 'PIDs in the output', v: r => r.out }],
        [...g.streams.map(e => row(e.pid, `${e.codec}${e.lang ? ' (' + e.lang + ')' : ''}`)), ...rest.map(x => row(x.pid, h('span', { class: 'dim' }, 'not in the stream at present')))], { empty: 'The input shows no streams at present.' }),
        form(v, [{ k: 'other_streams', label: 'Take streams that appear later', type: 'bool' }], touch));
    });

    const svcs = list(c.services, { order: true,
      title: v => { const i = st.inputs.find(x => x.id === v.input), p = i && (i.programs || []).find(x => x.sid === v.program); return [v.name || (p && p.name) || 'Service ' + (v.program || ''), h('span', { class: 'dim' }, `  from ${nameOf(v.input)}, no. ${v.program || 'first'}`)]; },
      extra: v => v.scrambling.mode !== 'none' && h('span', { class: 'tag' }, scrName(v.scrambling.mode)),
      body: v => {
        const sbox = h('div', {});
        return h('div', {}, form(v, [{ k: 'enabled', label: 'In operation', type: 'bool' }, { k: 'sid', label: 'Service number', type: 'int', zero: 'As in the input' }, { k: 'name', label: 'Name', zero: 'As in the input' }, { k: 'provider', label: 'Provider', zero: 'As in the input' }, { k: 'lcn', label: 'Channel number (LCN)', type: 'int', zero: 'None' }], touch),
          h('details', { ontoggle: e => { if (e.target.open) streams(v, sbox); } }, h('summary', {}, 'Streams and PIDs'), sbox, form(v, [{ k: 'pmt_pid', label: 'PID of the PMT', type: 'pid', zero: 'Automatic' }, { k: 'service_type', label: 'Service type', type: 'int', zero: 'As in the input' }, { k: 'ca', label: 'Conditional access of the input', type: 'enum', options: [['auto', 'Kept, unless keys are used here'], ['pass', 'Kept'], ['strip', 'Taken out']] }], touch)),
          h('details', {}, h('summary', {}, 'Programme guide'), form(v, [{ k: 'epg', label: 'Events', type: 'enum', options: [['input', 'From the input'], ['channel', 'From a guide channel'], ['off', 'None']] }, { k: 'epg_channel', label: 'Guide channel', list: 'epgch', when: o => o.epg === 'channel', hint: 'See Programme guide' }], touch)),
          h('details', { open: v.scrambling.mode !== 'none' }, h('summary', {}, 'Scrambling'), form(v.scrambling, keyFields(true), touch)));
      } });
    const add = (i, p) => { c.services.push({ ...blank(part(s, 'services')), input: i.id, program: p }); touch(); svcs.redraw(); };
    const avail = h('div', { class: 'avail' }, st.inputs.length ? st.inputs.map(i => [h('div', { class: 'in' }, i.name), (i.programs || []).length ? i.programs.map(p => h('div', { class: 'pg' }, h('span', { title: p.name }, p.name || 'Service ' + p.sid, h('span', { class: 'dim' }, '  ' + p.sid)), h('button', { class: 'small', 'aria-label': 'Add ' + (p.name || p.sid), onclick: () => add(i, p.sid) }, 'Add'))) : h('div', { class: 'pg' }, h('span', { class: 'dim' }, 'no services seen'), h('button', { class: 'small', onclick: () => add(i, 0) }, 'Add its first'))]) : h('div', { class: 'empty' }, 'Add an input first.'));
    const epgch = h('datalist', { id: 'epgch' });
    api('GET', 'epg/channels').then(l => epgch.replaceChildren(...l.filter(x => x.source === 'channel').map(x => h('option', { value: x.channel }, x.name))));

    const draw = () => mode.replaceChildren(...(c.mode === 'passthrough' ? [panel('Stream that passes', h('div', { class: 'body' }, form(c, [{ k: 'input', label: 'Input', type: 'enum', options: inputOptions('Choose an input') }, { k: 'drop_pids', label: 'PIDs to leave out', type: 'pids', zero: 'None' }], touch)))] : [
      panel('Services', h('div', { class: 'body split' }, avail, svcs)),
      panel('Identity', h('div', { class: 'body' }, form(c, [{ k: 'tsid', label: 'Transport stream ID', type: 'int' }, { k: 'onid', label: 'Original network ID', type: 'int' }, { k: 'network_id', label: 'Network ID', type: 'int' }, { k: 'network_name', label: 'Network name' }], touch))),
      panel('Tables (PSI and SI)', h('div', { class: 'body' }, form(c.psi, [{ k: 'sdt', label: 'SDT: service names', type: 'enum', options: pass() }, { k: 'nit', label: 'NIT: network', type: 'enum', options: pass() }, { k: 'eit', label: 'EIT: programme guide', type: 'enum', options: pass() }, { k: 'tdt', label: 'TDT: time', type: 'enum', options: pass() },
        { k: 'bat', label: 'BAT: bouquets', type: 'enum', options: [['off', 'Left out'], ['pass', 'Passed from an input']] }, { k: 'si_input', label: 'Passed tables come from', type: 'enum', options: inputOptions('The first service'), when: o => ['sdt', 'nit', 'eit', 'tdt', 'bat'].some(k => o[k] === 'pass') },
        { k: 'eit_schedule_days', label: 'Days in the guide', type: 'int', when: o => o.eit === 'regenerate', hint: '0: only present and following' }], touch),
        h('details', {}, h('summary', {}, 'Repetition, time zone, delivery descriptors'), form(c.psi, [{ k: 'pat_ms', label: 'PAT every (ms)', type: 'int' }, { k: 'pmt_ms', label: 'PMT every (ms)', type: 'int' }, { k: 'sdt_ms', label: 'SDT every (ms)', type: 'int' }, { k: 'nit_ms', label: 'NIT every (ms)', type: 'int' }, { k: 'eit_pf_ms', label: 'Present and following every (ms)', type: 'int' }, { k: 'eit_schedule_ms', label: 'Schedule every (ms)', type: 'int' }, { k: 'tdt_ms', label: 'TDT every (ms)', type: 'int' },
          { k: 'tot_country', label: 'Country of the time zone', zero: 'No TOT', hint: 'Three letters, for example DEU' }, { k: 'tot_offset_min', label: 'Offset from UTC (min)', type: 'int' }], touch), h('div', { style: 'height:12px' }), form(c, [{ k: 'nit_descriptors', label: 'Descriptors of this stream in the NIT', type: 'area', wide: true, zero: 'Hexadecimal, for example a delivery system descriptor' }], touch)))),
      panel('Single PIDs', h('div', { class: 'body' }, list(c.pids, { title: o => 'PID ' + (o.pid || '?'), add: 'Add a PID', make: () => { touch(); return { input: (st.inputs[0] || { id: '' }).id, pid: 0, out: [] }; }, body: o => form(o, [{ k: 'input', label: 'Input', type: 'enum', options: inputOptions() }, { k: 'pid', label: 'PID in the input', type: 'pid' }, { k: 'out', label: 'PIDs in the output', type: 'pids', hint: 'Several make copies' }], touch) })))]),
      panel('Injected tables', h('div', { class: 'body' }, list(c.inject, { title: o => o.name || 'Table', add: 'Add a table', make: () => { touch(); return blank(part(s, 'inject')); }, body: o => form(o, [{ k: 'name', label: 'Name' }, { k: 'pid', label: 'PID', type: 'pid' }, { k: 'interval_ms', label: 'Every (ms)', type: 'int' }, { k: 'enabled', label: 'In operation', type: 'bool' }, { k: 'file', label: 'File with sections', mono: true }, { k: 'data', label: 'Or sections in hexadecimal digits', type: 'area', wide: true, when: () => true }], touch) }),
        h('div', { style: 'height:12px' }), form(c, [{ k: 'spool_directory', label: 'Directory with tables to spool', wide: true, mono: true, hint: 'Each file is sent again and again: 0x0fa0_500_name.bin goes to PID 0x0fa0 every 500 ms. New files are taken at once.' }], touch))));
    draw();
    return [epgch, panel('General', h('div', { class: 'body' }, form(c, [{ k: 'name', label: 'Name' }, ...(id ? [] : [{ k: 'id', label: 'Identifier', zero: 'Given automatically', hint: 'Letters, digits, - and _' }]), { k: 'enabled', label: 'In operation', type: 'bool' },
      { k: 'mode', label: 'Kind', type: 'enum', options: [['remux', 'New stream from services'], ['passthrough', 'A whole input as it is']] },
      { k: 'rate_mode', label: 'Bit rate', type: 'enum', options: [['cbr', 'Constant (CBR)'], ['vbr', 'Variable (VBR)']] }, { k: 'bitrate', label: 'Mbit/s', type: 'int', scale: 1e6, hint: o => o.rate_mode === 'cbr' ? 'Filled up with null packets' : 'Peak; empty or 0 for no limit' }], k => { touch(); if (k === 'mode') draw(); }),
      h('details', {}, h('summary', {}, 'Timing'), form(c, [{ k: 'delay_ms', label: 'Delay (ms)', type: 'int', hint: 'Takes up jitter of the network' }, { k: 'pcr_restamp', label: 'Correct the PCR', type: 'bool', redraw: true, hint: 'Off only for tests' }, { k: 'pcr_interval_ms', label: 'Own PCR after (ms)', type: 'int', hint: '0: never', when: o => o.pcr_restamp }], touch)))),
      mode, panel('Destinations', h('div', { class: 'body' }, list(c.destinations, { title: o => (dstKind(o) || 'Destination').toUpperCase(), max: 16, add: 'Add a destination', make: () => { touch(); return blank(part(s, 'destinations')); }, body: o => form(o, dstFields, touch) })))];
  } });

/* ----------------------------------------------------------- routing */

function routing() {
  const box = h('div', { class: 'panel' });
  main.replaceChildren(head('Routing', 'Services of the inputs against the outputs. A mark puts the service into the output.'), box);
  let sig = '';
  page.live = () => {
    const outs = st.outputs, rows = st.inputs.flatMap(i => (i.programs || []).map(p => ({ i, p })));
    const s = JSON.stringify([outs.map(o => [o.id, o.name, o.mode, o.services.map(v => [v.input, v.program])]), rows.map(r => [r.i.id, r.p])]);
    if (s === sig) return;
    sig = s;
    if (!outs.length || !rows.length) { box.replaceChildren(h('div', { class: 'empty' }, 'Add an input with a signal and an output first.')); return; }
    const flip = (r, o, on) => attempt(async () => {
      if (!schema) schema = await api('GET', 'schema');
      const c = await api('GET', 'outputs/' + enc(o.id));
      const services = on ? [...c.services, { ...blank(part(schema.output, 'services')), input: r.i.id, program: r.p.sid }] : c.services.filter(v => !(v.input === r.i.id && (v.program === r.p.sid || (v.program === 0 && r.i.programs[0].sid === r.p.sid))));
      sig = '';
      await api('PATCH', 'outputs/' + enc(o.id), { services });
      toast(on ? `${r.p.name || r.p.sid} added to ${o.name}` : `${r.p.name || r.p.sid} taken out of ${o.name}`);
      await poll();
    })();
    box.replaceChildren(table([{ t: 'Service', v: r => h('div', {}, h('span', { class: 'name' }, r.p.name || 'Service ' + r.p.sid), h('span', { class: 'dim' }, `  ${r.p.sid}, ${r.i.name}`)) },
      ...outs.map(o => ({ t: h('a', { href: '#/outputs/' + enc(o.id), title: o.name }, o.name), cls: 'o', v: r => { const on = o.mode === 'passthrough' || o.services.some(v => v.input === r.i.id && v.program === r.p.sid); return h('input', { type: 'checkbox', checked: on, disabled: !isAdmin() || o.mode === 'passthrough', 'aria-label': `${r.p.name || r.p.sid} in ${o.name}`, onchange: e => flip(r, o, e.target.checked) }); } }))], rows, { class: 'matrix' }));
  };
  page.live();
}

/* ------------------------------------------------------------- guide */

async function guide() {
  const left = h('div', {}), right = h('div', {});
  let sel = null, chans = [];
  const showEvents = async () => {
    const c = chans.find(x => x.key === sel);
    if (!c) { right.replaceChildren(); return; }
    const l = await api('GET', 'epg/events?key=' + enc(sel)), now = Date.now(), own = c.source === 'channel' && isAdmin();
    const ev = { title: '', start: '', duration: 60, subtitle: '', description: '', lang: 'eng' };
    right.replaceChildren(panel(c.source === 'channel' ? c.name || c.channel : `${nameOf(c.input)}, service ${c.sid}`, table([{ t: 'Start', v: e => local(e.start) }, { t: 'Minutes', num: true, v: e => Math.round(e.duration / 60) },
      { t: 'Event', v: e => h('div', {}, h('span', { class: 'name' }, e.title), Date.parse(e.start) <= now && Date.parse(e.start) + e.duration * 1000 > now && h('span', { class: 'tag', style: 'margin-left:8px' }, 'now'), h('div', { class: 'dim' }, e.subtitle || (e.description || '').slice(0, 160))) },
      { t: '', v: e => own && h('button', { class: 'small danger', onclick: attempt(async () => { await api('DELETE', `epg/events?channel=${enc(c.channel)}&id=${e.id}`); await load(); }) }, 'Delete') }], l, { empty: 'No events from now on.' })),
      own && panel('Add an event', h('div', { class: 'body' }, h('div', { class: 'form' }, h('div', { class: 'field' }, h('label', { htmlFor: 'evs' }, 'Start'), h('input', { id: 'evs', type: 'datetime-local', onchange: e => { ev.start = e.target.value; } }))), h('div', { style: 'height:12px' }),
        form(ev, [{ k: 'duration', label: 'Minutes', type: 'int' }, { k: 'title', label: 'Title' }, { k: 'subtitle', label: 'Short text' }, { k: 'lang', label: 'Language', hint: 'Three letters' }, { k: 'description', label: 'Description', type: 'area', wide: true }]), h('div', { style: 'height:12px' }),
        h('button', { class: 'primary', onclick: attempt(async () => { if (!ev.start) throw new Error('Choose a start.'); await api('POST', 'epg/events', { ...ev, channel: c.channel, start: new Date(ev.start).toISOString().slice(0, 19) + 'Z', duration: ev.duration * 60 }); toast('Added'); await load(); }) }, 'Add'))));
  };
  const load = async () => {
    chans = await api('GET', 'epg/channels');
    left.replaceChildren(panel('Channels', table([{ t: 'Channel', v: c => h('div', {}, h('span', { class: 'name' }, c.source === 'channel' ? c.name || c.channel : `${nameOf(c.input)}, ${c.sid}`), h('div', { class: 'dim' }, c.source === 'channel' ? c.channel : 'from the EIT of the input')) }, { t: 'Events', num: true, v: c => count(c.events) }, { t: 'Until', v: c => c.last ? local(c.last) : '' },
      { t: '', v: c => c.source === 'channel' && isAdmin() && h('button', { class: 'small danger', onclick: attempt(async e => { e.stopPropagation(); if (await ask(`Delete the channel ${c.name || c.channel}?`, 'Its events go with it.', 'Delete', true)) { await api('DELETE', 'epg/channels?channel=' + enc(c.channel)); sel = null; await load(); } }) }, 'Delete') }], chans, { go: c => { sel = c.key; attempt(showEvents)(); }, empty: 'No events yet. Import an XMLTV file, or let an input with an EIT run for a moment.' })));
    await showEvents();
  };
  const file = h('input', { type: 'file', accept: '.xml,.xmltv,text/xml', hidden: true, onchange: attempt(async e => { const f = e.target.files[0]; if (!f) return; const r = await api('POST', 'epg/import', f, { raw: true }); toast(count(r.events) + ' events imported'); e.target.value = ''; await load(); }) });
  const newChan = attempt(async () => {
    const o = { channel: '', name: '' }, d = h('dialog', { onclose: () => d.remove() }, h('h2', {}, 'New channel'), h('p', { class: 'dim' }, 'The channel comes into being with its first event.'), form(o, [{ k: 'channel', label: 'Identifier', wide: true }, { k: 'name', label: 'Name', wide: true }]),
      h('div', { class: 'row' }, h('button', { onclick: () => d.close() }, 'Cancel'), h('button', { class: 'primary', onclick: attempt(async () => { if (!o.channel) throw new Error('An identifier is needed.'); const t = new Date(Math.floor(Date.now() / 3600000) * 3600000).toISOString().slice(0, 19) + 'Z'; await api('POST', 'epg/events', { channel: o.channel, channel_name: o.name, start: t, duration: 3600, title: o.name || o.channel }); d.close(); sel = 'ch:' + o.channel; await load(); }) }, 'Create')));
    document.body.append(d);
    d.showModal();
  });
  main.replaceChildren(head('Programme guide', 'Events for the EIT: present and following, and the schedule', isAdmin() && h('button', { onclick: newChan }, 'New channel'), isAdmin() && h('button', { class: 'primary', onclick: () => file.click() }, 'Import XMLTV'), file), left, right);
  await load();
}

/* ------------------------------------------------------------ events */

const lvl = { error: ['bad', 'Error'], warning: ['warn', 'Warning'], info: ['good', 'Info'], debug: ['off', 'Debug'] };
const eventTable = l => table([{ t: 'Time', v: e => h('span', { class: 'dim', style: 'white-space:nowrap' }, local(e.time)) }, { t: 'Level', v: e => state(...lvl[e.level]) }, { t: 'Source', v: e => h('span', { class: 'mono' }, e.source) }, { t: 'Event', v: e => e.text }], [...l].reverse(), { empty: 'No events.' });

async function events() {
  const box = h('div', { class: 'panel' });
  let level = 'all', last = -1;
  const draw = async () => {
    if (st.event_seq === last) return;
    last = st.event_seq;
    const l = await api('GET', 'events?limit=1000');
    box.replaceChildren(eventTable(l.filter(e => level === 'all' || e.level === 'error' || (level === 'warning' && e.level === 'warning'))));
  };
  main.replaceChildren(head('Events', '', h('select', { style: 'width:190px', 'aria-label': 'Level', onchange: e => { level = e.target.value; last = -1; draw(); } }, h('option', { value: 'all' }, 'All events'), h('option', { value: 'warning' }, 'Warnings and errors'), h('option', { value: 'error' }, 'Errors only'))), box);
  page.live = draw;
  await draw();
}

/* ------------------------------------------------------------ system */

async function system() {
  const adm = isAdmin(), c = await api('GET', 'system'), before = clone(c);
  const save = attempt(async () => {
    const moved = c.web_port !== before.web_port || c.web_bind !== before.web_bind || c.web_certificate !== before.web_certificate;
    await api('PUT', 'system', c);
    page.dirty = false;
    toast(moved ? 'Saved. The administration moves to its new address.' : 'Saved');
    if (moved && location.hostname) setTimeout(() => { location.href = `${c.web_certificate ? 'https' : 'http'}://${location.hostname}:${c.web_port}/`; }, 1500);
  });
  const touch = () => { page.dirty = true; };
  const pw = { old: '', new: '' }, ubox = h('div', {});
  const users = async () => {
    const l = await api('GET', 'users'), n = { name: '', role: 'viewer', password: '' };
    ubox.replaceChildren(panel('Users', h('div', {}, table([{ t: 'Name', v: u => u.name }, { t: 'Rights', v: u => u.role === 'admin' ? 'Administrator' : 'May only look' }, { t: '', v: u => h('button', { class: 'small danger', onclick: attempt(async () => { if (await ask(`Delete the user ${u.name}?`, 'The user is logged out at once.', 'Delete', true)) { await api('DELETE', 'users/' + enc(u.name)); await users(); } }) }, 'Delete') }], l),
      h('div', { class: 'body' }, form(n, [{ k: 'name', label: 'New user' }, { k: 'password', label: 'Password', type: 'password', hint: 'At least 8 characters' }, { k: 'role', label: 'Rights', type: 'enum', options: [['viewer', 'May only look'], ['admin', 'Administrator']] }]), h('div', { style: 'height:12px' }), h('button', { onclick: attempt(async () => { await api('POST', 'users', n); toast('Added'); await users(); }) }, 'Add user')))));
  };
  const load = h('input', { type: 'file', accept: '.json', hidden: true, onchange: attempt(async e => {
    const f = e.target.files[0];
    if (!f) return;
    const j = JSON.parse(await f.text());
    e.target.value = '';
    if (await ask('Replace the configuration?', `The file has ${(j.inputs || []).length} inputs and ${(j.outputs || []).length} outputs. All present channels are replaced.`, 'Replace', true)) { await api('PUT', 'config', j); page.dirty = false; toast('Replaced'); await poll(); current = null; route(); }
  }) });
  const backup = attempt(async () => { const b = await api('GET', 'config?secrets=1', undefined, { blob: true }), a = h('a', { href: URL.createObjectURL(b), download: 'tsremux-config.json' }); a.click(); setTimeout(() => URL.revokeObjectURL(a.href), 1000); });
  main.replaceChildren(...[head('System', `Version ${st.version}`),
    adm && panel('Settings', h('div', { class: 'body' }, form(c, [{ k: 'name', label: 'Name of this machine' }, { k: 'log_level', label: 'Messages', type: 'enum', options: [['error', 'Errors'], ['warning', 'Warnings'], ['info', 'Normal'], ['debug', 'Everything']] }, { k: 'web_bind', label: 'Address of the administration' }, { k: 'web_port', label: 'Port of the administration', type: 'int' },
      { k: 'web_certificate', label: 'Certificate file for HTTPS', mono: true, zero: 'Without: plain HTTP' }, { k: 'web_private_key', label: 'Private key file', mono: true }, { k: 'media_bind', label: 'Address for viewers' }, { k: 'media_port', label: 'Port for HLS and MPEG-DASH', type: 'int' }, { k: 'rtsp_port', label: 'Port for RTSP', type: 'int' }, { k: 'rtmp_port', label: 'Port for RTMP', type: 'int' },
      { k: 'workers', label: 'Output threads', type: 'int', zero: 'By the processor', hint: 'Takes effect after a restart' }, { k: 'csa3_module', label: 'Cipher module for DVB-CSA3', mono: true, wide: true, zero: 'None', hint: st.csa3 ? 'Loaded: ' + st.csa3 : 'The algorithm is licensed by ETSI and not part of this program. The library of a licensee goes here.' }], touch),
      h('h2', { style: 'margin:18px 0 8px' }, 'XMLTV guides loaded regularly'), list(c.xmltv, { title: o => o.url || 'New guide', add: 'Add a guide', make: () => { touch(); return { url: '', refresh_hours: 12 }; }, body: o => form(o, [{ k: 'url', label: 'Address or file', wide: true, mono: true }, { k: 'refresh_hours', label: 'Load again every (h)', type: 'int' }], touch) }),
      h('div', { style: 'height:14px' }), h('button', { class: 'primary', onclick: save }, 'Save'))),
    adm && panel('Configuration', h('div', { class: 'body' }, h('p', { class: 'dim', style: 'margin-top:0' }, 'A backup contains all channels with their keys. Keep it in a safe place.'), h('button', { onclick: backup }, 'Download a backup'), ' ', h('button', { onclick: () => load.click() }, 'Restore …'), load)),
    ubox,
    panel('My password', h('div', { class: 'body' }, form(pw, [{ k: 'old', label: 'Present password', type: 'password' }, { k: 'new', label: 'New password', type: 'password', hint: 'At least 8 characters' }]), h('div', { style: 'height:12px' }), h('button', { onclick: attempt(async () => { await api('POST', 'password', pw); toast('The password is changed'); }) }, 'Change')))].filter(Boolean));
  if (adm) await users();
}

/* ------------------------------------------------------------- start */

(async () => {
  try { const me = await api('GET', 'me'); session.role = me.role; session.user = me.user; await start(); } catch (e) { login(); }
})();
