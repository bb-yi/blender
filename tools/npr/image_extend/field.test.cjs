// SPDX-FileCopyrightText: 2026 Blender Authors
// SPDX-License-Identifier: GPL-2.0-or-later

const assert = require('node:assert/strict');
const test = require('node:test');
const {makeField, shade, directionAt} = require('./field.js');

test('hole normals point into the hole and tangents turn 90 degrees', () => {
  const w = 81;
  const ring = Uint8Array.from({length: w * w}, (_, i) => {
    const r = Math.hypot(i % w - 40, Math.floor(i / w) - 40);
    return r >= 15 && r <= 30;
  });
  const f = makeField(ring, w, w, 6);
  for (const [x, y, nx, ny] of [[73,40,1,0], [52,40,-1,0], [40,7,0,1], [40,28,0,-1]]) {
    const i = x + y * w;
    const angle = direction => directionAt({direction}, f.source[i], f, i);
    const n = angle('normal'), t = angle('tangent');
    assert.ok(Math.cos(n) * nx + Math.sin(n) * ny > 0.999);
    assert.ok(Math.abs(t - n - Math.PI / 2) < 1e-6);
  }
});

test('a source field can vary radius and alpha independently', () => {
  const field = makeField(Uint8Array.of(1, 0, 0, 0, 0, 0, 1), 7, 1, 3);
  const image = new Uint8ClampedArray(28).fill(255);
  image.fill(85, 0, 3);
  const layer = new Uint8ClampedArray(28);
  shade(field, image, layer, {style: 'plain', radius: 3, opacity: 1, fade: 0, mix: 0,
    tint: [0, 0, 0], fields: {radius: 'light', opacity: 'light'}});
  assert.deepEqual([...layer.filter((_, i) => i % 4 === 3)], [0, 85, 0, 0, 255, 255, 0]);
});

test('flow RG is sampled at the source and rotated in Y-up coordinates', () => {
  const params = {direction: 'flow', angle: 0, map: Uint8Array.of(255,128,0,255,128,255,0,255)};
  assert.ok(Math.abs(directionAt(params, 0)) < 0.01);
  assert.ok(Math.abs(directionAt(params, 1) - Math.PI / 2) < 0.01);
  assert.ok(Math.abs(directionAt({...params, angle: 90}, 0) - Math.PI / 2) < 0.01);
});

test('nearest source, holes, viewport edges and equidistant ties match brute force', () => {
  const width = 17, height = 13;
  const mask = new Uint8Array(width * height);
  const seeds = [0, 44, 65, 118, 154, 156, 159, 187, 220];
  for (const i of seeds) mask[i] = 1;
  const field = makeField(mask, width, height, 4);
  for (let i = 0; i < mask.length; i++) {
    const d = j => Math.hypot(i % width - j % width, Math.floor(i / width) - Math.floor(j / width));
    const source = seeds.reduce((s, j) => d(j) < d(s) ? j : s);
    assert.equal(field.source[i], d(source) <= 4 ? source : -1);
    if (d(source) <= 4) assert.ok(Math.abs(field.distance[i] - d(source)) < 1e-6);
  }
  assert.equal(new Set(field.band).size, field.band.length);
  for (const i of field.band) assert.equal(mask[i], 0);
});

test('only exterior pixels get color, and radius and alpha zero clear the layer', () => {
  const mask = new Uint8Array(25);
  mask.fill(1, 6, 9);
  mask.fill(1, 16, 19);
  mask[11] = mask[13] = 1;
  const field = makeField(mask, 5, 5, 3);
  const source = new Uint8ClampedArray(100);
  source.set([200, 130, 10, 255], 7 * 4);
  const layer = new Uint8ClampedArray(100);
  const params = {style: 'plain', radius: 1, opacity: 1, tint: [1, 2, 3], mix: 0, fade: 0};
  const draw = patch => shade(field, source, layer, {...params, ...patch});
  draw({});
  assert.deepEqual([...layer.slice(48, 52)], [200, 130, 10, 255]);
  assert.equal(layer[7 * 4 + 3], 0);
  assert.equal(layer[3], 0);
  draw({mix: 1, opacity: 0.5});
  assert.deepEqual([...layer.slice(48, 52)], [1, 2, 3, 128]);
  for (const patch of [{radius: 0}, {opacity: 0}]) {
    draw(patch);
    assert.ok(layer.every(v => v === 0));
    draw({});
  }
});
