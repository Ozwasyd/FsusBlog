import { readAvailability } from './internal/http.ts';
import { WireRoutes } from './wire-constants.generated.ts';

export async function passkeyAvailable(signal?: AbortSignal, serverAvailability?: boolean): Promise<boolean> {
  if (!globalThis.isSecureContext || typeof PublicKeyCredential !== 'function') return false;
  return serverAvailability ?? readAvailability(WireRoutes.PasskeyAvailability, signal);
}
