/* Building blocks: elements, requests, forms, small charts. Text from streams goes
 * into the page only as text nodes. */
export function h(tag, attrs, ...kids) {
  const svg = ['svg', 'path', 'line'].includes(tag);
  const e = svg ? document.createElementNS('http://www.w3.org/2000/svg', tag) : document.createElement(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v === undefined || v === null || v === false) continue;
    if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else if (k === 'class') e.setAttribute('class', v);
    else if (k in e && !svg && !['list', 'type'].includes(k)) e[k] = v;
    else e.setAttribute(k, v === true ? '' : v);
  }
  for (const c of kids.flat(Infinity)) if (c !== undefined && c !== null && c !== false) e.append(c.nodeType ? c : String(c));
  return e;
}

export const session = { role: 'viewer', user: '', onlogout: () => {}, onlost: () => {} };

export async function api(method, path, body, opt = {}) {
  let r;
  try {
    r = await fetch('/api/' + path, {
      method, credentials: 'same-origin',
      headers: body !== undefined && !opt.raw ? { 'Content-Type': 'application/json' } : {},
      body: body === undefined ? undefined : opt.raw ? body : JSON.stringify(body),
    });
  } catch (e) { session.onlost(true); throw new Error('The service cannot be reached.'); }
  session.onlost(false);
  if (r.status === 401 && path !== 'login') { session.onlogout(); throw new Error('The session has ended.'); }
  if (opt.blob && r.ok) return r.blob();
  const j = await r.json().catch(() => ({ error: 'The answer cannot be read.' }));
  if (!r.ok) throw new Error(j.error || 'Error ' + r.status);
  return j;
}

export function toast(text, bad) {
  document.querySelectorAll('.toast').forEach(t => t.remove());
  const t = h('div', { class: 'toast' + (bad ? ' bad' : ''), role: bad ? 'alert' : 'status' }, text);
  document.body.append(t);
  setTimeout(() => t.remove(), bad ? 8000 : 3000);
}
export const attempt = fn => async (...a) => { try { return await fn(...a); } catch (e) { toast(e.message, true); } };

export function ask(title, text, action, danger) {
  return new Promise(done => {
    const d = h('dialog', { onclose: () => { d.remove(); done(d.returnValue === 'yes'); } },
      h('h2', {}, title), h('p', { class: 'dim' }, text),
      h('div', { class: 'row' }, h('button', { onclick: () => d.close('no') }, 'Cancel'),
        h('button', { class: danger ? 'danger' : 'primary', onclick: () => d.close('yes') }, action)));
    document.body.append(d);
    d.showModal();
  });
}

