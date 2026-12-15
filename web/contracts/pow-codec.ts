import { decodeFixedText, ProtocolError } from './binary.ts';
import { WireLayouts, WireLimits } from './wire-constants.generated.ts';

export type PowChallenge = { salt: string; signature: string; difficulty: number; timestamp: number };

export function decodePowChallenge(payload: Uint8Array): PowChallenge {
  if (payload.length !== WireLayouts.PowChallengeBytes) throw new ProtocolError('Invalid PoW challenge size');
  const tOff = WireLayouts.PowChallengeTimestampOffset;
  const tsLo = (payload[tOff] | (payload[tOff + 1] << 8) | (payload[tOff + 2] << 16) | (payload[tOff + 3] << 24)) >>> 0;
  const tsHi = payload[tOff + 4] | (payload[tOff + 5] << 8) | (payload[tOff + 6] << 16) | (payload[tOff + 7] << 24);
  const dOff = WireLayouts.PowChallengeSaltBytes;
  const difficulty = payload[dOff] | (payload[dOff + 1] << 8) | (payload[dOff + 2] << 16) | (payload[dOff + 3] << 24);
  // MAX_SAFE_INTEGER = 2^53 - 1 => tsHi in [0, 0x1fffff]
  if (tsHi < 0 || tsHi > 0x1fffff || (tsHi === 0 && tsLo === 0) || difficulty < 1 || difficulty > 28)
    throw new ProtocolError('Invalid PoW challenge coordinates');
  const timestamp = tsHi * 4294967296 + tsLo;

  const padError = () => new ProtocolError('Invalid PoW challenge padding');
  const salt = decodeFixedText(payload.subarray(0, WireLayouts.PowChallengeSaltBytes), padError);
  const signature = decodeFixedText(payload.subarray(WireLayouts.PowChallengeSignatureOffset), padError);
  if (!salt || !signature) throw new ProtocolError('Incomplete PoW challenge');
  return { salt, signature, difficulty, timestamp };
}

const encoder = new TextEncoder();

export function encodePowProof(challenge: PowChallenge, nonce: string, clientNonce: string): string {
  const diff = challenge.difficulty;
  const ts = challenge.timestamp;
  if (!Number.isInteger(diff) || diff < 1 || diff > 28 || !Number.isSafeInteger(ts) || ts <= 0)
    throw new ProtocolError('Invalid PoW challenge coordinates');
  const fields = [challenge.salt, nonce, challenge.signature, clientNonce].map(value => encoder.encode(value));
  const size = WireLayouts.PowProofHeaderBytes + fields.reduce((total, field) => total + 2 + field.length, 0);
  if (Math.ceil(size / 3) * 4 > WireLimits.PowProofHeaderChars || fields.some(field => field.byteLength === 0))
    throw new ProtocolError('PoW proof exceeds its field limit');
  const bytes = new Uint8Array(size);
  bytes[0] = 70;
  bytes[1] = 80;
  bytes[2] = 79;
  bytes[3] = 87;
  bytes[4] = 1;
  bytes[5] = diff & 0xff;
  bytes[6] = (diff >>> 8) & 0xff;
  bytes[7] = (diff >>> 16) & 0xff;
  bytes[8] = (diff >>> 24) & 0xff;
  const tsLo = ts >>> 0;
  const tsHi = Math.floor(ts / 4294967296);
  bytes[9] = tsLo & 0xff;
  bytes[10] = (tsLo >>> 8) & 0xff;
  bytes[11] = (tsLo >>> 16) & 0xff;
  bytes[12] = (tsLo >>> 24) & 0xff;
  bytes[13] = tsHi & 0xff;
  bytes[14] = (tsHi >>> 8) & 0xff;
  bytes[15] = (tsHi >>> 16) & 0xff;
  bytes[16] = (tsHi >>> 24) & 0xff;
  let offset = WireLayouts.PowProofHeaderBytes;
  for (const field of fields) {
    const flen = field.length;
    bytes[offset] = flen & 0xff;
    bytes[offset + 1] = (flen >>> 8) & 0xff;
    bytes.set(field, offset + 2);
    offset += 2 + flen;
  }
  return btoa(String.fromCharCode(...bytes));
}
