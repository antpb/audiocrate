/**
 * The audio-thread half: hc_dynEQ in WASM (dsp/dyneq_kernel.cpp, the AU's
 * kernel ported verbatim), hc_send in plain JS (it copies its input and
 * publishes a peak, nothing a binary would speed up). Both meet on the
 * worklet realm's envelope bus (`envelopeBus.ts`).
 */
import createDyneqModule, { type DyneqModule } from '../wasm/dist/dyneq.js';
import type { KernelFactory, KernelProcessor } from './crate';
import { dyneqParams, sendParams } from './params';
import { claimSendSlot, publishSend, readSendMax, releaseSendSlot } from './envelopeBus';

export { DYNEQ_KERNEL_SLOT, SEND_KERNEL_SLOT } from './kernelSlot';

/** What `poll()` reports for the FINISH stage (the AU's limiter glass). */
export interface DyneqLimiterReadout {
  /** Deepest limiter gain over the last block, dB (0 = not limiting). */
  gainReductionDb: number;
  /** Integrated LUFS the limiter delivers at the current PUSH for everything heard; null until about 3 s. */
  songLufs: number | null;
  /** LUFS of the last 3 s after the limiter; null until measured. */
  shortLufs: number | null;
  heardSeconds: number;
  /** Current RELIEF dip per EQ band, dB (<= 0). */
  reliefDb: number[];
  /** The `limPush` that lands the heard audio on `limTarget`: what the AU's MATCH pad sets. */
  matchPush: number;
}

export interface DyneqKernelPayload {
  /** `dyneq.wasm` bytes. */
  wasm: ArrayBuffer;
}

const MAX_FRAMES = 128;
const DYNEQ_ADDRESSES = Object.entries(dyneqParams).map(([name, d]) => [name, d.address!] as const);

let modulePromise: Promise<DyneqModule> | null = null;

class DyneqKernel implements KernelProcessor {
  private readonly last = new Map<string, number>();

  constructor(private readonly mod: DyneqModule, private handle: number) {}

  applyParams(params: Record<string, number>): void {
    if (!this.handle) return;
    for (const [name, address] of DYNEQ_ADDRESSES) {
      const value = params[name];
      if (value === undefined || this.last.get(name) === value) continue;
      this.last.set(name, value);
      this.mod._dyneq_set_param(this.handle, address, value);
    }
  }

  processSource(inputL: Float32Array, inputR: Float32Array | null, outputL: Float32Array, outputR: Float32Array | null): void {
    if (!this.handle) {
      outputL.set(inputL);
      outputR?.set(inputR ?? inputL);
      return;
    }
    const mod = this.mod;
    for (let offset = 0; offset < outputL.length; offset += MAX_FRAMES) {
      const frames = Math.min(MAX_FRAMES, outputL.length - offset);
      // The AU reads the bus once per block, before it renders.
      const bus = readSendMax();
      let heap = mod.HEAPF32;
      heap.set(inputL.subarray(offset, offset + frames), mod._dyneq_buffer(this.handle, 0) >> 2);
      if (inputR) heap.set(inputR.subarray(offset, offset + frames), mod._dyneq_buffer(this.handle, 1) >> 2);
      mod._dyneq_process(this.handle, frames, inputR ? 1 : 0, bus);
      heap = mod.HEAPF32;
      const l = mod._dyneq_buffer(this.handle, 2) >> 2;
      const r = mod._dyneq_buffer(this.handle, 3) >> 2;
      outputL.set(heap.subarray(l, l + frames), offset);
      outputR?.set(heap.subarray(r, r + frames), offset);
    }
  }

  poll(): unknown {
    if (!this.handle) return undefined;
    const mod = this.mod;
    const h = this.handle;
    const lufs = (v: number) => (v > -99 ? v : null);
    const limiter: DyneqLimiterReadout = {
      gainReductionDb: mod._dyneq_lim_reduction_db(h),
      songLufs: lufs(mod._dyneq_lim_song(h)),
      shortLufs: lufs(mod._dyneq_lim_short(h)),
      heardSeconds: mod._dyneq_lim_heard(h),
      reliefDb: [0, 1, 2, 3, 4].map((band) => mod._dyneq_lim_relief_db(h, band)),
      matchPush: mod._dyneq_lim_match_push(h),
    };
    return { follower: mod._dyneq_follower(h), gainReduction: mod._dyneq_gain_reduction(h), limiter };
  }

  /** The limiter's lookahead, and only while it is on (108 frames at 48 kHz). */
  latencySamples(): number {
    return this.handle ? this.mod._dyneq_latency(this.handle) : 0;
  }

  dispose(): void {
    if (!this.handle) return;
    this.mod._dyneq_destroy(this.handle);
    this.handle = 0;
  }
}

export const dyneqKernelFactory: KernelFactory = async (sampleRate, payload) => {
  const { wasm } = (payload ?? {}) as DyneqKernelPayload;
  if (!wasm) throw new Error('dynEQ kernel needs dyneq.wasm bytes in its payload');
  modulePromise ??= createDyneqModule({ wasmBinary: wasm.slice(0), locateFile: (path) => path });
  const mod = await modulePromise;
  return new DyneqKernel(mod, mod._dyneq_create(sampleRate, MAX_FRAMES));
};

class SendKernel implements KernelProcessor {
  private level = sendParams.sendLevel!.default;
  private slot = claimSendSlot();

  applyParams(params: Record<string, number>): void {
    const value = params.sendLevel;
    if (value !== undefined) this.level = value;
  }

  processSource(inputL: Float32Array, inputR: Float32Array | null, outputL: Float32Array, outputR: Float32Array | null): void {
    // Bit-exact passthrough, always; the audio is never the send's to change.
    outputL.set(inputL);
    outputR?.set(inputR ?? inputL);
    let peak = 0;
    for (const channel of inputR ? [inputL, inputR] : [inputL]) {
      for (let i = 0; i < channel.length; i++) {
        const m = Math.abs(channel[i]!);
        if (m > peak) peak = m;
      }
    }
    publishSend(this.slot, Math.fround(peak * this.level));
  }

  dispose(): void {
    releaseSendSlot(this.slot);
  }
}

export const sendKernelFactory: KernelFactory = async () => new SendKernel();
