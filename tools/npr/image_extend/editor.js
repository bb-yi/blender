// SPDX-FileCopyrightText: 2026 Blender Authors
// SPDX-License-Identifier: GPL-2.0-or-later

'use strict';

const $ = selector => document.querySelector(selector);
const all = selector => document.querySelectorAll(selector);
const icons = {
  logo: 'M3 8 12 3 21 8 12 13Z M3 12 12 17 21 12 M3 16 12 21 21 16',
  book: 'M12 6Q7 3 2 5V19Q7 17 12 20Q17 17 22 19V5Q17 3 12 6V20',
  save: 'M12 3V15 M7 10 12 15 17 10 M4 15V20H20V15',
  down: 'M6 9 12 15 18 9', right: 'M9 6 15 12 9 18',
  compare: 'M12 2V22 M9 5H3V19H9 M15 5H21V19H15 M15 9 19 5 M15 14 21 8 M15 19 21 13',
  expand: 'M4 9V4H9 M15 4H20V9 M4 15V20H9 M15 20H20V15',
  minus: 'M5 12H19', plus: 'M5 12H19 M12 5V19', close: 'M6 6 18 18 M18 6 6 18',
  fit: 'M3 5H21V19H3Z M7 9H17V15H7Z',
  target: 'M12 4A8 8 0 1 1 11.99 4 M12 2V7 M12 17V22 M2 12H7 M17 12H22',
  tree: 'M3 4H10V10H3Z M14 14H21V20H14Z M10 7H15Q17 7 17 9V14 M3 15H8V20H3Z M8 17H14',
  group: 'M8 3H4Q3 3 3 4V8 M16 3H20Q21 3 21 4V8 M3 16V20Q3 21 4 21H8 M21 16V20Q21 21 20 21H16 M7 8H17V16H7Z',
  tune: 'M3 6H8 M12 6H21 M8 4H12V8H8Z M3 17H13 M17 17H21 M13 15H17V19H13Z',
  reset: 'M4 10A8 8 0 1 1 6 18 M4 4V10H10',
  extend: 'M4 10V20H14 M4 14H10V20 M9 4H12 M16 4H20V8 M20 12V15 M13 11 20 4',
  image: 'M3 4H21V20H3Z M3 17 9 11 14 16 17 13 21 17 M15 8A1.5 1.5 0 1 0 15.01 8',
  pointer: 'M5 3 20 12 13 13 17 20 14 21 10 14 5 19Z',
  output: 'M14 4H20V20H14 M3 12H16 M11 7 16 12 11 17',
};
const icon = key => `<svg aria-hidden="true" viewBox="0 0 24 24"><path d="${icons[key]}"/></svg>`;
for (const el of all('[data-icon]')) el.innerHTML = icon(el.dataset.icon);

