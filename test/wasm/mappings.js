import assert from '/assert.js';

export const decodeMappings = map => {
  const alphabet = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  let generated = 0, sourceIndex = 0, line = 0, column = 0;
  assert(!map.mappings.includes(';'), 'wasm mappings must stay on generated line one');
  return map.mappings.split(',').filter(Boolean).map(segment => {
    let cursor = 0;
    const vlq = () => {
      let value = 0, shift = 0, digit;
      do {
        digit = alphabet.indexOf(segment[cursor++]);
        assert(digit >= 0, `invalid source-map digit in ${segment}`);
        value |= (digit & 31) << shift;
        shift += 5;
      } while (digit & 32);
      return value & 1 ? -(value >> 1) : value >> 1;
    };
    generated += vlq(); sourceIndex += vlq(); line += vlq(); column += vlq();
    assert.strictEqual(cursor, segment.length);
    return { generated, sourceIndex, line, column };
  });
};
