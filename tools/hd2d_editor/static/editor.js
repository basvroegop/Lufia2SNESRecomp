/* Lufia II HD-2D object editor, browser side. Talks JSON to server.py, which owns the
 * map_XX.txt format. Tiles are 8x8 pixels, cells 16x16; a tile key is ty * tw + tx. */
'use strict';

const KINDS = [['house', 'Huis/gebouw'], ['tree', 'Boom/plant'], ['fence', 'Hek/muurtje'], ['bridge', 'Brug'],
  ['wall', 'Muur/rotswand'], ['dormer', 'Dakkapel/schoorsteen'], ['water', 'Water/verdiepte vloer'],
  ['furniture', 'Meubel/voorwerp'], ['rock', 'Rots'], ['other', 'Overig']];
const KIND_LABEL = Object.fromEntries(KINDS);
const LOWER = 1, UPPER = 2, BOTH = 3;
const LAYER_LABEL = { 1: 'onder', 2: 'boven', 3: 'beide' };
const MIN_ZOOM = 0.5, MAX_ZOOM = 8, UNDO_LIMIT = 200, WAND_LIMIT = 1500;
const MAX_EAVE = 254, MAX_SINK = 31;
/* Wall height (tile rows) a new object of a kind starts with; 0 = no roof. */
const DEFAULT_EAVE = { house: 6 };
/* Tile rows below the ground a new object of a kind lies; 0 = it stands on the ground. */
const DEFAULT_SINK = { water: 4 };

// --- pure logic (also loaded by the node tests) -------------------------------------

/* The foot rule. tiles, foot: arrays of [x, y] (tile units). Returns the base row of
 * every tile, in the order of `tiles`; its foot line is the bottom edge of that row. */
function footBase(tiles, foot) {
  const fc = new Map(), low = new Map();
  for (const [x, y] of foot) { if (!fc.has(x)) fc.set(x, []); fc.get(x).push(y); }
  for (const rows of fc.values()) rows.sort((a, b) => a - b);
  const cols = [...fc.keys()].sort((a, b) => a - b);
  const atOrBelow = (rows, y) => rows.find(r => r >= y);
  for (const [x, y] of tiles) if (!(low.get(x) >= y)) low.set(x, y);
  return tiles.map(([x, y]) => {
    const own = fc.get(x);
    const r1 = own && atOrBelow(own, y);
    if (r1 !== undefined) return r1;                            // 1. own column
    let best, bestD = Infinity;
    for (const c of cols) {                                     // 2. nearest other column (left wins ties)
      const d = Math.abs(c - x);
      if (c === x || d >= bestD) continue;
      const r = atOrBelow(fc.get(c), y);
      if (r !== undefined) { best = r; bestD = d; }
    }
    return best !== undefined ? best : low.get(x);              // 3. lowest tile of the column
  });
}

/* Foot line segments [x0, x1, row] (tiles, inclusive): one per column and base row,
 * merged with horizontal neighbours on the same row. */
function footSegments(tiles, foot) {
  const base = footBase(tiles, foot), byRow = new Map();
  tiles.forEach(([x], i) => {
    if (!byRow.has(base[i])) byRow.set(base[i], new Set());
    byRow.get(base[i]).add(x);
  });
  const out = [];
  for (const [row, xs] of byRow) {
    const sorted = [...xs].sort((a, b) => a - b);
    for (const x of sorted) {
      const last = out[out.length - 1];
      if (last && last[2] === row && last[1] === x - 1) last[1] = x; else out.push([x, x, row]);
    }
  }
  return out;
}

/* Offsets [dx, dy] (multiples of 2 tiles, not 0,0) where every owned (tile, layer) of
 * `pairs` ([tx, ty, bit]) has the same tilemap word and isFree(tx, ty, bit) holds.
 * Accepted places are reserved, so copies never overlap each other. */
function findCopies(pairs, words, tw, th, isFree) {
  if (!pairs.length) return [];
  const xs = pairs.map(p => p[0]), ys = pairs.map(p => p[1]);
  const want = pairs.map(([x, y, b]) => words[b - 1][y * tw + x]);
  const taken = new Set(), out = [];
  const free = (x, y, b) => isFree(x, y, b) && !taken.has((y * tw + x) * 4 + b);
  for (let dcy = -Math.floor(Math.min(...ys) / 2); 2 * dcy + Math.max(...ys) < th; dcy++) {
    for (let dcx = -Math.floor(Math.min(...xs) / 2); 2 * dcx + Math.max(...xs) < tw; dcx++) {
      if (!dcx && !dcy) continue;
      const dx = 2 * dcx, dy = 2 * dcy;
      if (!pairs.every(([x, y, b], i) => words[b - 1][(y + dy) * tw + x + dx] === want[i] && free(x + dx, y + dy, b))) continue;
      for (const [x, y, b] of pairs) taken.add(((y + dy) * tw + x + dx) * 4 + b);
      out.push([dx, dy]);
    }
  }
  return out;
}

/* Which tiles are roof. With a wall height of `eave` tile rows, a tile whose bottom edge
 * is at least that far above its foot line shows roof and not wall. `own` (a Map, tile
 * column -> rows) gives single columns a wall height of their own: a gable. Returns, in
 * the order of `tiles`, 0 wall, 1 roof, 2 the lowest roof row (the eaves run along its
 * bottom edge). */
function roofTiles(tiles, foot, eave, own) {
  if (!(eave > 0)) return tiles.map(() => 0);
  const base = footBase(tiles, foot);
  return tiles.map(([x, y], i) => {
    const e = own && own.get(x) || eave;
    return base[i] - y < e ? 0 : base[i] - y === e ? 2 : 1;
  });
}

if (typeof module !== 'undefined') module.exports = { footBase, footSegments, findCopies, roofTiles };

// --- browser side --------------------------------------------------------------------

