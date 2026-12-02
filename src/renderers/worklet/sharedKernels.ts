/**
 * Kernel factories registered by worklet add-ons rather than built into the
 * voice processor.
 *
 * Every `addModule` on one AudioContext evaluates into the same
 * `AudioWorkletGlobalScope`. So a small add-on module (the IR convolver, a
 * host's own engine) can be loaded beside crate's processor and register a
 * kernel here, and the processor finds it at `loadKernel` time. Nothing is
 * rebuilt, and an app that never loads the add-on never parses its code.
 *
 * The map lives on the global under `Symbol.for`, like the processor ledger in
 * `registerOnce.ts`, so it spans every bundle loaded into the realm: an
 * add-on built separately from the processor still reaches the same map.
 *
 * Lookup happens when a kernel is loaded, not when the processor is defined,
 * so add-on load order does not matter as long as it resolves before the
 * voice asks for its kernel.
 */
import type { KernelFactory, KernelFactoryMap } from '../kernel';

const KERNELS_KEY = Symbol.for('audiocrate.kernelFactories');

/** The realm's add-on kernel factories, by slot. */
export function sharedKernelFactories(): KernelFactoryMap {
  const scope = globalThis as unknown as Record<symbol, KernelFactoryMap | undefined>;
  let factories = scope[KERNELS_KEY];
  if (!factories) {
    factories = {};
    scope[KERNELS_KEY] = factories;
  }
  return factories;
}

/**
 * Makes `factory` available to every crate voice processor in this worklet
 * realm under `slot`. Call it from a worklet add-on module. A factory built
 * into the processor itself wins over one registered here.
 */
export function registerKernelFactory(slot: string, factory: KernelFactory): void {
  sharedKernelFactories()[slot] = factory;
}
