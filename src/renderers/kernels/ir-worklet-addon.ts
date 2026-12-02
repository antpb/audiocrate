/**
 * Worklet add-on entry: the IR convolution kernel.
 *
 * Bundled on its own by `scripts/build-worklet.mjs` and loaded beside crate's
 * voice processor with `renderer.loadAddon(irKernelAddon)`. `irPlugin` does
 * that for you before it loads the kernel, so the IR material works with no
 * host change and an app that never uses IR never parses the convolver.
 */
import { registerKernelFactory } from '../worklet/sharedKernels';
import { IR_KERNEL_SLOT, irKernelFactory } from './irKernel';

registerKernelFactory(IR_KERNEL_SLOT, irKernelFactory);
