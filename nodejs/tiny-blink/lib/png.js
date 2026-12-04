'use strict';
/* Minimal PNG encoder for the frames tiny-blink paints (BGRA, 8 bit).
 * Zero dependencies: zlib is built into Node. */

const zlib = require('zlib');

const CRC_TABLE = new Int32Array(256);
for (let n = 0; n < 256; n++) {
  let c = n;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
  CRC_TABLE[n] = c;
}

function crc32(buf) {
  let c = -1;
  for (let i = 0; i < buf.length; i++) c = CRC_TABLE[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  return (c ^ -1) >>> 0;
}

function chunk(type, data) {
  const len = Buffer.alloc(4);
  len.writeUInt32BE(data.length, 0);
  const typed = Buffer.concat([Buffer.from(type, 'ascii'), data]);
  const crc = Buffer.alloc(4);
  crc.writeUInt32BE(crc32(typed), 0);
  return Buffer.concat([len, typed, crc]);
}

/**
 * @param {{data: Buffer, width: number, height: number, stride?: number}} frame
 *        what View.paint() returned (data is reused by the next paint: this
 *        copies it into the PNG, which is all most callers need)
 * @param {{opaque?: boolean}} [options]  opaque (default true) forces alpha to
 *        255; pass false for a View created with transparent: true
 * @returns {Buffer} PNG file bytes
 */
function encode(frame, options = {}) {
  const opaque = options.opaque !== false;
  const width = frame.width;
  const height = frame.height;
  const stride = frame.stride || width * 4;
  const src = frame.data;
  const rows = Buffer.alloc((1 + width * 4) * height);
  let d = 0;
  for (let y = 0; y < height; y++) {
    rows[d++] = 0;  // filter: none
    let s = y * stride;
    for (let x = 0; x < width; x++) {
      rows[d++] = src[s + 2];
      rows[d++] = src[s + 1];
      rows[d++] = src[s];
      rows[d++] = opaque ? 255 : src[s + 3];
      s += 4;
    }
  }
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(width, 0);
  ihdr.writeUInt32BE(height, 4);
  ihdr[8] = 8;  // bit depth
  ihdr[9] = 6;  // color type: RGBA
  return Buffer.concat([
    Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
    chunk('IHDR', ihdr),
    chunk('IDAT', zlib.deflateSync(rows, { level: 3 })),
    chunk('IEND', Buffer.alloc(0)),
  ]);
}

module.exports = { encode, crc32 };
