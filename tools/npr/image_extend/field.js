// SPDX-FileCopyrightText: 2026 Blender Authors
// SPDX-License-Identifier: GPL-2.0-or-later

'use strict';

// Compute the exact nearest covered texel once. A row pass finds the horizontal
// minima, then the lower envelope of squared distances resolves each column.
// At ties the first source in raster order wins, including across silhouettes.
function makeField(mask, width, height, limit) {
  const source = new Int32Array(mask.length).fill(-1);
  const distance = new Float32Array(mask.length);
  const band = [];
  for (let y = 0; y < height; y++) {
    const start = y * width;
    let last = -1;
    for (let i = start; i < start + width; i++) {
      if (mask[i]) last = i;
      if (last !== -1 && i - last <= limit) source[i] = last;
    }
    last = -1;
    for (let i = start + width - 1; i >= start; i--) {
      if (mask[i]) last = i;
      if (last !== -1 && last - i <= limit && (source[i] === -1 || last - i < i - source[i])) {
        source[i] = last;
      }
    }
  }

  const row = new Int32Array(height);
  const origin = new Int32Array(height);
  const cost = new Int32Array(height);
  const boundary = new Float64Array(height);
  for (let x = 0; x < width; x++) {
    let end = -1;
    for (let y = 0; y < height; y++) {
      const i = y * width + x;
      if (source[i] === -1) continue;
      const base = (i - source[i]) ** 2 + y * y;
      let cross = -Infinity;
      while (end >= 0) {
        cross = (base - cost[end]) / (2 * (y - row[end]));
        if (cross > boundary[end]) break;
        end--;
      }
      end++;
      row[end] = y;
      origin[end] = source[i];
      cost[end] = base;
      boundary[end] = cross;
    }
    if (end === -1) continue;
    let k = 0;
    for (let y = 0; y < height; y++) {
      const i = y * width + x;
      while (k < end && boundary[k + 1] < y) k++;
      if (mask[i]) continue;
      const squared = cost[k] - 2 * y * row[k] + y * y;
      if (squared > limit * limit) continue;
      source[i] = origin[k];
      distance[i] = Math.sqrt(squared);
      band.push(i);
    }
  }
  return {source, distance, width, band: Int32Array.from(band)};
}

const clamp = value => Math.max(0, Math.min(1, value));
function smooth(value) {
  const t = clamp(value);
  return t * t * (3 - 2 * t);
}

function hash(x, y) {
  let n = Math.imul(x, 1973) ^ Math.imul(y, 9277);
  n = Math.imul(n ^ (n >>> 16), 0x7feb352d);
  n = Math.imul(n ^ (n >>> 15), 0x846ca68b);
  return ((n ^ (n >>> 16)) >>> 0) / 4294967296;
}

function noise(x, y) {
  const ix = Math.floor(x), iy = Math.floor(y);
  const u = smooth(x - ix), v = smooth(y - iy);
  const a = hash(ix, iy) * (1 - u) + hash(ix + 1, iy) * u;
  const b = hash(ix, iy + 1) * (1 - u) + hash(ix + 1, iy + 1) * u;
  return a * (1 - v) + b * v;
}

// The prototype evaluates one group per target texel. The color socket is
// straight RGB. Canvas performs source-over when the layer is composited.
function shade(field, image, layer, params) {
  const {source, distance, width, band} = field;
  const {style, radius, opacity, mix, tint, fade, grain, brush} = params;
  const angle = (params.angle || 0) * Math.PI / 180;
  const cos = Math.cos(angle), sin = Math.sin(angle);
  layer.fill(0);
  if (!radius || !opacity) return 0;
  let count = 0;
  for (const i of band) {
    const d = distance[i];
    if (d > radius) continue;
    const s = source[i];
    const x = i % width, y = Math.floor(i / width);
    let t = d / radius;
    let value = 1, alpha = opacity;
    if (style === 'oil') {
      // Rotate brush coordinates in the image plane, with positive Y up.
      const u = x * cos - y * sin;
      const v = x * sin + y * cos + 3.5 * noise(u / 49, y / 75);
      const stripe = noise(u / 30, v / 2.1);
      const dab = noise(u / 72, v / 13);
      const dx = x - s % width, dy = y - Math.floor(s / width);
      const alignment = Math.abs((dx * cos - dy * sin) / d);
      const reach = (0.32 + 0.68 * alignment) * (0.42 + 0.42 * dab + 0.16 * stripe);
      t /= reach;
      if (t >= 1) continue;
      const dry = smooth((stripe - grain * (0.21 + t * 0.46)) * 6);
      alpha *= (1 - grain + grain * dry) * smooth((1 - t) * 22);
      value += grain * ((stripe - 0.5) * 0.5 + (dab - 0.5) * 0.36);
      if (brush) {
        const tip = Math.floor(t * brush.width);
        const lane = v / params.brushWidth;
        const bristle = Math.floor((lane - Math.floor(lane)) * brush.height);
        alpha *= brush.mask[bristle * brush.width + tip];
      }
    }
    else if (style === 'water') {
      const cloud = noise(x / 28, y / 28) * 0.62 + noise(x / 8, y / 8) * 0.38;
      const paper = hash(x, y);
      t /= 1 - grain * (0.77 - 0.67 * cloud - 0.1 * paper);
      if (t >= 1) continue;
      const rim = smooth(1 - Math.abs(t - 0.88) / 0.105);
      alpha *= (1 - grain * (0.47 * paper + 0.25 * cloud)) * smooth((1 - t) * 11);
      value -= params.rim * rim * 0.55;
      alpha *= (1 - fade * smooth(t)) + params.rim * rim * 0.55;
    }
    if (style !== 'water' && fade > 0) alpha *= smooth((1 - t) / fade);
    if (alpha * 255 < 0.5) continue;
    for (let c = 0; c < 3; c++) {
      layer[i * 4 + c] = (image[s * 4 + c] * (1 - mix) + tint[c] * mix) * value;
    }
    layer[i * 4 + 3] = clamp(alpha) * 255;
    count++;
  }
  return count;
}

if (typeof module !== 'undefined') module.exports = {makeField, shade};
