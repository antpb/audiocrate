import type { WorkletAddon } from '../worklet/addons';
import { IR_ADDON_SOURCE } from './irAddon.generated';

/**
 * The IR convolution kernel as a worklet add-on. `irPlugin` loads it before
 * binding a live IR voice; load it yourself only if you drive the `ir` kernel
 * slot without that plugin.
 */
export const irKernelAddon: WorkletAddon = { name: 'audiocrate:ir', source: IR_ADDON_SOURCE };
