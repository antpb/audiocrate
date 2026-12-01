/**
 * hc_dynEQ and hc_send on the web: the ported kernel (dsp/dyneq_kernel.cpp
 * in WASM) and the envelope bus between them. Needs wasm/build_dyneq.sh.
 */
import fs from 'node:fs';
import { afterEach, describe, expect, it } from 'vitest';
import { dyneqKernelFactory, sendKernelFactory } from './kernel';
import { dyneqParams } from './params';
import { dyneqPlugin, sendPlugin, envelopeBusTracks, createDyneqMaterial, DYNEQ_LIMITER_LATENCY_SAMPLES } from './plugin';
import { AU_TYPE_EFFECT, AU_TYPE_MUSIC_EFFECT, AudioMaterialRegistry, decodeAddressedParams, mapPluginSlot } from './crate';
import type { DyneqLimiterReadout } from './kernel';

const SR = 48000;
const WASM = new URL('../wasm/dist/dyneq.wasm', import.meta.url);
const wasm = () => fs.readFileSync(WASM).buffer.slice(0) as ArrayBuffer;
const g = globalThis as unknown as { currentTime: number };
const defaults = () => Object.fromEntries(Object.entries(dyneqParams).map(([k, d]) => [k, d.default]));

function sine(freq: number, amp: number, from: number) {
  return Float32Array.from({ length: 128 }, (_, i) => amp * Math.sin((2 * Math.PI * freq * (from + i)) / SR));
}

async function dyneq(params: Record<string, number>) {
  const k = (await dyneqKernelFactory(SR, { wasm: wasm() }))!;
  k.applyParams!({ ...defaults(), ...params });
  return k;
}

/** Renders `seconds` of a tone through `k`, returning the peak of the last 0.1 s. */
function run(k: Awaited<ReturnType<typeof dyneq>>, freq: number, seconds: number, each?: (block: number) => void) {
  const blocks = Math.round((seconds * SR) / 128);
  const tail = Math.round((0.1 * SR) / 128);
  let peak = 0;
  for (let b = 0; b < blocks; b++) {
    each?.(b);
    const input = sine(freq, 0.25, b * 128);
    const l = new Float32Array(128);
    const r = new Float32Array(128);
    k.processSource!(input, input, l, r);
    g.currentTime += 128 / SR;
    if (b >= blocks - tail) for (const v of l) peak = Math.max(peak, Math.abs(v));
  }
  return peak;
}

