/**
 * Worklet add-ons: small modules loaded into the same AudioWorkletGlobalScope
 * as crate's voice processor, the way three.js keeps optional pieces out of
 * core.
 *
 * Each add-on is plain data: a name for the per-context load ledger and the
 * bundled source as a string. Importing one is what puts its bytes in your
 * bundle, so an app pays only for the add-ons it names.
 *
 * ```ts
 * import { WebAudioRenderer, foaEncoderAddon } from 'audiocrate';
 * await renderer.loadAddon(foaEncoderAddon);
 * ```
 */
import { crateWorkletUrls } from './workletUrls';

export interface WorkletAddon {
  /** Unique per add-on. Keys the per-context ledger so each loads once. */
  readonly name: string;
  /** The bundled, self-contained worklet module. */
  readonly source: string;
}

const urlCache = new WeakMap<WorkletAddon, string[]>();

/**
 * The candidate URLs for an add-on, minted once per add-on per page (a blob
 * URL holds a copy of the source, and a revoked one cannot be loaded again).
 */
export function workletAddonUrls(addon: WorkletAddon): string[] {
  let urls = urlCache.get(addon);
  if (!urls) {
    urls = crateWorkletUrls(addon.source);
    urlCache.set(addon, urls);
  }
  return urls;
}
