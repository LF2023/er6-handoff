'use strict';
// Offline only. Coordinates are calibrated display pixels, before phone mapping.
const layouts = Object.freeze({
  fit:     [168, 0, 624, 1280, 0,   0, 1176, 2400],
  crop:    [  0, 0, 960, 1280, 0, 416, 1176, 1568],
  virtual: [  0, 0, 960, 1280, 0,   0,  960, 1280],
});

function mapPoint(mode, x, y) {
  if (!Object.hasOwn(layouts, mode)) throw new Error('Unknown layout');
  const [left, top, w, h, sx, sy, sw, sh] = layouts[mode];
  if (!Number.isInteger(x) || !Number.isInteger(y) ||
      x < left || x >= left+w || y < top || y >= top+h) return null;
  return { x: sx + Math.round((x-left)*(sw-1)/(w-1)),
           y: sy + Math.round((y-top)*(sh-1)/(h-1)) };
}

// A touch starting outside the image stays ignored until the next down.
function tracker(mode) {
  let last = null;
  return (type, x, y) => {
    if (type === 'down' && !last) {
      last = mapPoint(mode, x, y);
      return last && { type, ...last };
    }
    if (!last) return null;
    const next = type === 'move' && mapPoint(mode, x, y);
    if (next) { last = next; return { type, ...next }; }
    const up = { type: 'up', ...last };
    last = null;
    return up;
  };
}
module.exports = { mapPoint, tracker };
