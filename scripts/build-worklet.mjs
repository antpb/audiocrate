/**
 * Bundles crate's voice worklet into a form a published package can deliver.
 *
 * ## Why this exists
 *
 * An `AudioWorkletProcessor` runs in a context with no imports and no network.
 * It has to arrive as one self-contained script, fetched from a URL. Every
 * bundler solves that with its own private syntax: Vite has `?worklet` and
 * `?url`, webpack has `new Worker(new URL(...))` heuristics, esbuild has
 * `loader: file`. A library that picks one of them picks its users' bundler
 * for them.
 *
 * Audiocrate used to import `'./crate-voice-processor.ts?worklet'`, which meant
 * installing Audiocrate from npm and building with anything other than Vite plus a
 * specific local plugin failed to resolve at build time. That is fine for an
 * app inside this repo and disqualifying for a published package.
 *
 * So the worklet is bundled here, ahead of time, into two artifacts:
 *
 * 1. **`src/renderers/worklet/bundled.generated.ts`** exports the bundle as a
 *    string. `crateWorkletUrls()` turns it into blob and data URLs at runtime.
 *    This is the default path and it needs nothing from the host's bundler:
 *    it is an ordinary string constant in an ordinary module.
 * 2. **`dist/crate-voice-processor.js`** is the same bundle as a file,
 *    for a host that would rather serve it as a cacheable asset and pass its
 *    URL in. Nothing requires this; it is there because a separate file is
 *    genuinely better when you can serve one. It ships with a linked
 *    sourcemap (`crate-voice-processor.js.map`), so devtools shows the
 *    original TypeScript.
 *
 * ## The staleness problem
 *
 * A generated file checked into source control is a file that can silently
 * describe the previous version of the code. That failure is quiet and it
 * lands as "my DSP fix did nothing". `bundledWorklet.test.ts` regenerates the
 * bundle and compares, so the test suite fails rather than the user.
 *
 * ## Minified, and how to debug it anyway
 *
 * Both artifacts are minified. The inlined string is the default path for
 * every real-time user, and a string constant is the one thing a consumer's
 * minifier cannot shrink: shipping it readable cost about 74 KB raw (10 KB
 * gzip) in every app that plays audio, which is most of the library's
 * real-time footprint.
 *
 * A worklet is still the hardest place in a web app to debug: errors surface
 * as silence, against a hard realtime deadline. So the served file carries a
 * linked sourcemap instead of being readable by itself. To debug the DSP, pass
 * `workletUrl` pointing at `audiocrate/worklet` and devtools shows the
 * original source with real frames. The inlined string carries no map,
 * because a map would cost more bytes than the readable code it replaces.
 */