// Paths are authored against 1024 by 576 reference frames. Even-odd fill
// preserves the negative space between the handle and the pitcher body.
const scenes = [
  {
    name: '午后青瓷', color: '#399c96',
    outline: `M525 211 Q534 205 552 204 Q574 225 585 264 Q590 281 601 282
      Q620 274 621 253 Q618 221 599 206 Q599 199 618 198
      Q681 182 730 193 Q746 194 742 202 L738 215
      C765 203 781 201 798 217 C820 238 815 273 797 302
      Q784 320 782 349 L775 359 Q766 409 737 439
      Q724 456 704 459 Q655 461 622 451 L612 444
      C602 420 579 398 573 355 Q551 335 555 281 Q557 239 525 211 Z
      M724 250 C741 229 755 216 773 222 C799 228 807 259 787 294
      L771 315 Q763 307 755 296 C734 277 724 277 724 250 Z`,
  },
  {
    name: '莲池锦鲤', color: '#f3a057',
    outline: `M604 98 Q613 82 648 83 Q684 82 727 97 Q761 77 796 82 L760 113
      Q805 139 822 146 L804 145 Q833 168 841 194 Q864 216 874 238
      Q853 224 840 210 Q855 265 838 302 L842 345 L829 311
      Q818 330 801 351 C781 397 734 437 680 452 Q709 425 736 379
      Q677 359 646 373 Q692 331 751 326 C796 321 815 297 814 269
      L777 299 L799 266 Q797 245 779 233 Q766 254 776 274 Q746 255 743 214
      L699 188 Q725 220 696 245 Q658 218 671 173 Q644 160 629 141 Q592 120 604 98 Z
      M435 493 Q418 517 372 502 Q328 485 294 463 Q223 503 177 444
      Q238 450 268 429 Q250 407 222 377 Q183 371 169 333 Q183 348 209 346
      C196 264 235 207 262 178 Q284 155 312 149 Q382 95 431 83
      Q393 113 395 153 Q436 169 475 176 Q420 215 370 190 Q330 182 304 209
      Q279 231 280 244 L324 216 L282 261 Q286 295 317 319 L305 273
      Q321 289 334 333 L365 369 Q386 357 382 311 Q414 344 392 393
      Q422 426 435 471 Z`,
  },
  {
    name: '海角灯塔', color: '#ffb67a',
    outline: `M668 237 Q675 194 680 120 L676 115 L676 111 L673 109 L673 106
      L680 104 L680 96 L687 91 L687 77 L681 77 L696 64 L698 57 L699 65 L714 76
      L707 77 L707 91 L715 96 L715 106 L721 108 L721 112 L717 115
      L717 124 L720 185 L735 187 L777 186 L780 174 L786 174 L787 185
      L805 212 L800 212 L800 235 L782 236 L776 232 L756 234 L749 227 L743 236 Z`,
  },
];
const presets = {
  plain: {name: '基础外扩', opacity: 100, fade: 0, mix: 0},
  oil: {name: '油画笔触', opacity: 92, fade: 26, mix: 24, grain: 76, angle: 0, brushWidth: 38},
  water: {name: '水彩晕染', opacity: 66, fade: 75, mix: 42, grain: 64, rim: 72},
};
const width = 1920, height = 1080, maxRadius = 64;
const state = {
  scene: -1, style: 'oil', mode: 'result', enabled: true, unpacked: false,
  direction: 'tangent', map: null, bindings: {oil: {}, plain: {}, water: {}},
  radius: 32, unit: 'pixel', ratio: 0, selected: 'extend', point: -1,
  color: '', customColor: false, brush: null, values: structuredClone(presets),
};
function surface(w = width, h = height) {
  const canvas = document.createElement('canvas');
  canvas.width = w;
  canvas.height = h;
  return canvas.getContext('2d', {willReadFrequently: true});
}
const original = surface(), layer = surface(), channel = surface(), matte = surface();
const rgba = layer.createImageData(width, height);
const debug = channel.createImageData(width, height);
const preview = $('#preview'), ctx = preview.getContext('2d');
const camera = {x: width / 2, y: height / 2, scale: 1, mode: 'initial'};
let field, pixels, mask, bounds, comparing = false, progressTimer;
const images = paintings.map(src => {
  const img = new Image();
  img.src = src;
  return img;
});
function notify(message) {
  clearTimeout(progressTimer);
  $('#notice').textContent = message;
  $('#notice').hidden = false;
  progressTimer = setTimeout(() => $('#notice').hidden = true, 1900);
}
function rgb(hex) {
  return [1, 3, 5].map(i => parseInt(hex.slice(i, i + 2), 16));
}
function hex(buffer, i) {
  return '#' + Array.from(buffer.subarray(i * 4, i * 4 + 3), c => c.toString(16).padStart(2, '0')).join('').toUpperCase();
}
function mark(selector, key) {
  for (const el of all(selector)) el.setAttribute('aria-pressed', el.dataset[key] === String(state[key]));
}
function loadScene(index) {
  const scene = scenes[index];
  state.scene = index;
  state.point = -1;
  if (!state.customColor) state.color = scene.color;
  original.drawImage(images[index], 0, 0);
  pixels = original.getImageData(0, 0, width, height).data;
  matte.fillStyle = 'black';
  matte.fillRect(0, 0, width, height);
  matte.save();
  matte.scale(width / 1024, height / 576);
  matte.fillStyle = 'white';
  matte.fill(new Path2D(scene.outline), 'evenodd');
  matte.restore();
  const data = matte.getImageData(0, 0, width, height);
  mask = new Uint8Array(width * height);
  let left = width, right = 0, top = height, bottom = 0;
  for (let i = 0; i < mask.length; i++) {
    const inside = data.data[4 * i] >= 128;
    data.data[4 * i] = data.data[4 * i + 1] = data.data[4 * i + 2] = inside ? 255 : 0;
    if (!inside) continue;
    mask[i] = 1;
    const x = i % width, y = Math.floor(i / width);
    left = Math.min(left, x);
    right = Math.max(right, x);
    top = Math.min(top, y);
    bottom = Math.max(bottom, y);
  }
  bounds = {x: (left + right) / 2, y: (top + bottom) / 2, w: right - left + 1, h: bottom - top + 1};
  matte.putImageData(data, 0, 0);
  field = makeField(mask, width, height, maxRadius);
  if (state.unit === 'object') state.radius = Math.min(maxRadius, state.ratio * bounds.w);
  $('#scene img').src = paintings[index];
  $('#scene b').textContent = scene.name;
  $('#notice').hidden = true;
  mark('#scenes button', 'scene');
  placeCamera('initial');
  controls();
  render();
}
function parameters() {
  const p = state.values[state.style];
  return {
    style: state.style, tint: rgb(state.color), radius: state.enabled ? state.radius : 0,
    direction: state.direction, map: state.map, fields: state.bindings[state.style],
    mix: p.mix / 100, opacity: p.opacity / 100, fade: p.fade / 100, grain: p.grain / 100,
    angle: p.angle, rim: p.rim / 100, brush: state.brush, brushWidth: p.brushWidth,
  };
}
function render() {
  const params = parameters();
  const count = shade(field, pixels, rgba.data, params);
  layer.putImageData(rgba, 0, 0);
  $('#pixels').textContent = `着色像素 ${count.toLocaleString('zh-CN')}`;
  updateChannel();
  updateGraph();
  ramp(params);
}
function updateChannel() {
  if (state.mode === 'result') {
    channel.drawImage(original.canvas, 0, 0);
    channel.drawImage(layer.canvas, 0, 0);
  }
  else if (state.mode === 'layer' || state.mode === 'mask') {
    channel.clearRect(0, 0, width, height);
    channel.drawImage(state.mode === 'layer' ? layer.canvas : matte.canvas, 0, 0);
  }
  else {
    const data = debug.data;
    new Uint32Array(data.buffer).fill(0xff000000);
    for (const i of field.band) {
      if (state.mode === 'alpha') {
        data[4 * i] = data[4 * i + 1] = data[4 * i + 2] = rgba.data[4 * i + 3];
      }
      else if (state.enabled && field.distance[i] <= state.radius) {
        const t = field.distance[i] / state.radius;
        data[4 * i] = 255 - 216 * smooth(t * 1.8);
        data[4 * i + 1] = 224 - 188 * t * t;
        data[4 * i + 2] = 90 + 120 * Math.sin(t * 2.55);
      }
    }
    channel.putImageData(debug, 0, 0);
  }
  draw();
}

