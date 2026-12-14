// SPDX-FileCopyrightText: 2026 Blender Authors
// SPDX-License-Identifier: GPL-2.0-or-later

const assert = require('node:assert/strict');
const test = require('node:test');
const {makeField, shade} = require('./field.js');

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
