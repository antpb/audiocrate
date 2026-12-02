/**
 * Worklet add-ons: optional modules that load beside crate's voice processor
 * into the same AudioWorkletGlobalScope and register into it.
 *
 * The claims under test are the ones a browser would only reveal as silence:
 * the voice worklet no longer carries IR or the FOA encoder, a kernel an
 * add-on registers after the processor is defined is still found, and the
 * shipped add-on bundles actually register what they say they do. The add-on
 * sources are the generated strings the package ships, evaluated here against
 * stubbed audio-thread globals.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { defineCrateVoiceProcessor } from '../../../src/renderers/worklet/defineVoiceProcessor';
import { registerKernelFactory } from '../../../src/renderers/worklet/sharedKernels';
import { irKernelFactory, IR_KERNEL_SLOT } from '../../../src/renderers/kernels/irKernel';
import { irKernelAddon } from '../../../src/renderers/kernels/irAddon';
import { foaEncoderAddon } from '../../../src/spatial/worklet/foaAddon';
import { FOA_ENCODER_PROCESSOR } from '../../../src/spatial/worklet/defineFoaEncoder';
import { CRATE_WORKLET_SOURCE } from '../../../src/renderers/worklet/workletUrls';
import { kernel } from '../../../src/asl/builders';
import { AudioMaterial } from '../../../src/graph/AudioMaterial';

interface FakePort {
  onmessage: ((event: { data: unknown }) => void) | null;
  posted: Array<Record<string, unknown>>;
  postMessage(message: Record<string, unknown>): void;
}

type ProcessorClass = new (options?: { processorOptions?: unknown }) => { port: FakePort };

const globals = globalThis as unknown as Record<string | symbol, unknown>;
let registered: Map<string, ProcessorClass>;

beforeEach(() => {
  registered = new Map();
  globals.sampleRate = 48000;
  globals.currentTime = 0;
  globals.AudioWorkletProcessor = class {
    port: FakePort = {
      onmessage: null,
      posted: [],
      postMessage(message) {
        this.posted.push(message);
      },
    };
  };
  globals.registerProcessor = (name: string, cls: unknown) => {
    if (registered.has(name)) throw new Error(`NotSupportedError: ${name} already registered`);
    registered.set(name, cls as ProcessorClass);
  };
  // A fresh worklet realm: no processors, no add-on kernels.
  delete globals[Symbol.for('audiocrate.registeredProcessors')];
  delete globals[Symbol.for('audiocrate.kernelFactories')];
});

afterEach(() => {
  delete globals.sampleRate;
  delete globals.currentTime;
  delete globals.AudioWorkletProcessor;
  delete globals.registerProcessor;
  vi.restoreAllMocks();
});

async function waitForKernel(port: FakePort, slot: string): Promise<Record<string, unknown>> {
  for (let i = 0; i < 200; i++) {
    const message = port.posted.find(
      (m) => m.slot === slot && (m.type === 'kernelReady' || m.type === 'kernelError'),
    );
    if (message) return message;
    await new Promise((resolve) => setTimeout(resolve, 1));
  }
  throw new Error(`no kernelReady/kernelError for "${slot}"`);
}

const irGraph = new AudioMaterial({
  name: 'IR test',
  kind: 'ir.test',
  params: {},
  graph: ({ input }) => kernel.seam(IR_KERNEL_SLOT, input),
}).graph;

function voiceWithIrGraph(): { port: FakePort } {
  defineCrateVoiceProcessor('addon-test', {});
  return new (registered.get('addon-test')!)({ processorOptions: { graph: irGraph } });
}

/** Evaluates a shipped worklet module the way `addModule` would, in this realm. */
function evaluate(source: string): void {
  new Function(source)();
}

describe('the voice worklet without add-ons', () => {
  it('registers no FOA encoder', () => {
    defineCrateVoiceProcessor('addon-test', {});
    expect(registered.has(FOA_ENCODER_PROCESSOR)).toBe(false);
  });

  it('does not carry the convolver or the encoder in its bundle', () => {
    expect(CRATE_WORKLET_SOURCE).not.toContain(FOA_ENCODER_PROCESSOR);
    expect(irKernelAddon.source.length).toBeGreaterThan(1000);
    expect(CRATE_WORKLET_SOURCE).not.toContain(irKernelAddon.source.slice(0, 200));
  });

  it('refuses the IR slot and says to load the add-on', async () => {
    const voice = voiceWithIrGraph();
    voice.port.onmessage!({ data: { type: 'loadKernel', slot: IR_KERNEL_SLOT, payload: {} } });
    const answer = await waitForKernel(voice.port, IR_KERNEL_SLOT);
    expect(answer.type).toBe('kernelError');
    expect(String(answer.message)).toMatch(/loadAddon/);
  });
});

describe('kernels registered by an add-on', () => {
  it('are found even when registered after the processor is defined', async () => {
    const voice = voiceWithIrGraph();
    registerKernelFactory(IR_KERNEL_SLOT, irKernelFactory);
    voice.port.onmessage!({ data: { type: 'loadKernel', slot: IR_KERNEL_SLOT, payload: {} } });
    expect((await waitForKernel(voice.port, IR_KERNEL_SLOT)).type).toBe('kernelReady');
  });

  it('come from the shipped IR add-on bundle', async () => {
    const voice = voiceWithIrGraph();
    evaluate(irKernelAddon.source);
    voice.port.onmessage!({ data: { type: 'loadKernel', slot: IR_KERNEL_SLOT, payload: {} } });
    expect((await waitForKernel(voice.port, IR_KERNEL_SLOT)).type).toBe('kernelReady');
  });
});

describe('the shipped FOA add-on bundle', () => {
  it('registers crate-foa-encoder', () => {
    evaluate(foaEncoderAddon.source);
    expect(registered.has(FOA_ENCODER_PROCESSOR)).toBe(true);
  });

  it('skips silently when the encoder is already registered', () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    evaluate(foaEncoderAddon.source);
    evaluate(foaEncoderAddon.source);
    expect(registered.has(FOA_ENCODER_PROCESSOR)).toBe(true);
    expect(warn).not.toHaveBeenCalled();
  });
});