describe.skipIf(!fs.existsSync(WASM))('hc_dynEQ', () => {
  afterEach(() => {
    g.currentTime = 0;
  });

  it('maps both of the AU registrations and hc_send', () => {
    const registry = new AudioMaterialRegistry().registerAll([dyneqPlugin, sendPlugin]);
    const slot = (type: number, sub: number) => mapPluginSlot({ componentType: type, componentSubType: sub, componentManufacturer: 0x4e414d70 }, null, registry);
    expect(slot(AU_TYPE_EFFECT, 0x64796571).kind).toBe('dyneq');
    expect(slot(AU_TYPE_MUSIC_EFFECT, 0x64796571).kind).toBe('dyneq');
    expect(slot(AU_TYPE_EFFECT, 0x73656e64).kind).toBe('send');
  });

  it('passes audio through untouched at its defaults, after the fade-in', async () => {
    const k = await dyneq({});
    for (let b = 0; b < 10; b++) k.processSource!(sine(440, 0.3, b * 128), null, new Float32Array(128), new Float32Array(128));
    const input = sine(440, 0.3, 1280);
    const out = new Float32Array(128);
    k.processSource!(input, null, out, new Float32Array(128));
    expect(Array.from(out)).toEqual(Array.from(input));
  });

  it('boosts a band by its gain at the band centre', async () => {
    const k = await dyneq({ eqBand3: 6.0206 });
    expect(run(k, 3500, 0.5) / 0.25).toBeCloseTo(2, 1);
  });

  it('ducks a band by its depth while a send plays at full scale, and lets go when it stops', async () => {
    const send = (await sendKernelFactory(SR, {}))!;
    send.applyParams!({ sendLevel: 1 });
    const k = await dyneq({ duckDepth2: -12, duckAttack: 5, duckRelease: 50 });
    const kick = new Float32Array(128).fill(1);
    const pushSend = () => send.processSource!(kick, kick, new Float32Array(128), new Float32Array(128));
    const ducked = run(k, 1200, 0.5, pushSend);
    expect(20 * Math.log10(ducked / 0.25)).toBeCloseTo(-12, 0);
    // The send stops rendering: after 150 ms it is stale, and the duck releases.
    const back = run(k, 1200, 1);
    expect(20 * Math.log10(back / 0.25)).toBeCloseTo(0, 0);
    send.dispose!();
  });

  it('compresses and makes up as the AU does with this song\'s settings', async () => {
    // Track 2's dynEQ in "November 22 Song": thresh -12.8, makeup +8, EQ lifts.
    const k = await dyneq({ eqBand2: 2.12, eqBand3: 6.82, eqBand4: 3.616, compThresh: -12.781, compMakeup: 7.951 });
    const out = run(k, 1000, 1);
    expect(out).toBeGreaterThan(0.25 * 1.5); // louder than in, by a lot: the layer the web was missing
  });

  // ── FINISH stage: the limiter ──────────────────────────────────────────────

  /** Renders `seconds` of `signal(i)` in 128-frame blocks, returning the left output. */
  function render(k: Awaited<ReturnType<typeof dyneq>>, seconds: number, signal: (i: number) => number) {
    const total = Math.round((seconds * SR) / 128) * 128;
    const out = new Float32Array(total);
    for (let at = 0; at < total; at += 128) {
      const input = Float32Array.from({ length: 128 }, (_, i) => signal(at + i));
      const l = new Float32Array(128);
      k.processSource!(input, input, l, new Float32Array(128));
      out.set(l, at);
    }
    return out;
  }
  const limiter = (k: Awaited<ReturnType<typeof dyneq>>) => (k.poll!() as { limiter: DyneqLimiterReadout }).limiter;
  /** A tone with a beat, so there are peaks to limit and a level to measure. */
  const pulse = (i: number) => 0.3 * Math.sin((2 * Math.PI * 220 * i) / SR) * (0.35 + 0.65 * Math.exp(-((i % 24000) / SR) * 9));

  it('leaves a project saved before the limiter with the stage off', async () => {
    // What an old fullState decodes to: EQ and comp values, nothing at 60..65.
    const decoded = decodeAddressedParams({ param_10: 3, param_40: -12 }, dyneqParams);
    expect(Object.keys(decoded).filter((name) => name.startsWith('lim'))).toEqual([]);
    expect(dyneqParams.limOn!.default).toBe(0);
    expect(decodeAddressedParams({ param_61: 40, param_62: -9 }, dyneqParams)).toEqual({ limPush: 18, limCeiling: -6 });

    const k = await dyneq(decoded);
    expect(k.latencySamples!()).toBe(0);
    const material = createDyneqMaterial();
    expect(dyneqPlugin.latencySamples!(material)).toBe(0);
    material.setParam('limOn', 1);
    expect(dyneqPlugin.latencySamples!(material)).toBe(DYNEQ_LIMITER_LATENCY_SAMPLES);
  });

  it('with the limiter on and nothing to limit, is the input delayed by its reported latency', async () => {
    const k = await dyneq({ limOn: 1 });
    const latency = k.latencySamples!();
    expect(latency).toBe(DYNEQ_LIMITER_LATENCY_SAMPLES);
    const signal = (i: number) => 0.2 * Math.sin((2 * Math.PI * 440 * i) / SR);
    const out = render(k, 0.5, signal);
    for (let i = 4096; i < out.length; i += 97) expect(out[i]).toBe(Math.fround(signal(i - latency)));
  });

  it('holds the ceiling however hard it is pushed', async () => {
    const ceiling = 10 ** (-1 / 20);
    const k = await dyneq({ limOn: 1, limPush: 18, limCeiling: -1 });
    const out = render(k, 2, (i) => 0.9 * Math.sin((2 * Math.PI * 97 * i) / SR) + 0.3 * Math.sin((2 * Math.PI * 3100 * i) / SR));
    let peak = 0;
    for (let i = 4096; i < out.length; i++) peak = Math.max(peak, Math.abs(out[i]!));
    expect(peak).toBeLessThanOrEqual(ceiling + 1e-6);
    expect(peak).toBeGreaterThan(ceiling * 0.8); // and it is loud, not just safe
    expect(limiter(k).gainReductionDb).toBeLessThan(-6);
  });

  it('reports a MATCH push that lands the song on its target in one go', async () => {
    const listen = await dyneq({ limOn: 1, limPush: 0, limTarget: -12 });
    expect(limiter(listen).songLufs).toBeNull();
    render(listen, 8, pulse);
    const heard = limiter(listen);
    expect(heard.songLufs).not.toBeNull();
    expect(heard.heardSeconds).toBeGreaterThan(6);
    expect(heard.matchPush).toBeGreaterThan(1);

    const matched = await dyneq({ limOn: 1, limPush: heard.matchPush, limTarget: -12 });
    render(matched, 8, pulse);
    expect(Math.abs(limiter(matched).songLufs! - -12)).toBeLessThan(0.5);
  });

  it('takes reduction out of the low band when RELIEF is up and the lows overflow', async () => {
    const bassy = (i: number) => 0.8 * Math.sin((2 * Math.PI * 80 * i) / SR) + 0.1 * Math.sin((2 * Math.PI * 2500 * i) / SR);
    const plain = await dyneq({ limOn: 1, limPush: 9 });
    const relieved = await dyneq({ limOn: 1, limPush: 9, limRelief: 1 });
    render(plain, 1, bassy);
    render(relieved, 1, bassy);
    const dips = limiter(relieved).reliefDb;
    expect(dips[0]).toBeLessThan(-2);
    expect(dips[0]).toBeLessThan(dips[3]!);
    expect(limiter(plain).reliefDb).toEqual([0, 0, 0, 0, 0]);
    expect(limiter(relieved).gainReductionDb).toBeGreaterThan(limiter(plain).gainReductionDb);
  });

  it('keeps the dynEQ and send tracks together only when a send exists', () => {
    const t = (...kinds: string[]) => ({ materials: { list: kinds.map((kind) => ({ kind })) } });
    const pad = t('dyneq');
    const kick = t('send');
    expect(envelopeBusTracks([pad, t()]).size).toBe(0);
    expect([...envelopeBusTracks([pad, kick, t()])]).toEqual([pad, kick]);
  });
});