export function rate(b) {
  if (!b) return '0';
  if (b >= 1e9) return (b / 1e9).toFixed(2) + ' Gbit/s';
  if (b >= 1e6) return (b / 1e6).toFixed(b >= 1e8 ? 0 : 2) + ' Mbit/s';
  return (b / 1e3).toFixed(b >= 1e5 ? 0 : 1) + ' kbit/s';
}
export const count = n => (n || 0).toLocaleString('en-US').replace(/,/g, '\u202f');
export function ago(ms) {
  const s = Math.round(ms / 1000);
  return s < 2 ? 'now' : s < 60 ? s + ' s ago' : s < 3600 ? Math.round(s / 60) + ' min ago' : Math.round(s / 3600) + ' h ago';
}
export function span(s) {
  const d = Math.floor(s / 86400), hh = Math.floor(s / 3600) % 24, m = Math.floor(s / 60) % 60;
  return d ? `${d} d ${hh} h` : hh ? `${hh} h ${m} min` : `${m} min ${s % 60} s`;
}
export const hex = (n, w = 4) => '0x' + n.toString(16).toUpperCase().padStart(w, '0');
export const pid = n => h('span', { class: 'mono', title: hex(n) }, n);
export const local = t => new Date(t).toLocaleString([], { year: 'numeric', month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit', second: '2-digit' });

/* State with a sign and a word, never by colour alone. */
export function state(kind, text) {
  const sign = { good: '✓', warn: '!', bad: '×', off: '–' }[kind];
  return h('span', { class: 'st ' + kind }, h('i', { 'aria-hidden': 'true' }, sign), text);
}

export function table(cols, rows, opt = {}) {
  if (!rows.length) return h('div', { class: 'empty' }, opt.empty || 'Nothing here yet.');
  return h('div', { class: 'scroll' }, h('table', { class: opt.class },
    h('thead', {}, h('tr', {}, cols.map(c => h('th', { class: c.num ? 'num' : c.cls }, c.t)))),
    h('tbody', {}, rows.map(r => h('tr', opt.go ? { class: 'go', tabIndex: 0, onclick: () => opt.go(r), onkeydown: e => { if (e.key === 'Enter' && e.target === e.currentTarget) opt.go(r); } } : {},
      cols.map(c => h('td', { class: c.num ? 'num' : c.cls }, c.v(r))))))));
}

export const panel = (title, body, ...actions) => h('section', { class: 'panel' }, h('header', {}, h('h2', {}, title), h('span', { class: 'grow' }), actions), body);

export function tabs(list, on, pick) {
  return h('div', { class: 'tabs', role: 'tablist' }, list.map(([k, t]) => h('button', { class: k === on ? 'on' : '', role: 'tab', 'aria-selected': String(k === on), onclick: () => pick(k) }, t)));
}

/* ---- history of bit rates, one value a second ---- */
const hist = new Map();
export function remember(key, v) {
  let a = hist.get(key);
  if (!a) hist.set(key, a = []);
  a.push(v);
  if (a.length > 180) a.shift();
}
function line(a, w, ht, max, n) {
  return a.map((v, i) => `${i ? 'L' : 'M'}${(w - (a.length - 1 - i) * w / (n - 1)).toFixed(1)} ${(ht - 2 - v / max * (ht - 5)).toFixed(1)}`).join('');
}
export function spark(key) {
  const a = (hist.get(key) || []).slice(-60), max = Math.max(1, ...a) * 1.05;
  return h('svg', { class: 'spark', viewBox: '0 0 120 28', preserveAspectRatio: 'none', role: 'img', 'aria-label': 'Bit rate of the last minute' }, a.length > 1 && h('path', { d: line(a, 120, 28, max, 60) }));
}
export function chart(key) {
  const a = hist.get(key) || [], raw = Math.max(1000, ...a) * 1.1, p = 10 ** Math.floor(Math.log10(raw)), max = Math.ceil(raw / p * 2) / 2 * p, N = 180, W = 600, H = 150;
  const cross = h('line', { class: 'cross', y1: 0, y2: H, visibility: 'hidden' }), tip = h('div', { class: 'tip', hidden: true });
  const box = h('div', { class: 'chartbox' },
    h('svg', { class: 'chart', viewBox: `0 0 ${W} ${H}`, preserveAspectRatio: 'none', role: 'img', 'aria-label': 'Bit rate of the last three minutes' },
      [0, 0.5, 1].map(f => h('line', { x1: 0, x2: W, y1: H - 2 - f * (H - 5), y2: H - 2 - f * (H - 5) })), a.length > 1 && h('path', { d: line(a, W, H, max, N) }), cross),
    [0.5, 1].map(f => h('span', { class: 'ax', style: `top:${H - 2 - f * (H - 5) + 15}px` }, rate(max * f))), tip);
  box.addEventListener('pointermove', e => {
    const r = box.getBoundingClientRect(), back = Math.round((1 - (e.clientX - r.left) / r.width) * (N - 1)), i = a.length - 1 - back;
    if (i < 0 || i >= a.length) { tip.hidden = true; cross.setAttribute('visibility', 'hidden'); return; }
    const x = W - back * W / (N - 1);
    cross.setAttribute('x1', x); cross.setAttribute('x2', x); cross.setAttribute('visibility', 'visible');
    tip.hidden = false;
    tip.replaceChildren(h('b', {}, rate(a[i])), ' · ', back ? back + ' s ago' : 'now');
    const px = (e.clientX - r.left);
    tip.style.left = Math.min(px + 12, r.width - tip.offsetWidth - 4) + 'px';
    tip.style.top = '6px';
  });
  box.addEventListener('pointerleave', () => { tip.hidden = true; cross.setAttribute('visibility', 'hidden'); });
  return box;
}

/* ---- forms ----
 * A field: { k, label, type, hint, options, when, wide, ... } on a plain object. */
let uid = 0;
export const parsePid = s => { s = String(s).trim(); const n = /^0x[0-9a-f]+$/i.test(s) ? parseInt(s, 16) : /^\d+$/.test(s) ? parseInt(s, 10) : NaN; return n >= 0 && n <= 8191 ? n : NaN; };

export function form(obj, fields, changed) {
  const box = h('div', { class: 'form' });
  const draw = () => box.replaceChildren(...fields.filter(f => !f.when || f.when(obj)).map(f => field(obj, f, again => { if (again) draw(); if (changed) changed(f.k); })));
  draw();
  return box;
}

function field(obj, f, changed) {
  const id = 'f' + ++uid, v = obj[f.k], hint = f.hint && h('div', { class: 'hint' }, typeof f.hint === 'function' ? f.hint(obj) : f.hint);
  let e;
  if (f.type === 'bool') {
    return h('div', { class: 'field check' + (f.wide ? ' wide' : '') }, h('input', { id, type: 'checkbox', checked: !!v, onchange: ev => { obj[f.k] = ev.target.checked; changed(f.redraw); } }), h('div', {}, h('label', { htmlFor: id }, f.label), hint));
  }
  if (f.type === 'enum') {
    e = h('select', { id, onchange: ev => { obj[f.k] = f.num ? Number(ev.target.value) : ev.target.value; changed(true); } }, f.options.map(([val, t]) => h('option', { value: val, selected: val === v }, t)));
    if (!f.options.some(o => o[0] === v)) e.prepend(h('option', { value: v, selected: true }, v || '–'));
  } else if (f.type === 'pid' || f.type === 'int') {
    e = h('input', { id, inputMode: 'numeric', value: v === 0 && f.zero !== undefined ? '' : v ?? '', placeholder: f.zero ?? '', autocomplete: 'off', oninput: ev => {
      const t = ev.target.value.trim();
      let n = t === '' && f.zero !== undefined ? 0 : f.type === 'pid' ? parsePid(t) : /^-?\d+(\.\d+)?$/.test(t) ? Number(t) : NaN;
      if (f.scale && !isNaN(n)) n = Math.round(n * f.scale);
      ev.target.classList.toggle('bad', isNaN(n));
      if (!isNaN(n)) { obj[f.k] = n; changed(); }
    } });
    if (f.scale && v) e.value = v / f.scale;
  } else if (f.type === 'pids') {
    e = h('input', { id, value: (v || []).join(', '), placeholder: f.zero ?? '', autocomplete: 'off', oninput: ev => {
      const l = ev.target.value.split(/[\s,;]+/).filter(Boolean).map(parsePid), bad = l.some(isNaN);
      ev.target.classList.toggle('bad', bad);
      if (!bad) { obj[f.k] = l; changed(); }
    } });
  } else if (f.type === 'area') e = h('textarea', { id, value: v || '', placeholder: f.zero ?? '', spellcheck: false, oninput: ev => { obj[f.k] = ev.target.value; changed(); } });
  else {
    e = h('input', { id, type: f.type === 'password' ? 'password' : 'text', value: v || '', placeholder: f.zero ?? '', autocomplete: f.type === 'password' ? 'new-password' : 'off', spellcheck: false, list: f.list, oninput: ev => { obj[f.k] = ev.target.value; changed(); },
      onchange: () => f.redraw && changed(true) });
    if (f.mono) e.classList.add('mono');
  }
  return h('div', { class: 'field' + (f.wide ? ' wide' : '') }, h('label', { htmlFor: id }, f.label), e, hint);
}

/* A list of objects that can be extended, shortened and put in order. */
export function list(arr, opt) {
  const box = h('div', {}), titles = [];
  box.addEventListener('change', () => arr.forEach((o, i) => titles[i] && titles[i].replaceChildren(...[opt.title(o, i)].flat())));
  const draw = () => box.replaceChildren(...arr.map((o, i) => h('div', { class: 'item' },
    h('div', { class: 'top' }, titles[i] = h('b', { class: 'grow' }, opt.title(o, i)), opt.extra && opt.extra(o, i, draw),
      opt.order && i > 0 && h('button', { class: 'small', title: 'Move up', 'aria-label': 'Move up', onclick: () => { arr.splice(i - 1, 0, ...arr.splice(i, 1)); draw(); } }, '↑'),
      (!opt.min || arr.length > opt.min) && h('button', { class: 'small danger', onclick: () => { arr.splice(i, 1); draw(); } }, 'Remove')),
    opt.body(o, i, draw))),
    ...(opt.add && (!opt.max || arr.length < opt.max) ? [h('button', { onclick: () => { arr.push(opt.make()); draw(); } }, opt.add)] : []));
  draw();
  box.redraw = draw;
  return box;
}
