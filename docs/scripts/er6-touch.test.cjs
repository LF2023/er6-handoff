'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const { mapPoint, tracker } = require('./er6-touch.cjs');
test('fit: edges and both side bars', () => {
  assert.equal(mapPoint('fit', 167, 500), null);
  assert.equal(mapPoint('fit', 792, 500), null);
  assert.deepEqual(mapPoint('fit', 168, 0), {x:0, y:0});
  assert.deepEqual(mapPoint('fit', 791, 1279), {x:1175, y:2399});
});
test('crop: offset is in phone pixels', () => {
  assert.deepEqual(mapPoint('crop', 0, 0), {x:0,y:416});
  assert.deepEqual(mapPoint('crop', 959, 1279), {x:1175,y:1983});
});
test('virtual: identity, no wraparound', () => {
  assert.deepEqual(mapPoint('virtual', 102, 75), {x:102,y:75});
  for (const x of [NaN, 1.5, -1, 960]) assert.equal(mapPoint('virtual', x, 75), null);
  assert.equal(mapPoint('virtual', 0, 1280), null);
});
test('drag starting in a bar never emits a press', () => {
  const send = tracker('fit');
  assert.equal(send('down', 0, 0), null);
  assert.equal(send('move', 400, 400), null);
  assert.equal(send('up'), null);
});
for (const event of ['move','disconnect','hide','up']) {
  test(event + ': release last valid point exactly once', () => {
    const send = tracker('fit');
    assert.equal(send('down', 400, 400).type, 'down');
    assert.deepEqual(send('move', 791, 1279), {type:'move',x:1175,y:2399});
    assert.deepEqual(send(event, 900, 400), {type:'up',x:1175,y:2399});
    assert.equal(send('up'), null);
  });
}