// Camera uses CSS pixels. Pixel readout uses bottom-left origin, like Buffer UV.
function placeCamera(mode) {
  const w = preview.clientWidth, h = preview.clientHeight;
  if (!w || !h || !bounds) return;
  camera.mode = mode;
  const fit = Math.min(w / width, h / height);
  if (mode === 'fit') {
    Object.assign(camera, {scale: fit, x: width / 2, y: height / 2});
  }
  else if (mode === 'initial') {
    const cover = Math.max(w / width, h / height);
    camera.scale = Math.max(fit, Math.min(cover, h / (bounds.h + 130), w / (bounds.w + 130)));
    camera.x = width / 2;
    camera.y = bounds.y;
  }
  else if (mode === 'focus') {
    Object.assign(camera, {scale: Math.min(w / (bounds.w + 150), h / (bounds.h + 150)), x: bounds.x, y: bounds.y});
  }
}
function zoomTo(scale, x = preview.clientWidth / 2, y = preview.clientHeight / 2) {
  const next = Math.max(Math.min(preview.clientWidth / width, preview.clientHeight / height) / 2, Math.min(18, scale));
  camera.x += (x - preview.clientWidth / 2) * (1 / camera.scale - 1 / next);
  camera.y += (y - preview.clientHeight / 2) * (1 / camera.scale - 1 / next);
  camera.scale = next;
  camera.mode = 'free';
  draw();
}
const tiles = surface(22, 22);
tiles.fillStyle = '#36383f';
tiles.fillRect(0, 0, 22, 22);
tiles.fillStyle = '#464950';
tiles.fillRect(0, 0, 11, 11);
tiles.fillRect(11, 11, 11, 11);
const checker = ctx.createPattern(tiles.canvas, 'repeat');
function draw() {
  if (!field) return;
  const w = preview.clientWidth, h = preview.clientHeight, z = camera.scale;
  if (!w || !h) return;
  const keepVisible = (v, size, span) => span >= size ? size / 2 : Math.max(span / 2, Math.min(size - span / 2, v));
  camera.x = keepVisible(camera.x, width, w / z);
  camera.y = keepVisible(camera.y, height, h / z);
  const x = w / 2 - z * camera.x, y = h / 2 - z * camera.y;
  ctx.setTransform(preview.width / w, 0, 0, preview.height / h, 0, 0);
  ctx.clearRect(0, 0, w, h);
  ctx.imageSmoothingEnabled = z < 3;
  ctx.imageSmoothingQuality = 'high';
  if (!comparing && state.mode === 'layer') {
    ctx.fillStyle = checker;
    ctx.fillRect(x, y, width * z, height * z);
  }
  ctx.drawImage(comparing ? original.canvas : channel.canvas, x, y, width * z, height * z);
  if (!comparing && state.enabled && state.style === 'oil' && $('#arrows').checked) {
    const p = parameters();
    const occupied = new Set();
    ctx.save();
    ctx.beginPath();
    for (const i of field.band) {
      if (field.distance[i] > Math.min(state.radius, 2)) continue;
      const s = field.source[i];
      const a = x + (s % width + 0.5) * z, b = y + (Math.floor(s / width) + 0.5) * z;
      if (a < 0 || b < 0 || a > w || b > h) continue;
      const cell = Math.floor(a / 32) + Math.floor(b / 32) * 10000;
      if (occupied.has(cell)) continue;
      occupied.add(cell);
      const angle = directionAt(p, s, field, i);
      const dx = Math.cos(angle), dy = -Math.sin(angle);
      ctx.moveTo(a - 6 * dx, b - 6 * dy);
      ctx.lineTo(a + 12 * dx, b + 12 * dy);
      for (const sign of [-1, 1]) {
        ctx.moveTo(a + 6 * dx + sign * 4 * dy, b + 6 * dy - sign * 4 * dx);
        ctx.lineTo(a + 12 * dx, b + 12 * dy);
      }
    }
    ctx.lineWidth = 4;
    ctx.strokeStyle = '#10161bd9';
    ctx.stroke();
    ctx.lineWidth = 1.8;
    ctx.strokeStyle = '#8fffe1';
    ctx.stroke();
    ctx.restore();
  }
  $('#zoom').textContent = `${Math.round(z * 100)}%`;
  $('#probe').hidden = state.point < 0 || comparing;
  if (!$('#probe').hidden) inspect(x, y, z);
}
function inspect(left, top, z) {
  const i = state.point;
  const hasSource = !mask[i] && field.source[i] !== -1 && field.distance[i] <= state.radius && state.enabled;
  const s = hasSource ? field.source[i] : -1;
  const x = i % width, y = Math.floor(i / width);
  const sx = s % width, sy = Math.floor(s / width);
  const u = left + (x + 0.5) * z, v = top + (y + 0.5) * z;
  const a = left + (sx + 0.5) * z, b = top + (sy + 0.5) * z;
  const line = (label, value) => `<div>${label}<strong>${value}</strong></div>`;
  const swatch = color => `<em style="background:${color}"></em>${color}`;
  $('#location').textContent = hasSource ? '外扩像素' : mask[i] ? '物体内部' : '范围外';
  let info = line('目标 XY', `${x}, ${height - 1 - y}`);
  if (hasSource) {
    info += line('来源 XY', `${sx}, ${height - 1 - sy}`);
    info += line('Source UV', `${((sx + 0.5) / width).toFixed(4)}, ${(1 - (sy + 0.5) / height).toFixed(4)}`);
    info += line('Offset', `${x - sx}, ${sy - y} px`);
    info += line('Distance', `${field.distance[i].toFixed(2)} px`);
    for (const [direction, name] of Object.entries(edgeOutputs)) {
      const angle = directionAt({direction}, s, field, i);
      info += line(name, `${Math.cos(angle).toFixed(3)}, ${Math.sin(angle).toFixed(3)}`);
    }
    if (state.style === 'oil') {
      const angle = directionAt(parameters(), s, field, i);
      info += line('笔触方向', `${Math.cos(angle).toFixed(2)}, ${Math.sin(angle).toFixed(2)}`);
    }
    info += line('来源颜色', swatch(hex(pixels, s)));
    info += line('外扩颜色', rgba.data[i * 4 + 3] ? swatch(hex(rgba.data, i)) : '透明');
    ctx.beginPath();
    ctx.moveTo(a, b);
    ctx.lineTo(u, v);
    ctx.strokeStyle = '#111c';
    ctx.lineWidth = 3.5;
    ctx.stroke();
    ctx.strokeStyle = '#fff';
    ctx.lineWidth = 1.4;
    ctx.stroke();
    ctx.beginPath();
    ctx.arc(a, b, 4, 0, Math.PI * 2);
    ctx.fillStyle = '#ffba60';
    ctx.fill();
    ctx.strokeStyle = '#15181d';
    ctx.stroke();
  }
  else info += line('原图颜色', swatch(hex(pixels, i)));
  info += line('外扩 Alpha', (rgba.data[i * 4 + 3] / 255).toFixed(3));
  $('#reading').innerHTML = info;
  $('#probe').style.left = u < preview.clientWidth / 2 ? 'auto' : '';
  $('#probe').style.right = u < preview.clientWidth / 2 ? '10px' : 'auto';
  ctx.beginPath();
  ctx.arc(u, v, 6, 0, 2 * Math.PI);
  ctx.lineWidth = 4;
  ctx.strokeStyle = '#111d';
  ctx.stroke();
  ctx.lineWidth = 2;
  ctx.strokeStyle = '#80ffda';
  ctx.stroke();
}