import { build } from 'esbuild';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { dirname, relative, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const pkg = resolve(here, '..');

/**
 * Every worklet module this package ships: crate's voice processor, then the
 * add-ons that load beside it into the same AudioWorkletGlobalScope
 * (`src/renderers/worklet/addons.ts`). Each becomes a generated string module
 * and a served file with a linked sourcemap.
 */
export const WORKLETS = [
  {
    label: 'crate worklet',
    entry: resolve(pkg, 'src/renderers/worklet/crate-voice-processor.ts'),
    generated: resolve(pkg, 'src/renderers/worklet/bundled.generated.ts'),
    dist: resolve(pkg, 'dist/crate-voice-processor.js'),
    exportName: 'CRATE_WORKLET_SOURCE',
    describe: [
      "This is crate's AudioWorklet processor: the ASL interpreter, the portable",
      'WASM kernel loader, and the message protocol, bundled into one',
      'self-contained ES module. It is a string rather than a file so that',
      'installing crate from npm requires no bundler plugin and no build step.',
      'See `scripts/build-worklet.mjs`.',
      '',
      'It is reachable only from `WebAudioRenderer`, so a host that never plays',
      'audio in real time (offline rendering, analysis, the theory package)',
      'tree-shakes it away entirely.',
    ],
  },
  {
    label: 'IR add-on',
    entry: resolve(pkg, 'src/renderers/kernels/ir-worklet-addon.ts'),
    generated: resolve(pkg, 'src/renderers/kernels/irAddon.generated.ts'),
    dist: resolve(pkg, 'dist/worklet-addons/ir.js'),
    exportName: 'IR_ADDON_SOURCE',
    describe: [
      'The IR convolution kernel as a worklet add-on, registered into the realm',
      "beside crate's voice processor. Reachable only from `irKernelAddon`.",
    ],
  },
  {
    label: 'FOA add-on',
    entry: resolve(pkg, 'src/spatial/worklet/foa-worklet-addon.ts'),
    generated: resolve(pkg, 'src/spatial/worklet/foaAddon.generated.ts'),
    dist: resolve(pkg, 'dist/worklet-addons/foa.js'),
    exportName: 'FOA_ADDON_SOURCE',
    describe: [
      'The FOA spatial encoder (`crate-foa-encoder`) as a worklet add-on.',
      'Reachable only from `foaEncoderAddon`.',
    ],
  },
];

const [VOICE] = WORKLETS;
export const WORKLET_ENTRY = VOICE.entry;
export const GENERATED_TS = VOICE.generated;
export const DIST_JS = VOICE.dist;

/**
 * Bundles one worklet entry. Minified, so the inlined string costs what the
 * code costs rather than what its whitespace and comments cost.
 *
 * With `sourcemap: true` it returns `{ code, map }` for the served file, with
 * the `sourceMappingURL` comment pointing at the map beside it.
 */
async function bundle(worklet, { sourcemap = false } = {}) {
  const result = await build({
    entryPoints: [worklet.entry],
    outfile: worklet.dist,
    bundle: true,
    write: false,
    minify: true,
    sourcemap: sourcemap ? 'linked' : false,
    sourcesContent: true,
    format: 'esm',
    platform: 'browser',
    target: 'es2022',
    legalComments: 'none',
    // The worklet realm has no `module`, and nothing in the DSP path wants it.
    // Anything that reaches for it is a bundler artifact, not crate code.
    plugins: [
      {
        name: 'stub-node-builtins',
        setup(b) {
          b.onResolve({ filter: /^(module|node:module)$/ }, () => ({
            path: 'stub',
            namespace: 'crate-stub',
          }));
          b.onLoad({ filter: /.*/, namespace: 'crate-stub' }, () => ({
            contents: 'export default {};',
            loader: 'js',
          }));
        },
      },
    ],
  });
  const code = result.outputFiles.find((f) => f.path.endsWith('.js'));
  if (!code) throw new Error(`crate: the ${worklet.label} bundle produced no output`);
  const map = result.outputFiles.find((f) => f.path.endsWith('.map'));
  return { code: code.text, map: map?.text };
}

/** An inlined worklet: minified JavaScript as a string, no sourcemap. Defaults to the voice processor. */
export async function bundleWorklet(worklet = VOICE) {
  return (await bundle(worklet)).code;
}

/** A served worklet file and its linked sourcemap. */
export async function bundleWorkletAsset(worklet = VOICE) {
  const { code, map } = await bundle(worklet, { sourcemap: true });
  if (!map) throw new Error(`crate: the ${worklet.label} asset produced no sourcemap`);
  return { code, map };
}

/**
 * The exact text of a generated string module for a given bundle.
 *
 * Shared with the staleness test so that "is the checked-in file current"
 * compares whole files rather than trying to parse the string back out.
 */
export function renderGeneratedModule(source, worklet = VOICE) {
  return [
    '/**',
    ' * GENERATED FILE. Do not edit.',
    ' *',
    " * Rebuild with `npm run build:worklet` from this package. `bundledWorklet.test.ts`",
    ' * fails if this file does not match what the current sources bundle to, so a',
    ' * stale copy is a red test rather than a DSP change that appears to do nothing.',
    ' *',
    ...worklet.describe.map((line) => (line ? ` * ${line}` : ' *')),
    ' */',
    '',
    '/** The bundled worklet module, ready to hand to `audioWorklet.addModule`. */',
    `export const ${worklet.exportName} = ${JSON.stringify(source)};`,
    '',
  ].join('\n');
}

/** True when the checked-in generated module already matches `source`. */
export async function generatedIsCurrent(source, worklet = VOICE) {
  try {
    const onDisk = await readFile(worklet.generated, 'utf8');
    return onDisk === renderGeneratedModule(source, worklet);
  } catch {
    return false;
  }
}

async function main() {
  const kb = (n) => `${(n / 1024).toFixed(1)} KB`;
  for (const worklet of WORKLETS) {
    const source = await bundleWorklet(worklet);
    const asset = await bundleWorkletAsset(worklet);
    await writeFile(worklet.generated, renderGeneratedModule(source, worklet), 'utf8');
    await mkdir(dirname(worklet.dist), { recursive: true });
    await writeFile(worklet.dist, asset.code, 'utf8');
    await writeFile(`${worklet.dist}.map`, asset.map, 'utf8');
    process.stdout.write(
      `${worklet.label}: ${kb(source.length)}\n` +
        `  ${relative(pkg, worklet.generated)} (inlined as a string)\n` +
        `  ${relative(pkg, worklet.dist)} (standalone asset, with .map)\n`,
    );
  }
}

if (process.argv[1] && resolve(process.argv[1]) === resolve(fileURLToPath(import.meta.url))) {
  main().catch((error) => {
    process.stderr.write(`${error?.stack ?? error}\n`);
    process.exit(1);
  });
}