if (typeof document !== 'undefined') (function () {
  const $ = id => document.getElementById(id);
  const canvas = $('view'), ctx = canvas.getContext('2d');
  const hex = n => n.toString(16).toUpperCase().padStart(2, '0');
  const prefs = JSON.parse(localStorage.getItem('hd2dEditor') || '{}');

  const S = {
    maps: [], mapId: null, M: null, loadToken: 0,
    objects: [], byId: new Map(), nextId: 1, sel: null,
    tool: prefs.tool || 'brush', brushCell: prefs.brushCell !== false, kind: prefs.kind || 'house',
    view: 'normal', showPri: !!prefs.showPri, showBlocked: !!prefs.showBlocked, showGrid: !!prefs.showGrid,
    zoom: 2, ox: 0, oy: 0, space: false, drag: null, hover: null, opSnap: null, nameSnap: null,
    hist: new Map(), views: new Map(), manual: new Map(),
    dirty: false, saving: null, saveTimer: null,
  };
  const savePrefs = () => localStorage.setItem('hd2dEditor', JSON.stringify({
    tool: S.tool, brushCell: S.brushCell, kind: S.kind, showPri: S.showPri, showBlocked: S.showBlocked, showGrid: S.showGrid }));

  // --- helpers ---
  async function getJSON(url, opts) {
    const r = await fetch(url, opts);
    const j = await r.json().catch(() => ({}));
    if (!r.ok) throw new Error(j.error || ('HTTP ' + r.status));
    return j;
  }
  const loadImg = src => new Promise((ok, fail) => {
    const im = new Image(); im.onload = () => ok(im); im.onerror = () => fail(new Error('afbeelding ' + src)); im.src = src;
  });
  function b64(s) {
    const b = atob(s), a = new Uint8Array(b.length);
    for (let i = 0; i < b.length; i++) a[i] = b.charCodeAt(i);
    return a;
  }
  function colourOf(id) {          // distinct hues by the golden angle
    const h = (id * 137.508) % 360 / 360, s = 0.75, l = 0.58;
    const q = l + s - l * s, p = 2 * l - q;
    const f = t => { t = (t + 1) % 1; return Math.round(255 * (t < 1 / 6 ? p + (q - p) * 6 * t : t < 1 / 2 ? q : t < 2 / 3 ? p + (q - p) * (2 / 3 - t) * 6 : p)); };
    return [f(h + 1 / 3), f(h), f(h - 1 / 3)];
  }
  let toastTimer;
  function toast(msg) {
    const t = $('toast'); t.textContent = msg; t.classList.add('show');
    clearTimeout(toastTimer); toastTimer = setTimeout(() => t.classList.remove('show'), 3500);
  }
  const kindLabel = k => KIND_LABEL[k] || k;

  // --- objects and ownership ---
  const M = () => S.M;
  const keyXY = k => [k % S.M.tw, Math.floor(k / S.M.tw)];
  function addObject(kind, name, id, eave, sink) {
    id = id || S.nextId++;
    S.nextId = Math.max(S.nextId, id + 1);
    const c = colourOf(id);
    const o = { id, kind, name: name || '', eave: eave | 0, sink: sink | 0, eaves: new Map(), tiles: new Map(), foot: new Set(), rgb: c, css: `rgb(${c})`, cache: null };
    S.objects.push(o); S.byId.set(id, o);
    return o;
  }
  function removeObject(o) {
    for (const [k, m] of o.tiles) for (const b of [LOWER, UPPER]) if (m & b && S.M.own[b - 1][k] === o.id) S.M.own[b - 1][k] = 0;
    S.objects.splice(S.objects.indexOf(o), 1); S.byId.delete(o.id);
    if (S.sel === o) S.sel = null;
    changed();
  }
  function rebuildOwners() {
    const m = S.M; m.own = [new Int32Array(m.tw * m.th), new Int32Array(m.tw * m.th)];
    for (const o of S.objects) { o.cache = null; for (const [k, mask] of o.tiles) for (const b of [LOWER, UPPER]) if (mask & b) m.own[b - 1][k] = o.id; }
    changed();
  }
  /* Set o's layers at tile k to mask; layers it gains are taken from their owners. */
  function setMask(o, k, mask) {
    const own = S.M.own, old = o.tiles.get(k) | 0;
    if (mask === old) return;
    for (const b of [LOWER, UPPER]) {
      if (mask & b) {
        const p = own[b - 1][k];
        if (p && p !== o.id) {
          const q = S.byId.get(p), m = q.tiles.get(k) & ~b;
          if (m) q.tiles.set(k, m); else { q.tiles.delete(k); q.foot.delete(k); }
          q.cache = null;
        }
        own[b - 1][k] = o.id;
      } else if (old & b) own[b - 1][k] = 0;
    }
    if (mask) o.tiles.set(k, mask); else { o.tiles.delete(k); o.foot.delete(k); }
    o.fresh = false; o.cache = null;
    changed();
  }
  function layerChoice(k) {          // U and G -> upper; U, not G -> both; not U -> lower
    const m = S.M, [tx, ty] = keyXY(k);
    if (!m.opaque[k]) return LOWER;
    return m.ground[(ty >> 1) * m.w + (tx >> 1)] ? UPPER : BOTH;
  }
  function pruneEmpty() {
    for (const o of [...S.objects]) if (!o.tiles.size && !(o === S.sel && o.fresh)) removeObject(o);
  }
  function select(o) {
    const prev = S.sel;
    S.sel = o || null;
    if (prev && prev !== S.sel && !prev.tiles.size) removeObject(prev);
    changed(); refreshProps();
  }

  // --- undo ---
  const snapshot = () => JSON.stringify({ n: S.nextId, s: S.sel ? S.sel.id : 0,
    o: S.objects.map(o => [o.id, o.kind, o.name, [...o.tiles], [...o.foot], o.eave, [...o.eaves], o.sink]) });
  function restore(str) {
    const d = JSON.parse(str);
    S.objects = []; S.byId = new Map(); S.nextId = 1;
    for (const [id, kind, name, tiles, foot, eave, eaves, sink] of d.o) {
      const o = addObject(kind, name, id, eave, sink); o.tiles = new Map(tiles); o.foot = new Set(foot); o.eaves = new Map(eaves || []);
    }
    S.nextId = Math.max(S.nextId, d.n);
    S.sel = S.byId.get(d.s) || null;
    rebuildOwners(); refreshProps();
  }
  const hist = () => S.hist.get(S.mapId);
  function beginOp() { if (!S.opSnap) S.opSnap = snapshot(); }
  function endOp() {
    if (!S.opSnap) return;
    pruneEmpty();
    const before = S.opSnap; S.opSnap = null;
    if (snapshot() !== before) pushUndo(before);
    refreshProps();
  }
  function pushUndo(before) {
    const h = hist();
    h.undo.push(before); if (h.undo.length > UNDO_LIMIT) h.undo.shift();
    h.redo = [];
    scheduleSave();
  }
  function undoRedo(from, to) {
    const h = hist();
    if (!h || S.drag || !h[from].length) return;
    h[to].push(snapshot());
    restore(h[from].pop());
    scheduleSave();
  }

  // --- saving ---
  function setSaveState(kind, msg) {
    const el = $('saveState');
    el.className = kind;
    el.textContent = kind === 'saved' ? 'Opgeslagen' : kind === 'dirty' ? 'Niet opgeslagen…' : 'Fout bij opslaan: ' + msg;
  }
  function payload() {
    const tw = S.M.tw, xy = k => [k % tw, Math.floor(k / tw)];
    return { objects: S.objects.filter(o => o.tiles.size).map(o => ({ kind: o.kind, name: o.name, eave: o.eave, sink: o.sink, eaves: [...o.eaves],
      tiles: [...o.tiles].map(([k, m]) => [...xy(k), m]), foot: [...o.foot].map(xy) })) };
  }
  function scheduleSave() {
    S.dirty = true; setSaveState('dirty');
    clearTimeout(S.saveTimer); S.saveTimer = setTimeout(saveNow, 500);
  }
  async function saveNow() {
    clearTimeout(S.saveTimer); S.saveTimer = null;
    while (S.saving) await S.saving;
    if (!S.dirty || S.mapId === null) return true;
    S.dirty = false;
    const id = S.mapId, body = JSON.stringify(payload());
    let ok = true;
    S.saving = getJSON('/api/objects/' + hex(id), { method: 'PUT', body, headers: { 'Content-Type': 'application/json' } })
      .then(j => {
        S.hist.get(id).saved = JSON.stringify(j.objects);
        const e = S.maps.find(e => e.id === id); if (e) { e.objects = j.objects.length; renderMapList(); }
        if (!S.dirty) setSaveState('saved');
      })
      .catch(err => {
        ok = false;
        if (S.mapId === id) S.dirty = true;
        setSaveState('error', err.message);
        clearTimeout(S.saveTimer); S.saveTimer = setTimeout(saveNow, 3000);
      })
      .finally(() => { S.saving = null; });
    await S.saving;
    return ok;
  }
  async function flush() { return (S.dirty || S.saving) ? saveNow() : true; }
  window.addEventListener('beforeunload', e => {
    if (!S.dirty) return;
    fetch('/api/objects/' + hex(S.mapId), { method: 'PUT', body: JSON.stringify(payload()), keepalive: true });
    e.preventDefault();
  });

  // --- map list ---
  function renderMapList() {
    const f = $('mapFilter').value.trim().toLowerCase(), ul = $('mapList');
    ul.textContent = '';
    for (const e of S.maps) {
      const h = hex(e.id);
      if (f && !h.toLowerCase().includes(f) && !e.name.toLowerCase().includes(f)) continue;
      const li = document.createElement('li');
      li.className = e.id === S.mapId ? 'sel' : '';
      li.innerHTML = `<span class="id">${h}</span><span class="name"></span>` + (e.objects ? `<span class="badge">${e.objects}</span>` : '');
      li.querySelector('.name').textContent = e.name || '(naamloos)';
      li.title = `${e.width}x${e.height} cellen`;
      li.onclick = () => loadMap(e.id);
      ul.appendChild(li);
    }
  }
  async function loadMaps() {
    const j = await getJSON('/api/maps');
    S.maps = j.maps; $('romTitle').textContent = j.rom;
    renderMapList();
  }

  async function loadMap(id) {
    if (S.mapId === id && S.M) return;
    if (!(await flush())) { toast('Opslaan mislukt; blijf op deze kaart.'); return; }
    if (S.mapId !== null && S.M) {
      S.views.set(S.mapId, { zoom: S.zoom, ox: S.ox, oy: S.oy });
      hist().state = snapshot();
    }
    const token = ++S.loadToken, h = hex(id);
    let info, objs, lower, upper;
    try {
      [info, objs, lower, upper] = await Promise.all([getJSON(`/api/map/${h}`), getJSON(`/api/objects/${h}`),
        loadImg(`/api/map/${h}/lower.png`), loadImg(`/api/map/${h}/upper.png`)]);
    } catch (err) { toast('Kaart ' + h + ' laden mislukt: ' + err.message); return; }
    if (token !== S.loadToken) return;
    const w = info.width, hh = info.height;
    S.M = { id, name: info.name, w, h: hh, tw: w * 2, th: hh * 2, W: w * 16, H: hh * 16, lower, upper,
      words: [new Uint16Array(b64(info.lower).buffer), new Uint16Array(b64(info.upper).buffer)],
      blocked: b64(info.blocked), walls: b64(info.walls), ground: b64(info.ground), opaque: b64(info.opaque) };
    if (!S.manual.has(id)) S.manual.set(id, new Set());
    S.M.manual = S.manual.get(id);   // tiles set by hand with Laag (this session only)
    S.mapId = id; S.sel = null; S.dirty = false; setSaveState('saved');
    const saved = JSON.stringify(objs.objects);
    let hs = S.hist.get(id);
    if (hs && hs.saved === saved && hs.state) restore(hs.state);
    else {
      hs = { undo: [], redo: [], saved }; S.hist.set(id, hs);
      S.objects = []; S.byId = new Map(); S.nextId = 1;
      for (const it of objs.objects) {
        const o = addObject(it.kind, it.name, 0, it.eave, it.sink); o.eaves = new Map(it.eaves || []);
        for (const [x, y, m] of it.tiles) o.tiles.set(y * S.M.tw + x, m);
        for (const [x, y] of it.foot) o.foot.add(y * S.M.tw + x);
      }
      rebuildOwners();
    }
    const v = S.views.get(id);
    if (v) Object.assign(S, v); else fitView();
    history.replaceState(null, '', '#' + h);
    renderMapList(); refreshProps(); draw();
    const li = $('mapList').querySelector('li.sel'); if (li) li.scrollIntoView({ block: 'nearest' });
  }

  // --- view ---
  function canvasSize() { return [canvas.clientWidth, canvas.clientHeight]; }
  function fitView() {
    const [cw, ch] = canvasSize(), m = S.M;
    S.zoom = Math.min(MAX_ZOOM, Math.max(MIN_ZOOM, Math.min(cw / m.W, ch / m.H) * 0.95));
    S.ox = (m.W - cw / S.zoom) / 2; S.oy = (m.H - ch / S.zoom) / 2;
  }
  function zoomAt(sx, sy, z) {
    z = Math.min(MAX_ZOOM, Math.max(MIN_ZOOM, z));
    const mx = S.ox + sx / S.zoom, my = S.oy + sy / S.zoom;
    S.zoom = z; S.ox = mx - sx / z; S.oy = my - sy / z;
    draw();
  }
  function centreOn(o) {
    const c = objCache(o), [cw, ch] = canvasSize();
    S.ox = (c.x0 + c.x1 + 1) * 4 - cw / 2 / S.zoom; S.oy = (c.y0 + c.y1 + 1) * 4 - ch / 2 / S.zoom;
    draw();
  }

  // --- derived drawing data ---
  let derivedDirty = true, listDirty = true;
  function changed() { derivedDirty = true; listDirty = true; draw(); }

  function objCache(o) {             // outline, foot lines, markers, roof and eaves in map pixels
    if (o.cache) return o.cache;
    const tw = S.M.tw, outline = new Path2D(), feet = new Path2D(), marks = new Path2D();
    const roof = new Path2D(), eaves = new Path2D();
    let x0 = Infinity, y0 = Infinity, x1 = -1, y1 = -1;
    const tiles = [];
    for (const k of o.tiles.keys()) {
      const x = k % tw, y = (k - x) / tw;
      tiles.push([x, y]);
      x0 = Math.min(x0, x); y0 = Math.min(y0, y); x1 = Math.max(x1, x); y1 = Math.max(y1, y);
      const has = (dx, dy) => x + dx >= 0 && x + dx < tw && o.tiles.has(k + dy * tw + dx);
      if (!has(-1, 0)) { outline.moveTo(x * 8, y * 8); outline.lineTo(x * 8, y * 8 + 8); }
      if (!has(1, 0)) { outline.moveTo(x * 8 + 8, y * 8); outline.lineTo(x * 8 + 8, y * 8 + 8); }
      if (!has(0, -1)) { outline.moveTo(x * 8, y * 8); outline.lineTo(x * 8 + 8, y * 8); }
      if (!has(0, 1)) { outline.moveTo(x * 8, y * 8 + 8); outline.lineTo(x * 8 + 8, y * 8 + 8); }
    }
    const foot = [...o.foot].map(k => [k % tw, Math.floor(k / tw)]);
    for (const [a, b, row] of footSegments(tiles, foot)) { feet.moveTo(a * 8, row * 8 + 8); feet.lineTo(b * 8 + 8, row * 8 + 8); }
    for (const [x, y] of foot) { marks.moveTo(x * 8 + 4, y * 8 + 2.5); marks.lineTo(x * 8 + 6.5, y * 8 + 6.5); marks.lineTo(x * 8 + 1.5, y * 8 + 6.5); marks.closePath(); }
    let roofCount = 0;
    roofTiles(tiles, foot, o.eave, o.eaves).forEach((r, i) => {
      if (!r) return;
      const X = tiles[i][0] * 8, Y = tiles[i][1] * 8;
      roofCount++;
      roof.moveTo(X, Y + 2); roof.lineTo(X + 8, Y + 2); roof.moveTo(X, Y + 6); roof.lineTo(X + 8, Y + 6);
      if (r === 2) { eaves.moveTo(X, Y + 8); eaves.lineTo(X + 8, Y + 8); }
    });
    return (o.cache = { outline, feet, marks, roof, eaves, roofCount, x0, y0, x1, y1 });
  }

  function updateTint() {            // one pixel per tile, drawn scaled up without smoothing
    const m = S.M;
    if (!m.tint) { m.tint = document.createElement('canvas'); m.tint.width = m.tw; m.tint.height = m.th; }
    const tc = m.tint.getContext('2d'), img = tc.createImageData(m.tw, m.th), d = img.data;
    const sel = S.sel ? S.sel.id : 0;
    for (let k = 0; k < m.tw * m.th; k++) {
      const id = m.own[1][k] || m.own[0][k];
      if (!id) continue;
      const rgb = S.byId.get(id).rgb;
      d[k * 4] = rgb[0]; d[k * 4 + 1] = rgb[1]; d[k * 4 + 2] = rgb[2]; d[k * 4 + 3] = id === sel ? 125 : 80;
    }
    tc.putImageData(img, 0, 0);
  }

  /* "Staand": what the game stands up at full colour, everything else dark and grey.
   * Pixel-exact: where the upper layer is opaque the pixel is the upper one, lit if the
   * tile's upper layer is owned or its lower layer is (what is drawn on a standing thing
   * stands with it); elsewhere the lower pixel, lit only if its lower layer is owned.
   * A floor that lies lower (sink) does not stand: it is shown half lit and blue, with
   * what the upper layer draws on it unless that stands itself. */
  function updateStand() {
    const m = S.M;
    if (!m.stand) {
      const grab = im => { const c = document.createElement('canvas'); c.width = m.W; c.height = m.H;
        const g = c.getContext('2d'); g.drawImage(im, 0, 0); return g.getImageData(0, 0, m.W, m.H).data; };
      m.px = [grab(m.lower), grab(m.upper)];
      m.dark = m.px.map(src => { const d = new Uint8ClampedArray(src.length);
        for (let i = 0; i < src.length; i += 4) { const v = (src[i] * 0.3 + src[i + 1] * 0.59 + src[i + 2] * 0.11) * 0.25 + 10;
          d[i] = v; d[i + 1] = v; d[i + 2] = v * 1.2; d[i + 3] = 255; } return d; });
      m.deep = m.px.map(src => { const d = new Uint8ClampedArray(src.length);
        for (let i = 0; i < src.length; i += 4) { d[i] = src[i] * 0.35; d[i + 1] = src[i + 1] * 0.5 + 10; d[i + 2] = src[i + 2] * 0.6 + 45; d[i + 3] = 255; } return d; });
      m.stand = document.createElement('canvas'); m.stand.width = m.W; m.stand.height = m.H;
      m.standImg = m.stand.getContext('2d').createImageData(m.W, m.H);
      m.standMask = new Int8Array(m.tw * m.th).fill(-1);
    }
    const out = m.standImg.data, [L, U] = m.px, [DL, DU] = m.dark, [PL, PU] = m.deep;
    let bx0 = Infinity, by0 = Infinity, bx1 = -1, by1 = -1;
    for (let k = 0; k < m.tw * m.th; k++) {
      // upper rides along with an owned lower; 4, 8: the lower, the upper pixel lies on a sunk floor
      const lo = m.own[0][k] ? S.byId.get(m.own[0][k]) : null, up = m.own[1][k] ? S.byId.get(m.own[1][k]) : null;
      const lowSunk = !!(lo && lo.sink), upSunk = up ? !!up.sink : lowSunk;
      const mask = (lo && !lowSunk ? LOWER : 0) | ((up || lo) && !upSunk ? UPPER : 0) | (lowSunk ? 4 : 0) | ((up || lo) && upSunk ? 8 : 0);
      if (mask === m.standMask[k]) continue;
      m.standMask[k] = mask;
      const tx = k % m.tw, ty = (k - tx) / m.tw;
      bx0 = Math.min(bx0, tx); by0 = Math.min(by0, ty); bx1 = Math.max(bx1, tx); by1 = Math.max(by1, ty);
      for (let py = 0; py < 8; py++) {
        let i = ((ty * 8 + py) * m.W + tx * 8) * 4;
        for (let px = 0; px < 8; px++, i += 4) {
          const src = U[i + 3] ? (mask & UPPER ? U : mask & 8 ? PU : DU) : (mask & LOWER ? L : mask & 4 ? PL : DL);
          out[i] = src[i]; out[i + 1] = src[i + 1]; out[i + 2] = src[i + 2]; out[i + 3] = 255;
        }
      }
    }
    if (bx1 >= 0) m.stand.getContext('2d').putImageData(m.standImg, 0, 0, bx0 * 8, by0 * 8, (bx1 - bx0 + 1) * 8, (by1 - by0 + 1) * 8);
  }

  // --- drawing ---
  let drawQueued = false;
  function draw() { if (!drawQueued) { drawQueued = true; requestAnimationFrame(render); } }
  function render() {
    drawQueued = false;
    const dpr = window.devicePixelRatio || 1, [cw, ch] = canvasSize();
    if (canvas.width !== Math.round(cw * dpr) || canvas.height !== Math.round(ch * dpr)) {
      canvas.width = Math.round(cw * dpr); canvas.height = Math.round(ch * dpr);
    }
    const g = ctx, m = S.M;
    g.setTransform(1, 0, 0, 1, 0, 0); g.fillStyle = '#0e0f12'; g.fillRect(0, 0, canvas.width, canvas.height);
    if (listDirty) { listDirty = false; renderObjList(); }
    if (!m) return;
    if (derivedDirty) { derivedDirty = false; updateTint(); m.standDirty = true; }
    const z = S.zoom * dpr, px = 1 / S.zoom;    // px = one CSS pixel in map units
    g.setTransform(z, 0, 0, z, -S.ox * z, -S.oy * z);
    g.imageSmoothingEnabled = false;
    if (S.view === 'stand') {
      if (m.standDirty || !m.stand) { m.standDirty = false; updateStand(); }
      g.drawImage(m.stand, 0, 0);
    } else { g.drawImage(m.lower, 0, 0); g.drawImage(m.upper, 0, 0); }
    // visible tile range
    const vx0 = Math.max(0, Math.floor(S.ox / 8)), vy0 = Math.max(0, Math.floor(S.oy / 8));
    const vx1 = Math.min(m.tw - 1, Math.floor((S.ox + cw / S.zoom) / 8)), vy1 = Math.min(m.th - 1, Math.floor((S.oy + ch / S.zoom) / 8));
    const inView = c => c.x1 >= vx0 && c.x0 <= vx1 && c.y1 >= vy0 && c.y0 <= vy1;
    g.lineCap = 'round'; g.lineJoin = 'round';
    if (S.view === 'normal') {
      g.drawImage(m.tint, 0, 0, m.W, m.H);
      for (const o of S.objects) {
        if (!o.tiles.size || o === S.sel) continue;
        const c = objCache(o); if (!inView(c)) continue;
        g.strokeStyle = o.css; g.lineWidth = 1.5 * px; g.stroke(c.outline);
      }
      for (const o of S.objects) {
        if (!o.tiles.size) continue;
        const c = objCache(o); if (!inView(c)) continue;
        g.strokeStyle = '#000'; g.lineWidth = 6 * px; g.stroke(c.feet);
        g.strokeStyle = o === S.sel ? '#ffe14d' : o.css; g.lineWidth = 3.5 * px; g.stroke(c.feet);
        g.fillStyle = '#fff'; g.strokeStyle = '#000'; g.lineWidth = px; g.fill(c.marks); g.stroke(c.marks);
      }
    }
    if (S.view !== 'bare') {
      for (const o of S.objects) {
        if (!o.eave || !o.tiles.size) continue;
        const c = objCache(o); if (!c.roofCount || !inView(c)) continue;
        g.strokeStyle = 'rgba(255,255,255,0.32)'; g.lineWidth = px; g.stroke(c.roof);
        g.strokeStyle = '#000'; g.lineWidth = 5 * px; g.stroke(c.eaves);
        g.strokeStyle = '#6fe8ff'; g.lineWidth = 2.5 * px; g.setLineDash([5 * px, 4 * px]); g.stroke(c.eaves); g.setLineDash([]);
      }
    }
    if (S.sel && S.sel.tiles.size && S.view !== 'bare') {
      const c = objCache(S.sel);
      g.strokeStyle = '#000'; g.lineWidth = 4.5 * px; g.stroke(c.outline);
      g.strokeStyle = '#fff'; g.lineWidth = 2.2 * px; g.stroke(c.outline);
    }
    if (S.showGrid) {
      const p = new Path2D(), step = S.zoom >= 3 ? 1 : 2;
      for (let x = vx0 - (vx0 % 2); x <= vx1 + 1; x += step) { p.moveTo(x * 8, vy0 * 8); p.lineTo(x * 8, (vy1 + 1) * 8); }
      for (let y = vy0 - (vy0 % 2); y <= vy1 + 1; y += step) { p.moveTo(vx0 * 8, y * 8); p.lineTo((vx1 + 1) * 8, y * 8); }
      g.strokeStyle = 'rgba(255,255,255,0.18)'; g.lineWidth = px; g.stroke(p);
    }
    if (S.showBlocked) {
      const p = new Path2D();
      for (let cy = vy0 >> 1; cy <= vy1 >> 1; cy++) for (let cx = vx0 >> 1; cx <= vx1 >> 1; cx++) {
        if (!m.blocked[cy * m.w + cx]) continue;
        p.rect(cx * 16, cy * 16, 16, 16); p.moveTo(cx * 16, cy * 16); p.lineTo(cx * 16 + 16, cy * 16 + 16);
        p.moveTo(cx * 16 + 16, cy * 16); p.lineTo(cx * 16, cy * 16 + 16);
      }
      g.fillStyle = 'rgba(255,40,40,0.28)'; g.fill(p); g.strokeStyle = 'rgba(255,80,80,0.8)'; g.lineWidth = px; g.stroke(p);
      const wp = new Path2D();             // edge walls: bits 1 top, 2 left, 4 bottom, 8 right
      for (let cy = vy0 >> 1; cy <= vy1 >> 1; cy++) for (let cx = vx0 >> 1; cx <= vx1 >> 1; cx++) {
        const w = m.walls[cy * m.w + cx], X = cx * 16, Y = cy * 16;
        if (w & 1) { wp.moveTo(X, Y); wp.lineTo(X + 16, Y); }
        if (w & 2) { wp.moveTo(X, Y); wp.lineTo(X, Y + 16); }
        if (w & 4) { wp.moveTo(X, Y + 16); wp.lineTo(X + 16, Y + 16); }
        if (w & 8) { wp.moveTo(X + 16, Y); wp.lineTo(X + 16, Y + 16); }
      }
      g.strokeStyle = '#000'; g.lineWidth = 3.5 * px; g.stroke(wp);
      g.strokeStyle = '#ff5a5a'; g.lineWidth = 2 * px; g.stroke(wp);
    }
    if (S.showPri) {
      for (const layer of [0, 1]) {
        const p = new Path2D(), w = m.words[layer];
        for (let y = vy0; y <= vy1; y++) for (let x = vx0; x <= vx1; x++) {
          if (!(w[y * m.tw + x] & 0x2000)) continue;
          const X = x * 8, Y = y * 8;
          if (layer === 0) { p.moveTo(X, Y + 8); p.lineTo(X + 8, Y); p.moveTo(X, Y + 4); p.lineTo(X + 4, Y); p.moveTo(X + 4, Y + 8); p.lineTo(X + 8, Y + 4); }
          else { p.moveTo(X, Y); p.lineTo(X + 8, Y + 8); p.moveTo(X + 4, Y); p.lineTo(X + 8, Y + 4); p.moveTo(X, Y + 4); p.lineTo(X + 4, Y + 8); }
        }
        g.strokeStyle = layer ? 'rgba(255,170,40,0.9)' : 'rgba(60,220,255,0.9)'; g.lineWidth = px; g.stroke(p);
      }
    }
    // tool preview
    const d = S.drag;
    if (d && d.tool === 'rect') {
      const [x0, y0, x1, y1] = rectTiles(d.a, d.b);
      g.strokeStyle = '#fff'; g.setLineDash([4 * px, 3 * px]); g.lineWidth = 1.5 * px;
      g.strokeRect(x0 * 8, y0 * 8, (x1 - x0 + 1) * 8, (y1 - y0 + 1) * 8); g.setLineDash([]);
    } else if (S.hover && !S.space) {
      const cell = S.brushCell && ['brush', 'rect', 'erase'].includes(S.tool) || S.tool === 'wand';
      const x = cell ? S.hover.tx & ~1 : S.hover.tx, y = cell ? S.hover.ty & ~1 : S.hover.ty, n = cell ? 16 : 8;
      g.strokeStyle = S.tool === 'erase' ? '#ff6b6b' : '#fff'; g.lineWidth = 1.5 * px;
      g.strokeRect(x * 8, y * 8, n, n);
    }
  }

  // --- object list and properties ---
  function renderObjList() {
    const ul = $('objList'); ul.textContent = '';
    $('objCount').textContent = S.M ? `(${S.objects.filter(o => o.tiles.size).length}) – ${hex(S.M.id)} ${S.M.name}` : '';
    for (const o of S.objects) {
      const li = document.createElement('li');
      if (o === S.sel) li.className = 'sel';
      li.innerHTML = `<span class="swatch" style="background:${o.css}"></span><span class="name"></span><span class="dim">${o.tiles.size}</span>`;
      li.querySelector('.name').textContent = kindLabel(o.kind) + (o.name ? ' – ' + o.name : '');
      li.onclick = () => select(o);
      li.ondblclick = () => { select(o); if (o.tiles.size) centreOn(o); };
      ul.appendChild(li);
    }
    const li = ul.querySelector('li.sel'); if (li) li.scrollIntoView({ block: 'nearest' });
  }
  function fillKinds(sel, extra) {
    sel.textContent = '';
    const all = KINDS.slice(); if (extra && !KIND_LABEL[extra]) all.push([extra, extra]);
    for (const [k, label] of all) { const op = document.createElement('option'); op.value = k; op.textContent = label; sel.appendChild(op); }
  }
  function refreshProps() {
    const o = S.sel;
    $('noSel').hidden = !!o; $('selProps').hidden = !o;
    listDirty = true; draw();
    if (!o) return;
    fillKinds($('propKind'), o.kind); $('propKind').value = o.kind;
    if (document.activeElement !== $('propName')) $('propName').value = o.name;
    if (document.activeElement !== $('propEave')) $('propEave').value = o.eave || '';
    if (document.activeElement !== $('propSink')) $('propSink').value = o.sink || '';
    const n = [0, 0, 0, 0]; for (const m of o.tiles.values()) n[m]++;
    $('propInfo').textContent = `${o.tiles.size} tegels (boven ${n[UPPER]}, onder ${n[LOWER]}, beide ${n[BOTH]}), ${o.foot.size} voettegels` +
      (o.sink ? `; ligt plat, ${o.sink} tegels onder de grond: wat er met zijn voetlijn op staat, staat er verticaal in` :
        (o.eave ? (o.tiles.size && !objCache(o).roofCount ? `; muur ${o.eave} hoog, geen tegels daarboven` : `; muur ${o.eave} tegels hoog, daarboven dak`) +
          (o.eaves.size ? `, geveltop over ${o.eaves.size} kolommen` : '') : '; staat helemaal rechtop') +
        (o.kind === 'dormer' ? '; staat op het object onder zijn voetlijn (dak of muur)' : ''));
    $('gableClear').hidden = !o.eaves.size;
  }

  // --- tools ---
  function setTool(t) { S.tool = t; for (const b of document.querySelectorAll('#tools button')) b.classList.toggle('on', b.dataset.tool === t); savePrefs(); draw(); }
  function setView(v) { S.view = v; for (const b of document.querySelectorAll('#views button')) b.classList.toggle('on', b.dataset.view === v); draw(); }
  function setBrush(cell) { S.brushCell = cell; $('brushSize').textContent = cell ? 'Cel 16x16' : 'Tegel 8x8'; savePrefs(); draw(); }
  function toggles() {
    $('togPri').classList.toggle('on', S.showPri); $('togBlocked').classList.toggle('on', S.showBlocked);
    $('togGrid').classList.toggle('on', S.showGrid); savePrefs(); draw();
  }

  function posOf(e) {
    const r = canvas.getBoundingClientRect();
    const mx = S.ox + (e.clientX - r.left) / S.zoom, my = S.oy + (e.clientY - r.top) / S.zoom;
    return { mx, my, tx: Math.floor(mx / 8), ty: Math.floor(my / 8) };
  }
  const inMap = (tx, ty) => tx >= 0 && ty >= 0 && tx < S.M.tw && ty < S.M.th;
  function footprint(tx, ty, cell) {          // tile keys under the brush
    const out = [];
    if (cell) { tx &= ~1; ty &= ~1; for (const [dx, dy] of [[0, 0], [1, 0], [0, 1], [1, 1]]) if (inMap(tx + dx, ty + dy)) out.push((ty + dy) * S.M.tw + tx + dx); }
    else if (inMap(tx, ty)) out.push(ty * S.M.tw + tx);
    return out;
  }
  /* Visit the brush positions on the line from a to b (in cell or tile steps). */
  function stroke(a, b, cell, fn) {
    const s = cell ? 2 : 1, x0 = Math.floor(a.tx / s), y0 = Math.floor(a.ty / s), x1 = Math.floor(b.tx / s), y1 = Math.floor(b.ty / s);
    const n = Math.max(Math.abs(x1 - x0), Math.abs(y1 - y0));
    for (let i = n ? 1 : 0; i <= n; i++) {
      const x = Math.round(x0 + (x1 - x0) * (n ? i / n : 0)), y = Math.round(y0 + (y1 - y0) * (n ? i / n : 0));
      fn(x * s, y * s);
    }
  }
  function rectTiles(a, b) {
    let x0 = Math.min(a.tx, b.tx), y0 = Math.min(a.ty, b.ty), x1 = Math.max(a.tx, b.tx), y1 = Math.max(a.ty, b.ty);
    if (S.brushCell) { x0 &= ~1; y0 &= ~1; x1 |= 1; y1 |= 1; }
    return [Math.max(0, x0), Math.max(0, y0), Math.min(S.M.tw - 1, x1), Math.min(S.M.th - 1, y1)];
  }
  function target() {                 // object being painted; a new one if none is selected
    if (!S.sel) { const o = addObject(S.kind, '', 0, DEFAULT_EAVE[S.kind], DEFAULT_SINK[S.kind]); o.fresh = true; S.sel = o; }
    return S.sel;
  }
  function addTiles(keys) {
    const o = target();
    for (const k of keys) if (!o.tiles.has(k)) setMask(o, k, layerChoice(k));
  }
  /* Pass 2 of the layer choice: an upper-only tile between two tiles of the same object
   * that own their lower layer gets the lower layer too (a sign on a wall). Tiles set by
   * hand with the Laag tool are left alone. */
  function fillBetween(o) {
    if (!o) return;
    const tw = S.M.tw, low = k => (o.tiles.get(k) | 0) & LOWER;
    const grow = [...o.tiles].filter(([k, m]) => m === UPPER && !S.M.manual.has(k) && k % tw > 0 && k % tw < tw - 1 && low(k - 1) && low(k + 1));
    for (const [k] of grow) setMask(o, k, BOTH);
  }
  function erase(keys, onlySel) {
    for (const k of keys) for (const b of [LOWER, UPPER]) {
      const id = S.M.own[b - 1][k];
      if (!id || (onlySel && (!S.sel || id !== S.sel.id))) continue;
      const q = S.byId.get(id); setMask(q, k, q.tiles.get(k) & ~b);
    }
  }
  function plainGround(cx, cy) {
    const m = S.M;
    if (!m.ground[cy * m.w + cx]) return false;
    for (const k of footprint(cx * 2, cy * 2, true)) if (m.opaque[k]) return false;
    return true;
  }
  function wand(tx, ty) {
    const m = S.M, cx0 = tx >> 1, cy0 = ty >> 1;
    if (!inMap(tx, ty) || plainGround(cx0, cy0)) { toast('Toverstaf: dit is kale grond.'); return; }
    const seen = new Set([cy0 * m.w + cx0]), queue = [[cx0, cy0]];
    while (queue.length && seen.size < WAND_LIMIT) {
      const [cx, cy] = queue.shift();
      for (const [nx, ny] of [[cx - 1, cy], [cx + 1, cy], [cx, cy - 1], [cx, cy + 1]]) {
        const c = ny * m.w + nx;
        if (nx < 0 || ny < 0 || nx >= m.w || ny >= m.h || seen.has(c) || plainGround(nx, ny)) continue;
        seen.add(c); queue.push([nx, ny]);
      }
    }
    if (seen.size >= WAND_LIMIT) toast(`Toverstaf: gebied afgekapt op ${WAND_LIMIT} cellen.`);
    beginOp();
    addTiles([...seen].flatMap(c => footprint((c % m.w) * 2, Math.floor(c / m.w) * 2, true)));
    fillBetween(S.sel);
    endOp();
  }
  function setEave(o, eave) {
    eave = Math.max(0, Math.min(MAX_EAVE, Math.round(eave) || 0));
    if (o.eave === eave) return;
    o.eave = eave; o.cache = null;
    if (!eave) o.eaves.clear();
    for (const [x, rows] of o.eaves) if (rows === eave) o.eaves.delete(x);
    changed(); refreshProps();
  }
  function setSink(o, sink) {
    sink = Math.max(0, Math.min(MAX_SINK, Math.round(sink) || 0));
    if (o.sink === sink) return;
    o.sink = sink; o.cache = null;
    changed(); refreshProps();
  }
  /* Dakrand: put the eaves of the chosen object on the tile edge nearest the pointer,
   * measured from the foot line of the tile of the object nearest to it in that column.
   * With `column` only that tile column gets the height: that draws a gable. */
  function eaveAt(p, column) {
    const o = S.sel; if (!o || !o.tiles.size) return;
    const tw = S.M.tw, tiles = [...o.tiles.keys()].map(k => [k % tw, Math.floor(k / tw)]);
    let best = -1, bestD = Infinity;
    tiles.forEach(([x, y], i) => { const d = Math.abs(x - p.tx) * 1000 + Math.abs(y - p.ty); if (d < bestD) { bestD = d; best = i; } });
    const base = footBase(tiles, [...o.foot].map(k => [k % tw, Math.floor(k / tw)]))[best];
    const rows = base + 1 - Math.round(p.my / 8);
    if (!column) return setEave(o, rows);
    const x = tiles[best][0];
    if (x !== p.tx) return;                       // only on the object's own columns
    if (!o.eave) { toast('Zet eerst de dakrand van het hele object (klik zonder Shift).'); return; }
    const want = Math.max(1, Math.min(MAX_EAVE, rows));
    if ((o.eaves.get(x) || o.eave) === want) return;
    if (want === o.eave) o.eaves.delete(x); else o.eaves.set(x, want);
    o.cache = null; changed(); refreshProps();
  }
  function gableClear() { const o = S.sel; if (!o || !o.eaves.size) return; beginOp(); o.eaves.clear(); o.cache = null; changed(); endOp(); }
  function pick(tx, ty) {
    if (!inMap(tx, ty)) return select(null);
    const k = ty * S.M.tw + tx, ids = [...new Set([S.M.own[1][k], S.M.own[0][k]].filter(Boolean))];
    if (!ids.length) return select(null);
    select(S.byId.get(S.sel && ids[0] === S.sel.id && ids[1] ? ids[1] : ids[0]));
  }

  function toolDown(p, e) {
    const t = S.tool;
    if (t === 'select') return pick(p.tx, p.ty);
    if (t === 'wand') return wand(p.tx, p.ty);
    if (t === 'rect') { S.drag = { tool: 'rect', a: p, b: p }; return draw(); }
    beginOp();
    S.drag = { tool: t, last: p, value: undefined, alt: e.altKey, shift: e.shiftKey };
    toolMove(p, e, true);
  }
  function toolMove(p, e, first) {
    const d = S.drag;
    if (d.tool === 'rect') { d.b = p; return draw(); }
    if (d.tool === 'eave') {                      // with Shift every column passed gets its own height
      if (!(d.shift || e.shiftKey)) eaveAt(p);
      else {
        const a = first ? p : d.last, n = Math.max(1, Math.abs(p.tx - a.tx));
        for (let i = first ? n : 1; i <= n; i++) {
          const t = i / n, mx = a.mx + (p.mx - a.mx) * t, my = a.my + (p.my - a.my) * t;
          eaveAt({ mx, my, tx: Math.floor(mx / 8), ty: Math.floor(my / 8) }, true);
        }
      }
      d.last = p; return;
    }
    const cell = S.brushCell && (d.tool === 'brush' || d.tool === 'erase');
    stroke(first ? p : d.last, p, cell, (tx, ty) => {
      const keys = footprint(tx, ty, cell);
      if (d.tool === 'brush') addTiles(keys);
      else if (d.tool === 'erase') erase(keys, d.alt || e.altKey);
      else if (S.sel) for (const k of keys) {
        if (!S.sel.tiles.has(k)) continue;
        if (d.tool === 'foot') {
          if (d.value === undefined) d.value = !S.sel.foot.has(k);
          if (d.value) S.sel.foot.add(k); else S.sel.foot.delete(k);
          S.sel.cache = null; changed();
        } else if (d.tool === 'layer') {
          if (d.value === undefined) d.value = { [UPPER]: LOWER, [LOWER]: BOTH, [BOTH]: UPPER }[S.sel.tiles.get(k)];
          setMask(S.sel, k, d.value); S.M.manual.add(k);
        }
      }
    });
    d.last = p;
  }
  function toolUp() {
    const d = S.drag; S.drag = null;
    if (d.tool === 'rect') {
      const [x0, y0, x1, y1] = rectTiles(d.a, d.b), keys = [];
      for (let y = y0; y <= y1; y++) for (let x = x0; x <= x1; x++) keys.push(y * S.M.tw + x);
      beginOp(); addTiles(keys);
    }
    if (d.tool === 'rect' || d.tool === 'brush') fillBetween(S.sel);
    endOp(); draw();
  }

  function newObject() { beginOp(); const prev = S.sel; S.sel = null; if (prev && !prev.tiles.size) removeObject(prev); target(); endOp(); refreshProps(); }
  function deleteSel() { if (!S.sel) return; beginOp(); removeObject(S.sel); endOp(); }
  function footBottom() { if (!S.sel) return; beginOp(); S.sel.foot.clear(); S.sel.cache = null; changed(); endOp(); }
  function footCells() {
    const o = S.sel; if (!o) return;
    beginOp(); o.foot.clear();
    for (const k of o.tiles.keys()) {        // lowest tile of the object in each cell column
      const [x, y] = keyXY(k);
      if ((y & 1) === 0 && o.tiles.has(k + S.M.tw)) continue;
      o.foot.add(k);
    }
    o.cache = null; changed(); endOp();
  }
  function findSame() {
    const o = S.sel; if (!o || !o.tiles.size) return;
    const m = S.M, pairs = [];
    for (const [k, mask] of o.tiles) for (const b of [LOWER, UPPER]) if (mask & b) pairs.push([...keyXY(k), b]);
    const offs = findCopies(pairs, m.words, m.tw, m.th, (x, y, b) => !m.own[b - 1][y * m.tw + x]);
    beginOp();
    for (const [dx, dy] of offs) {
      const c = addObject(o.kind, o.name, 0, o.eave, o.sink), dk = dy * m.tw + dx;
      for (const [x, rows] of o.eaves) c.eaves.set(x + dx, rows);
      for (const [k, mask] of o.tiles) setMask(c, k + dk, mask);
      for (const k of o.foot) c.foot.add(k + dk);
    }
    endOp();
    toast(`Zoek gelijke: ${offs.length} gevonden.`);
    return offs.length;
  }
  async function findAll() {
    const o = S.sel; if (!o || !o.tiles.size) return;
    if (!(await flush())) return toast('Eerst opslaan lukt niet.');
    toast('Zoeken op alle kaarten…');
    try {
      const obj = payload().objects[S.objects.filter(x => x.tiles.size).indexOf(o)];
      const j = await getJSON('/api/findall/' + hex(S.mapId), { method: 'POST', body: JSON.stringify({ object: obj }) });
      const parts = Object.entries(j.found).map(([id, n]) => `${id}: ${n}`);
      toast(j.total ? `Op andere kaarten ${j.total} gevonden (${parts.join(', ')}).` : 'Op andere kaarten niets gevonden.');
      await loadMaps();
      return j;
    } catch (err) { toast('Zoeken mislukt: ' + err.message); }
  }

  function statusLine(p) {
    const m = S.M;
    if (!m || !inMap(p.tx, p.ty)) { $('status').textContent = ' '; return; }
    const k = p.ty * m.tw + p.tx, c = (p.ty >> 1) * m.w + (p.tx >> 1), parts = [];
    for (const id of new Set([m.own[1][k], m.own[0][k]].filter(Boolean))) {
      const o = S.byId.get(id);
      parts.push(`${kindLabel(o.kind)}${o.name ? ' «' + o.name + '»' : ''} (${LAYER_LABEL[o.tiles.get(k)]})`);
    }
    $('status').textContent = `cel ${p.tx >> 1},${p.ty >> 1}  tegel ${p.tx},${p.ty}  ` +
      `boven ${m.opaque[k] ? 'beeld' : 'leeg'}, onder ${m.ground[c] ? 'grondachtig' : 'geen grond'}${m.blocked[c] ? ', geblokkeerd' : ''}` +
      (parts.length ? '  |  ' + parts.join(' + ') : '') + `  |  zoom ${S.zoom.toFixed(2)}x`;
  }

  // --- input ---
  canvas.addEventListener('contextmenu', e => e.preventDefault());
  canvas.addEventListener('pointerdown', e => {
    if (!S.M || S.drag) return;
    try { canvas.setPointerCapture(e.pointerId); } catch (_) { /* synthetic events */ }
    if (e.button === 1 || e.button === 2 || (e.button === 0 && S.space)) {
      S.drag = { tool: 'pan', x: e.clientX, y: e.clientY, ox: S.ox, oy: S.oy }; e.preventDefault(); return;
    }
    if (e.button === 0) toolDown(posOf(e), e);
  });
  canvas.addEventListener('pointermove', e => {
    if (!S.M) return;
    const p = posOf(e), d = S.drag;
    S.hover = p; statusLine(p);
    if (d && d.tool === 'pan') { S.ox = d.ox - (e.clientX - d.x) / S.zoom; S.oy = d.oy - (e.clientY - d.y) / S.zoom; }
    else if (d) toolMove(p, e, false);
    draw();
  });
  const up = () => { if (S.drag) { if (S.drag.tool === 'pan') S.drag = null; else toolUp(); } };
  canvas.addEventListener('pointerup', up);
  canvas.addEventListener('pointercancel', up);
  canvas.addEventListener('pointerleave', () => { S.hover = null; draw(); });
  canvas.addEventListener('wheel', e => {
    e.preventDefault();
    const r = canvas.getBoundingClientRect();
    zoomAt(e.clientX - r.left, e.clientY - r.top, S.zoom * Math.exp(-e.deltaY * (e.deltaMode ? 0.05 : 0.0015)));
  }, { passive: false });
  new ResizeObserver(draw).observe($('canvasWrap'));

  window.addEventListener('keydown', e => {
    const typing = /^(INPUT|SELECT|TEXTAREA)$/.test(e.target.tagName);
    const k = e.key.toLowerCase();
    if ((e.ctrlKey || e.metaKey) && (k === 'z' || k === 'y')) {
      if (typing && e.target.type === 'text') return;
      e.preventDefault();
      if (k === 'y' || e.shiftKey) undoRedo('redo', 'undo'); else undoRedo('undo', 'redo');
      return;
    }
    if (typing) { if (e.key === 'Escape' || e.key === 'Enter') e.target.blur(); return; }
    if (e.key === ' ') { S.space = true; e.preventDefault(); draw(); return; }
    if (e.ctrlKey || e.metaKey || e.altKey) return;
    const tools = { s: 'select', b: 'brush', r: 'rect', e: 'erase', v: 'foot', d: 'eave', l: 'layer', w: 'wand' };
    if (tools[k]) setTool(tools[k]);
    else if (k === 'n') newObject();
    else if (k === '1' || k === '2' || k === '3') setView(['normal', 'stand', 'bare'][k - 1]);
    else if (k === 't') setBrush(!S.brushCell);
    else if (k === 'g') { S.showGrid = !S.showGrid; toggles(); }
    else if (k === 'p') { S.showPri = !S.showPri; toggles(); }
    else if (k === 'k') { S.showBlocked = !S.showBlocked; toggles(); }
    else if (k === 'delete' || k === 'backspace') { e.preventDefault(); deleteSel(); }
    else if (k === 'escape') select(null);
    else return;
    e.preventDefault();
  });
  window.addEventListener('keyup', e => { if (e.key === ' ') { S.space = false; draw(); } });
  window.addEventListener('blur', () => { S.space = false; });

  // --- toolbar and panels ---
  for (const b of document.querySelectorAll('#tools button')) b.onclick = () => setTool(b.dataset.tool);
  for (const b of document.querySelectorAll('#views button')) b.onclick = () => setView(b.dataset.view);
  $('brushSize').onclick = () => setBrush(!S.brushCell);
  $('togPri').onclick = () => { S.showPri = !S.showPri; toggles(); };
  $('togBlocked').onclick = () => { S.showBlocked = !S.showBlocked; toggles(); };
  $('togGrid').onclick = () => { S.showGrid = !S.showGrid; toggles(); };
  $('undo').onclick = () => undoRedo('undo', 'redo');
  $('redo').onclick = () => undoRedo('redo', 'undo');
  fillKinds($('kindSelect')); $('kindSelect').value = KIND_LABEL[S.kind] ? S.kind : 'house';
  $('kindSelect').onchange = () => { S.kind = $('kindSelect').value; savePrefs(); };
  $('newObj').onclick = newObject;
  $('propKind').onchange = () => {
    if (!S.sel) return;
    beginOp(); S.sel.kind = $('propKind').value;
    if (DEFAULT_SINK[S.sel.kind] && !S.sel.sink) setSink(S.sel, DEFAULT_SINK[S.sel.kind]);
    listDirty = true; endOp(); refreshProps();
  };
  $('propName').onfocus = () => { S.nameSnap = snapshot(); };
  $('propName').oninput = () => { if (!S.sel) return; S.sel.name = $('propName').value; listDirty = true; draw(); scheduleSave(); };
  $('propName').onchange = () => { if (S.nameSnap && snapshot() !== S.nameSnap) pushUndo(S.nameSnap); S.nameSnap = snapshot(); };
  $('propEave').onfocus = () => { S.nameSnap = snapshot(); };
  $('propEave').oninput = () => { if (!S.sel) return; setEave(S.sel, +$('propEave').value); scheduleSave(); };
  $('propEave').onchange = () => { if (S.nameSnap && snapshot() !== S.nameSnap) pushUndo(S.nameSnap); S.nameSnap = snapshot(); refreshProps(); };
  $('propSink').onfocus = () => { S.nameSnap = snapshot(); };
  $('propSink').oninput = () => { if (!S.sel) return; setSink(S.sel, +$('propSink').value); scheduleSave(); };
  $('propSink').onchange = () => { if (S.nameSnap && snapshot() !== S.nameSnap) pushUndo(S.nameSnap); S.nameSnap = snapshot(); refreshProps(); };
  $('gableClear').onclick = gableClear;
  $('footBottom').onclick = footBottom;
  $('footCells').onclick = footCells;
  $('findSame').onclick = findSame;
  $('findAll').onclick = findAll;
  $('delObj').onclick = deleteSel;
  $('mapFilter').oninput = renderMapList;
  // Keep keyboard shortcuts (and Space for panning) away from the last clicked control.
  document.addEventListener('click', e => { const b = e.target.closest('button'); if (b) b.blur(); });
  for (const id of ['kindSelect', 'propKind']) $(id).addEventListener('change', () => $(id).blur());

  // --- start ---
  (async function start() {
    setTool(S.tool); setView('normal'); setBrush(S.brushCell); toggles();
    try { await loadMaps(); } catch (err) { toast('Kaartenlijst laden mislukt: ' + err.message); return; }
    const want = parseInt(location.hash.slice(1), 16);
    const first = S.maps.find(e => e.id === want) || S.maps[0];
    if (first) await loadMap(first.id);
    const q = new URLSearchParams(location.search);       // ?view=stand|bare&zoom=N&sel=N (handy for screenshots)
    if (q.get('view')) setView(q.get('view'));
    if (q.get('zoom') && S.M) { const [cw, ch] = canvasSize(); zoomAt(cw / 2, ch / 2, +q.get('zoom')); }
    if (q.get('overlays')) { S.showPri = S.showBlocked = S.showGrid = true; toggles(); }
    if (q.get('sel') && S.objects[+q.get('sel')]) { select(S.objects[+q.get('sel')]); centreOn(S.sel); }
    if (/[?&]selftest=1/.test(location.search)) selftest();
  })();

  /* Headless check (?selftest=1): drives the tools through the pointer handlers on a
   * blank spot of the map, saves, reads back, and writes a report into #selftest. */
  async function selftest() {
    const out = $('selftest'), log = [], m = S.M, r = canvas.getBoundingClientRect();
    const ev = (type, tx, ty, opts = {}) => canvas.dispatchEvent(new PointerEvent(type, Object.assign({ bubbles: true, pointerId: 1, button: 0,
      clientX: r.left + (tx * 8 + 4 - S.ox) * S.zoom, clientY: r.top + (ty * 8 + 4 - S.oy) * S.zoom }, opts)));
    const drag = (pts, opts) => { ev('pointerdown', ...pts[0], opts); for (const p of pts.slice(1)) ev('pointermove', ...p, opts); ev('pointerup', ...pts[pts.length - 1], opts); };
    const check = (name, ok, info) => log.push((ok ? 'OK   ' : 'FAIL ') + name + (info !== undefined ? ' ' + JSON.stringify(info) : ''));
    try {
      S.zoom = 2; S.ox = 0; S.oy = 0;
      while (S.objects.length) removeObject(S.objects[0]);
      const n0 = S.objects.length;
      setBrush(true); setTool('brush'); select(null);
      drag([[4, 4], [9, 4]]);                                    // cells 2..4 of row 2
      check('brush creates object', S.objects.length === n0 + 1 && S.sel && S.sel.tiles.size === 12, S.sel && S.sel.tiles.size);
      setTool('rect'); drag([[4, 6], [7, 9]]);
      check('rect adds 4 cells', S.sel.tiles.size === 28, S.sel.tiles.size);
      setBrush(false); setTool('erase'); drag([[9, 4], [9, 5]]);
      check('erase tile column', S.sel.tiles.size === 26, S.sel.tiles.size);
      setTool('foot'); drag([[4, 9], [5, 9]]);
      check('foot toggled', S.sel.foot.size === 2, S.sel.foot.size);
      setTool('layer'); const k = 4 * m.tw + 4, before = S.sel.tiles.get(k); drag([[4, 4]]);
      check('layer cycles', S.sel.tiles.get(k) === { 2: 1, 1: 3, 3: 2 }[before], [before, S.sel.tiles.get(k)]);
      let kept = S.sel; setTool('select'); drag([[0, 0]]);
      check('select empty deselects', S.sel === null);
      drag([[5, 5]]); check('select picks object', S.sel === kept);
      undoRedo('undo', 'redo'); check('undo', S.sel.tiles.get(k) === before);
      undoRedo('redo', 'undo'); check('redo', S.sel.tiles.get(k) !== before);
      footBottom(); setTool('eave'); drag([[5, 7]]);               // rows 8..9 are wall, the rest roof
      check('dakrand sets wall height', S.sel.eave === 2, S.sel.eave);
      check('roof tiles', objCache(S.sel).roofCount > 0, objCache(S.sel).roofCount);
      undoRedo('undo', 'redo'); check('dakrand undo', S.sel.eave !== 2, S.sel.eave);
      undoRedo('redo', 'undo'); check('dakrand redo', S.sel.eave === 2, S.sel.eave);
      drag([[4, 6], [5, 5], [6, 6]], { shiftKey: true });         // a gable over columns 4..6
      check('gable per column', S.sel.eave === 2 && S.sel.eaves.get(4) === 3 && S.sel.eaves.get(5) === 4 && S.sel.eaves.get(6) === 3, [...S.sel.eaves]);
      undoRedo('undo', 'redo'); check('gable undo', S.sel.eaves.size === 0, [...S.sel.eaves]);
      undoRedo('redo', 'undo'); check('gable redo', S.sel.eaves.size === 3, [...S.sel.eaves]);
      footCells(); check('voet per cel', S.sel.foot.size > 0, S.sel.foot.size);
      const segs = footSegments([...S.sel.tiles.keys()].map(keyXY), [...S.sel.foot].map(keyXY));
      check('foot segments', segs.length > 0, segs.length);
      for (const v of ['stand', 'bare', 'normal']) { setView(v); render(); }
      S.showPri = S.showBlocked = S.showGrid = true; render(); S.showPri = S.showBlocked = S.showGrid = false;
      check('views drawn', true);
      kept = S.sel;                                               // undo and redo made new objects
      {                                                           // layer choice pass 2
        beginOp(); const t = addObject('sign'), b = 60 * m.tw + 60;
        setMask(t, b - 1, LOWER); setMask(t, b, UPPER); setMask(t, b + 1, BOTH); setMask(t, b + 3, UPPER);
        m.manual.add(b + 3); setMask(t, b + 2, LOWER); setMask(t, b + 4, LOWER);
        fillBetween(t);
        check('pass 2 fills between, skips manual', t.tiles.get(b) === BOTH && t.tiles.get(b + 3) === UPPER, [t.tiles.get(b), t.tiles.get(b + 3)]);
        removeObject(t); m.manual.delete(b + 3); endOp(); select(kept);
      }
      const copies = findSame(); check('zoek gelijke ran', copies >= 0, copies);
      check('copies keep wall height, gable and feet', S.objects.every(o => o.eave === 2 && o.eaves.size === 3 && o.foot.size === kept.foot.size), S.objects.map(o => [o.eave, o.eaves.size, o.foot.size]));
      setTool('wand'); drag([[20, 20]]); check('wand ran', S.objects.includes(S.sel), S.sel ? S.sel.tiles.size : 0);
      {                                                           // a floor that lies lower, and a dormer
        beginOp(); const w = addObject('water', 'vijver', 0, 0, 3); setMask(w, 70 * m.tw + 70, LOWER);
        const d = addObject('dormer', 'kapel'); setMask(d, 72 * m.tw + 70, LOWER); endOp();
        select(w); $('propSink').value = '5'; $('propSink').oninput();
        check('sink set from the panel', w.sink === 5 && $('propInfo').textContent.includes('ligt plat'), w.sink);
        setSink(w, 3); setView('stand'); render(); setView('normal');
        select(d); $('propKind').value = 'water'; $('propKind').onchange();
        check('water kind starts sunk', d.sink === DEFAULT_SINK.water, d.sink);
        undoRedo('undo', 'redo'); check('kind change undone with its depth', S.byId.get(d.id).kind === 'dormer' && S.byId.get(d.id).sink === 0, [S.byId.get(d.id).kind, S.byId.get(d.id).sink]);
      }
      const saved = await flush(); const back = await getJSON('/api/objects/' + hex(S.mapId));
      const norm = objs => JSON.stringify(objs.map(o => [o.kind, o.name, o.eave | 0, o.sink | 0, (o.eaves || []).map(String).sort(), o.tiles.map(String).sort(), o.foot.map(String).sort()]));
      check('saved and read back', saved && norm(back.objects) === norm(payload().objects), back.objects.length);
      check('wall height saved', back.objects.some(o => o.eave === 2), back.objects.map(o => o.eave));
      check('sunk floor and dormer saved', back.objects.some(o => o.kind === 'water' && o.sink === 3) && back.objects.some(o => o.kind === 'dormer' && !o.sink), back.objects.map(o => [o.kind, o.sink]));
    } catch (err) { check('exception', false, String(err && err.stack || err)); }
    out.textContent = log.join('\n'); out.hidden = false;
    document.title = log.some(l => l.startsWith('FAIL')) ? 'SELFTEST FAIL' : 'SELFTEST OK';
    console.log(log.join('\n'));
  }
  window.addEventListener('error', e => { $('selftest').hidden = false; $('selftest').textContent += '\nJS ERROR ' + e.message; });
})();