let queued = false;
function redrawSoon() {
  if (queued) return;
  queued = true;
  requestAnimationFrame(() => {
    queued = false;
    render();
  });
}
function slider(container, id, label, value, unit, min, max, step, onChange) {
  const block = document.createElement('div');
  block.className = 'slider';
  const attrs = `min="${min}" max="${max}" step="${step}" aria-label="${label || '外扩半径'}"`;
  block.innerHTML = `${label ? `<label for="${id}">${label}</label>` : ''}
    <input type="range" id="${id}" ${attrs}>
    <div class="numeric"><input type="number" id="${id}-value" ${attrs}>${unit}</div>`;
  const [range, numeric] = block.querySelectorAll('input');
  function set(v) {
    range.value = v;
    numeric.value = range.value;
    range.style.setProperty('--value', `${100 * (range.valueAsNumber - min) / (max - min)}%`);
  }
  set(value);
  range.oninput = () => {
    set(range.value);
    onChange(range.valueAsNumber);
    redrawSoon();
  };
  numeric.onchange = () => {
    if (Number.isFinite(numeric.valueAsNumber)) range.value = numeric.value;
    range.oninput();
  };
  numeric.onkeydown = e => { if (e.key === 'Enter') numeric.blur(); };
  $(container).append(block);
}
function controls() {
  mark('#styles button', 'style');
  $('#enabled').setAttribute('aria-checked', state.enabled);
  $('#unit').value = state.unit;
  $('#tint').value = state.color;
  $('#hex').value = state.color.toUpperCase();
  for (const group of all('#radius-control, #mix-controls, #texture-controls, #rotation, #bindings')) group.replaceChildren();
  $('#directions').hidden = state.style !== 'oil';
  mark('#direction button', 'direction');
  function bind(key, label) {
    const row = document.createElement('label');
    const select = document.createElement('select');
    select.id = `field-${key}`;
    for (const [mode, name] of Object.entries({constant: '常量', light: '来源亮度', noise: '噪波', blue: '流向图 B'})) {
      const option = new Option(name, mode);
      option.disabled = mode === 'blue' && !state.map;
      select.add(option);
    }
    const fields = state.bindings[state.style];
    select.value = fields[key] || 'constant';
    select.onchange = () => {
      fields[key] = select.value;
      render();
    };
    row.append(label, select);
    $('#bindings').append(row);
  }
  bind('radius', '外扩半径');
  const object = state.unit === 'object';
  slider('#radius-control', 'radius', '', object ? state.ratio * 100 : state.radius,
    object ? '%' : 'px', 0, object ? Math.max(10, Math.ceil(1000 * maxRadius / bounds.w) / 10, Math.ceil(state.ratio * 100)) : maxRadius,
    object ? 0.1 : 1, v => {
      if (object) state.ratio = v / 100;
      state.radius = Math.min(maxRadius, object ? v / 100 * bounds.w : v);
      state.selected = 'extend';
    });
  const p = state.values[state.style];
  function groupInput(group, key, name, unit = '%', min = 0, max = 100) {
    if (key !== 'angle') bind(key, name);
    slider(group, key, name, p[key], unit, min, max, 1, v => {
      p[key] = v;
      state.selected = state.unpacked ? (key === 'mix' ? 'color' : 'coverage') : 'style';
    });
  }
  groupInput('#mix-controls', 'mix', '混合强度');
  groupInput('#mix-controls', 'opacity', '不透明度');
  groupInput('#mix-controls', 'fade', '边缘衰减');
  $('#texture').hidden = state.style === 'plain';
  $('#upload').hidden = state.style !== 'oil';
  if (state.style === 'oil') {
    $('#texture-label').textContent = '笔触纹理';
    groupInput('#rotation', 'angle', state.direction === 'fixed' ? '笔触角度' : '角度偏移', '°', -180, 180);
    groupInput('#texture-controls', 'grain', '飞白');
    if (state.brush) groupInput('#texture-controls', 'brushWidth', '贴图宽度', 'px', 4, 160);
    $('#load span').textContent = state.brush ? state.brush.name : '载入笔刷贴图';
    $('#remove').hidden = !state.brush;
  }
  if (state.style === 'water') {
    $('#texture-label').textContent = '水彩纹理';
    groupInput('#texture-controls', 'grain', '纸张颗粒');
    groupInput('#texture-controls', 'rim', '边缘水痕');
  }
  buildGraph();
}
function ramp(p) {
  const canvas = $('#ramp');
  canvas.width = 512;
  canvas.height = 50;
  const c = canvas.getContext('2d');
  for (let i = 0; i < canvas.width; i++) {
    const t = i / (canvas.width - 1);
    const f = p.style === 'water' ? 1 - p.fade * smooth(t) : p.fade ? smooth((1 - t) / p.fade) : 1;
    c.fillStyle = state.color;
    c.globalAlpha = f * p.opacity;
    c.fillRect(i, 0, 1, canvas.height);
  }
}
function previewStyles() {
  for (const button of all('#styles button')) {
    const style = button.dataset.style;
    const canvas = button.querySelector('canvas');
    canvas.width = 200;
    canvas.height = 100;
    const c = canvas.getContext('2d');
    c.fillStyle = '#262c32';
    c.fillRect(0, 0, 200, 100);
    c.translate(95, 48);
    c.rotate(-0.29);
    for (let k = 0; k < 130; k++) {
      const y = (hash(k, 2) - 0.5) * 50;
      const t = hash(k, 3);
      c.fillStyle = `hsl(${168 + 14 * t} ${28 + 12 * t}% ${37 + 32 * t}%)`;
      if (style === 'plain') {
        c.fillStyle = '#85c5b8';
        c.fillRect(-65, -23, 141, 46);
        break;
      }
      if (style === 'oil') {
        const start = -58 - 16 * hash(k, 7);
        c.fillRect(start, y, 97 + 64 * hash(k, 1) - Math.abs(y) * 0.55, 1 + 4 * hash(k, 6));
      }
      else {
        c.globalAlpha = 0.11;
        c.beginPath();
        c.ellipse((hash(k, 7) - 0.5) * 115, y * 0.66, 11 + t * 22, 7 + t * 13, 0, 0, 2 * Math.PI);
        c.fill();
      }
    }
  }
}

