import assert from 'node:assert/strict'
import { test } from '@playwright/test'
import { decodeFrame, encodeFrame, ProtocolError } from '../../web/src/Contracts/aeds'
import { FrameType, WireHeader } from '../../web/src/Contracts/wire.generated'

function referenceCrc16(payload: Uint8Array): number {
  let crc = 0xffff
  for (const byte of payload) {
    crc ^= byte
    for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xa001 : 0)
  }
  return crc
}

test('AEDS frame CRC covers unaligned slices and every trailing byte', () => {
  const storage = new Uint8Array(4104)
  let seed = 1
  for (let i = 0; i < storage.length; i++) {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0
    storage[i] = seed >>> 24
  }
  for (const length of [...Array.from({ length: 33 }, (_, n) => n), 255, 256, 257, 1479, 4096]) {
    for (let offset = 0; offset < 8; offset++) {
      const payload = storage.subarray(offset, offset + length)
      const frame = encodeFrame(FrameType.ArticleDetail, payload)
      assert.equal(new DataView(frame.buffer).getUint16(WireHeader.CrcOffset, true), referenceCrc16(payload))
      const carrier = new Uint8Array(frame.length + 7)
      carrier.set(frame, offset)
      const view = carrier.subarray(offset, offset + frame.length)
      assert.deepEqual(decodeFrame(view, FrameType.ArticleDetail).payload, payload)
      if (length > 0) {
        view[view.length - 1] ^= 1
        assert.throws(() => decodeFrame(view, FrameType.ArticleDetail), ProtocolError)
      }
    }
  }
})
