import type { WorkletAddon } from '../../renderers/worklet/addons';
import { FOA_ADDON_SOURCE } from './foaAddon.generated';

/**
 * The FOA spatial encoder (`crate-foa-encoder`) as a worklet add-on. Load it
 * with `renderer.loadAddon(foaEncoderAddon)` before creating a spatial
 * source's `AudioWorkletNode`.
 */
export const foaEncoderAddon: WorkletAddon = { name: 'audiocrate:foa', source: FOA_ADDON_SOURCE };