const edgeOutputs = {normal: 'Edge Normal', tangent: 'Edge Tangent'};
const pins = {image: '#e887b5', color: '#f4d16b', vector: '#a69bed', value: '#c4c8cf'};
let links = [];
function buildGraph() {
  const port = (side, id, type, title) => {
    const pin = `<i id="pin-${id}" style="--pin:${pins[type]}"></i>`;
    return `<span class="port ${side}">${side === 'in' ? pin + title : title + pin}</span>`;
  };
  const input = (...args) => port('in', ...args);
  const output = (...args) => port('out', ...args);
  const value = (name, id) => `<div class="node-value">${name}<strong id="node-${id}"></strong></div>`;
  const row = (...items) => `<div class="node-row">${items.join('')}</div>`;
  const node = (key, title, color, glyph, ...content) => `
    <div class="node" data-key="${key}" style="--head:${color}">
      <h3 tabindex="0" role="button">${icon(glyph)}${title}</h3>${content.join('')}
    </div>`;
  const source = node('input', 'NPR Input', '#764254', 'image',
    row(output('combined', 'image', 'Combined Color')));
  const contour = state.style === 'oil' && Object.hasOwn(edgeOutputs, state.direction);
  const extend = node('extend', 'Image Extend', '#365e83', 'extend',
    row(input('image', 'image', 'Image'), output('color', 'color', 'Color')),
    row(output('uv', 'vector', 'Source UV')), row(output('offset', 'vector', 'Offset')),
    row(output('distance', 'value', 'Distance')),
    ...Object.entries(edgeOutputs).map(([id, name]) => row(output(id, 'vector', name))),
    value('Radius', 'radius'));
  const target = node('output', 'Extend Output', '#84403f', 'output',
    row(input('outcolor', 'color', 'Color')), row(input('outalpha', 'value', 'Alpha')));
  const texture = state.style !== 'plain';
  links = [['combined', 'image'], ['color', 'base'], ['distance', 'length'],
    ['result', 'outcolor'], ['alpha', 'outalpha']];
  if (state.style === 'oil') links.push(['offset', 'vector']);
  if (contour) links.push([state.direction, 'axis']);
  if (state.style === 'oil' && state.direction === 'flow') links.push(['uv', 'axis']);
  const axis = contour ? row(input('axis', 'vector', 'Direction')) :
    state.style === 'oil' && state.direction === 'flow' ? row(input('axis', 'vector', 'Source UV')) : '';
  let style;
  if (state.unpacked) {
    const mix = node('color', 'Mix Color', '#726036', 'tune',
      row(input('base', 'color', 'A'), output(texture ? 'mixed' : 'result', 'color', 'Color')),
      value('Factor', 'mix'));
    if (texture) links.push(['mixed', 'paint']);
    const coverage = node('coverage', texture ? 'GLSL Function' : 'Color Ramp', '#4d6356', 'tree',
      texture ? row(input('paint', 'color', 'Color'), output('result', 'color', 'Color')) : '',
      state.style === 'oil' ? row(input('vector', 'vector', 'Offset')) : '',
      row(input('length', 'value', 'Distance'), output('alpha', 'value', 'Alpha')), axis, value('Opacity', 'opacity'));
    style = `<div class="node-group">${mix}${coverage}</div>`;
  }
  else {
    style = node('style', presets[state.style].name, '#3f6955', 'group',
      row(input('base', 'color', 'Color'), output('result', 'color', 'Color')),
      state.style === 'oil' ? row(input('vector', 'vector', 'Offset')) : '',
      row(input('length', 'value', 'Distance'), output('alpha', 'value', 'Alpha')),
      axis, value('Opacity', 'opacity'));
  }
  $('#nodes').innerHTML = source + extend + style + target;
  $('#crumb').textContent = state.unpacked ? presets[state.style].name : '图像外扩';
  $('#unpack span').textContent = state.unpacked ? '收起节点组' : '展开节点组';
  $('#graph').classList.toggle('expanded', state.unpacked && texture);
  updateGraph();
  drawLinks();
}
function updateGraph() {
  const p = state.values[state.style];
  $('#node-radius').textContent = state.enabled ? `${+state.radius.toFixed(1)} px` : '已关闭';
  $('#limit').hidden = state.unit !== 'object' || state.ratio * bounds.w <= maxRadius;
  $('#node-opacity').textContent = `${p.opacity} %`;
  if ($('#node-mix')) $('#node-mix').textContent = `${p.mix} %`;
  for (const el of all('.node')) el.classList.toggle('selected', el.dataset.key === state.selected);
}
function drawLinks() {
  const canvas = $('#wires');
  const rect = canvas.getBoundingClientRect();
  if (!rect.width || !links.length) return;
  canvas.width = rect.width * devicePixelRatio;
  canvas.height = rect.height * devicePixelRatio;
  const c = canvas.getContext('2d');
  c.scale(devicePixelRatio, devicePixelRatio);
  for (const [start, end] of links) {
    const first = $(`#pin-${start}`);
    const a = first.getBoundingClientRect(), b = $(`#pin-${end}`).getBoundingClientRect();
    const x = a.left + a.width / 2 - rect.left, y = a.top + a.height / 2 - rect.top;
    const u = b.left + b.width / 2 - rect.left, v = b.top + b.height / 2 - rect.top;
    c.beginPath();
    c.moveTo(x, y);
    if (start === 'mixed') {
      const bottom = first.closest('.node').getBoundingClientRect().bottom - rect.top + 8;
      c.bezierCurveTo(x + 21, y, x + 21, bottom, x, bottom);
      c.lineTo(u, bottom);
      c.bezierCurveTo(u - 21, bottom, u - 21, v, u, v);
    }
    else {
      c.bezierCurveTo(x + (u - x) * 0.55, y, u - (u - x) * 0.55, v, u, v);
    }
    c.lineWidth = 4;
    c.strokeStyle = '#11141a';
    c.stroke();
    c.lineWidth = 2;
    c.strokeStyle = first.style.getPropertyValue('--pin');
    c.stroke();
  }
}

