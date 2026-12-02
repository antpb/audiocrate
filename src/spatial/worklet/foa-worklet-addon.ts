/**
 * Worklet add-on entry: the FOA spatial encoder (`crate-foa-encoder`).
 *
 * Bundled on its own by `scripts/build-worklet.mjs` and loaded with
 * `renderer.loadAddon(foaEncoderAddon)` before creating a spatial source
 * node. Skips registration silently when the host's own worklet build
 * already carries the encoder, so loading it is always safe.
 */
import { isProcessorRegistered } from '../../renderers/worklet/registerOnce';
import { defineCrateFoaEncoder, FOA_ENCODER_PROCESSOR } from './defineFoaEncoder';

if (!isProcessorRegistered(FOA_ENCODER_PROCESSOR)) defineCrateFoaEncoder();