function showScenes(open) {
  $('#scene').setAttribute('aria-expanded', open);
  $('#scenes').hidden = !open;
}
function setCompare(on) {
  if (comparing === on) return;
  comparing = on;
  $('#compare').setAttribute('aria-pressed', on);
  draw();
}
function setColor(color) {
  if (/^#?[a-f0-9]{6}$/i.test(color)) {
    state.color = color.startsWith('#') ? color : '#' + color;
    state.customColor = true;
    $('#tint').value = state.color;
    redrawSoon();
  }
  $('#hex').value = state.color.toUpperCase();
}
function removeProbe() {
  state.point = -1;
  draw();
}

let drag = null;
preview.onpointerdown = e => {
  if (drag || e.button > 1) return;
  preview.setPointerCapture(e.pointerId);
  drag = {x: e.clientX, y: e.clientY, cx: camera.x, cy: camera.y, moved: false, id: e.pointerId};
};
preview.onpointermove = e => {
  if (!drag || drag.id !== e.pointerId) return;
  const dx = e.clientX - drag.x, dy = e.clientY - drag.y;
  if (!drag.moved && Math.hypot(dx, dy) < 4) return;
  drag.moved = true;
  camera.mode = 'free';
  preview.style.cursor = 'grabbing';
  camera.x = drag.cx - dx / camera.scale;
  camera.y = drag.cy - dy / camera.scale;
  draw();
};
preview.onpointerup = e => {
  if (!drag || drag.id !== e.pointerId || drag.moved) return;
  const box = preview.getBoundingClientRect();
  const x = Math.floor(camera.x + (e.clientX - box.left - box.width / 2) / camera.scale);
  const y = Math.floor(camera.y + (e.clientY - box.top - box.height / 2) / camera.scale);
  state.point = x >= 0 && y >= 0 && x < width && y < height ? y * width + x : -1;
  draw();
};
preview.onlostpointercapture = e => {
  if (drag?.id === e.pointerId) {
    drag = null;
    preview.style.cursor = '';
  }
};
preview.ondblclick = () => {
  state.point = -1;
  placeCamera(camera.mode === 'focus' ? 'fit' : 'focus');
  draw();
};
preview.addEventListener('wheel', e => {
  e.preventDefault();
  const rect = preview.getBoundingClientRect();
  zoomTo(camera.scale * Math.exp(-0.0015 * e.deltaY), e.clientX - rect.left, e.clientY - rect.top);
}, {passive: false});
$('#clear-probe').onclick = removeProbe;
$('#minus').onclick = () => zoomTo(camera.scale / 1.35);
$('#plus').onclick = () => zoomTo(camera.scale * 1.35);
$('#zoom').onclick = () => zoomTo(1);
for (const mode of ['fit', 'focus']) {
  $(`#${mode}`).onclick = () => {
    placeCamera(mode);
    draw();
  };
}
$('#compare').onpointerdown = e => {
  e.currentTarget.setPointerCapture(e.pointerId);
  setCompare(true);
};
$('#compare').onlostpointercapture = () => setCompare(false);
window.onblur = () => setCompare(false);
window.onkeydown = e => {
  if ($('#help').open || e.target.matches('input,select')) return;
  if (e.code === 'Space') {
    e.preventDefault();
    setCompare(true);
  }
  if (e.code === 'Escape') {
    showScenes(false);
    removeProbe();
    $('main').className = '';
  }
};
window.onkeyup = e => { if (e.code === 'Space') setCompare(false); };
$('#scene').onclick = () => showScenes($('#scenes').hidden);
document.addEventListener('pointerdown', e => {
  if (!e.target.closest('#scene-menu')) showScenes(false);
});
for (const [index, scene] of scenes.entries()) {
  const button = document.createElement('button');
  button.dataset.scene = index;
  const thumb = new Image();
  thumb.src = paintings[index];
  thumb.alt = '';
  button.append(thumb, scene.name);
  button.onclick = () => {
    showScenes(false);
    loadScene(index);
  };
  $('#scenes').append(button);
}
for (const button of all('#modes button')) {
  button.onclick = () => {
    state.mode = button.dataset.mode;
    mark('#modes button', 'mode');
    updateChannel();
  };
}
for (const button of all('#styles button')) {
  button.onclick = () => {
    state.style = button.dataset.style;
    state.selected = state.unpacked ? 'coverage' : 'style';
    controls();
    render();
  };
}
$('#unit').onchange = e => {
  state.unit = e.target.value;
  if (state.unit === 'object') state.ratio = state.radius / bounds.w;
  else state.radius = Math.round(state.radius);
  controls();
  render();
};
$('#enabled').onclick = () => {
  state.enabled = !state.enabled;
  $('#enabled').setAttribute('aria-checked', state.enabled);
  render();
};
$('#reset').onclick = () => {
  state.bindings[state.style] = {};
  if (state.style === 'oil') state.direction = 'tangent';
  state.values[state.style] = {...presets[state.style]};
  state.enabled = true;
  state.radius = 32;
  state.unit = 'pixel';
  state.color = scenes[state.scene].color;
  state.customColor = false;
  if (state.style === 'oil') state.brush = null;
  controls();
  render();
};
$('#tint').oninput = e => setColor(e.target.value);
$('#hex').onchange = e => setColor(e.target.value.trim());
$('#hex').onkeydown = e => { if (e.key === 'Enter') e.target.blur(); };
$('#load').onclick = () => $('#file').click();
$('#arrows').onchange = draw;
let useFlow = false;
for (const button of all('#direction button')) {
  button.onclick = () => {
    if (button.dataset.direction === 'flow' && !state.map) {
      useFlow = true;
      $('#map-file').click();
      return;
    }
    state.direction = button.dataset.direction;
    controls();
    render();
  };
}
$('#load-map').onclick = () => {
  useFlow = false;
  $('#map-file').click();
};
$('#map-file').onchange = async e => {
  const file = e.target.files[0];
  if (!file) return;
  e.target.value = '';
  const activate = useFlow;
  try {
    const bitmap = await createImageBitmap(file, {colorSpaceConversion: 'none'});
    const c = surface();
    c.drawImage(bitmap, 0, 0, width, height);
    bitmap.close();
    state.map = c.getImageData(0, 0, width, height).data;
    $('#load-map').textContent = file.name;
    if (activate) state.direction = 'flow';
  }
  catch (error) {
    notify('流向图读取失败，请选择 PNG、WebP 或 JPEG');
    console.error(error);
    return;
  }
  controls();
  render();
};
$('#remove').onclick = () => {
  state.brush = null;
  controls();
  render();
};
$('#file').onchange = async e => {
  const file = e.target.files[0];
  if (!file) return;
  e.target.value = '';
  $('#load').disabled = true;
  try {
    const bitmap = await createImageBitmap(file);
    const c = surface(512, 256);
    c.drawImage(bitmap, 0, 0, 512, 256);
    bitmap.close();
    const data = c.getImageData(0, 0, 512, 256).data;
    const alpha = data.some((v, i) => i % 4 === 3 && v < 255);
    const weights = new Float32Array(512 * 256);
    for (let i = 0; i < weights.length; i++) {
      const j = i * 4;
      const luminance = 0.2126 * data[j] + 0.7152 * data[j + 1] + 0.0722 * data[j + 2];
      weights[i] = (alpha ? data[j + 3] : luminance) / 255;
    }
    state.brush = {width: 512, height: 256, name: file.name, mask: weights};
    controls();
    render();
    notify(alpha ? '已使用贴图 Alpha' : '已使用贴图亮度');
  }
  catch (error) {
    notify('无法解码笔刷，请选择 PNG、WebP 或 JPEG');
    console.error(error);
  }
  finally {
    $('#load').disabled = false;
  }
};
$('#unpack').onclick = () => {
  state.unpacked = !state.unpacked;
  state.selected = state.unpacked ? 'coverage' : 'style';
  buildGraph();
};
$('#nodes').onclick = e => {
  const node = e.target.closest('.node');
  if (!node) return;
  state.selected = node.dataset.key;
  updateGraph();
  if (state.selected === 'input') {
    $('main').classList.remove('large-tree');
    showScenes(true);
    $('#scene').scrollIntoView({block: 'nearest'});
    return;
  }
  const targets = {extend: '#radius', style: '#styles [aria-pressed=true]', output: '#opacity', color: '#mix', coverage: '#fade'};
  const control = $(targets[state.selected]);
  control.focus({preventScroll: true});
  control.scrollIntoView({block: 'nearest', behavior: 'smooth'});
};
$('#nodes').onkeydown = e => { if (e.key === 'Enter') e.target.click(); };
for (const key of ['tree', 'view']) {
  $(`#big-${key}`).onclick = () => $('main').classList.toggle(`large-${key}`);
}
$('#guide').onclick = () => $('#help').showModal();
$('#close').onclick = () => $('#help').close();
$('#export').onclick = () => {
  const name = `${scenes[state.scene].name}-${presets[state.style].name}-${state.mode}.png`;
  channel.canvas.toBlob(blob => {
    if (!blob) return notify('导出失败');
    const anchor = document.createElement('a');
    anchor.href = URL.createObjectURL(blob);
    anchor.download = name;
    anchor.click();
    setTimeout(() => URL.revokeObjectURL(anchor.href), 10000);
  });
};
new ResizeObserver(() => {
  preview.width = Math.round(preview.clientWidth * devicePixelRatio);
  preview.height = Math.round(preview.clientHeight * devicePixelRatio);
  placeCamera(camera.mode);
  draw();
}).observe($('#stage'));
new ResizeObserver(drawLinks).observe($('#graph'));
async function start() {
  $('main').inert = true;
  $('#export').disabled = true;
  previewStyles();
  const results = await Promise.allSettled(images.map(img => img.decode()));
  const errors = results.filter(result => result.status === 'rejected');
  if (errors.length) {
    $('#notice').textContent = '画面加载失败，请使用支持 WebP 的浏览器打开。';
    console.error(errors);
    return;
  }
  loadScene(0);
  $('#notice').hidden = true;
  $('main').inert = false;
  $('#export').disabled = false;
}
start();
